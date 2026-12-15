/**
 * @file        app_dispatch.c
 * @brief       协议调度框架实现（Application 层核心）
 *
 * 数据流（接收路径）:
 *   物理接口 → 通道任务 → app_ccb_dispatch() → 各协议自有环形缓冲区 + ccb_queue
 *       → app_dispatch_task() → 协议探测 → 协议帧队列 → 协议处理任务
 *
 * 通道发送通过 ccb_ops 虚表分派（OCP 模式），不依赖具体传输实现。
 *
 * 每个协议持有自己的缓冲区，因此一个缓冲区只有唯一主人：探测时不存在协议争用，
 * 框架不需要协议优先级，也不会出现跨协议/跨通道的数据污染。
 */

#include "app_dispatch.h"

#include "FreeRTOS.h"
#include "task.h" /* configASSERT 用到 taskDISABLE_INTERRUPTS */
#include "cmsis_os2.h"
#include "initcall.h"
#include "pl_mem.h"

#include <stdio.h> /* 诊断输出（限次；DISPATCH_DIAG 默认关，排障时开） */
#include <string.h>
#include "pl_task.h"

/* ---- 分发层诊断（限次）----
 *
 * **为什么要有**：本层有两条**静默**路径会把一整帧吞掉 —— 探针判 WAIT（帧明明在
 * 缓冲里）、以及 `frame_len` 越界被逐字节跳掉。两者与"字节根本没到"在现场完全分不开，
 * 而排查方向相反。**默认关**（每行都不小，RTT 缓冲只有 1KB）；再遇到"帧到了却没被解析"把它置 1。 */
#ifndef DISPATCH_DIAG
#define DISPATCH_DIAG (0)
#endif
#if DISPATCH_DIAG
#define PRINTF_DISPATCH(...) printf(__VA_ARGS__)
#else
#define PRINTF_DISPATCH(...) ((void)0)
#endif

/* app_dispatch_msg_t 的 data 必须 4 字节对齐：探针会把 scratch 直接 cast 成
 * uint32 字段的帧结构体（如 IAP）访问。 */
static_assert(offsetof(app_dispatch_msg_t, data) % 4 == 0, "app_dispatch_msg_t.data 必须 4 字节对齐");

/* ================================================================
 *  通道通知队列 — 编译期静态分配
 * ================================================================ */

/* 通知元素：通道指针 + 本批字节数 + 来源副本。
 *
 * 三件事一次解决：
 *   1. 来源**按值拷贝**，归框架所有 —— 不受通道侧缓冲被后续派发覆盖的影响；
 *   2. 记下本批字节数，排空按量计量 —— 先到的那批不会把后到者的字节算进自己的来源。
 *
 *   反方向没有保证：先到者未排完的余量会由后到者的来源解析（补齐需要"挂起
 *   来源"状态，未实现）。完整说明见 app_dispatch.h 里 app_ccb_src_t 的归属一节。 */
typedef struct {
    app_ccb_t *ccb;
    uint16_t len;                  /**< 本次派发写入的字节数 */
    char topic[APP_CCB_SRC_TOPIC_MAX]; /**< 来源副本；空串表示无来源 */
} app_ccb_notify_t;

static StaticQueue_t s_ccb_queue_cb;
static app_ccb_notify_t s_ccb_queue_buf[APP_CCB_NOTIFY_MAX];
static const osMessageQueueAttr_t s_ccb_queue_attr = {
    .name    = "g_ccb_queue",
    .cb_mem  = &s_ccb_queue_cb,
    .cb_size = sizeof(s_ccb_queue_cb),
    .mq_mem  = s_ccb_queue_buf,
    .mq_size = sizeof(s_ccb_queue_buf),
};

/* ================================================================
 *  帧暂存区 — 兼作探针 scratch
 *
 *  探针窥视的目标与入队缓冲是同一块内存：探针把帧窥视到 msg->data，
 *  READY 后框架再 rb_read 到同一位置（内容本就相同，等于一次冗余拷贝）。
 *  这样既省掉每个协议一份专用 scratch，又不依赖"探针一定窥视过完整帧"
 *  这一约定 —— 最终入队的内容只由 rb_read 决定。
 * ================================================================ */

static uint8_t _msg_dispatch_buf[sizeof(app_dispatch_msg_t) + FRAME_DATA_MAX_LEN]
    __attribute__((aligned(4))) PL_CCMRAM;

/* ================================================================
 *  调度上下文
 * ================================================================ */

app_dispatch_ctx_t g_dispatch_ctx;           /**< 全局调度上下文 */
osThreadId_t g_dispatch_task_handle; /**< 帧分发任务句柄（外部用于 Suspend/Resume） */

