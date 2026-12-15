/**
 * @file    app_fcty.c
 * @brief   FCTY 工厂测试协议族：帧探测、任务分派、内部 485 命令
 *
 * 帧格式: 0x5A5A5A5A (4B) | seq (4B) | cmd (4B) | len (4B) | data | CRC32 (4B)
 * 承载于 RS485 + UDP；上位机功能号按子集分片（见 app_fcty.h）。
 */

#include "app_fcty.h"

#include "FreeRTOS.h"
#include "initcall.h"

#include "pl_crc.h"
#include "pl_net.h"
#include "pl_task.h"

#include "app_rs485.h"
#include "app_udp.h"
#include "app_flash_cfg.h"
#include "app_fcty_cmd.h"

#include "app_screen.h"
#include "pl_rtc.h"
#include "pl_sys.h"
#include "pl_iwdg.h"

#include <string.h>

/* ---- IAP 记录镜像同步 ----
 * IAP 记录里的 net_cfg 唯一职责 = 镜像 main app 当前使用的网络参数（供 Recovery 上报）。
 * 触发有两条：pl_net 的 IP 变更监听（任何协议调 pl_net_set_ip 都会走到），
 * 以及上电对账一次（兜底"本上电周期没有 set_ip 调用"的场景）。
 *
 * 实际写入**延迟到本任务里做**：内部 Flash 擦除会硬停总线，不该阻塞改 IP 的调用方。
 *
 * 上电对账的取源是**运行态**（app_flash_cfg_sync_from_runtime → pl_net_get_ip），
 * 因此必须跑在"各协议把自己的地址应用到运行态"之后。这个顺序由启动结构保证、
 * 不依赖任何初值：`_init_task` 以 osPriorityHigh 同步跑完整个 initcall_run_sw，
 * 而 app_fcty_task 是 osPriorityNormal —— LDI 的 sw_post(4) initcall
 * （app_ldi_ctx_init，两条分支都调 pl_net_set_ip）必定先于本任务首次取队列超时
 * （100ms）完成，也就先于第一次对账。若把本任务提到 High、或让某个 initcall 让出
 * CPU，上电对账会读到编译期默认值并把记录写歪（现场"LDI 报的 / 实际运行的 /
 * 记录里的"三者漂移），届时正确的修法是"把对账推迟到 LDI 应用之后"（例如改由
 * IP 变更监听被动触发），而不是去调这个初值。 */
static volatile bool s_sync_pending = true; /* 初始 true：上电必须对账一次 */

static void _fcty_ip_change_cb(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4])
{
    (void)ip;
    (void)mask;
    (void)gw;
    s_sync_pending = true;
}
#include "pl_mem.h"

/* ---- proto_fcty_queue 静态分配 ---- */
#define FCTY_PAYLOAD_MAX (1044U) /* FCTY_FRAME_MAX_LEN * 4 */
#define FCTY_MSG_SIZE    (sizeof(app_dispatch_msg_t) + FCTY_PAYLOAD_MAX)

static StaticQueue_t s_fcty_queue_cb;
static uint8_t s_fcty_queue_buf[2 * FCTY_MSG_SIZE] PL_CCMRAM;
static const osMessageQueueAttr_t s_fcty_queue_attr = {
    .name    = "proto_fcty_queue",
    .cb_mem  = &s_fcty_queue_cb,
    .cb_size = sizeof(s_fcty_queue_cb),
    .mq_mem  = s_fcty_queue_buf,
    .mq_size = sizeof(s_fcty_queue_buf),
};

static osMessageQueueId_t s_fcty_msg_queue;
static osThreadId_t s_fcty_task_handle;
static const osThreadAttr_t s_fcty_task_attr = {
    .name       = "app_fcty_task",
    .stack_size = 384 * 4,
    .priority   = (osPriority_t)osPriorityNormal,
};

/* ---- 协议控制块：协议自有缓冲区与队列，静态持有 ----
 * RB 容量必须**严格大于**传输层单次最大写入：ring buffer 保留一个空槽来区分满/空
 * （rb_space = size - avail - 1），所以装下 N 字节需要 size ≥ N+1。取相等的值会
 * 让 rb_write 静默截掉尾巴那一字节，帧尾被切 → CRC 失败 → 整帧丢。
 * 本协议承载 RS485/RS232（DMA 单次可达 2048）与 UDP，故取 2112 = 2048 + 余量。 */
