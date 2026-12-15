/**
 * @file    app_factory_test.c
 * @brief   出厂检测模式 — monitor 监听 TEST 驱动状态机
 */

#include "app_factory_test.h"

#include "board.h" /* BOARD_CASC_ENABLED —— 必须先于下面的条件包含 */

#include <string.h>
#include "cmsis_os2.h"
#include "initcall.h"
#include "dev_display.h"
#include "dev_key.h"
#if BOARD_CASC_ENABLED
#include "app_casc.h" /* 首次按键时认领主卡（单卡板不引：那一档没有级联） */
#endif
#include "app_render.h"
#include "app_screen.h" /* app_screen_rows/cols/layout/card：渲染用**逻辑屏**几何与切分表，
                          * 不是实屏（程序码要按卡分带、不骑缝） */
#include "app_dispatch.h"
#include "app_factory_cfg.h"
#include "app_light_sensor.h"
#include "pl_task.h"

#define AGING_TEXT   "重庆创迪科技发展有限公司设备老化测试"

static const app_font_size_t s_aging_sizes[] = {
    APP_FONT_SIZE_16,
    APP_FONT_SIZE_24,
    APP_FONT_SIZE_32,
};
static const app_font_type_t s_aging_types[] = {
    APP_FONT_TYPE_ST,
    APP_FONT_TYPE_FS,
    APP_FONT_TYPE_KT,
    APP_FONT_TYPE_HT,
};
#define AGING_SIZE_COUNT (sizeof(s_aging_sizes) / sizeof(s_aging_sizes[0]))
#define AGING_TYPE_COUNT (sizeof(s_aging_types) / sizeof(s_aging_types[0]))

/* 长等待的分步轮询步长：决定 abort（见 s_factory_abort_req / _wait_press_or_abort）
 * 的**最坏响应延迟** —— 一次等待动作最多晚这么久让出。 */
#define FACTORY_POLL_STEP_MS (50U)

static osThreadId_t s_factory_test_task_handle;

/** 工厂测试是否正在进行（IDLE 之外的所有阶段）。
 *  置位/清零都在 _factory_monitor_task 内，app_factory_mode_interrupt 只读它 ——
 *  用它把"每收一包数据"的路径挡在"重复置 abort 请求"之外。 */
static volatile bool s_factory_active;

/** @brief "请工厂任务自行退出"的请求位（见 app_factory_mode_interrupt 的说明）。
 *
 *  中断路径**只置位、不异步终止任务** —— 这是协作式自退的握手点。工厂任务在每个
 *  安全点（长等待的每步、以及两次渲染之间）检查它，自行走统一收尾回 IDLE。
 *  由 `_factory_cleanup` 在收尾的最后一步清零。 */
static volatile bool s_factory_abort_req;

/** @brief 远程注入的一次 TEST 事件（FCTY 0x20 置位，按键等待处消费）
 *
 *  **不能复用 dev_key 的信号量**：`_settle_test_key()` 会主动排空残留令牌，远程
 *  事件会被静默丢掉。这里单独一个标志，事件等待函数优先消费它。 */
static volatile bool s_remote_press_pending;

/** @brief 显式工厂测试模式请求（FCTY 0x23 投递，由工厂任务消费）
 *
 *  协议任务只做参数校验并投递请求，显示/渲染/光感状态全部归工厂任务独占，
 *  避免两个任务并发操作渲染锁与显示状态。 */
static volatile bool    s_mode_req_pending;
static volatile uint8_t s_mode_req_mode;
static volatile uint8_t s_mode_req_param;

/** @brief 等待工厂事件的结果 */
typedef enum {
    FACTORY_WAIT_TIMEOUT = 0, /**< 等待超时（仅有限等待） */
    FACTORY_WAIT_KEY,         /**< TEST 键或远程注入事件 */
    FACTORY_WAIT_ABORT,       /**< 上位机非工厂命令要求中止 */
    FACTORY_WAIT_MODE_REQ,    /**< 显式测试模式请求到达 */
} factory_wait_event_t;

/** @brief 老化轮播游标（旧版按键流程与显式老化模式共用） */
typedef struct {
    uint8_t     type_idx;
    uint8_t     size_idx;
    const char *char_ptr;
    bool        initialized;
} factory_aging_state_t;