/** 接收事件监听：框架不直接依赖任何业务模块，由模块自行注册 */
static app_dispatch_rx_listener_fn_t s_rx_listener_fn;

void app_dispatch_register_rx_listener(app_dispatch_rx_listener_fn_t fn)
{
    s_rx_listener_fn = fn;
}

/* ================================================================
 *  协议绑定 — 协议模块通过 sw_app_initcall 自注册
 *
 *  协议在自己的 init 里填好 pcb 字段（name/ops/rb/payload_max，建好 queue），
 *  然后对每个承载通道调用一次 app_dispatch_bind 即完成注册：
 *      app_dispatch_bind(&s_ldi_pcb, app_tcp_server_ccb());
 *
 *  绑定只写 ccb->protos[]，而 app_dispatch_task 只读它；只要所有绑定发生在
 *  任何通道任务启动之前（initcall_run_sw 早于各 app_xxx_start）即天然安全。
 * ================================================================ */

void app_dispatch_bind(app_pcb_t *pcb, app_ccb_t *ccb)
{
    if (pcb == nullptr || ccb == nullptr) return;

    /* 重复绑定忽略 */
    for (uint8_t i = 0; i < ccb->proto_cnt; i++)
        if (ccb->protos[i] == pcb) return;

    if (ccb->proto_cnt >= APP_CCB_PROTO_MAX) {
        configASSERT(0); /* 槽位不足：调大 APP_CCB_PROTO_MAX */
        return;
    }
    ccb->protos[ccb->proto_cnt++] = pcb;
}

/* ================================================================
 *  板级通道：交出 + 按名字认领（见 app_dispatch.h 的说明）
 *
 *  两张小表而已，但把"通道 → 具体协议"的链接依赖拆掉了：板级文件只报名字，
 *  协议只登记名字，双方在运行期配对。任一方没编进构建时，这里只是少一条配对。
 * ================================================================ */

static app_pcb_t *s_pcb_registry[APP_DISPATCH_PCB_MAX];
static uint8_t    s_pcb_registry_cnt;

typedef struct {
    app_ccb_t  *ccb;
    const char *proto_name; /**< 静态字符串（板级宏），随通道对象同寿命 */
} app_dispatch_offer_t;

static app_dispatch_offer_t s_offers[APP_DISPATCH_OFFER_MAX];
static uint8_t              s_offer_cnt;

/** @brief 把某个待分配通道绑给指定协议（重复绑定由 app_dispatch_bind 忽略） */
static void _bind_named(app_ccb_t *ccb, app_pcb_t *pcb)
{
    app_dispatch_bind(pcb, ccb);
}

bool app_dispatch_register_pcb(app_pcb_t *pcb)
{
    if (pcb == nullptr || pcb->name == nullptr) return false;

    for (uint8_t i = 0; i < s_pcb_registry_cnt; i++)
        if (s_pcb_registry[i] == pcb) return true; /* 幂等 */

    if (s_pcb_registry_cnt >= APP_DISPATCH_PCB_MAX) {
        printf("[disp] 协议登记表已满（%u），%s 无法被板级通道认领\n",
               (unsigned)APP_DISPATCH_PCB_MAX, pcb->name);
        return false;
    }
    s_pcb_registry[s_pcb_registry_cnt++] = pcb;

    /* 补绑"先交出、后登记"的通道（从后往前删，避免下标失效） */
    for (uint8_t i = s_offer_cnt; i > 0; i--) {
        app_dispatch_offer_t *o = &s_offers[i - 1U];
        if (o->ccb == nullptr || o->proto_name == nullptr) continue;
        if (strcmp(o->proto_name, pcb->name) != 0) continue;

        _bind_named(o->ccb, pcb);
        for (uint8_t k = (uint8_t)(i - 1U); k + 1U < s_offer_cnt; k++)
            s_offers[k] = s_offers[k + 1U];
        s_offer_cnt--;
    }
    return true;
}