RB_DEFINE_ATTR(s_fcty_rb, 2112, PL_CCMRAM); /**< max(2 × 最长帧 1044, 单次最大写入 2048 + 1) */

/** @brief 判断命令是否不走接收事件监听（工厂控制命令 / 非上位机命令）
 *
 *  工厂测试进行中，亮度/颜色/程序编码/远程 TEST 等工厂命令本身不能把测试打断；
 *  其余上位机命令仍视为普通指令，触发工厂测试中止。
 *  @param cmd 完整命令码
 *  @return true = 控制类命令（抑制监听） */
bool app_fcty_is_control_cmd(uint32_t cmd)
{
    const uint32_t dir  = (cmd >> 8) & 0xFFU;
    const uint32_t addr = (cmd >> 16) & 0xFFFFU;
    if (dir != 0x4BU || addr != 0U) return true; /* 内部/非上位机命令空间不触发中止 */

    const uint8_t fn = (uint8_t)(cmd & 0xFFU);
    return (fn >= FCTY_FN_FACTORY_MIN && fn <= FCTY_FN_FACTORY_MAX);
}

static const app_pcb_ops_t s_fcty_ops = {
    .probe          = app_fcty_probe_frame,
    .cmd_of         = app_fcty_frame_cmd,
    .is_control_cmd = app_fcty_is_control_cmd,
};

static app_pcb_t s_fcty_pcb = {
    .name        = "fcty",
    .ops         = &s_fcty_ops,
    .rb          = &s_fcty_rb,
    .payload_max = FCTY_PAYLOAD_MAX,
};

static_assert(FCTY_PAYLOAD_MAX <= FRAME_DATA_MAX_LEN, "FCTY 最长帧超过框架暂存上限");

app_pcb_t *app_fcty_pcb(void)
{
    return &s_fcty_pcb;
}

/* ---- 协议模块自注册 ---- */
[[maybe_unused]] static void _fcty_module_init(void)
{
    rb_init(&s_fcty_rb, "fcty");

    /* 队列在 initcall 内建好：通道任务可能早于协议任务首次运行就投递帧，
       晚建会留下"向空队列投递"的窗口 */
    s_fcty_msg_queue = osMessageQueueNew(2, FCTY_MSG_SIZE, &s_fcty_queue_attr);
    s_fcty_pcb.queue = s_fcty_msg_queue;

    /* 绑定两块板都有的通道。板级特有的通道（如 3833024 的 RS232）不在这里直接绑：
       本文件登记名字，板级通道用 app_dispatch_offer_ccb() 说明"这路留给 fcty"，
       由框架配对 —— 双方都不需要认识对方的具体符号。 */
    app_dispatch_bind(&s_fcty_pcb, app_rs485_ccb());
    app_dispatch_bind(&s_fcty_pcb, app_udp_ccb());
    (void)app_dispatch_register_pcb(&s_fcty_pcb);

    /* 注册 IP 变更监听：任何协议改 IP 都触发 IAP 记录的镜像同步 */
    pl_net_register_ip_listener(_fcty_ip_change_cb);

    /* 创建协议处理任务 */
    s_fcty_task_handle = pl_task_new(app_fcty_task, nullptr, &s_fcty_task_attr);
}
/* sw_post(4)：让"读配置"排在"加载配置"之后（cfg 调度器在 sw_app(3) 执行加载遍）。
   同层 initcall 的相对次序 = 链接顺序 = 构建清单文件次序，移动源文件即改变，
   不能用同层顺序表达依赖。 */
sw_post_initcall(_fcty_module_init);

/* ================================================================
 *  任务实现
 * ================================================================ */

uint32_t app_fcty_frame_cmd(const uint8_t *frame, uint16_t len)
{
    if (len < sizeof(app_fcty_frame_t)) return 0U;
    return ((const app_fcty_frame_t *)frame)->cmd;
}

void app_fcty_send_internal(uint32_t cmd, uint32_t seq, uint32_t len, const uint32_t *data)
{
    static uint32_t tx[FCTY_FRAME_MAX_LEN] = {0};

    app_fcty_frame_t *f = (app_fcty_frame_t *)tx;
    f->head            = 0x5A5A5A5A;
    f->seq             = seq;
    f->cmd             = cmd;
    f->len             = len;
    if (len != 0U && data != NULL)
        memcpy(f->data_crc, data, len * sizeof(uint32_t));
    f->data_crc[len] = pl_crc32_calc(pl_crc_get_handle(), (uint8_t *)tx, sizeof(app_fcty_frame_t) + len * sizeof(uint32_t));

    app_ccb_send_to(app_rs485_ccb(), NULL, (uint8_t *)tx,
                    sizeof(app_fcty_frame_t) + len * sizeof(uint32_t) + sizeof(uint32_t));
}