/** @brief 显式模式请求的校验（合法返回 OK，同时检查颜色是否为本模组支持） */
static app_factory_status_t _factory_validate_mode(uint8_t mode, uint8_t param)
{
    if (mode > (uint8_t)APP_FACTORY_TEST_AGING) return APP_FACTORY_STATUS_INVALID;
    if (mode == (uint8_t)APP_FACTORY_TEST_COLOR) {
        if (param > (uint8_t)DEV_DISPLAY_COLOR_WHITE) return APP_FACTORY_STATUS_INVALID;
        if (!dev_display_supports_color(dev_display_get(), (dev_display_color_t)param))
            return APP_FACTORY_STATUS_INVALID;
        return APP_FACTORY_STATUS_OK;
    }
    return (param == 0U) ? APP_FACTORY_STATUS_OK : APP_FACTORY_STATUS_INVALID;
}

/** @brief 取走显式模式请求（单消费者：工厂任务） */
static bool _factory_take_mode_req(uint8_t *mode, uint8_t *param)
{
    if (!s_mode_req_pending) return false;
    *mode  = s_mode_req_mode;
    *param = s_mode_req_param;
    s_mode_req_pending = false;
    return true;
}

/* ---- 老化辅助 ---- */
/** @brief 清屏（走**逻辑屏**：多卡时是整台设备，单卡时就是本卡）
 *
 *  **它必须与紧随其后的那次渲染一起**被 `dev_display_frame_begin/end` 包住 ——
 *  单独一次清屏会让屏上闪一帧全黑；包住之后只输出最终那一帧。
 *  两处调用点（SHOW_CODE、老化逐字）都是这个写法。 */
static void _clear_screen(void)
{
    app_render(&(app_render_cfg_t){
        .type  = APP_RENDER_TYPE_FILL,
        .x     = 0,
        .y     = 0,
        .color = DEV_DISPLAY_COLOR_BLACK,
    });
}

/** @brief 丢弃 TEST 键**已经累积**的信号量令牌（非阻塞排空）
 *
 *  **为什么需要它**：机械按键一次按压/释放可能产生**不止一个**下降沿
 *  （`dev_key.c` 的去抖窗口只有 50ms，而实测抖动/释放回弹可以更晚），而
 *  EXTI 回调是**每个边沿都释放一次**信号量（上限 1）。于是上一次操作会留下
 *  一个"残留令牌"，被下一次 `dev_key_wait_press` 立刻消费。
 *
 *  现场症状 A：进入 SHOW_CODE 后，紧随的"等第二下"立刻返回，红色
 *  DEAD_PIXEL 当场盖掉程序码 —— 排障结论就是那次等待消费了这次按键留下的
 *  残留令牌（老代码只在进 AGING 轮播前排空，两处不对称，本函数补齐）。
 *
 *  语义：**进入一个新的等待阶段前，先丢弃之前累积的计数**。正常单击
 *  （只有一个令牌、且已被上一次 wait 消费）不受影响；本函数不阻塞、不等待新按键。 */
static void _drain_test_tokens(void)
{
    while (dev_key_wait_press(DEV_KEY_TST, 0)) {}
}

/* ---- "等键稳定释放"的静默窗与步进 ----
 *
 * **为什么需要"稳定"而不只是"排空"**：`_drain_test_tokens` 是**时点**排空 —— 只丢弃
 * 调用那一刻已累积的令牌，挡不住**调用之后**才到达的尾随边沿。而慢按（边沿间隔 > 去抖
 * 窗口 50ms）的尾随下降沿，恰好会落进"渲染第一帧（读字库 SPI，几十 ms）→ 带超时等待"
 * 这个窗口：等待立刻返回 true → 退出轮播；若还有第二个尾随沿，IDLE 的等待再消费一个 →
 * 又回程序码。所以要在**进新阶段前**等键真正松开并安静一小段。
 *
 * `TEST_SETTLE_MS` 是"慢按尾随边沿"的静默窗：键必须连续这么久**未被读到按下**才认稳定。
 * 取值 150ms（> 去抖窗 50ms 的 3 倍），留出释放回弹的余量；据现场表现可调。 */
