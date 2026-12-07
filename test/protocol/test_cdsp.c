/**
 * @file    test_cdsp.c
 * @brief   CDSP（485 精简版 CDSTD，仅 A7/A8）host 单测：
 *          探针四态 / 非 A7-A8 整帧 SKIP（含 B7，堵回灌）/ A7·A8 半屏门禁（上/下半、主/从）/
 *          位图与颜色越界 / B7 单应答逐字节 / A8 无应答且落盘 / 单卡几何 / 任务分派
 *
 * **为什么需要这套件**：CDSP 的"不写画布"是它不与级联抢总线的前提，而这一点在 host
 * 上没法直接观察级联是否开轮 —— 于是把它拆成两条可测的事实：
 *   1. 落屏只调 `app_screen_commit_bitmap()`，**不调任何画布 API**（本 TU 不提供
 *      画布桩，生产源码一旦引用就会链接失败 —— 这是编译/链接级的守门）；
 *   2. A7 只有归属卡回一条 B7、A8 一条都不回（tx 计数）。
 *
 * 手法与 test_cdstd 一致：用例 TU-include 生产 TU（探针/任务/资源都是 static），
 * 命令层跑真的；帧由用例独立构造，CRC 尾大端。
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* 让生产 TU 里的 sw_post_initcall 参与编译（host 上只是往段里放个指针，不会被执行） */
#define BOARD_HAS_CDSP 1

#include "app_cdsp.h"
#include "app_cdsp_cmd.h"
#include "app_dispatch.h"
#include "app_render.h"
#include "app_screen.h"
#include "crc_utils.h"
#include "dev_display.h"
#include "ring_buffer.h"

/* ================================================================
 *  桩：通道绑定 / RS485 访问器
 * ================================================================ */

static int      s_bind_calls;
static app_ccb_t s_rs485_ccb = {.name = "cdsp_ut_rs485"};
static app_ccb_t s_chan      = {.name = "cdsp_ut_chan"};

void app_dispatch_bind(app_pcb_t *pcb, app_ccb_t *ccb)
{
    (void)pcb;
    (void)ccb;
    s_bind_calls++;
}

app_ccb_t *app_rs485_ccb(void) { return &s_rs485_ccb; }

/* ================================================================
 *  桩：整屏几何（切分表）
 * ================================================================ */

static app_screen_card_t   s_cards[2];
static app_screen_layout_t s_layout;
static uint8_t             s_self_idx;
static bool                s_master;
static uint8_t             s_fold_count;

const app_screen_layout_t *app_screen_layout(void) { return &s_layout; }

const app_screen_card_t *app_screen_card(uint8_t card_idx)
{
    return (card_idx < s_layout.count) ? &s_cards[card_idx] : NULL;
}

uint8_t app_screen_self_index(void) { return s_self_idx; }
uint8_t app_screen_fold_count(void) { return s_fold_count; }
bool    app_screen_is_master(void) { return s_master; }

/* ================================================================
 *  桩：落屏 / 显示原语 / 持久化
 *
 *  刻意**不提供**任何画布接口（app_screen_canvas_* / app_screen_color_frame_begin）：
 *  CDSP 的设计前提是"不碰画布"，生产源码若引用它们，本套件在链接期就会失败。
 * ================================================================ */

static dev_display_t s_disp; /* 只用到 screen_rows / screen_cols */

dev_display_t *dev_display_get(void) { return &s_disp; }

static int      s_commit_calls;
static uint16_t s_commit_len;
static uint8_t  s_commit_color;

void app_screen_commit_bitmap(const uint8_t *bm, uint16_t len, uint8_t color)
{
    (void)bm;
    s_commit_calls++;
    s_commit_len   = len;
    s_commit_color = color;
}

static int                 s_frame_begin_calls;
static int                 s_frame_end_calls;
static int                 s_fill_calls;
static uint16_t            s_fill_y;
static uint16_t            s_fill_w;
static uint16_t            s_fill_h;
static dev_display_color_t s_fill_color;
static int                 s_draw_calls;
static uint16_t            s_draw_y;
static uint16_t            s_draw_w;
static uint16_t            s_draw_h;
static dev_display_color_t s_draw_color;