bool app_fcty_wait_internal_ack(uint32_t expect_cmd, uint32_t timeout_ms)
{
    static uint8_t msg_buf[FCTY_MSG_SIZE];
    app_dispatch_msg_t *m = (app_dispatch_msg_t *)msg_buf;
    uint32_t t0           = osKernelGetTickCount();

    while ((osKernelGetTickCount() - t0) < timeout_ms) {
        if (osMessageQueueGet(s_fcty_msg_queue, m, NULL, 10) != osOK)
            continue;

        app_fcty_frame_t *f = (app_fcty_frame_t *)m->data;
        if (f->cmd == expect_cmd)
            return true;
    }
    return false;
}

/** @brief 内部 485 请求（0x4Cxx）：main app 支持 0x10 查询、0x14 进 Recovery、0x15 重启 */
static void _fcty_handle_internal(app_fcty_frame_t *f)
{
    app_flash_cfg_sys_info_t cfg = *g_flash_cfg_sys_info;
    uint32_t id                  = f->cmd & 0xFFU;

    switch (id) {
    case 0x10U: {
        /* 主卡不由本机应答：避免主/从两张卡都回 0x10 */
        if (app_screen_is_master()) return;
        uint32_t out[4] = {0U /* main app */, cfg.app_info.size, cfg.app_info.crc32, cfg.update_status};
        app_fcty_send_internal(0x0000BC10U, f->seq, 4U, out);
        break;
    }
    case 0x14U: {
        if (app_screen_is_master()) {
            uint32_t st = 2U;
            app_fcty_send_internal(0x0000BC14U, f->seq, 1U, &st);
            return;
        }
        cfg.role = APP_FLASH_CFG_ROLE_SLAVE;
        app_flash_cfg_edit_config(&cfg);
        pl_rtc_bkup_write(pl_rtc_get_handle(), 0, FLAG_FORCE_UPDATE);
        uint32_t st = 0U;
        app_fcty_send_internal(0x0000BC14U, f->seq, 1U, &st);
        osDelay(50);
        pl_iwdg_refresh(pl_iwdg_get_handle());
        pl_system_reset();
        break;
    }
    case 0x15U: {
        /* 主卡重启从卡：回 ACK 后按请求的 delay 复位；主卡自身收到总线回显不应答 */
        if (app_screen_is_master()) {
            uint32_t st = 2U;
            app_fcty_send_internal(0x0000BC15U, f->seq, 1U, &st);
            return;
        }
        uint32_t delay_ms = (f->len >= 1U) ? f->data_crc[0] : 100U;
        if (delay_ms > 5000U) delay_ms = 5000U;
        if (delay_ms < 20U) delay_ms = 20U;

        uint32_t st = 0U;
        app_fcty_send_internal(0x0000BC15U, f->seq, 1U, &st);
        osDelay(delay_ms);
        pl_iwdg_refresh(pl_iwdg_get_handle());
        pl_system_reset();
        break;
    }
    default: {
        uint32_t st = 2U;
        app_fcty_send_internal(0x0000BC00U | id, f->seq, 1U, &st);
        break;
    }
    }
}

/** @brief FCTY 协议族处理任务：阻塞等待帧队列 → 按功能号分片分派 */
void app_fcty_task(void *argument)
{
    (void)argument;

    static uint8_t _msg_buf[FCTY_MSG_SIZE];
    app_dispatch_msg_t *msg = (app_dispatch_msg_t *)_msg_buf;

    for (;;) {
        /* 带超时地取帧：空闲窗口用来做 IAP 记录的镜像同步（延迟写，不阻塞改 IP 的调用方） */
        if (osOK != osMessageQueueGet(s_fcty_msg_queue, msg, NULL, 100)) {
            if (s_sync_pending) {
                s_sync_pending = false;
                app_flash_cfg_sync_from_runtime(); /* 内部内容去重，无变化零擦写 */
            }
            continue;
        }

        app_fcty_frame_t *frame_data = (app_fcty_frame_t *)msg->data;

        /* 按完整命令码的方向字节路由：
         *   0x00004Bxx 上位机 → 协议族命令分派（升级 0x00~0x0F / 工厂 0x20~0x2F）
         *   0x00014Cxx 主卡→从卡 → 内部请求（0x10/0x14/0x15 在 main app 也要应答）
         *   其余（含 0x0000BCxx）忽略 */
        uint32_t dir  = (frame_data->cmd >> 8) & 0xFFU;
        uint32_t addr = (frame_data->cmd >> 16) & 0xFFFFU;

        if (dir == 0x4BU && addr == 0U) {
            app_fcty_cmd_dispatch(msg->ccb, frame_data);
        } else if (dir == 0x4CU && addr == 1U) {
            /* 内部命令只认 RS485 通道：网口上来的 0x4C 一律当伪造，避免被一条
               UDP 包骗去改角色/复位 */
            if (msg->ccb == app_rs485_ccb())
                _fcty_handle_internal(frame_data);
        }
    }
}