#define TEST_SETTLE_MS      (150U)
#define TEST_SETTLE_STEP_MS (10U)   /* 轮询步进：比静默窗小一个量级，不误判 */
#define TEST_SETTLE_MAX_MS  (1000U) /* 硬上界：键卡住/长按也不能把流程等死 */

/** @brief 进新阶段前，等 TEST 键**已释放且稳定**，再排空一次令牌
 *
 *  语义：**排空 → 轮询等键"已释放"并连续静默 `TEST_SETTLE_MS` → 再排空一次**。
 *  两次排空把"静默窗外累积的"和"静默窗内到达的"尾随令牌都清掉；中间那段稳定等待
 *  则是主动把慢按的尾随边沿**等过去**，而不是被它打断下一个等待。
 *
 *  **有界**：整段最多等 `TEST_SETTLE_MAX_MS`；超界就（再排空后）继续往下走，不在这里
 *  死等 —— 键卡住或用户长按都只是多一次排空，绝不会让工厂流程停住。超界不打日志：
 *  它是"键被按住"的常态，每进一个阶段都刷一行只会淹没现场输出。
 *
 *  **也查 abort**：本段最长 1s，若不查 `s_factory_abort_req`，abort 的响应上界就会被
 *  它拉长到 1s、破坏"一个轮询步长"的承诺；收到请求即提前退出，交给调用方走收尾。 */
static void _settle_test_key(void)
{
    _drain_test_tokens(); /* ① 先丢弃调用点之前已累积的令牌 */

    const uint32_t t0    = osKernelGetTickCount();
    uint32_t quiet_since = t0; /* "最近一次读到按下"的时刻；未按下则一直是 t0 */

    while (osKernelGetTickCount() - t0 < TEST_SETTLE_MAX_MS) {
        if (s_factory_abort_req || s_mode_req_pending) break; /* 被要求中止/切模式：尽早让出 */
        if (dev_key_get_state(DEV_KEY_TST)) {
            /* 仍按下（或释放回弹被读到）：静默窗重新起算 */
            quiet_since = osKernelGetTickCount();
        } else if (osKernelGetTickCount() - quiet_since >= TEST_SETTLE_MS) {
            break; /* 已释放且连续静默满窗 → 稳定 */
        }
        osDelay(TEST_SETTLE_STEP_MS);
    }

    /* ② 再排空一次：把静默窗内到达的尾随令牌一并丢弃 */
    _drain_test_tokens();
}

/** @brief 分步等待工厂事件（TEST/中止/显式模式请求），每步检查一次
 *
 *  **为什么分步**：`dev_key_wait_press(…, osWaitForever/3000)` 一睡到底 —— 协作式自退
 *  或模式请求置位也唤不醒它；拆成 `FACTORY_POLL_STEP_MS` 的小步后，响应上界 = 一个步长。
 *
 *  @param timeout_ms `osWaitForever` = 一直等；否则累计最多等这么久
 *  @return 事件类型（超时返回 FACTORY_WAIT_TIMEOUT） */
static factory_wait_event_t _factory_wait_event(uint32_t timeout_ms)
{
    const uint32_t t0 = osKernelGetTickCount();
    for (;;) {
        if (s_factory_abort_req) return FACTORY_WAIT_ABORT;
        if (s_mode_req_pending) return FACTORY_WAIT_MODE_REQ;
        if (s_remote_press_pending) {
            s_remote_press_pending = false;
            return FACTORY_WAIT_KEY;
        }
        if (dev_key_wait_press(DEV_KEY_TST, FACTORY_POLL_STEP_MS)) return FACTORY_WAIT_KEY;
        if (timeout_ms != osWaitForever && (osKernelGetTickCount() - t0) >= timeout_ms)
            return FACTORY_WAIT_TIMEOUT;
    }
}