void dev_display_frame_begin(dev_display_t *dev)
{
    (void)dev;
    s_frame_begin_calls++;
}

void dev_display_frame_end(dev_display_t *dev)
{
    (void)dev;
    s_frame_end_calls++;
}

void dev_display_fill(dev_display_t *dev, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                      dev_display_color_t color)
{
    (void)dev;
    (void)x;
    s_fill_calls++;
    s_fill_y     = y;
    s_fill_w     = w;
    s_fill_h     = h;
    s_fill_color = color;
}

void dev_display_draw_bitmap(dev_display_t *dev, uint16_t x, uint16_t y, uint16_t w, uint16_t h,
                             const uint8_t *bitmap, dev_display_color_t color)
{
    (void)dev;
    (void)x;
    (void)bitmap;
    s_draw_calls++;
    s_draw_y     = y;
    s_draw_w     = w;
    s_draw_h     = h;
    s_draw_color = color;
}

static int s_save_calls;

void app_render_save(void) { s_save_calls++; }

/* ================================================================
 *  桩：应答发送
 * ================================================================ */

static int      s_tx_calls;
static uint16_t s_tx_len;
static uint8_t  s_tx_buf[32];

int32_t app_ccb_send(app_ccb_t *ccb, const uint8_t *data, uint16_t len)
{
    (void)ccb;
    s_tx_calls++;
    s_tx_len = len;
    if (len <= sizeof(s_tx_buf)) memcpy(s_tx_buf, data, len);
    return (int32_t)len;
}

/* ================================================================ */
/*  被测：生产源码本体                                               */
/* ================================================================ */

#include "../../Application/Src/CDSP/app_cdsp.c"
#include "../../Application/Src/CDSP/app_cdsp_cmd.c"

/* ================================================================ */
/*  夹具                                                            */
/* ================================================================ */

RB_DEFINE(s_ut_rb, 4096);

static uint8_t s_frame[2048];
__attribute__((aligned(4))) static uint8_t s_scratch_buf[FRAME_DATA_MAX_LEN];

static void fixture_reset(void)
{
    s_ut_rb.read_index  = 0;
    s_ut_rb.write_index = 0;
    s_cdsp_pcb.rb       = &s_ut_rb;
}

static void cdsp_feed(const uint8_t *d, uint16_t n) { rb_write(&s_ut_rb, d, n, nullptr); }

static app_pcb_probe_state_t cdsp_probe(uint32_t *total_len, uint8_t *aux)
{
    return _cdsp_probe(&s_cdsp_pcb, nullptr, nullptr, s_scratch_buf, sizeof(s_scratch_buf),
                       total_len, aux);
}

/**
 * @brief 按帧结构体组一帧（独立构造，不复用探针中间量）
 *
 * LEN = plen + 1（含 CMD_TYPE）；CRC16 覆盖 VER ~ DATA 尾，大端落在 DATA 之后。
 * @param plen DATA 域字节数（不含 CMD_TYPE）
 */
static uint16_t cdsp_build(uint8_t *out, uint8_t cmd, uint16_t plen, const void *payload)
{
    app_cdsp_frame_t *f = (app_cdsp_frame_t *)out;
    memset(out, 0, (size_t)sizeof(app_cdsp_frame_t) + plen + 2U);

    f->head[0] = 0xFF;
    f->head[1] = 0xFF;
    f->ver     = 0x00;
    f->seq     = 0x00;
    f->len[0]  = (uint8_t)((plen + 1U) >> 8);
    f->len[1]  = (uint8_t)(plen + 1U);
    f->cmd     = cmd;
    if ((payload != NULL) && (plen > 0)) memcpy(&f->data_crc[0], payload, plen);

    const uint16_t crc = crc16_xmodem(out + 2, (size_t)plen + sizeof(app_cdsp_frame_t) - 2U);
    f->data_crc[plen]     = (uint8_t)(crc >> 8);
    f->data_crc[plen + 1] = (uint8_t)(crc & 0xFF);

    return (uint16_t)(sizeof(app_cdsp_frame_t) + plen + 2U);
}

