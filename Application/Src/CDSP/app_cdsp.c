/**
 * @file    app_cdsp.c
 * @brief   CDSP：485 精简版 CDSTD（仅 A7/A8）—— 探针、任务、模块注册
 *
 * 只绑 RS485（不绑 UDP），只认 0xA7 / 0xA8 两条请求；其余帧（含 B7 应答）在探针里
 * 直接按整帧 SKIP —— 既省掉整帧拷贝与 CRC，也堵掉"应答被当命令再执行"的回灌路径。
 *
 * 落屏由命令层直写实屏（`app_screen_commit_bitmap`），**不写画布**：
 * 级联的 `_round_ready()` 以"画布被写过"为闸，因此本协议的图帧不会触发开轮/发带。
 */

#include "app_cdsp.h"

#include <stdio.h>

#include "FreeRTOS.h"
#include "initcall.h"
#include "crc_utils.h"

#include "pl_task.h"
#include "pl_mem.h"

#include "app_rs485.h"
#include "app_cdsp_cmd.h"

/* ---- 队列和缓冲区资源静态分配 ---- */
/* 1403 = A8 的 3 + 1400 字节（本协议最大的 DATA）；A7 半屏是 2 + 1400 = 1402。
   整帧 1414 仍 ≤ FRAME_DATA_MAX_LEN(1440)。 */
#define CDSP_MSG_SIZE (sizeof(app_dispatch_msg_t) + CDSP_FRAME_MAX)

static StaticQueue_t s_cdsp_queue_cb;
static uint8_t s_cdsp_queue_buf[2 * CDSP_MSG_SIZE] PL_CCMRAM;
static const osMessageQueueAttr_t s_cdsp_queue_attr = {
    .name    = "proto_cdsp_queue",
    .cb_mem  = &s_cdsp_queue_cb,
    .cb_size = sizeof(s_cdsp_queue_cb),
    .mq_mem  = s_cdsp_queue_buf,
    .mq_size = sizeof(s_cdsp_queue_buf),
};

static osMessageQueueId_t s_cdsp_msg_queue;
static osThreadId_t s_cdsp_task_handle;
static const osThreadAttr_t s_cdsp_task_attr = {
    .name       = "app_cdsp_task",
    .stack_size = 384 * 4,
    .priority   = (osPriority_t)osPriorityNormal,
};

/* 收包环：max(2 × 最长帧 1414, 单次最大写入 2048 + 1) */
RB_DEFINE_ATTR(s_cdsp_rb, 2944, PL_CCMRAM);

static app_pcb_probe_state_t _cdsp_probe(app_pcb_t *self, const app_ccb_t *ccb,
                                         const app_ccb_src_t *src, uint8_t *scratch,
                                         uint16_t scratch_size, uint32_t *total_len, uint8_t *aux);

static const app_pcb_ops_t s_cdsp_ops = {.probe = _cdsp_probe};

static app_pcb_t s_cdsp_pcb = {
    .name        = "cdsp",
    .ops         = &s_cdsp_ops,
    .rb          = &s_cdsp_rb,
    .payload_max = CDSP_FRAME_MAX,
};

static_assert(CDSP_FRAME_MAX <= FRAME_DATA_MAX_LEN, "CDSP 最长帧超过框架暂存上限");

/**
 * @brief CDSP 帧探测
 *
 * FFFF 帧头 → 长度合法 → **只认 A7/A8**（其余整帧 SKIP）→ CRC16 → READY。
 *
 * @retval APP_PCB_PROBE_STATE_READY  本协议要处理的 A7/A8，aux = 完整命令字节
 * @retval APP_PCB_PROBE_STATE_WAIT   数据不足
 * @retval APP_PCB_PROBE_STATE_FAKE   伪帧头 / 长度非法 / CRC 错，跳过 1 字节重试
 * @retval APP_PCB_PROBE_STATE_SKIP   帧合法但不是 A7/A8（含 B7），整帧跳过
 */