/** @brief 统一收尾：正常退出（老化里按 TEST）与 abort 退出（上位机来帧）共用
 *
 *  唯一差异是**是否清屏**：
 *   · 正常退出清**逻辑屏**（多卡时两块一起清空）——保持原有行为；
 *   · abort **不清屏**：收到帧本身就说明上位机在通信，它随后的显示命令会重画；这里再清
 *     一次只会让屏多闪一帧黑，且清出来的也不是上位机要的最终画面。
 *
 *  **颜色覆盖必须在这里取消**（正常与 abort 两条路都要）：DEAD_PIXEL 逐色设过
 *  `app_screen_set_color_override(c)`，不取消的话残留覆盖 = 那一轮的颜色，下次渲染的
 *  程序码整块被染成那个色（现场症状：重置回程序码、且用的是那一轮的颜色）。
 *
 *  两处复位都幂等：正常路径上覆盖早已取消、光感任务早已恢复，重复一遍无副作用。
 *  `s_factory_abort_req` **最后清** —— 清掉才算真正回到可再次响应的 IDLE。 */
static void _factory_cleanup(bool aborted)
{
    app_screen_set_color_override(0xFF);        /* 幂等：正常路径此处已复位过 */
    osThreadResume(g_light_sensor_task_handle); /* 幂等：未挂起是空操作 */
    if (!aborted) {
        app_render(&(app_render_cfg_t){
            .type  = APP_RENDER_TYPE_FILL,
            .x     = 0,
            .y     = 0,
            .color = DEV_DISPLAY_COLOR_BLACK,
        });
    }
    s_factory_active    = false;
    s_factory_abort_req = false;
}

/** @brief 在**每张卡**的矩形内各居中渲染一份程序码
 *
 *  **为什么不沿用"整屏逻辑坐标垂直居中"**：5006048 是 1×2 双卡、逻辑屏
 *  224×100，两块实屏的缝在 y=50；16px 高的程序码整屏居中后落在 y=42..58，
 *  **骑在缝上**，每块实屏只剩 8 行 —— 症状 B。工厂测试的目的是"技术员在每块
 *  卡上都能读到程序码"，所以按切分表逐卡分带渲染。
 *
 *  **不改 app_screen/app_render 语义**：级联下发的仍是"整块画布按卡抽带"，
 *  主卡把每张卡那一份渲染进各自矩形，抽带时各得其所 —— 与既有契约一致。
 *  单卡时切分表只有一项、且矩形 == 整屏，逐卡渲染等价于旧的一整份居中。 */
static void _show_program_code(void)
{
    char code[APP_FACTORY_CODE_LEN + 1U];
    app_factory_cfg_get_program_code(code);

    const app_screen_layout_t *L = app_screen_layout();
    if (!L || L->count == 0) {
        /* 兜底：门面停用（显示未就绪/地址不在表里）时按整屏逻辑几何渲染一份，
           与加级联之前的行为一致（app_screen_rows/cols 会回落到本卡实屏几何）。 */
        app_render(&(app_render_cfg_t){
            .type      = APP_RENDER_TYPE_TEXT,
            .x         = 0,
            .y         = 0,
            .w         = app_screen_rows(),
            .h         = app_screen_cols(),
            .color     = DEV_DISPLAY_COLOR_GREEN,
            .text      = code,
            .len       = APP_FACTORY_CODE_LEN,
            .font_size = APP_FONT_SIZE_16,
            .font_type = APP_FONT_TYPE_ST,
            .text_enc  = APP_FONT_ENC_UTF8,
            .style     = &(app_render_style_t){
                .h_align = APP_RENDER_ALIGN_CENTER,
                .v_align = APP_RENDER_ALIGN_CENTER,
            },
        });
        return;
    }

    for (uint8_t i = 0; i < L->count; i++) {
        const app_screen_card_t *c = app_screen_card(i);
        if (!c) continue;
        /* 在卡自己的矩形内居中：不骑缝，每块实屏各得一份完整程序码。 */
        app_render(&(app_render_cfg_t){
            .type      = APP_RENDER_TYPE_TEXT,
            .x         = c->x,
            .y         = c->y,
            .w         = c->w,
            .h         = c->h,
            .color     = DEV_DISPLAY_COLOR_GREEN,
            .text      = code,
            .len       = APP_FACTORY_CODE_LEN,
            .font_size = APP_FONT_SIZE_16,
            .font_type = APP_FONT_TYPE_ST,
            .text_enc  = APP_FONT_ENC_UTF8,
            .style     = &(app_render_style_t){
                .h_align = APP_RENDER_ALIGN_CENTER,
                .v_align = APP_RENDER_ALIGN_CENTER,
            },
        });
    }
}