/* ---- 两卡（1×2）：下标 0 = 上半、1 = 下半（默认主卡在下）---- */
static void layout_2card(uint8_t self_idx)
{
    s_cards[0] = (app_screen_card_t){
        .addr = 1U, .color = 2U, .x = 0U, .y = 0U, .w = 224U, .h = 50U, .state = 1U};
    s_cards[1] = (app_screen_card_t){
        .addr = 0U, .color = 2U, .x = 0U, .y = 50U, .w = 224U, .h = 50U, .state = 1U};
    s_layout       = (app_screen_layout_t){.cards = s_cards, .count = 2U, .rows = 224U, .cols = 100U};
    s_self_idx     = self_idx;
    s_master       = (1U == self_idx);
    s_fold_count   = 2U;
    s_disp.screen_rows = 224U;
    s_disp.screen_cols = 50U;
}

/* ---- 单卡：一块 224×100，A7/A8 的 1/2 是同一块屏的上下半 ---- */
static void layout_1card(void)
{
    s_cards[0] = (app_screen_card_t){
        .addr = 0U, .color = 2U, .x = 0U, .y = 0U, .w = 224U, .h = 100U, .state = 1U};
    s_layout       = (app_screen_layout_t){.cards = s_cards, .count = 1U, .rows = 224U, .cols = 100U};
    s_self_idx     = 0U;
    s_master       = true;
    s_fold_count   = 1U;
    s_disp.screen_rows = 224U;
    s_disp.screen_cols = 100U;
}

static void tx_reset(void)
{
    s_tx_calls = 0;
    s_tx_len   = 0;
    memset(s_tx_buf, 0, sizeof(s_tx_buf));
}

static void draw_reset(void)
{
    s_commit_calls = 0;
    s_commit_len   = 0;
    s_commit_color = 0xFFU;

    s_frame_begin_calls = 0;
    s_frame_end_calls   = 0;
    s_fill_calls        = 0;
    s_fill_y = s_fill_w = s_fill_h = 0;
    s_fill_color        = DEV_DISPLAY_COLOR_BLACK;
    s_draw_calls        = 0;
    s_draw_y = s_draw_w = s_draw_h = 0;
    s_draw_color        = DEV_DISPLAY_COLOR_BLACK;
    s_save_calls        = 0;
}

static bool wait_tx(int n, int timeout_ms)
{
    for (int i = 0; i < timeout_ms; i++) {
        if (s_tx_calls >= n) return true;
        usleep(1000);
    }
    return s_tx_calls >= n;
}

/* ================================================================ */
/*  断言与统计                                                       */
/* ================================================================ */

