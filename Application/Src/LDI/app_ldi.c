/**
 * @file    app_ldi.c
 * @brief   LDI 协议主实现：帧探测、消息任务、状态机与应答头构建
 */

#include "app_ldi.h"
#include "pl_net_diag.h"
#include "FreeRTOS.h"
#include "initcall.h"

#include "app_ldi_cmd.h"
#include "app_vms_ctrl.h"
#include "crc_utils.h"
#include "app_ldi_cfg.h"
#include "app_flash_cfg.h"
#include "app_tcp_client.h"
#include "app_tcp_server.h"
#include "app_udp.h"
#include "pl_net.h"
#include "pl_rtc.h"
#include "pl_task.h"
#include "pl_mem.h"

/* ---- proto_ldi_queue 静态分配 ---- */
#define LDI_DATA_MAX  (512U)                                        /**< DATA 域最大长度 */
#define LDI_FRAME_MAX (sizeof(app_ldi_frame_t) + LDI_DATA_MAX + 2U) /**< 8 + 512 + 2 = 522 */
#define LDI_MSG_SIZE  (sizeof(app_dispatch_msg_t) + LDI_FRAME_MAX)

static StaticQueue_t s_ldi_queue_cb;
static uint8_t s_ldi_queue_buf[2 * LDI_MSG_SIZE] PL_CCMRAM;
static const osMessageQueueAttr_t s_ldi_queue_attr = {
    .name    = "proto_ldi_queue",
    .cb_mem  = &s_ldi_queue_cb,
    .cb_size = sizeof(s_ldi_queue_cb),
    .mq_mem  = s_ldi_queue_buf,
    .mq_size = sizeof(s_ldi_queue_buf),
};

static_assert(sizeof(app_ldi_device_t) == 1, "app_ldi_device_t must be 1 byte");
static_assert(sizeof(app_ldi_cmd_type_t) == 1, "app_ldi_cmd_type_t must be 1 byte");

static const app_ldi_cmd_type_t cmd_index_table[] = {
    APP_LDI_CMD_TYPE_SET_IP_REQ,
    APP_LDI_CMD_TYPE_SET_PARA_REQ,
    APP_LDI_CMD_TYPE_REBOOT_REQ,
    APP_LDI_CMD_TYPE_GET_IP_REQ,
    APP_LDI_CMD_TYPE_GET_PARA_REQ,
    APP_LDI_CMD_TYPE_STA_RPT_RSP,
    APP_LDI_CMD_TYPE_CERT_RSP,
    APP_LDI_CMD_TYPE_UPDATE_RSP,
    APP_LDI_CMD_TYPE_INIT_REQ,
    APP_LDI_CMD_TYPE_CTRL_REQ,
    APP_LDI_CMD_TYPE_FUNC_RPT_REQ,
    APP_LDI_CMD_TYPE_SEARCH_REQ,
};

/* ---- 协议上下文 ---- */
app_ldi_ctx_t g_ldi_ctx = {
    .state = APP_LDI_STATE_UNINIT,
    .cfg   = {
        .module_count = 2,
        .modules      = {
            {.device_type = APP_LDI_DEVICE_VMS, .device_index = 1},
            {.device_type = APP_LDI_DEVICE_CANOPY_LIGHT, .device_index = 1},
        },
    },
};