static void _aging_fill_screen(app_font_size_t size, app_font_type_t type, const char *ch_utf8, uint8_t ch_len)
{
    /* **一律用逻辑屏几何**（`app_screen_rows/cols`），不用实屏（`dsp->screen_*`）：
       多卡时逻辑屏是整台设备（如 224×100），实屏只是本卡那半幅（224×50）。
       用实屏的话内容会落到整屏的左上角那一格 —— 也就是**从卡那一格**，
       于是"主卡按一下、整设备一起老化"变成"主卡自己黑屏、从卡显示内容"。

       `app_screen_rows/cols` 在门面停用（单卡、地址不在表里）时会回落到本卡屏几何，
       所以这段在哪种形态下都对。 */
    const uint16_t sw = app_screen_rows();
    const uint16_t sh = app_screen_cols();

    uint8_t cols = (uint8_t)(sh / size);
    uint8_t rows = (uint8_t)(sw / size);
    if (cols == 0) cols = 1;
    if (rows == 0) rows = 1;

    /* 清屏也走逻辑屏（多卡主卡上"本卡实屏缓冲"与画布是两回事） ——
       与紧随的文字**当成一帧**输出，见 _clear_screen 的说明 */
    dev_display_frame_begin(dev_display_get());
    _clear_screen();

    /* 把字符重复 cols×rows 份放缓冲区，word_wrap 自动分行 */
    static char buf[256];
    uint16_t pos   = 0;
    uint16_t count = cols * rows;
    while (count--) {
        memcpy(buf + pos, ch_utf8, ch_len);
        pos += ch_len;
    }

    app_render(&(app_render_cfg_t){
        .type = APP_RENDER_TYPE_TEXT,
        .x    = 0,
        .y    = 0,
        .w    = sw,
        .h    = sh,
        /* 老化文字用白：全彩模组是三通道全亮；只有 R/G 灯珠的模组（P20）上
           B 位没有灯珠，物理呈现就是黄 —— 位与即物理现实，不必按能力特判。 */
        .color     = DEV_DISPLAY_COLOR_WHITE,
        .text      = buf,
        .len       = pos,
        .font_size = size,
        .font_type = type,
        .text_enc  = APP_FONT_ENC_UTF8,
        .style     = &(app_render_style_t){
            .h_align   = APP_RENDER_ALIGN_CENTER,
            .v_align   = APP_RENDER_ALIGN_CENTER,
            .word_wrap = true,
        },
    });
    dev_display_frame_end(dev_display_get());
}

/* ================================================================
 *  老化轮播游标
 * ================================================================ */

static void _aging_state_reset(factory_aging_state_t *st)
{
    st->type_idx    = 0;
    st->size_idx    = 0;
    st->char_ptr    = AGING_TEXT;
    st->initialized = true;
}

/** @brief 在当前游标处找可放下的字号；找不到返回 false（不改变已扫描游标） */
static bool _aging_pick_valid_size(factory_aging_state_t *st)
{
    const uint16_t rows = app_screen_rows();
    const uint16_t cols = app_screen_cols();
    for (uint32_t guard = 0; guard < AGING_TYPE_COUNT * AGING_SIZE_COUNT; guard++) {
        if (s_aging_sizes[st->size_idx] <= rows && s_aging_sizes[st->size_idx] <= cols)
            return true;
        if (++st->size_idx >= AGING_SIZE_COUNT) {
            st->size_idx = 0;
            st->type_idx = (uint8_t)((st->type_idx + 1U) % AGING_TYPE_COUNT);
        }
    }
    return false;
}