static int g_pass;
static int g_fail;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (cond) {                                                              \
            g_pass++;                                                            \
        } else {                                                                 \
            g_fail++;                                                            \
            printf("    \033[31m✘\033[0m %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                                        \
    } while (0)

#define CHECK_MSG(cond, ...)                                                     \
    do {                                                                         \
        if (cond) {                                                              \
            g_pass++;                                                            \
        } else {                                                                 \
            g_fail++;                                                            \
            printf("    \033[31m✘\033[0m %s:%d  ", __FILE__, __LINE__);          \
            printf(__VA_ARGS__);                                                 \
            printf("\n");                                                        \
        }                                                                        \
    } while (0)

#define TEST_BEGIN(name) printf("\n\033[36m▶ %s\033[0m\n", name)

/* ================================================================ */
/*  用例                                                             */
/* ================================================================ */

/** @brief 探针四态：WAIT / FAKE（帧头/长度/CRC）/ READY，A7、A8 都走一遍 */
static void case_probe_states(void)
{
    TEST_BEGIN("探针：WAIT / FAKE（帧头/长度/CRC）/ READY，A7 与 A8 的整帧长度");

    uint32_t tl = 0;
    uint8_t  ax = 0xEE;

    static uint8_t pic[2 + 1400];
    pic[0] = 1U;
    pic[1] = 0x31U;
    memset(pic + 2, 0xA5, 1400);

    uint16_t n = cdsp_build(s_frame, CDSP_CMD_PIC, (uint16_t)sizeof(pic), pic);

    fixture_reset();
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_WAIT, "空缓冲应 WAIT");

    fixture_reset();
    cdsp_feed(s_frame, 10U);
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_WAIT, "不足 11 字节应 WAIT");

    /* 帧头错 */
    s_frame[0] = 0x00U;
    fixture_reset();
    cdsp_feed(s_frame, n);
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_FAKE, "帧头错应 FAKE");
    s_frame[0] = 0xFFU;

    /* LEN=0（物理上仍有 CMD 字节）：非法 */
    fixture_reset();
    cdsp_feed(s_frame, n);
    s_frame[6] = 0x00U;
    s_frame[7] = 0x00U;
    fixture_reset();
    cdsp_feed(s_frame, 11U);
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_FAKE, "LEN=0 应 FAKE");

    /* DATA=1404（LEN=1405）超过 1403+1 → FAKE（只看头，不等整帧） */
    fixture_reset();
    cdsp_build(s_frame, CDSP_CMD_PIC, 1404U, nullptr);
    cdsp_feed(s_frame, 11U);
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_FAKE, "LEN=1405 应 FAKE");

    /* A7：READY，aux 是完整命令字节 */
    fixture_reset();
    n = cdsp_build(s_frame, CDSP_CMD_PIC, (uint16_t)sizeof(pic), pic);
    cdsp_feed(s_frame, n);
    tl = 0;
    ax = 0xEE;
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_READY, "A7 应 READY");
    CHECK_MSG(tl == n, "total_len 应为 %u，得到 %u", (unsigned)n, (unsigned)tl);
    CHECK_MSG(ax == CDSP_CMD_PIC, "aux 应为完整命令字节 0xA7，得到 0x%02X", (unsigned)ax);

    /* A8：最长帧 1414（DATA 1403） */
    static uint8_t fix[1403];
    memset(fix, 0x5A, sizeof(fix));
    fix[0] = 1U;
    fix[1] = 0x01U;
    fix[2] = 0x31U;
    fixture_reset();
    n = cdsp_build(s_frame, CDSP_CMD_FIX, (uint16_t)sizeof(fix), fix);
    cdsp_feed(s_frame, n);
    tl = 0;
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_READY, "A8 应 READY");
    CHECK_MSG(n == 1414U && tl == 1414U, "A8 最长帧应为 1414 字节（构造 %u / 返回 %u）",
              (unsigned)n, (unsigned)tl);
    CHECK_MSG(ax == CDSP_CMD_FIX, "aux 应为 0xA8，得到 0x%02X", (unsigned)ax);

    /* CRC 错 → FAKE（不是 SKIP：不能按伪长度吞掉后面的真帧） */
    fixture_reset();
    n = cdsp_build(s_frame, CDSP_CMD_PIC, (uint16_t)sizeof(pic), pic);
    s_frame[9] ^= 0xFFU;
    cdsp_feed(s_frame, n);
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_FAKE, "CRC 错应 FAKE");
}

/** @brief 非 A7/A8（B7 应答、其它 A 命令）整帧 SKIP，且不产生分派 */
static void case_probe_skip_others(void)
{
    TEST_BEGIN("非 A7/A8：B7 与其它命令整帧 SKIP（B 帧不再回灌成命令）");

    uint32_t tl = 0;
    uint8_t  ax = 0xEE;

    /* B7 状态应答：DATA = 0x31 */
    const uint8_t status = 0x31U;
    uint16_t      n      = cdsp_build(s_frame, 0xB7U, 1U, &status);

    fixture_reset();
    cdsp_feed(s_frame, n);
    tl = 0;
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_SKIP, "B7 应 SKIP");
    CHECK_MSG(tl == n, "SKIP 的 total_len 应为整帧 %u，得到 %u", (unsigned)n, (unsigned)tl);
    CHECK_MSG(ax == 0xEE, "SKIP 不应改写 aux（得到 0x%02X）", (unsigned)ax);

    /* 整帧未到齐时不得 SKIP：否则框架只能跳过半帧，尾巴会被当新帧头去扫 */
    fixture_reset();
    cdsp_feed(s_frame, 10U);
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_WAIT,
              "B7 只到 10 字节应 WAIT（不能提前 SKIP）");
    cdsp_feed(s_frame + 10, (uint16_t)(n - 10U));
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_SKIP, "B7 到齐后应 SKIP");

    /* 按框架的做法把整帧吃掉，再喂一帧真 A7 —— 后面的真帧仍能找回 */
    rb_skip(&s_ut_rb, (uint16_t)tl, nullptr);
    static uint8_t pic[2 + 1400];
    pic[0] = 1U;
    pic[1] = 0x31U;
    memset(pic + 2, 0xA5, 1400);
    n = cdsp_build(s_frame, CDSP_CMD_PIC, (uint16_t)sizeof(pic), pic);
    cdsp_feed(s_frame, n);
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_READY, "B7 之后的真 A7 应 READY");
    CHECK_MSG(ax == CDSP_CMD_PIC, "真帧 aux 应为 0xA7");

    /* 其它 A 命令（A3）也 SKIP */
    const uint8_t color = 0x31U;
    fixture_reset();
    n = cdsp_build(s_frame, 0xA3U, 1U, &color);
    cdsp_feed(s_frame, n);
    CHECK_MSG(cdsp_probe(&tl, &ax) == APP_PCB_PROBE_STATE_SKIP, "A3 应 SKIP（本模块只做 A7/A8）");
}