void app_ldi_ctx_init(app_ldi_ctx_t *self)
{
    app_flash_ldi_cfg_info_t flash_cfg = {0};

    bool cfg_ok = app_flash_ldi_load_config(&flash_cfg);
    PL_NET_DIAG("LDI 配置%s（决定运行态 IP 是编译期默认值还是配置值）", cfg_ok ? "有效" : "无效/不存在");

    if (cfg_ok) {
        /* Flash 有有效配置：应用到运行环境 */

        /* 网络参数（device_ip/mask/gw/host_ip/host_port 等） */
        memcpy(self->cfg.device_ip, flash_cfg.device_ip, sizeof(self->cfg.device_ip));
        self->cfg.device_port = flash_cfg.device_port;
        memcpy(self->cfg.netmask, flash_cfg.netmask, sizeof(self->cfg.netmask));
        memcpy(self->cfg.gateway, flash_cfg.gateway, sizeof(self->cfg.gateway));
        memcpy(self->cfg.host_ip, flash_cfg.host_ip, sizeof(self->cfg.host_ip));
        self->cfg.host_port = flash_cfg.host_port;
        memcpy(self->cfg.lane_hex, flash_cfg.lane_hex, sizeof(self->cfg.lane_hex));
        memcpy(self->cfg.cert, flash_cfg.cert, sizeof(self->cfg.cert));

        /* 应用到 LwIP / TCP Server / TCP Client */
        pl_net_set_ip(self->cfg.device_ip, self->cfg.netmask, self->cfg.gateway);
        app_tcp_server_set_port(self->cfg.device_port);
        app_tcp_client_set_remote(self->cfg.host_ip, self->cfg.host_port);

        /* module: **编译期默认表是"设备类型集合"的来源** —— 产品变体（v1/v2）由
           `g_ldi_ctx` 初始化表里那行 `CANOPY_LIGHT` 的开关决定，出两版固件。
           Flash 记录**只承载"这台设备被配过什么"**：对编译期表里**同类型**的条目，
           用记录里的项覆盖 `device_index` + `vendor[10]`（比旧实现只同步 index 完整）；
           **module_count / 类型集合始终是编译期的**。

           记录里出现编译期表没有的类型 → **忽略**并记一条日志（诊断用）。这样即使
           记录损坏、或来自别的产品形态，也不会把本机变成错误的设备组合；也**不允许**
           通过配置新增/删除类型（那是编译期的事）。 */
        for (uint8_t i = 0; i < self->cfg.module_count; i++) {
            for (uint8_t j = 0; j < flash_cfg.module_count && j < APP_FLASH_LDI_MAX_MODULES; j++) {
                if (flash_cfg.modules[j].device_type == self->cfg.modules[i].device_type) {
                    self->cfg.modules[i].device_index = flash_cfg.modules[j].device_index;
                    memcpy(self->cfg.modules[i].vendor, flash_cfg.modules[j].vendor,
                           sizeof(self->cfg.modules[i].vendor));
                    break;
                }
            }
        }
        for (uint8_t j = 0; j < flash_cfg.module_count && j < APP_FLASH_LDI_MAX_MODULES; j++) {
            if (flash_cfg.modules[j].device_type == 0) continue; /* 空槽不算"额外类型" */
            bool known = false;
            for (uint8_t i = 0; i < self->cfg.module_count; i++)
                if (self->cfg.modules[i].device_type == flash_cfg.modules[j].device_type) {
                    known = true;
                    break;
                }
            if (!known)
                PL_NET_DIAG("LDI 记录里的 device_type 0x%02X 不在本机模块表（类型由编译期决定），已忽略",
                            (unsigned)flash_cfg.modules[j].device_type);
        }
        self->cfg_valid = true;

    } else {
        /* 外部 flash 无有效配置，尝试从 IAP 内部 flash 读取 */
        app_flash_cfg_net_cfg_t iap_net = {0};
        if (app_flash_cfg_get_net_cfg(&iap_net)) {
            memcpy(self->cfg.device_ip, iap_net.ip, 4);
            memcpy(self->cfg.netmask, iap_net.mask, 4);
            memcpy(self->cfg.gateway, iap_net.gw, 4);
        } else {
            /* IAP 也无有效配置，使用上电默认 IP */
            uint8_t ip[4] = {0}, mask[4] = {0}, gw[4] = {0};
            pl_net_get_ip(ip, mask, gw);
            memcpy(self->cfg.device_ip, ip, sizeof(ip));
            memcpy(self->cfg.netmask, mask, sizeof(mask));
            memcpy(self->cfg.gateway, gw, sizeof(gw));
        }
        self->cfg.device_port = app_tcp_server_get_port();
        memcpy(self->cfg.host_ip, app_tcp_client_get_host_ip(), 4);
        self->cfg.host_port = app_tcp_client_get_host_port();
        self->cfg_valid     = true;

        /* 与上面"W25Qxx 有效"分支对称：把采纳的地址应用到运行态。**这一步不能省** ——
           少了它，采纳只停留在 RAM 里的 self->cfg，运行态仍是 pl_net_init 的编译期默认值，
           且不会经 IP 变更监听触发 IAP 记录镜像同步（见 app_fcty.c 的 _fcty_ip_change_cb）。
           现场表现就是 IAP 报出的地址、实际运行的地址与记录里的地址三者漂移。
           放在这里不会引入"启动早期写 Flash"的新风险：监听器只置 s_sync_pending，
           真正的擦写由 IAP 任务在空闲超时里做，且 update_net_cfg 自带内容去重
           （本分支采纳的 IAP 地址与记录一致时零擦写）。 */
        pl_net_set_ip(self->cfg.device_ip, self->cfg.netmask, self->cfg.gateway);

        /* 不在上电阶段写 Flash：擦除会暂停 CPU 总线 1~2s，损坏 LwIP 时序。
           配置由 0AH 命令在出厂配置阶段写入，写入时网络负载低，风险可控。 */
    }
}