/** @brief 渲染老化序列的下一帧并推进游标（3s 节奏由调用方等待） */
static void _aging_render_next(factory_aging_state_t *st)
{
    if (!st->initialized) _aging_state_reset(st);
    if (!_aging_pick_valid_size(st)) return;

    const char *p       = st->char_ptr;
    const uint8_t ch_len = ((uint8_t)*p >= 0xE0U) ? 3U : 1U;
    char single_ch[4]   = {p[0], ch_len > 1 ? p[1] : 0, ch_len > 2 ? p[2] : 0, 0};

    _aging_fill_screen(s_aging_sizes[st->size_idx], s_aging_types[st->type_idx], single_ch, ch_len);

    p += ch_len;
    if (*p == '\0') {
        st->char_ptr = AGING_TEXT;
        if (++st->size_idx >= AGING_SIZE_COUNT) {
            st->size_idx = 0;
            st->type_idx = (uint8_t)((st->type_idx + 1U) % AGING_TYPE_COUNT);
        }
    } else {
        st->char_ptr = p;
    }
}

/* ================================================================
 *  旧版按键流程与显式模式
 * ================================================================ */

typedef enum {
    LEGACY_RESULT_IDLE = 0, /**< 正常退出或 abort 收尾完成，回 IDLE */
    LEGACY_RESULT_MODE_REQ, /**< 被显式模式请求打断，输出已收尾（未清屏） */
} factory_legacy_result_t;

/** @brief 旧版按键流程：SHOW_CODE → DEAD_PIXEL 逐色 → AGING */
static factory_legacy_result_t _factory_run_legacy_flow(void)
{
    s_factory_active = true;
    bool aborted     = false; /* abort 退出标记：供统一收尾区分"清不清屏" */

    /* ===== 主从识别（并入"第一次按键"这一步）=====
     * 用户定的口径：老化测试走 render API、而 render 已兼容级联，所以按主卡
     * 一个键就能触发整设备老化 —— **不必区分老化与主副卡识别**。
     *
     * **只投递请求**：写身份记录要几十毫秒、发识别帧要占 s_tx_buf 并等 ACK（最长约
     * 1s）——那些必须由**级联任务**做（s_tx_buf 与轮次都是它的）。 */
#if BOARD_CASC_ENABLED
    app_casc_claim_master();
#endif

    /* ===== SHOW_CODE ===== */
    _drain_test_tokens();
    dev_display_frame_begin(dev_display_get());
    _clear_screen();
    _show_program_code();
    dev_display_frame_end(dev_display_get());

    _settle_test_key();
    factory_wait_event_t ev = _factory_wait_event(osWaitForever);
    if (ev == FACTORY_WAIT_ABORT) {
        aborted = true;
        goto factory_done;
    }
    if (ev == FACTORY_WAIT_MODE_REQ) goto factory_mode_req;

    /* ===== DEAD_PIXEL ===== */
    osThreadSuspend(g_light_sensor_task_handle);
    /* 亮度走**整屏**那个入口（级联下发），并会被最大亮度上限夹紧。 */
    app_screen_set_brightness(7);
    const dev_display_t *dsp = dev_display_get();
    for (uint8_t c = (uint8_t)DEV_DISPLAY_COLOR_RED; c <= (uint8_t)DEV_DISPLAY_COLOR_WHITE; c++) {
        if (!dev_display_supports_color(dsp, (dev_display_color_t)c)) continue;

        app_screen_set_color_override(c);
        app_render(&(app_render_cfg_t){
            .type  = APP_RENDER_TYPE_FILL,
            .x     = 0,
            .y     = 0,
            .color = (dev_display_color_t)c,
        });
        ev = _factory_wait_event(osWaitForever);
        if (ev == FACTORY_WAIT_ABORT) {
            aborted = true;
            goto factory_done;
        }
        if (ev == FACTORY_WAIT_MODE_REQ) goto factory_mode_req;
    }
    app_screen_set_color_override(0xFF);

    /* ===== AGING ===== */
    osThreadResume(g_light_sensor_task_handle);
    _settle_test_key();
    if (s_factory_abort_req) {
        aborted = true;
        goto factory_done;
    }
    if (s_mode_req_pending) goto factory_mode_req;

    factory_aging_state_t aging = {0};
    for (;;) {
        _aging_render_next(&aging);
        ev = _factory_wait_event(3000);
        if (ev == FACTORY_WAIT_TIMEOUT) continue;
        if (ev == FACTORY_WAIT_KEY) goto factory_done; /* 正常退出：清屏 */
        if (ev == FACTORY_WAIT_ABORT) {
            aborted = true;
            goto factory_done;
        }
        if (ev == FACTORY_WAIT_MODE_REQ) goto factory_mode_req;
    }

factory_done:
    _factory_cleanup(aborted);
    return LEGACY_RESULT_IDLE;

factory_mode_req:
    _factory_cleanup(true); /* 取消覆盖/恢复光感、不清屏，交给显式模式接手 */
    return LEGACY_RESULT_MODE_REQ;
}