/** @brief A7 半屏门禁：上/下半 × 主/从，只有归属卡落屏并回 B7 */
static void case_a7_gate(void)
{
    TEST_BEGIN("A7 门禁：上/下半各归其卡，非归属卡不落屏不回帧");

    static uint8_t pic[2 + 1400];
    pic[1] = 0x31U;
    memset(pic + 2, 0xA5, 1400);

    /* 从卡（上半）：pos=1 归我 */
    layout_2card(0U);
    pic[0] = 1U;
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));
    CHECK_MSG(s_commit_calls == 1, "上半卡处理 pos=1 应落屏一次（得到 %d）", s_commit_calls);
    CHECK_MSG(s_commit_len == 1400U && s_commit_color == 1U,
              "落屏参数应为 1400 字节 / 颜色 1（得到 %u / %u）", (unsigned)s_commit_len,
              (unsigned)s_commit_color);
    CHECK_MSG(s_tx_calls == 1 && s_tx_len == 12U && s_tx_buf[8] == 0xB7U &&
                  s_tx_buf[9] == 0x31U,
              "归属卡应回一条 B7/0x31（calls=%d len=%u cmd=%02X status=%02X）", s_tx_calls,
              (unsigned)s_tx_len, s_tx_buf[8], s_tx_buf[9]);

    /* 从卡（上半）：pos=2 不是我的 */
    pic[0] = 2U;
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));
    CHECK_MSG(s_commit_calls == 0 && s_tx_calls == 0, "上半卡收到 pos=2 应静默（commit=%d tx=%d）",
              s_commit_calls, s_tx_calls);

    /* 主卡（下半）：pos=2 归我 */
    layout_2card(1U);
    pic[0] = 2U;
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));
    CHECK_MSG(s_commit_calls == 1 && s_tx_calls == 1, "下半卡处理 pos=2 应落屏并回 B7");
    CHECK_MSG(s_commit_color == 1U, "颜色应透传为 1（红）");

    /* 主卡（下半）：pos=1 不是我的 */
    pic[0] = 1U;
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));
    CHECK_MSG(s_commit_calls == 0 && s_tx_calls == 0, "下半卡收到 pos=1 应静默");
}