/* ---- 协议控制块：协议自有缓冲区与队列，静态持有 ----
 * RB 容量取「2 × 最长帧」与「传输层单次最大写入 + 1」的较大者：app_ccb_dispatch 一次
 * 投递的是传输层一整段读数（TCP 单段 ≤1460、UDP ≤1472），比它小的 RB 会被 rb_write 截断。
 * **+1 是必须的**：ring buffer 保留一个空槽区分满/空（rb_space = size - avail - 1），
 * 容量取成与单次写入相等时，恰好满的那一次会静默丢掉最后一个字节。 */
RB_DEFINE_ATTR(s_ldi_rb, 2112, PL_CCMRAM); /**< max(2 × 最长帧 522, 单次最大写入 2048 + 1) */

static const app_pcb_ops_t s_ldi_ops = {.probe = app_ldi_probe_frame};

static app_pcb_t s_ldi_pcb = {
    .name        = "ldi",
    .ops         = &s_ldi_ops,
    .rb          = &s_ldi_rb,
    .payload_max = LDI_FRAME_MAX,
};

static_assert(LDI_FRAME_MAX <= FRAME_DATA_MAX_LEN, "LDI 最长帧超过框架暂存上限");

static osMessageQueueId_t s_ldi_msg_queue;
static osThreadId_t s_ldi_task_handle;
static const osThreadAttr_t s_ldi_task_attr = {
    .name       = "app_ldi_task",
    .stack_size = 384 * 4,
    .priority   = (osPriority_t)osPriorityNormal,
};

static osThreadId_t s_ldi_timer_task_handle;
static const osThreadAttr_t s_ldi_timer_task_attr = {
    .name = "app_ldi_timer_task",
    /* 1536：实测峰值 768 字节（app_diag 的栈水位），留 2 倍余量。
       曾按 -fstack-usage 的函数帧估成 ~310 而收窄到 1024，实测只剩 256 字节 ——
       那次估算漏了 LwIP 那段（app_ccb_send → netconn_write 走 mailbox，栈消耗不小）
       与 app_vms_timer_poll → app_render → draw_bitmap 的渲染链。
       教训：函数帧累加低估库调用，以实测水位为准。 */
    .stack_size = 384 * 4,
    .priority   = (osPriority_t)osPriorityNormal,
};

/* ---- 协议自注册 ---- */
[[maybe_unused]] static void _ldi_module_init(void)
{
    rb_init(&s_ldi_rb, "ldi");

    /* 队列在 initcall 内建好：通道任务可能早于协议任务首次运行就投递帧，
       晚建会留下"向空队列投递"的窗口 */
    s_ldi_msg_queue = osMessageQueueNew(2, LDI_MSG_SIZE, &s_ldi_queue_attr);
    s_ldi_pcb.queue = s_ldi_msg_queue;

    // 绑定协议使用到的通道
    app_dispatch_bind(&s_ldi_pcb, app_tcp_server_ccb());
    app_dispatch_bind(&s_ldi_pcb, app_tcp_client_ccb());
    app_dispatch_bind(&s_ldi_pcb, app_udp_ccb());

    /* 上下文初始化必须在创建任务之前，保证 IP/端口在通道任务启动前就绪 */
    app_ldi_ctx_init(&g_ldi_ctx);

    /* 保护 tx_buf，app_ldi_task 和 app_ldi_timer_task 共享 */
    const osMutexAttr_t tx_lock_attr = {.name = "ldi_tx_lock", .attr_bits = osMutexPrioInherit};
    g_ldi_ctx.tx_lock                = osMutexNew(&tx_lock_attr);

    // 创建协议相关处理任务
    s_ldi_task_handle       = pl_task_new(app_ldi_task, nullptr, &s_ldi_task_attr);
    s_ldi_timer_task_handle = pl_task_new(app_ldi_timer_task, nullptr, &s_ldi_timer_task_attr);
}
/* sw_post(4)：让"读配置"排在"加载配置"之后（cfg 调度器在 sw_app(3) 执行加载遍）。
   同层 initcall 的相对次序 = 链接顺序 = 构建清单文件次序，不能用它表达依赖。 */