/** @brief 显式工厂测试模式：全屏纯色或老化，直到退出/切换/按键/中止 */
static void _factory_run_explicit_mode(uint8_t mode, uint8_t param)
{
    s_factory_active = true;
    factory_aging_state_t aging = {0};

    for (;;) {
        if (mode == (uint8_t)APP_FACTORY_TEST_COLOR) {
            app_screen_set_color_override(param);
            app_render(&(app_render_cfg_t){
                .type  = APP_RENDER_TYPE_FILL,
                .x     = 0,
                .y     = 0,
                .color = (dev_display_color_t)param,
            });
        } else {
            app_screen_set_color_override(0xFF);
            _aging_render_next(&aging);
        }

        const factory_wait_event_t ev = (mode == (uint8_t)APP_FACTORY_TEST_COLOR)
                                            ? _factory_wait_event(osWaitForever)
                                            : _factory_wait_event(3000);
        if (ev == FACTORY_WAIT_TIMEOUT) continue;
        if (ev == FACTORY_WAIT_ABORT) {
            _factory_cleanup(true);
            return;
        }
        if (ev == FACTORY_WAIT_KEY) {
            _factory_cleanup(false);
            return;
        }
        if (ev == FACTORY_WAIT_MODE_REQ) {
            uint8_t new_mode = 0, new_param = 0;
            if (!_factory_take_mode_req(&new_mode, &new_param)) continue;
            if (new_mode == (uint8_t)APP_FACTORY_TEST_OFF) {
                _factory_cleanup(false);
                return;
            }
            if (_factory_validate_mode(new_mode, new_param) != APP_FACTORY_STATUS_OK) continue;
            if (new_mode == (uint8_t)APP_FACTORY_TEST_AGING) {
                factory_aging_state_t reset = {0};
                aging = reset;
            }
            mode  = new_mode;
            param = new_param;
            continue;
        }
    }
}

/* ================================================================
 *  _factory_monitor_task
 * ================================================================ */

static void _factory_monitor_task(void *argument)
{
    (void)argument;

    for (;;) {
        /* IDLE: 等待 TEST 激活或显式模式请求。
           先等键稳定释放再挂起等待，避免上一轮尾随令牌误触发。 */
        _settle_test_key();
        if (s_factory_abort_req) {
            /* IDLE 期 interrupt 因 !s_factory_active 直接返回，正常不会收到 abort；
               万一有陈旧标志就清掉重试，避免忙转。 */
            s_factory_abort_req = false;
            continue;
        }

        uint8_t req_mode = 0, req_param = 0;
        if (_factory_take_mode_req(&req_mode, &req_param)) {
            if (req_mode != (uint8_t)APP_FACTORY_TEST_OFF)
                _factory_run_explicit_mode(req_mode, req_param);
            continue;
        }

        const factory_wait_event_t ev = _factory_wait_event(osWaitForever);
        if (ev == FACTORY_WAIT_ABORT) {
            s_factory_abort_req = false;
            continue;
        }
        if (ev == FACTORY_WAIT_MODE_REQ) {
            if (_factory_take_mode_req(&req_mode, &req_param) &&
                req_mode != (uint8_t)APP_FACTORY_TEST_OFF)
                _factory_run_explicit_mode(req_mode, req_param);
            continue;
        }
        if (ev == FACTORY_WAIT_KEY) {
            if (_factory_run_legacy_flow() == LEGACY_RESULT_MODE_REQ) {
                if (_factory_take_mode_req(&req_mode, &req_param)) {
                    if (req_mode == (uint8_t)APP_FACTORY_TEST_OFF)
                        _factory_cleanup(false);
                    else
                        _factory_run_explicit_mode(req_mode, req_param);
                }
            }
        }
    }
}