bool app_dispatch_offer_ccb(app_ccb_t *ccb, const char *proto_name)
{
    if (ccb == nullptr || proto_name == nullptr) return false;

    /* 已有同名协议：当场绑上 */
    for (uint8_t i = 0; i < s_pcb_registry_cnt; i++) {
        app_pcb_t *p = s_pcb_registry[i];
        if (p != nullptr && p->name != nullptr && strcmp(p->name, proto_name) == 0) {
            _bind_named(ccb, p);
            return true;
        }
    }

    /* 还没有：记账等它登记（重复通告同一通道则忽略） */
    for (uint8_t i = 0; i < s_offer_cnt; i++)
        if (s_offers[i].ccb == ccb) return true;

    if (s_offer_cnt >= APP_DISPATCH_OFFER_MAX) {
        printf("[disp] 通道 %s 的通告表已满（%u），%s 未绑定\n", ccb->name,
               (unsigned)APP_DISPATCH_OFFER_MAX, proto_name);
        return false;
    }
    s_offers[s_offer_cnt++] = (app_dispatch_offer_t){.ccb = ccb, .proto_name = proto_name};
    return true;
}

/* ================================================================
 *  调度系统初始化 — sw_app_initcall，RTOS 后自动调用
 * ================================================================ */

void app_dispatch_init(void)
{
    g_dispatch_ctx.ccb_queue = osMessageQueueNew(APP_CCB_NOTIFY_MAX, sizeof(app_ccb_notify_t), &s_ccb_queue_attr);

    const osThreadAttr_t frame_dispatch_task_attr = {
        .name       = "app_dispatch_task",
        .stack_size = 256 * 4,
        .priority   = osPriorityNormal,
    };
    g_dispatch_task_handle = pl_task_new(app_dispatch_task, nullptr, &frame_dispatch_task_attr);
}
sw_app_initcall(app_dispatch_init);

/* ================================================================
 *  app_dispatch_task — 帧分发引擎（核心调度循环）
 *
 *  流程:
 *    1. 阻塞等待 ccb_queue 中的通道指针通知
 *    2. 遍历该通道承载的协议，每个协议持有自己的环形缓冲区
 *    3. 持锁跨整轮"探测 + 读取"，消除 TOCTOU 窗口
 *    4. 一次通知可能触发多帧解析 (while avail > 0)
 *
 *  因为每个缓冲区只有唯一的主人，探测不必按优先级依次询问多个协议，
 *  读取结果也只由该协议自己的探针决定。
 * ================================================================ */