sw_post_initcall(_ldi_module_init);

/* ================================================================
 *  状态门禁
 * ================================================================ */

static bool _ldi_cmd_allowed(app_ldi_state_t state, uint8_t cmd)
{
    /* 配置接口命令不受状态限制，任何时候都可执行 */
    if (cmd == APP_LDI_CMD_TYPE_SET_IP_REQ || cmd == APP_LDI_CMD_TYPE_SET_PARA_REQ ||
        cmd == APP_LDI_CMD_TYPE_REBOOT_REQ || cmd == APP_LDI_CMD_TYPE_GET_IP_REQ ||
        cmd == APP_LDI_CMD_TYPE_GET_PARA_REQ || cmd == APP_LDI_CMD_TYPE_SEARCH_REQ)
        return true;

    switch (state) {
        case APP_LDI_STATE_UNINIT:
            return cmd == APP_LDI_CMD_TYPE_CERT_RSP;
        case APP_LDI_STATE_AUTHED:
            return cmd == APP_LDI_CMD_TYPE_CERT_RSP || cmd == APP_LDI_CMD_TYPE_INIT_REQ;
        case APP_LDI_STATE_READY:
            return true;
        default:
            return false;
    }
}

/* ================================================================
 *  响应帧头部构建（从内部状态，不从请求拷贝）
 * ================================================================ */

/**
 * @brief 从内部状态构建标准响应头（4 字节时间戳）
 *
 * Unix 时间戳取自内部 RTC，lane_code / cert_info 取自 g_ldi_ctx.cfg，
 * reserve 填零。不再从请求帧拷贝头部。
 *
 * 参数契约见 app_ldi.h 的声明（公开接口处）。
 */
void app_ldi_build_rsp_head(app_ldi_req_head_t *head, uint8_t cmd_type)
{
    uint32_t ts             = pl_rtc_get_timestamp(pl_rtc_get_handle());
    head->cmd_type          = cmd_type;
    head->unix_timestamp[0] = (uint8_t)(ts >> 24);
    head->unix_timestamp[1] = (uint8_t)(ts >> 16);
    head->unix_timestamp[2] = (uint8_t)(ts >> 8);
    head->unix_timestamp[3] = (uint8_t)ts;
    memcpy(head->lane_code, g_ldi_ctx.cfg.lane_hex, sizeof(head->lane_code));
    memcpy(head->cert_info, g_ldi_ctx.cfg.cert, sizeof(head->cert_info));
    memset(head->reserve, 0, sizeof(head->reserve));
}

/**
 * @brief 从内部状态构建控制/查询响应头（8 字节时间戳，毫秒精度）
 *
 * 与 app_ldi_build_rsp_head 同理，但时间戳为 8 字节毫秒格式（秒×1000）。
 * 仅 B1H 控制查询应答使用。
 *
 * 参数契约见 app_ldi.h 的声明（公开接口处）。
 */
void app_ldi_build_ctrl_rsp_head(app_ldi_ctrl_head_t *head, uint8_t cmd_type)
{
    uint64_t ts_ms          = (uint64_t)pl_rtc_get_timestamp(pl_rtc_get_handle()) * 1000;
    head->cmd_type          = cmd_type;
    head->unix_timestamp[0] = (uint8_t)(ts_ms >> 56);
    head->unix_timestamp[1] = (uint8_t)(ts_ms >> 48);
    head->unix_timestamp[2] = (uint8_t)(ts_ms >> 40);
    head->unix_timestamp[3] = (uint8_t)(ts_ms >> 32);
    head->unix_timestamp[4] = (uint8_t)(ts_ms >> 24);
    head->unix_timestamp[5] = (uint8_t)(ts_ms >> 16);
    head->unix_timestamp[6] = (uint8_t)(ts_ms >> 8);
    head->unix_timestamp[7] = (uint8_t)ts_ms;
    memcpy(head->lane_code, g_ldi_ctx.cfg.lane_hex, sizeof(head->lane_code));
    memcpy(head->cert_info, g_ldi_ctx.cfg.cert, sizeof(head->cert_info));
    memset(head->reserve, 0, sizeof(head->reserve));
}