/** @brief A7 越界矩阵：非法位置码 / 短位图 / 颜色越界 / 空 DATA */
static void case_a7_invalid(void)
{
    TEST_BEGIN("A7 越界：pos=0/3 · 短位图 · 颜色越界 · 空 DATA → 不落屏，归属卡/主卡回 0x30");

    static uint8_t pic[2 + 1400];
    pic[0] = 1U;
    pic[1] = 0x31U;
    memset(pic + 2, 0xA5, 1400);

    /* 主卡收到 pos=0：非法位置码由主卡统一回 0x30 */
    layout_2card(1U);
    pic[0] = 0U;
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));
    CHECK_MSG(s_commit_calls == 0 && s_tx_calls == 1 && s_tx_buf[9] == 0x30U,
              "主卡收到 pos=0 应回 0x30 且不落屏（commit=%d tx=%d status=%02X）", s_commit_calls,
              s_tx_calls, s_tx_buf[9]);

    /* 从卡收到 pos=0：静默（避免双应答） */
    layout_2card(0U);
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));
    CHECK_MSG(s_commit_calls == 0 && s_tx_calls == 0, "从卡收到非法位置码应静默");

    /* 主卡 pos=3：同非法 */
    pic[0] = 3U;
    layout_2card(1U);
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));
    CHECK_MSG(s_tx_calls == 1 && s_tx_buf[9] == 0x30U, "pos=3 应回 0x30");

    /* 归属卡 + 短位图：回 0x30 且不落屏 */
    pic[0] = 1U;
    layout_2card(0U);
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, 2U + 100U);
    CHECK_MSG(s_commit_calls == 0 && s_tx_calls == 1 && s_tx_buf[9] == 0x30U,
              "位图不足应回 0x30 且不落屏（commit=%d status=%02X）", s_commit_calls, s_tx_buf[9]);

    /* 颜色越界：0x38 / 0x2F */
    pic[1] = 0x38U;
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));
    CHECK_MSG(s_commit_calls == 0 && s_tx_calls == 1 && s_tx_buf[9] == 0x30U, "0x38 应回 0x30");

    pic[1] = 0x2FU;
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));
    CHECK_MSG(s_commit_calls == 0 && s_tx_calls == 1 && s_tx_buf[9] == 0x30U, "0x2F 应回 0x30");

    /* 空 DATA：连位置码都没有 → 静默 */
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, 0U);
    CHECK_MSG(s_tx_calls == 0 && s_commit_calls == 0, "空 DATA 应静默");
}

/** @brief B7 应答逐字节：帧头 / LEN=2 / CMD / 状态 / 大端 CRC */
static void case_a7_reply_bytes(void)
{
    TEST_BEGIN("B7 应答逐字节：FFFF / LEN=2 / 0xB7 / 状态 / 大端 CRC（12 字节）");

    static uint8_t pic[2 + 1400];
    pic[0] = 1U;
    pic[1] = 0x32U;
    memset(pic + 2, 0x3C, 1400);

    layout_2card(0U);
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));

    CHECK_MSG(s_tx_len == 12U, "B7 应为 12 字节（得到 %u）", (unsigned)s_tx_len);
    CHECK_MSG(s_tx_buf[0] == 0xFFU && s_tx_buf[1] == 0xFFU, "帧头应为 FF FF");
    CHECK_MSG(s_tx_buf[2] == 0x00U && s_tx_buf[3] == 0x00U, "VER/RSCTL 应为 0");
    CHECK_MSG(s_tx_buf[6] == 0x00U && s_tx_buf[7] == 0x02U, "LEN 应为 2");
    CHECK_MSG(s_tx_buf[8] == 0xB7U, "CMD 应为 0xB7");
    CHECK_MSG(s_tx_buf[9] == 0x31U, "状态应为 0x31");

    const uint16_t crc = crc16_xmodem(s_tx_buf + 2, 8U);
    CHECK_MSG(s_tx_buf[10] == (uint8_t)(crc >> 8) && s_tx_buf[11] == (uint8_t)(crc & 0xFFU),
              "CRC 应为 VER~DATA 的 crc16 大端（期望 %02X %02X，得到 %02X %02X）",
              (unsigned)(crc >> 8), (unsigned)(crc & 0xFFU), s_tx_buf[10], s_tx_buf[11]);
}