static app_pcb_probe_state_t _cdsp_probe(app_pcb_t *self, const app_ccb_t *ccb,
                                         const app_ccb_src_t *src, uint8_t *scratch,
                                         uint16_t scratch_size, uint32_t *total_len, uint8_t *aux)
{
    (void)ccb;
    (void)src;

    const ring_buffer_t *buff = self->rb;
    const uint32_t       available = rb_avail(buff, nullptr);

    /* 一帧最短：头 9 + CRC 2 = 11 字节（LEN=1，只有命令字） */
    if (available < (uint32_t)(sizeof(app_cdsp_frame_t) + 2U)) return APP_PCB_PROBE_STATE_WAIT;

    /* 伪造帧头 */
    uint16_t head = 0;
    rb_peek(buff, 0, (uint8_t *)&head, 2, nullptr);
    if (head != CDSTD_HEAD) return APP_PCB_PROBE_STATE_FAKE;

    /* LEN 是"CMD_TYPE + DATA"的长度（文档口径），不是 DATA 长度 */
    uint8_t len[2] = {0};
    rb_peek(buff, 6, len, 2, nullptr);
    const uint16_t payload_len = (uint16_t)(((uint16_t)len[0] << 8) | len[1]);
    if ((payload_len < 1U) || (payload_len > (uint16_t)(CDSP_PAYLOAD_MAX + 1U)))
        return APP_PCB_PROBE_STATE_FAKE;

    const uint32_t full_bytes = (uint32_t)sizeof(app_cdsp_frame_t) + payload_len + 1U;

    /* 整帧到齐闸门。**SKIP 也必须等整帧到齐**：框架的 SKIP 会按 total_len 跳过，
       若帧还没到齐就返回，skip 只能吃掉半帧、剩下的尾巴会被当成新帧头去扫。 */
    if (available < full_bytes) return APP_PCB_PROBE_STATE_WAIT;

    /* 全帧长度超过解析缓冲区上限，无法解析（按契约整帧跳过） */
    if (full_bytes > scratch_size) {
        *total_len = full_bytes;
        return APP_PCB_PROBE_STATE_SKIP;
    }

    /* 命令字先判：不是 A7/A8 的（尤其是对方的 B7 应答）整帧跳过，
       **不拷全帧、也不算 CRC** —— 1.4KB 的位图帧不值得为一条应答拷两遍。 */
    uint8_t cmd = 0;
    rb_peek(buff, 8, &cmd, 1, nullptr);
    if ((CDSP_CMD_PIC != cmd) && (CDSP_CMD_FIX != cmd)) {
        *total_len = full_bytes;
        return APP_PCB_PROBE_STATE_SKIP;
    }

    rb_peek(buff, 0, scratch, scratch_size, nullptr);
    const app_cdsp_frame_t *frame = (const app_cdsp_frame_t *)scratch;

    /* CRC16 覆盖 VER ~ DATA 尾：从 offset 2 起、共 payload_len + 6 字节 */
    const uint16_t crc       = crc16_xmodem(scratch + 2, (size_t)payload_len + 6U);
    const uint16_t frame_crc = (uint16_t)((uint16_t)frame->data_crc[payload_len] |
                                          ((uint16_t)frame->data_crc[payload_len - 1U] << 8));
    if (crc != frame_crc) return APP_PCB_PROBE_STATE_FAKE;

    *total_len = full_bytes;
    *aux       = cmd; /* **完整命令字节**：B7 因此不会落回 A7 分支 */
    return APP_PCB_PROBE_STATE_READY;
}

/** @brief 协议处理任务：按完整命令字节分派，只认 A7/A8 */
static void _cdsp_task(void *argument)
{
    (void)argument;

    static uint8_t _msg_buf[CDSP_MSG_SIZE] = {0};
    app_dispatch_msg_t *msg                = (app_dispatch_msg_t *)_msg_buf;

    for (;;) {
        if (osOK != osMessageQueueGet(s_cdsp_msg_queue, msg, NULL, 100)) continue;

        const app_cdsp_frame_t *frame = (const app_cdsp_frame_t *)msg->data;
        const uint16_t payload_len =
            (uint16_t)(((uint16_t)frame->len[0] << 8) | frame->len[1]);
        if (payload_len < 1U) continue;

        /* DATA 长度 = LEN - 1（LEN 含 CMD_TYPE） */
        const uint16_t data_len = (uint16_t)(payload_len - 1U);

        switch (msg->aux) {
        case CDSP_CMD_PIC: app_cdsp_pic_display(msg->ccb, frame->data_crc, data_len); break;
        case CDSP_CMD_FIX: app_cdsp_pic_fix(msg->ccb, frame->data_crc, data_len); break;
        default: break;
        }
    }
}

[[maybe_unused]] static void _cdsp_module_init(void)
{
    rb_init(&s_cdsp_rb, "cdsp");

    s_cdsp_msg_queue = osMessageQueueNew(2, CDSP_MSG_SIZE, &s_cdsp_queue_attr);
    s_cdsp_pcb.queue = s_cdsp_msg_queue;
    if (nullptr == s_cdsp_msg_queue) {
        printf("[cdsp] 队列创建失败，协议停用\n");
        return;
    }

    /* 只绑 RS485：本协议是网口方案的 485 替代品，不碰 UDP */
    app_dispatch_bind(&s_cdsp_pcb, app_rs485_ccb());

    s_cdsp_task_handle = pl_task_new(_cdsp_task, nullptr, &s_cdsp_task_attr);

    /* 现场一眼确认"模块真的注册了"：宏置 0 时这段代码会被整段丢掉，不会打印 */
    printf("[cdsp] 已启动：仅 A7/A8，绑 RS485\n");
}

#if BOARD_HAS_CDSP
sw_post_initcall(_cdsp_module_init);
#endif