/* ================================================================
 *  协议处理任务
 * ================================================================ */

void app_ldi_task(void *argument)
{
    (void)argument;

    static uint8_t _msg_buf[LDI_MSG_SIZE];
    app_dispatch_msg_t *msg = (app_dispatch_msg_t *)_msg_buf;

    for (;;) {
        if (osOK != osMessageQueueGet(s_ldi_msg_queue, msg, NULL, osWaitForever))
            continue;

        app_ldi_frame_t *ldi_frame   = (app_ldi_frame_t *)msg->data;
        app_ldi_req_head_t *req_head = (app_ldi_req_head_t *)ldi_frame->data_crc;

        /* 序号回显的来源。必须在**本任务内**、于分派之前取：探针不能写它（一次排空里
           会被反复调用），而本任务逐帧串行处理，处理完当前帧才会取下一帧，
           因此不会被后续帧覆盖。 */
        g_ldi_ctx.rsp_seq = ldi_frame->seq;

        /* 状态门禁 */
        if (!_ldi_cmd_allowed(g_ldi_ctx.state, req_head->cmd_type))
            continue;

        /* 查表分派 */
        uint8_t idx = 0xFF;
        for (uint8_t i = 0; i < sizeof(cmd_index_table) / sizeof(cmd_index_table[0]); i++)
            if (cmd_index_table[i] == req_head->cmd_type)
                idx = i;

        /* DATA 域字节数（不含 8B 帧头与 2B CRC）。探针已校验 ≤ LDI_DATA_MAX，
           这里传给处理器用于**校验帧内字段**：device_num 之类是帧内值，不能当
           数组长度/循环边界直接用（见 app_ldi_cmd.c 各处理器的长度夹取）。 */
        const uint16_t data_len =
            (uint16_t)(((uint32_t)ldi_frame->len[0] << 24) | ((uint32_t)ldi_frame->len[1] << 16) |
                       ((uint32_t)ldi_frame->len[2] << 8) | (uint32_t)ldi_frame->len[3]);

        if (idx < sizeof(cmd_index_table) / sizeof(cmd_index_table[0]))
            g_ldi_cmd_table[idx](msg->ccb, ldi_frame->data_crc, data_len);
    }
}

/* ================================================================
 *  帧探测
 * ================================================================ */

static const uint8_t ldi_stx[2] = {0xFF, 0xFF};

/**
 * @brief LDI 帧探测（pcb_ops.probe）
 *
 * **只窥视、不写全局**：序号回显所需的 seq 由处理任务从帧里取（见 app_ldi_task）。
 * 探针在一次排空里会被反复调用（FAKE 时逐字节重试），在此写全局状态会让后续帧
 * 覆盖前一帧的取值，而前一帧可能还排在队列里没被处理。
 *
 * 窥视一律经 rb_peek —— 它按暂存区容量夹紧。此前用旧语义的 rb_peek(buff, 0, mem_pool,
 * avail, nullptr) 配一个 512 字节的 mem_pool，而 rb 有 2048 字节，avail 超过 512 时
 * 就会写穿栈数组（TCP 合并分段时是常态）。
 */