/* ---- 模块自注册 ---- */
static void _factory_test_init(void)
{
    const osThreadAttr_t attr = {
        .name       = "factory_monitor",
        .stack_size = 512 * 4,
        .priority   = osPriorityBelowNormal,
    };
    s_factory_test_task_handle = pl_task_new(_factory_monitor_task, NULL, &attr);
}

static void _factory_module_init(void)
{
    /* 框架不再直接认识本模块 —— 收到数据就退出工厂模式这件事，
       由本模块自己注册监听（见 app_dispatch_register_rx_listener）。 */
    app_dispatch_register_rx_listener(app_factory_mode_rx_notify);
    _factory_test_init();
}
sw_app_initcall(_factory_module_init);

/**
 * @brief 请求退出工厂测试模式，回到 IDLE（**协作式自退**）
 *
 *  **只置 `s_factory_abort_req`，不在这里动线程**。异步 `osThreadTerminate` 会从半途
 *  删除工厂任务，留下渲染互斥量锁死 / `dirty_hold` 永久为真 / 光感任务永久挂起三类
 *  不可恢复的损坏（host 无工厂 harness 可覆盖，故长期潜伏）——详见函数体内注释。
 *  由 `_factory_monitor_task` 在**安全点**自行走统一收尾回 IDLE；线程只在启动时创建
 *  一次，"终止—重建"的 churn 一并消失。
 */
void app_factory_mode_interrupt(void)
{
    if (!s_factory_active) return; /* 已在 IDLE：无可中断 */

    /* **为什么不能异步终止（本函数以前的做法）**：本函数挂在"收到任意有效非 internal_bus
       帧"的路径上，会在工厂流程**半途**（正在渲染、正在逐色老化、或 frame 未闭合时）删掉
       工厂任务。FreeRTOS 的 `vTaskDelete` 立即回收任务、**不释放**它持有的资源：
         · 若删除点落在 `app_render()` 持 `s_render_lock` 期间（渲染逐字读字库 SPI、单笔
           持久化还会写 W25Qxx，窗口几十~上百 ms），该 mutex 永久锁死 —— 之后**任何**任务
           的渲染都在 `osMutexAcquire(…, osWaitForever)` 上永久阻塞；
         · 若删除点落在 `dev_display_frame_begin..end` 之间，`dirty_hold` 永久为真 →
           `_scan_task` 再也不认脏帧，**屏永久冻结**；
         · 若删除点落在 DEAD_PIXEL 的"挂起光感任务"与"恢复"之间，光感任务**永久挂起**。
       本函数**只置请求位**：工厂任务在安全点（长等待拆成小步、每步检查；以及渲染 / frame
       闭合之后）自行走到统一收尾，把颜色覆盖、光感挂起、`s_factory_active` 全部按正常
       路径复位。**响应上界 = 一个 `FACTORY_POLL_STEP_MS`**（settle 段也查该标志）。
       这里也不做屏幕复位：收尾由工厂任务自己完成，避免"中断方与任务方"两处改同一状态。 */
    s_factory_abort_req = true;
}

/** @brief 远程注入一次 TEST 事件：只置待处理标志，不阻塞协议任务 */
void app_factory_test_trigger(void)
{
    s_remote_press_pending = true;
}

/** @brief 设置显式模式：先做参数/颜色能力校验，再投递给工厂任务执行 */
app_factory_status_t app_factory_test_set_mode(uint8_t mode, uint8_t param)
{
    const app_factory_status_t st = _factory_validate_mode(mode, param);
    if (st != APP_FACTORY_STATUS_OK) return st;
    if (s_mode_req_pending) return APP_FACTORY_STATUS_BUSY;

    s_mode_req_mode    = mode;
    s_mode_req_param   = param;
    s_mode_req_pending = true;
    return APP_FACTORY_STATUS_OK;
}

/** @brief 接收事件监听：工厂控制命令由分发引擎按协议声明过滤，这里只处理其余上位机帧
 *
 *  具体哪些命令不触发中止由协议自身的控制命令分类决定（见 app_dispatch.h 的
 *  `is_control_cmd`），本模块不再认识协议名或命令码。 */
void app_factory_mode_rx_notify(const char *proto, uint32_t cmd)
{
    (void)proto;
    (void)cmd;
    app_factory_mode_interrupt();
}