void app_dispatch_task(void *argument)
{
    (void)argument;

    app_ccb_notify_t notify;
    app_dispatch_msg_t *msg = (app_dispatch_msg_t *)_msg_dispatch_buf;

    for (;;) {
        if (osMessageQueueGet(g_dispatch_ctx.ccb_queue, &notify, NULL, osWaitForever) != osOK)
            continue;

        app_ccb_t *ccb = notify.ccb;
        if (ccb == nullptr) continue;

        /* 探针看到的来源指向通知元素里的副本（框架自有存储，本次排空内稳定）*/
        const app_ccb_src_t src   = {.topic = (notify.topic[0] != '\0') ? notify.topic : nullptr};
        const app_ccb_src_t *psrc = (src.topic != nullptr) ? &src : nullptr;

        for (uint8_t i = 0; i < ccb->proto_cnt; i++) {
            app_pcb_t *p = ccb->protos[i];
            if (p == nullptr || p->ops == nullptr || p->ops->probe == nullptr) continue;
            if (p->rb == nullptr || p->queue == nullptr) continue;

            /* 持锁跨整轮探测+读取，消除 TOCTOU */
            rb_lock(p->rb);

            /* 只消费本次派发写入的字节：否则先到的那批会把后到者的字节也算进
               自己的来源里。反方向不保证 —— 本批未排完的余量（半帧）留在缓冲
               区，会由后到者的来源解析；补齐需要"挂起来源"状态，未实现，
               影响面见 app_dispatch.h 里 app_ccb_src_t 的归属一节。 */
            uint32_t budget = notify.len;

            while (budget > 0 && rb_avail(p->rb, nullptr) > 0) {
                uint32_t frame_len = 0;
                uint8_t aux        = 0;
                uint16_t before    = rb_avail(p->rb, nullptr);

                /* 调用探测函数（调用者持锁，探测内部传 nullptr 跳过锁） */
                app_pcb_probe_state_t state = p->ops->probe(p, ccb, psrc, msg->data,
                                                      FRAME_DATA_MAX_LEN, &frame_len, &aux);

#if DISPATCH_DIAG
                /* 诊断（限次）：**大段数据**在这一层有两条静默路径会把它吞掉 ——
                   判 WAIT（帧在缓冲里却被认为没到齐）与 frame_len 越界被逐字节跳掉。
                   把 head / 声明长度 / avail 打出来，这两条与"字节根本没到"才能一刀切开。
                   **只报 READY/WAIT**：伪帧逐字节重跳会刷满屏（实测把 RTT 冲垮，
                   反而把要看的 IMAGE/交付行挤掉了），而那不是要找的东西。用完置 0。 */
                if (state <= APP_PCB_PROBE_STATE_WAIT && rb_avail(p->rb, nullptr) >= 256U) {
                    static uint8_t s_diag;
                    if (s_diag < 8U) {
                        s_diag++;
                        PRINTF_DISPATCH("[disp] %s state=%u avail=%u head=%02X%02X%02X%02X "
                                        "flen=%u budget=%u/%u\n",
                                        p->name, (unsigned)state,
                                        (unsigned)rb_avail(p->rb, nullptr), msg->data[0],
                                        msg->data[1], msg->data[2], msg->data[3],
                                        (unsigned)frame_len, (unsigned)budget,
                                        (unsigned)notify.len);
                    }
                }
#endif

                if (state == APP_PCB_PROBE_STATE_WAIT) break; /* 数据不足：等下一批数据 */

                if (state == APP_PCB_PROBE_STATE_READY) {
                    /* 探针契约：0 < frame_len ≤ payload_max ≤ FRAME_DATA_MAX_LEN。
                     * 违规时丢弃 1 字节并继续，避免零进度死循环。 */
                    if (frame_len == 0 || frame_len > p->payload_max ||
                        frame_len > FRAME_DATA_MAX_LEN) {
                        PRINTF_DISPATCH("[disp] %s READY 但长度越界 flen=%u payload_max=%u —— "
                                        "逐字节跳掉（静默丢整帧）\n",
                                        p->name, (unsigned)frame_len, (unsigned)p->payload_max);
                        rb_skip(p->rb, 1, nullptr);
                        goto account; /* 违规帧：丢弃 1 字节，避免零进度死循环 */
                    }
                    /* 读出长度以 rb_read 的返回值为准（与窥视内容一致） */
                    uint16_t actual = rb_read(p->rb, msg->data, (uint16_t)frame_len, nullptr);
                    if (actual != frame_len) {
                        PRINTF_DISPATCH("[disp] %s rb_read 只读出 %u/%u 字节 —— 这帧丢了\n",
                                        p->name, (unsigned)actual, (unsigned)frame_len);
                        goto account; /* 已消费 actual 字节，无零进度风险 */
                    }

                    msg->data_len = (uint16_t)frame_len;
                    msg->aux      = aux;
                    msg->ccb      = ccb;
                    /* **返回值必须看**：队列满时 Put 失败（超时 0）—— 帧就这么没了，
                       而调用方与协议侧都看不出任何异常（与 RS485 槽位那次同一个坑）。 */
                    if (osMessageQueuePut(p->queue, msg, 0, 0) != osOK) {
                        static uint8_t s_drop_logged;
                        if (s_drop_logged < 4U) {
                            s_drop_logged++;
                            PRINTF_DISPATCH("[disp] %s 帧队列满，丢弃一帧 %u 字节\n", p->name,
                                            (unsigned)frame_len);
                        }
                    }

                    /* ---- 接收事件监听：**在这里**通知，而不是在通道收字节那一层 ----
                       两个差别都是现场踩出来的：
                        · 只有到这一步才知道这帧属于**哪个协议** —— 设备内部总线（级联）
                         的 ACK/PRESENT 不是"上位机来数据"，不能算（它会把正在跑的工厂
                         测试反复打断：按第一下之后再也推不动）。
                        · 到了这一步说明**一整帧已经收齐并通过了本协议的帧头校验** ——
                         半帧、伪帧、别人的帧都不算"上位机下发了指令"。 */
                    if (s_rx_listener_fn && !p->internal_bus) {
                        uint32_t rx_cmd = (p->ops->cmd_of != nullptr) ? p->ops->cmd_of(msg->data, msg->data_len) : 0U;
                        const bool is_control =
                            (p->ops->is_control_cmd != nullptr) && p->ops->is_control_cmd(rx_cmd);
                        if (!is_control) s_rx_listener_fn(p->name, rx_cmd);
                    }
                    goto account;
                }

                /* SKIP: 帧结构合法但不属于本设备 → 跳过整帧
                 * FAKE: 伪帧头 → 跳过 1 字节重试 */
                uint16_t skip =
                    (state == APP_PCB_PROBE_STATE_SKIP && frame_len > 0) ? (uint16_t)frame_len : 1;
                rb_skip(p->rb, skip, nullptr);

            account: {
                uint16_t used = (uint16_t)(before - rb_avail(p->rb, nullptr));
                budget        = (used >= budget) ? 0 : budget - used;
            }
            }

            rb_unlock(p->rb);
        }
    }
}