app_pcb_probe_state_t app_ldi_probe_frame(app_pcb_t *self, const app_ccb_t *ccb, const app_ccb_src_t *src,
                                          uint8_t *scratch, uint16_t scratch_size, uint32_t *total_len,
                                          uint8_t *aux)
{
    (void)src; /* 本协议不区分来源 */
    (void)ccb;
    const ring_buffer_t *buff = self->rb;

    uint32_t avail = rb_avail(buff, nullptr);
    if (avail < sizeof(app_ldi_frame_t) + sizeof(app_ldi_req_head_t) + 2)
        return APP_PCB_PROBE_STATE_WAIT;

    /* 先窥视帧头（含 4 字节长度域），据此判断整帧是否已到齐。
       rb_peek 按暂存区容量截断；连帧头都放不下时该协议无法工作，整帧丢弃。
       **注意这里拷的只有帧头那几个字节**（原先传的是 scratch_size，等于每探一次就把
       整帧拷一遍）：框架对伪帧的做法是"跳 1 字节再探"，每次拷一整帧就退化成 O(n²) 的
       memcpy —— 实测一条 1428 字节的杂物 ~2MB、两个协议 ~4MB，把帧分发任务拖住
       几十毫秒，而这段时间里后到的帧会把前一条**完整但还没轮到解析**的帧从协议缓冲里
       挤掉（"装不下就丢旧留新"）。判"是不是本协议的帧"只要这 8 个字节。 */
    const uint16_t head_cap = (scratch_size < (uint16_t)sizeof(app_ldi_frame_t))
                                  ? scratch_size
                                  : (uint16_t)sizeof(app_ldi_frame_t);
    if (rb_peek(buff, 0, scratch, head_cap, nullptr) < sizeof(app_ldi_frame_t))
        return APP_PCB_PROBE_STATE_SKIP;
    app_ldi_frame_t *frame = (app_ldi_frame_t *)scratch;

    if (memcmp(ldi_stx, frame->stx, sizeof(ldi_stx)))
        return APP_PCB_PROBE_STATE_FAKE;
    if (frame->ver != 0x00)
        return APP_PCB_PROBE_STATE_FAKE;

    uint32_t data_len = ((uint32_t)frame->len[0] << 24) | ((uint32_t)frame->len[1] << 16) |
                        ((uint32_t)frame->len[2] << 8) | (uint32_t)frame->len[3];

    /* 长度域下界校验：协议不存在 LEN=0 的帧（DATA 域至少有 1 字节命令码），这种字节流
       只能当坏数据。**不能放行给 READY/SKIP**：两者都必须回正帧长（框架据此推进消费），
       LEN=0 会让框架零进度空转；且此刻帧内没有命令字节，命令码只能由 data_crc[0]（恰是
       CRC 高字节）顶替，再按身份分支误判归档。整帧只可能是"坏字节流的巧合"，判伪帧让
       框架跳 1 字节重新同步。注意与"字节不够"区分：入口门禁 avail 不足时先返回 WAIT
       （等更多数据），只有帧头（含长度域）已到齐、长度明确为 0 才走这里。 */
    if (data_len == 0)
        return APP_PCB_PROBE_STATE_FAKE;

    /* 长度域上界校验：DATA 域最大 LDI_DATA_MAX，超限即伪帧。
       必须在用 data_len 索引之前校验 —— 否则下面的 data_crc[data_len] 会越界读
       （data_len 是帧内取来的 32 位值，最远可索引到暂存区之外）。 */
    if (data_len > LDI_DATA_MAX)
        return APP_PCB_PROBE_STATE_FAKE;

    uint32_t full_len = (uint32_t)sizeof(app_ldi_frame_t) + data_len + 2U;

    if (avail < full_len)
        return APP_PCB_PROBE_STATE_WAIT;

    if (full_len > scratch_size) {
        *total_len = full_len; /* 暂存区装不下 → 无法校验，整帧丢弃 */
        return APP_PCB_PROBE_STATE_SKIP;
    }

    /* 取整帧到暂存区（上面已保证 full_len ≤ scratch_size，且 avail ≥ full_len）。
       **拷的正好是 full_len**，不必按 scratch_size 多拷一截无关数据。
       身份校验最多读到 data_crc[21]，而顶部已保证 avail ≥ 8+20+2 = 30，
       故这些字节必在本次拷入的范围内。 */
    rb_peek(buff, 0, scratch, (uint16_t)full_len, nullptr);

    uint16_t frame_crc =
        (uint16_t)((frame->data_crc[data_len] << 8) | frame->data_crc[data_len + 1]);
    uint16_t calc_crc = crc16_xmodem(&frame->ver, data_len + sizeof(*frame) - sizeof(frame->stx));
    if (frame_crc != calc_crc)
        return APP_PCB_PROBE_STATE_FAKE;

    /* 配置指令 (0AH/0BH/0DH/1DH/1EH) 不校验 lane_code/cert_info，
       直接放行；其余指令需匹配设备身份 */
    uint8_t cmd = frame->data_crc[0];
    if (!(cmd == APP_LDI_CMD_TYPE_SET_IP_REQ || cmd == APP_LDI_CMD_TYPE_SET_PARA_REQ ||
          cmd == APP_LDI_CMD_TYPE_REBOOT_REQ || cmd == APP_LDI_CMD_TYPE_GET_IP_REQ ||
          cmd == APP_LDI_CMD_TYPE_GET_PARA_REQ || cmd == APP_LDI_CMD_TYPE_SEARCH_REQ)) {

        /* 1BH/B1H 使用 app_ldi_ctrl_head_t (24B, UnixTimestamp 8B)，lane_code 偏移 9，cert_info 偏移 14 */
        uint8_t lane_off, cert_off;
        if (cmd == APP_LDI_CMD_TYPE_CTRL_REQ || cmd == APP_LDI_CMD_TYPE_CTRL_RSP) {
            lane_off = 9;
            cert_off = 14;
        } else {
            lane_off = 5; /* app_ldi_req_head_t: cmd(1) + timestamp(4) */
            cert_off = 10;
        }

        if (g_ldi_ctx.cfg_valid) {
            /* 帧结构合法但车道/设备不匹配 → SKIP 整帧 */
            if (memcmp(g_ldi_ctx.cfg.lane_hex, frame->data_crc + lane_off, sizeof(g_ldi_ctx.cfg.lane_hex)) ||
                memcmp(g_ldi_ctx.cfg.cert, frame->data_crc + cert_off, sizeof(g_ldi_ctx.cfg.cert))) {
                *total_len = full_len;
                return APP_PCB_PROBE_STATE_SKIP;
            }
        }
    }

    *aux       = cmd;
    *total_len = full_len;
    return APP_PCB_PROBE_STATE_READY;
}