/** @brief A8：定长 1403、门禁、落盘、**无应答** */
static void case_a8(void)
{
    TEST_BEGIN("A8：定长 1403 / 半屏门禁 / 落盘 / 无应答");

    static uint8_t fix[1403];
    memset(fix, 0x00, sizeof(fix));
    fix[0] = 1U;    /* seq */
    fix[1] = 0x01U; /* 固化编号（保留不用） */
    fix[2] = 0x31U; /* 颜色 */

    /* 上半卡：seq=1 → 落屏 + 保存，不回帧 */
    layout_2card(0U);
    draw_reset();
    tx_reset();
    app_cdsp_pic_fix(&s_chan, fix, (uint16_t)sizeof(fix));
    CHECK_MSG(s_commit_calls == 1 && s_commit_len == 1400U && s_commit_color == 1U,
              "A8 seq=1 应落屏 1400 字节 / 颜色 1（commit=%d len=%u color=%u）", s_commit_calls,
              (unsigned)s_commit_len, (unsigned)s_commit_color);
    CHECK_MSG(s_save_calls == 1, "A8 应落盘一次（得到 %d）", s_save_calls);
    CHECK_MSG(s_tx_calls == 0, "A8 不应回帧（协议无反馈，得到 %d 次）", s_tx_calls);

    /* 下半卡：seq=2 → 落屏 + 保存 */
    layout_2card(1U);
    fix[0] = 2U;
    draw_reset();
    tx_reset();
    app_cdsp_pic_fix(&s_chan, fix, (uint16_t)sizeof(fix));
    CHECK_MSG(s_commit_calls == 1 && s_save_calls == 1 && s_tx_calls == 0, "A8 seq=2 应落屏并保存");

    /* 上半卡收到 seq=2 → 静默 */
    layout_2card(0U);
    draw_reset();
    tx_reset();
    app_cdsp_pic_fix(&s_chan, fix, (uint16_t)sizeof(fix));
    CHECK_MSG(s_commit_calls == 0 && s_save_calls == 0 && s_tx_calls == 0,
              "非归属半屏的 A8 应完全静默");

    /* 长度不对：1402 / 1404 都不接 */
    fix[0] = 1U;
    layout_2card(0U);
    draw_reset();
    app_cdsp_pic_fix(&s_chan, fix, 1402U);
    CHECK_MSG(s_commit_calls == 0, "A8 短 1 字节应拒收");
    draw_reset();
    app_cdsp_pic_fix(&s_chan, fix, 1404U);
    CHECK_MSG(s_commit_calls == 0, "A8 长 1 字节应拒收");

    /* 颜色越界 → 静默 */
    fix[2] = 0x38U;
    draw_reset();
    app_cdsp_pic_fix(&s_chan, fix, (uint16_t)sizeof(fix));
    CHECK_MSG(s_commit_calls == 0 && s_save_calls == 0, "A8 颜色越界应静默");
}

/** @brief 单卡：同一块屏的上下半，走 dev_display_* 的矩形路径，不走 commit_bitmap */
static void case_single_card(void)
{
    TEST_BEGIN("单卡：pos/seq 1/2 = 同屏上下半（y=0 / h/2），不调 commit_bitmap");

    static uint8_t pic[2 + 1400];
    pic[1] = 0x31U;
    memset(pic + 2, 0xA5, 1400);

    layout_1card();
    pic[0] = 1U;
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));
    CHECK_MSG(s_commit_calls == 0, "单卡不应走 commit_bitmap");
    CHECK_MSG(s_frame_begin_calls == 1 && s_frame_end_calls == 1, "单卡应把清+画包成一帧");
    CHECK_MSG(s_fill_calls == 1 && s_fill_y == 0U && s_fill_h == 50U && s_fill_w == 224U,
              "上半屏应在 y=0、高 50 处清底（y=%u h=%u）", (unsigned)s_fill_y,
              (unsigned)s_fill_h);
    CHECK_MSG(s_draw_calls == 1 && s_draw_y == 0U && s_draw_h == 50U, "上半屏应在 y=0 处画");
    CHECK_MSG(s_tx_calls == 1 && s_tx_buf[9] == 0x31U, "单卡 A7 应回 0x31");

    pic[0] = 2U;
    draw_reset();
    tx_reset();
    app_cdsp_pic_display(&s_chan, pic, (uint16_t)sizeof(pic));
    CHECK_MSG(s_commit_calls == 0 && s_fill_y == 50U && s_draw_y == 50U,
              "下半屏应在 y=50 处画（fill_y=%u draw_y=%u）", (unsigned)s_fill_y,
              (unsigned)s_draw_y);

    /* A8 单卡下半 + 落盘 */
    static uint8_t fix[1403];
    memset(fix, 0, sizeof(fix));
    fix[0] = 2U;
    fix[2] = 0x32U;
    draw_reset();
    tx_reset();
    app_cdsp_pic_fix(&s_chan, fix, (uint16_t)sizeof(fix));
    CHECK_MSG(s_commit_calls == 0 && s_fill_y == 50U && s_draw_y == 50U, "单卡 A8 下半应在 y=50");
    CHECK_MSG(s_save_calls == 1 && s_tx_calls == 0, "单卡 A8 应落盘且不回帧");
}