/* ================================================================
 *  app_ccb_send / app_ccb_send_to — 通道发送（OCP：虚表分派）
 *
 *  协议把数据交给通道，目的地用 app_ccb_dst_t 表达：nullptr = 回复到本帧来源，
 *  否则由通道解释自己能认识的字段（broadcast / topic），其余忽略并退化为
 *  默认行为。协议只表达意图，通道翻译成自己的机制 —— 新增通道类型无需改此处，
 *  协议也不必认识具体通道类型。
 *
 *  安全守卫：ops / ops->send 为空表示通道尚未就绪，直接丢弃。
 * ================================================================ */

int32_t app_ccb_send_to(app_ccb_t *ccb, const app_ccb_dst_t *dst, const uint8_t *data, uint16_t len)
{
    /* **返回值必须露出来**：通道自己的 ops->send 会返回 -1（如 RS485 在通道未 UP 时
       直接返回），原先这里把它就地丢掉，于是"帧根本没发出去"与"发出去了"在调用方
       完全分不开 —— 而两者的排查方向相反（查本机通道状态 vs 查线）。 */
    if (ccb == nullptr || ccb->ops == nullptr || ccb->ops->send == nullptr) return -1;
    return ccb->ops->send(ccb, dst, data, len);
}

int32_t app_ccb_send(app_ccb_t *ccb, const uint8_t *data, uint16_t len)
{
    return app_ccb_send_to(ccb, nullptr, data, len);
}

/* ================================================================
 *  app_ccb_dispatch — 通道接收分发
 *
 *  所有通道任务的接收路径统一入口：
 *    1. 遍历该通道承载的协议，各自写入自己的环形缓冲区
 *    2. 触发接收事件监听（工厂模式等由监听者自行注册）
 *    3. 向 ccb_queue 发送通道指针通知帧分发任务
 *
 *  每个协议持有独立缓冲区，故无需去重。某一路装不下时按"丢旧留新"处理：
 *  缓冲区里剩下的只可能是不完整的半截帧，留着它去毒化后续解析比丢掉更糟。
 *
 *  注意：通道任务不要直接操作 ring buffer 或 mutex。
 * ================================================================ */

void app_ccb_dispatch(const app_ccb_t *ccb, const app_ccb_src_t *src, const uint8_t *data,
                      uint16_t len)
{
    if (ccb == nullptr || data == nullptr || len == 0) return;

    for (uint8_t i = 0; i < ccb->proto_cnt; i++) {
        ring_buffer_t *rb = ccb->protos[i]->rb;
        if (rb == nullptr) continue;

        /* 装不下就整段丢弃旧数据重来（"新数据优先"）：缓冲区里剩下的只可能是不完整的
           半截帧，留着它去毒化后续解析（探针只能逐字节重新同步，还可能同步到错误位置）
           比直接丢掉更糟。持锁完成"判断 + 清空 + 写入"，避免与分发任务竞争。
           注：len 超过缓冲区总容量时怎么都装不下，那属于 RB 定容错误 ——
           RB 容量必须 ≥ 传输层单次最大写入。 */
        rb_lock(rb);
        if (rb_space(rb, nullptr) < len) {
            /* **诊断（限次）**：这一次 flush 会把缓冲里**没解析完的半帧**一起丢掉，
               而且一声不响 —— 现场就是"字节明明到了、协议层却一行都没有"。 */
            if (rb_avail(rb, nullptr) > 64U) {
                PRINTF_DISPATCH("[disp] %s 装不下：清掉 %u 字节旧数据，再写 %u 字节\n",
                                ccb->protos[i]->name, (unsigned)rb_avail(rb, nullptr),
                                (unsigned)len);
            }
            rb_flush(rb, nullptr);
        }
        /* **返回值必须看**：写不进就是静默截断（rb_write 会按剩余空间截短）。 */
        const uint16_t wrote = rb_write(rb, data, len, nullptr);
        if (wrote != len) {
            PRINTF_DISPATCH("[disp] %s rb_write 只写进 %u/%u 字节（空间不足，帧被截断）\n",
                            ccb->protos[i]->name, (unsigned)wrote, (unsigned)len);
        }
        rb_unlock(rb);
    }

    /* 通知帧分发任务：来源在此拷进框架自有存储，调用方的指针随后即可失效 */
    app_ccb_notify_t notify = {.ccb = (app_ccb_t *)ccb, .len = len, .topic = {0}};
    if (src != nullptr && src->topic != nullptr)
        strncpy(notify.topic, src->topic, sizeof(notify.topic) - 1);

    osMessageQueuePut(g_dispatch_ctx.ccb_queue, &notify, 0, 0);
}