/* ================================================================
 *  定时任务 — 周期发送 0EH（验证申请）和 0CH（状态上报）
 *
 *  每秒检查一次，根据状态机决定发送：
 *    UNINIT/AUTHED → 每 3 秒发 0EH
 *    READY        → 每 5 秒发 0CH
 *  通道断开时自动重置状态到 UNINIT。
 * ================================================================ */

void app_ldi_timer_task(void *argument)
{
    (void)argument;

    for (;;) {
        osDelay(1000);

        app_vms_timer_poll(); /* VMS 定时清屏 — 不受通道状态影响 */

        /* 主动上报固定走 TCP 客户端通道。控制块是静态对象、永不悬空，
           断线只置 state，所以这里可以直接持有指针而不必每次重新查找。 */
        app_ccb_t *ccb = app_tcp_client_ccb();

        if (ccb == nullptr || ccb->state != APP_CCB_STATE_UP) {
            g_ldi_ctx.state = APP_LDI_STATE_UNINIT;
            continue;
        }

        uint32_t now = osKernelGetTickCount();

        if (g_ldi_ctx.state == APP_LDI_STATE_UNINIT) {
            if (now - g_ldi_ctx.last_cert_tick >= 3000) {
                app_ldi_send_cert_req(ccb);
                g_ldi_ctx.last_cert_tick = now;
            }
        }

        if (g_ldi_ctx.state == APP_LDI_STATE_AUTHED || g_ldi_ctx.state == APP_LDI_STATE_READY) {
            if (now - g_ldi_ctx.last_rpt_tick >= 5000) {
                app_ldi_send_state_rpt(ccb);
                g_ldi_ctx.last_rpt_tick = now;
            }
        }
    }
}

/* ================================================================
 *  设备索引查表
 * ================================================================ */

uint8_t app_ldi_get_device_idx(app_ldi_device_t device_type)
{
    for (uint8_t n = 0; n < g_ldi_ctx.cfg.module_count; n++)
        if (g_ldi_ctx.cfg.modules[n].device_type == (uint8_t)device_type)
            return g_ldi_ctx.cfg.modules[n].device_index;
    return 0xFF;
}

void app_ldi_set_device_idx(app_ldi_device_t device_type, uint8_t device_index)
{
    for (uint8_t n = 0; n < g_ldi_ctx.cfg.module_count; n++)
        if (g_ldi_ctx.cfg.modules[n].device_type == (uint8_t)device_type)
            g_ldi_ctx.cfg.modules[n].device_index = device_index;
}