/** @brief 任务：只绑 RS485、按完整命令字节分派、B 帧不进命令层 */
static void case_task(void)
{
    TEST_BEGIN("任务：只绑 RS485 / A7·A8 分派 / B7 不进命令层");

    layout_2card(0U); /* 从卡（上半）：pos=1 归我 */
    s_cdsp_pcb.rb = &s_cdsp_rb;

    _cdsp_module_init();
    CHECK_MSG(s_bind_calls == 1, "应只绑定一个通道（RS485），得到 %d", s_bind_calls);
    CHECK_MSG(s_cdsp_msg_queue != nullptr, "帧队列应已建立");

    static uint8_t     msg_buf[CDSP_MSG_SIZE] __attribute__((aligned(4)));
    app_dispatch_msg_t *m = (app_dispatch_msg_t *)msg_buf;

    static uint8_t pic[2 + 1400];
    pic[0] = 1U;
    pic[1] = 0x31U;
    memset(pic + 2, 0xA5, 1400);
    uint16_t n = cdsp_build(s_frame, CDSP_CMD_PIC, (uint16_t)sizeof(pic), pic);

    draw_reset();
    tx_reset();
    m->ccb = &s_chan;
    m->aux = CDSP_CMD_PIC;
    memcpy(m->data, s_frame, n);
    CHECK_MSG(osMessageQueuePut(s_cdsp_msg_queue, m, 0, 0) == osOK, "投递 A7 失败");
    CHECK_MSG(wait_tx(1, 2000), "投递的 A7 未被分派");
    CHECK_MSG(s_commit_calls == 1 && s_commit_len == 1400U, "任务分派 A7 后应落屏");
    CHECK_MSG(s_tx_buf[8] == 0xB7U && s_tx_buf[9] == 0x31U, "任务分派 A7 后应回 B7/0x31");

    /* B7：即便被误投进队列，命令层也不认（aux 是完整字节） */
    s_frame[8] = 0xB7U;
    draw_reset();
    tx_reset();
    m->aux = 0xB7U;
    memcpy(m->data, s_frame, n);
    CHECK_MSG(osMessageQueuePut(s_cdsp_msg_queue, m, 0, 0) == osOK, "投递 B7 失败");
    usleep(200 * 1000);
    CHECK_MSG(s_commit_calls == 0 && s_tx_calls == 0, "B7 不应进入命令层（commit=%d tx=%d）",
              s_commit_calls, s_tx_calls);

    /* A8：落屏 + 保存，不回帧 */
    static uint8_t fix[1403];
    memset(fix, 0, sizeof(fix));
    fix[0] = 1U;
    fix[2] = 0x31U;
    n      = cdsp_build(s_frame, CDSP_CMD_FIX, (uint16_t)sizeof(fix), fix);
    draw_reset();
    tx_reset();
    m->aux = CDSP_CMD_FIX;
    memcpy(m->data, s_frame, n);
    CHECK_MSG(osMessageQueuePut(s_cdsp_msg_queue, m, 0, 0) == osOK, "投递 A8 失败");
    usleep(300 * 1000);
    CHECK_MSG(s_commit_calls == 1 && s_save_calls == 1, "任务分派 A8 后应落屏并保存");
    CHECK_MSG(s_tx_calls == 0, "A8 不应回帧");
}

/* ================================================================ */

int main(void)
{
    printf("\033[1mCDSP（485 精简版 CDSTD，仅 A7/A8）host 单测\033[0m\n");

    case_probe_states();
    case_probe_skip_others();
    case_a7_gate();
    case_a7_invalid();
    case_a7_reply_bytes();
    case_a8();
    case_single_card();
    case_task();

    printf("\n通过 %d，失败 %d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