/**
 * @brief   FCTY 帧探测函数
 *
 * 检测 0x5A5A5A5A 帧头 → 校验 len 合法性 (<=256) → CRC32 验证 → 返回完整帧长度
 * @retval APP_PCB_PROBE_STATE_READY  帧就绪
 * @retval APP_PCB_PROBE_STATE_WAIT   数据不足
 * @retval APP_PCB_PROBE_STATE_FAKE   伪帧头，跳过 1 字节重试
 * @retval APP_PCB_PROBE_STATE_SKIP   帧长超出暂存区，无法校验，交由框架整帧跳过
 */
app_pcb_probe_state_t app_fcty_probe_frame(app_pcb_t *self, const app_ccb_t *ccb, const app_ccb_src_t *src,
                                          uint8_t *scratch, uint16_t scratch_size, uint32_t *total_len,
                                          uint8_t *aux)
{
    (void)src; /* 本协议不区分来源 */
    (void)ccb;
    const ring_buffer_t *buff = self->rb;
    uint32_t available        = rb_avail(buff, nullptr);

    /* min size check */
    if (available < 4) return APP_PCB_PROBE_STATE_WAIT;

    /* frame header check */
    uint32_t head = 0;
    rb_peek(buff, 0, (uint8_t *)&head, 4, nullptr);
    if (head != FCTY_FRAME_HEAD)
        return APP_PCB_PROBE_STATE_FAKE;

    /* payload len sanity check (protocol max 256) */
    uint32_t payload_len = 0;
    if (available >= (FCTY_FRAME_LEN_OFFSET + 1) * 4) {
        rb_peek(buff, FCTY_FRAME_LEN_OFFSET * 4, (uint8_t *)&payload_len, 4, nullptr);
        if (payload_len > 256)
            return APP_PCB_PROBE_STATE_FAKE;
    } else {
        return APP_PCB_PROBE_STATE_WAIT;
    }

    uint32_t full_bytes = (payload_len + FCTY_FRAME_MIN_LEN) * 4;

    /* 半帧只等待，不能扫描“下一帧头”：合法帧的 seq 也可能让头部出现连续 0x5A。
       例如 seq=0x5A 时前 5 字节是 5A 5A 5A 5A 5A，偏移 1 处仍像帧头；
       旧逻辑会在这里返回 FAKE 并 skip 1，导致该 seq 的帧永远收不全。
       残包/伪头交给 CRC 校验：收满长度后校验不过再 skip 1 重扫。 */
    if (available < full_bytes) {
        return APP_PCB_PROBE_STATE_WAIT;
    }

    /* 暂存区容量校验：payload_len 已被限制在 256，full_bytes 最大 1044 = 框架暂存上限。
       此处显式拦截是为了暂存区一旦被调小即在此拦下，而不是越界写。 */
    if (full_bytes > scratch_size) {
        *total_len = full_bytes;
        return APP_PCB_PROBE_STATE_SKIP;
    }

    /* CRC32 validation（scratch 由框架提供且 4 字节对齐，可直接按 app_fcty_frame_t 访问）*/
    rb_peek(buff, 0, scratch, scratch_size, nullptr);
    app_fcty_frame_t *ptemp = (app_fcty_frame_t *)scratch;

    uint32_t crc = pl_crc32_calc(pl_crc_get_handle(), scratch, (ptemp->len + 4) * 4);
    if (crc != ptemp->data_crc[ptemp->len])
        return APP_PCB_PROBE_STATE_FAKE;

    *total_len = full_bytes;
    *aux       = ptemp->cmd & 0xFF;
    return APP_PCB_PROBE_STATE_READY;
}
