/**
 * @file    test_factory_test.c
 * @brief   出厂检测模式（显式颜色/老化/退出 + 参数校验）host 单测
 *
 * 手法：TU-include 生产 TU `app_factory_test.c`（模式校验、显式模式请求、老化游标、
 * 收尾与程序码显示都是 static 或依赖任务之外的状态）；渲染/屏幕/按键/光感句柄用
 * 记录桩替代，验证：
 *   · `_factory_validate_mode()` 的模式、保留位、可见色范围与模组颜色能力矩阵；
 *   · `app_factory_test_set_mode()` 的参数先校验、单 pending、重复请求 BUSY；
 *   · `app_factory_mode_rx_notify()` 不再按协议名/命令码白名单（由分发层过滤），
 *     活动时请求协作式中止；
 *   · `_factory_cleanup()` 正常/中止两条路径的颜色覆盖取消、清屏差异与状态复位；
 *   · 远程 TEST 事件/模式请求/中止在 `_factory_wait_event()` 中的优先级与消费；
 *   · 老化游标按字号/字型轮播与几何门禁，以及 `_show_program_code()` 按卡分带读取
 *     当前工厂配置中的程序编码。
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cmsis_os2.h"
#include "dev_key.h"
#include "dev_display.h"
#include "app_dispatch.h"
#include "app_factory_svc.h"
#include "app_render.h"
#include "app_screen.h"

/* ================================================================
 *  断言与统计（套件 A 型）
 * ================================================================ */

static int g_pass;
static int g_fail;

#define CHECK(cond)                                                                \
    do {                                                                           \
        if (cond) {                                                                \
            g_pass++;                                                              \
        } else {                                                                   \
            g_fail++;                                                              \
            printf("    \033[31m✘\033[0m %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                                          \
    } while (0)

#define CHECK_MSG(cond, ...)                                                       \
    do {                                                                           \
        if (cond) {                                                                \
            g_pass++;                                                              \
        } else {                                                                   \
            g_fail++;                                                              \
            printf("    \033[31m✘\033[0m %s:%d  ", __FILE__, __LINE__);            \
            printf(__VA_ARGS__);                                                   \
            printf("\n");                                                          \
        }                                                                          \
    } while (0)

#define TEST_BEGIN(name) printf("\n\033[36m▶ %s\033[0m\n", name)

/* ================================================================
 *  记录桩：显示 / 屏幕 / 渲染 / 按键 / 任务
 * ================================================================ */

static dev_display_t s_dev;
static uint8_t       s_mask = DEV_DISPLAY_COLOR_ALL;
static bool          s_dev_null;

static int      s_suspend_calls;
static int      s_resume_calls;
static int      s_color_override = -1;
static int      s_brightness_set_calls;
static uint8_t  s_brightness_set_level;
static int      s_frame_begin_calls;
static int      s_frame_end_calls;

static int                 s_render_calls;
static app_render_type_t   s_render_type;
static dev_display_color_t s_render_color;
static uint16_t            s_render_x;
static uint16_t            s_render_y;
static uint16_t            s_render_w;
static uint16_t            s_render_h;
static app_font_size_t     s_render_size;
static app_font_type_t     s_render_font_type;
static uint8_t             s_render_len;
static char                s_render_text[64];

static const app_screen_card_t  *s_cards;
static const app_screen_layout_t *s_layout;
static char                      s_cfg_code[APP_FACTORY_CODE_LEN + 1U];

osThreadId_t        g_light_sensor_task_handle;

dev_display_t *dev_display_get(void) { return s_dev_null ? NULL : &s_dev; }

bool dev_display_supports_color(const dev_display_t *dev, dev_display_color_t c)
{
    if (dev == NULL) return false;
    if (c == DEV_DISPLAY_COLOR_BLACK) return true;
    const uint8_t mask = (s_mask == 0U) ? DEV_DISPLAY_COLOR_ALL : s_mask;
    return (mask & DEV_DISPLAY_COLOR_BIT(c)) != 0U;
}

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

dev_key_t *dev_key_get(dev_key_id_t id)
{
    (void)id;
    return NULL;
}

osStatus_t osThreadSuspend(osThreadId_t thread_id)
{
    (void)thread_id;
    s_suspend_calls++;
    return osOK;
}

osStatus_t osThreadResume(osThreadId_t thread_id)
{
    (void)thread_id;
    s_resume_calls++;
    return osOK;
}

osThreadId_t pl_task_new(osThreadFunc_t func, void *argument, const osThreadAttr_t *attr)
{
    (void)func;
    (void)argument;
    (void)attr;
    return NULL;
}

void app_dispatch_register_rx_listener(app_dispatch_rx_listener_fn_t fn) { (void)fn; }

void app_casc_claim_master(void) {}

void app_render(const app_render_cfg_t *cfg)
{
    s_render_calls++;
    s_render_type  = cfg->type;
    s_render_color = cfg->color;
    s_render_x     = cfg->x;
    s_render_y     = cfg->y;
    s_render_w     = cfg->w;
    s_render_h     = cfg->h;
    s_render_len   = 0;
    s_render_text[0] = '\0';
    if (cfg->type == APP_RENDER_TYPE_TEXT) {
        s_render_size      = cfg->font_size;
        s_render_font_type = cfg->font_type;
        s_render_len       = (uint8_t)cfg->len;
        const uint32_t n   = (cfg->len < sizeof(s_render_text) - 1U) ? cfg->len
                                                                     : (uint32_t)(sizeof(s_render_text) - 1U);
        memcpy(s_render_text, cfg->text, n);
        s_render_text[n] = '\0';
    }
}

void app_screen_set_color_override(uint8_t color) { s_color_override = (int)color; }

void app_screen_set_brightness(uint8_t level)
{
    s_brightness_set_calls++;
    s_brightness_set_level = level;
}

uint16_t app_screen_rows(void) { return s_dev.screen_rows; }
uint16_t app_screen_cols(void) { return s_dev.screen_cols; }

const app_screen_layout_t *app_screen_layout(void) { return s_layout; }

const app_screen_card_t *app_screen_card(uint8_t card_idx)
{
    return (s_cards != NULL && card_idx < s_layout->count) ? &s_cards[card_idx] : NULL;
}

void app_factory_cfg_get_program_code(char out[APP_FACTORY_CODE_LEN + 1U])
{
    memcpy(out, s_cfg_code, APP_FACTORY_CODE_LEN + 1U);
}

/* ---- 被测：生产源码本体（静态状态/辅助函数都在这里触达） ---- */
#include "../../Application/Src/Factory/app_factory_test.c"

/* ================================================================
 *  夹具
 * ================================================================ */

static void fixture_reset(void)
{
    memset(&s_dev, 0, sizeof(s_dev));
    s_dev.screen_rows = 128U;
    s_dev.screen_cols = 32U;
    s_mask            = DEV_DISPLAY_COLOR_ALL;
    s_dev_null        = false;

    s_suspend_calls = 0;
    s_resume_calls  = 0;
    s_color_override = -1;
    s_brightness_set_calls = 0;
    s_brightness_set_level = 0;
    s_frame_begin_calls = 0;
    s_frame_end_calls   = 0;
    s_render_calls      = 0;
    s_render_type       = (app_render_type_t)0;
    s_render_color      = (dev_display_color_t)0;
    s_render_x = s_render_y = s_render_w = s_render_h = 0;
    s_render_size      = (app_font_size_t)0;
    s_render_font_type = (app_font_type_t)0;
    s_render_len       = 0;
    memset(s_render_text, 0, sizeof(s_render_text));

    s_cards  = NULL;
    s_layout = NULL;
    memset(s_cfg_code, 0, sizeof(s_cfg_code));
    memcpy(s_cfg_code, APP_FACTORY_CODE_DEFAULT, APP_FACTORY_CODE_LEN);
    s_cfg_code[APP_FACTORY_CODE_LEN] = '\0';

    s_factory_active       = false;
    s_factory_abort_req    = false;
    s_remote_press_pending = false;
    s_mode_req_pending     = false;
    s_mode_req_mode        = 0;
    s_mode_req_param       = 0;
}

/** @brief 刷新记录桩里的屏幕几何与颜色能力 */
static void set_screen(uint16_t rows, uint16_t cols, uint8_t mask)
{
    s_dev.screen_rows = rows;
    s_dev.screen_cols = cols;
    s_mask            = mask;
}

/* ================================================================
 *  用例
 * ================================================================ */

/** @brief 模式参数先校验：越界/保留位/模组不支持的颜色一律 INVALID */
static void case_mode_validation_matrix(void)
{
    TEST_BEGIN("模式校验矩阵：模式/保留位/颜色编号/模组能力");

    fixture_reset();
    set_screen(128U, 32U, DEV_DISPLAY_COLOR_ALL);

    CHECK(_factory_validate_mode(APP_FACTORY_TEST_OFF, 0U) == APP_FACTORY_STATUS_OK);
    for (uint8_t c = 0U; c <= 7U; c++)
        CHECK(_factory_validate_mode(APP_FACTORY_TEST_COLOR, c) == APP_FACTORY_STATUS_OK);
    CHECK(_factory_validate_mode(APP_FACTORY_TEST_AGING, 0U) == APP_FACTORY_STATUS_OK);

    CHECK(_factory_validate_mode(3U, 0U) == APP_FACTORY_STATUS_INVALID);
    CHECK(_factory_validate_mode(APP_FACTORY_TEST_COLOR, 8U) == APP_FACTORY_STATUS_INVALID);
    CHECK(_factory_validate_mode(APP_FACTORY_TEST_OFF, 1U) == APP_FACTORY_STATUS_INVALID);
    CHECK(_factory_validate_mode(APP_FACTORY_TEST_AGING, 1U) == APP_FACTORY_STATUS_INVALID);

    /* RG 双色模组（P15/P20 同口径）：只支持 R/G/Y，蓝/紫/青/白一律拒绝 */
    set_screen(128U, 32U, (uint8_t)((1U << DEV_DISPLAY_COLOR_RED) |
                                    (1U << DEV_DISPLAY_COLOR_GREEN) |
                                    (1U << DEV_DISPLAY_COLOR_YELLOW)));
    CHECK_MSG(_factory_validate_mode(APP_FACTORY_TEST_COLOR, DEV_DISPLAY_COLOR_BLACK) ==
                  APP_FACTORY_STATUS_OK,
              "黑色恒应支持");
    CHECK(_factory_validate_mode(APP_FACTORY_TEST_COLOR, DEV_DISPLAY_COLOR_RED) ==
          APP_FACTORY_STATUS_OK);
    CHECK(_factory_validate_mode(APP_FACTORY_TEST_COLOR, DEV_DISPLAY_COLOR_GREEN) ==
          APP_FACTORY_STATUS_OK);
    CHECK(_factory_validate_mode(APP_FACTORY_TEST_COLOR, DEV_DISPLAY_COLOR_YELLOW) ==
          APP_FACTORY_STATUS_OK);
    CHECK_MSG(_factory_validate_mode(APP_FACTORY_TEST_COLOR, DEV_DISPLAY_COLOR_BLUE) ==
                  APP_FACTORY_STATUS_INVALID,
              "RG 模组请求蓝色应判 INVALID");
    CHECK(_factory_validate_mode(APP_FACTORY_TEST_COLOR, DEV_DISPLAY_COLOR_WHITE) ==
          APP_FACTORY_STATUS_INVALID);

    /* 显示设备未就绪时颜色模式不可用（由组合根/协议层回 BUSY/FAIL 前先被拦下） */
    fixture_reset();
    s_dev_null = true;
    CHECK(_factory_validate_mode(APP_FACTORY_TEST_COLOR, DEV_DISPLAY_COLOR_RED) ==
          APP_FACTORY_STATUS_INVALID);
}

/** @brief set_mode 校验后才投递：单 pending、重复请求 BUSY、取走后清空 */
static void case_set_mode_pending_busy(void)
{
    TEST_BEGIN("显式模式投递：合法置 pending、重复 BUSY、取走清空");

    fixture_reset();
    set_screen(128U, 32U, DEV_DISPLAY_COLOR_ALL);
    uint8_t mode = 0, param = 0;

    CHECK(_factory_take_mode_req(&mode, &param) == false);
    CHECK(app_factory_test_set_mode(APP_FACTORY_TEST_COLOR, 3U) == APP_FACTORY_STATUS_OK);
    CHECK_MSG(s_mode_req_pending, "合法请求应置 pending");
    CHECK_MSG(app_factory_test_set_mode(APP_FACTORY_TEST_AGING, 0U) ==
                  APP_FACTORY_STATUS_BUSY,
              "pending 未消费时重复请求应为 BUSY");
    CHECK(_factory_take_mode_req(&mode, &param));
    CHECK(mode == APP_FACTORY_TEST_COLOR && param == 3U);
    CHECK_MSG(!s_mode_req_pending, "取走后 pending 应清零");
    CHECK(!_factory_take_mode_req(&mode, &param));

    /* 非法参数不得留下 pending（校验在前） */
    CHECK(app_factory_test_set_mode(APP_FACTORY_TEST_COLOR, 9U) == APP_FACTORY_STATUS_INVALID);
    CHECK(!s_mode_req_pending);
    CHECK(app_factory_test_set_mode(APP_FACTORY_TEST_AGING, 1U) == APP_FACTORY_STATUS_INVALID);
    CHECK(!s_mode_req_pending);

    /* 退出/老化同样经 pending 投递 */
    CHECK(app_factory_test_set_mode(APP_FACTORY_TEST_OFF, 0U) == APP_FACTORY_STATUS_OK);
    CHECK(_factory_take_mode_req(&mode, &param) && mode == APP_FACTORY_TEST_OFF && param == 0U);
    CHECK(app_factory_test_set_mode(APP_FACTORY_TEST_AGING, 0U) == APP_FACTORY_STATUS_OK);
    CHECK(_factory_take_mode_req(&mode, &param) && mode == APP_FACTORY_TEST_AGING && param == 0U);
}

/** @brief 接收监听不再认识协议名/命令码；仅活动时置 abort，非活动无副作用 */
static void case_rx_notify_and_interrupt(void)
{
    TEST_BEGIN("中止请求：监听入口不认白名单、仅活动时置 abort");

    fixture_reset();
    app_factory_mode_interrupt();
    CHECK_MSG(!s_factory_abort_req, "IDLE 时 interrupt 应为空操作");
    app_factory_mode_rx_notify("fcty", 0x00004B20U);
    CHECK_MSG(!s_factory_abort_req, "IDLE 时监听入口也不应置 abort");

    s_factory_active = true;
    app_factory_mode_rx_notify("fcty", 0x00004B20U);
    CHECK_MSG(s_factory_abort_req, "活动时任何有效监听回调都应请求中止（过滤在分发层）");

    s_factory_abort_req = false;
    s_factory_active    = true;
    app_factory_mode_interrupt();
    CHECK(s_factory_abort_req);

    /* 远程 TEST 只置一次性标志，不阻塞 */
    s_remote_press_pending = false;
    app_factory_test_trigger();
    CHECK(s_remote_press_pending);
}

/** @brief 等待事件：消费远程 TEST、识别 abort/mode 请求、空等超时 */
static void case_wait_event_priority(void)
{
    TEST_BEGIN("工厂事件等待：远程 TEST / 中止 / 显式模式 / 超时");

    fixture_reset();
    app_factory_test_trigger();
    CHECK(_factory_wait_event(0U) == FACTORY_WAIT_KEY);
    CHECK_MSG(!s_remote_press_pending, "远程 TEST 事件应被消费一次");
    CHECK(_factory_wait_event(0U) == FACTORY_WAIT_TIMEOUT);

    fixture_reset();
    s_mode_req_pending = true;
    s_mode_req_mode    = APP_FACTORY_TEST_AGING;
    CHECK(_factory_wait_event(0U) == FACTORY_WAIT_MODE_REQ);
    uint8_t mode = 0, param = 0;
    CHECK(_factory_take_mode_req(&mode, &param) && mode == APP_FACTORY_TEST_AGING);

    fixture_reset();
    s_factory_abort_req = true;
    CHECK(_factory_wait_event(0U) == FACTORY_WAIT_ABORT);
}

/** @brief 统一收尾：取消颜色覆盖、恢复光感；正常清屏、中止不清屏 */
static void case_cleanup_paths(void)
{
    TEST_BEGIN("统一收尾：颜色覆盖/恢复光感/清屏差异/状态复位");

    fixture_reset();
    s_color_override = DEV_DISPLAY_COLOR_RED;
    s_factory_active = true;
    s_factory_abort_req = true;
    _factory_cleanup(true);

    CHECK_MSG(s_color_override == 0xFF, "中止收尾也必须取消颜色覆盖，实际 %d", s_color_override);
    CHECK_MSG(s_resume_calls == 1, "收尾应恢复光感任务一次，实际 %d", s_resume_calls);
    CHECK_MSG(s_render_calls == 0, "中止收尾不清屏，实际调用渲染 %d 次", s_render_calls);
    CHECK(!s_factory_active && !s_factory_abort_req);

    fixture_reset();
    s_color_override = DEV_DISPLAY_COLOR_BLUE;
    s_factory_active = true;
    s_factory_abort_req = true;
    _factory_cleanup(false);

    CHECK(s_color_override == 0xFF && s_resume_calls == 1);
    CHECK_MSG(s_render_calls == 1 && s_render_type == APP_RENDER_TYPE_FILL &&
                  s_render_color == DEV_DISPLAY_COLOR_BLACK,
              "正常收尾应清逻辑屏为黑，实际 type=%d color=%d calls=%d",
              (int)s_render_type, (int)s_render_color, s_render_calls);
    CHECK(!s_factory_active && !s_factory_abort_req);
}

/** @brief 老化轮播：逐字 3s 节奏由调用方等待，游标按字号/字型推进，几何放不下跳过 */
static void case_aging_cursor(void)
{
    TEST_BEGIN("老化游标：逐字推进/字号与字型轮转/几何字号门禁");

    fixture_reset();
    set_screen(128U, 32U, DEV_DISPLAY_COLOR_ALL);
    factory_aging_state_t st = {0};

    _aging_render_next(&st);
    CHECK_MSG(st.size_idx == 0U && st.type_idx == 0U, "首帧应为 16px 宋体");
    CHECK_MSG(s_render_calls == 2 && s_render_type == APP_RENDER_TYPE_TEXT &&
                  s_render_color == DEV_DISPLAY_COLOR_WHITE,
              "老化应清屏后渲染白色文字，实际 type=%d color=%d calls=%d",
              (int)s_render_type, (int)s_render_color, s_render_calls);
    CHECK_MSG(s_render_size == APP_FONT_SIZE_16 && s_render_font_type == APP_FONT_TYPE_ST,
              "首帧字号/字型应为 16/ST，实际 %d/%d", (int)s_render_size,
              (int)s_render_font_type);
    CHECK_MSG(s_frame_begin_calls == 1 && s_frame_end_calls == 1,
              "清屏+文字必须包在 frame_begin/end 内");
    CHECK_MSG(s_render_len == 48U && memcmp(s_render_text, "重", 3U) == 0,
              "128×32/16px 应平铺 16 个汉字（48 字节），实际 len=%u", (unsigned)s_render_len);

    /* 走完一整串 18 个汉字后游标应回到串首，并推进到下一个字号 */
    for (uint32_t i = 1U; i < 18U; i++) _aging_render_next(&st);
    CHECK_MSG(strcmp(st.char_ptr, AGING_TEXT) == 0 && st.size_idx == 1U && st.type_idx == 0U,
              "18 字后应回到串首并切到 24px，实际 size=%u type=%u", (unsigned)st.size_idx,
              (unsigned)st.type_idx);
    _aging_render_next(&st);
    CHECK_MSG(s_render_size == APP_FONT_SIZE_24 && s_render_font_type == APP_FONT_TYPE_ST,
              "第二档字号应为 24/ST，实际 %d/%d", (int)s_render_size,
              (int)s_render_font_type);

    /* 小屏只有 16px 可放下：完成一串后直接跳到下一个字型，不渲染 24/32 */
    fixture_reset();
    set_screen(16U, 16U, DEV_DISPLAY_COLOR_ALL);
    factory_aging_state_t small = {0};
    for (uint32_t i = 0U; i < 18U; i++) _aging_render_next(&small);
    CHECK_MSG(small.size_idx == 1U && small.type_idx == 0U, "16×16 一串后游标先停在下一字号");
    _aging_render_next(&small);
    CHECK_MSG(s_render_size == APP_FONT_SIZE_16 && s_render_font_type == APP_FONT_TYPE_FS,
              "16×16 应跳过大字号并切到仿宋 16px，实际 %d/%d", (int)s_render_size,
              (int)s_render_font_type);

    /* 屏太小（8×8）任何字号都放不下：不渲染也不崩 */
    fixture_reset();
    set_screen(8U, 8U, DEV_DISPLAY_COLOR_ALL);
    factory_aging_state_t tiny = {0};
    _aging_render_next(&tiny);
    CHECK_MSG(s_render_calls == 0, "8×8 无可放下字号，不应渲染（实际 %d 次）", s_render_calls);
}

/** @brief SHOW_CODE 显示工厂配置里的当前编码；多卡时按切分表每卡各渲染一份 */
static void case_show_program_code(void)
{
    TEST_BEGIN("SHOW_CODE：读取当前程序编码，多卡按切分表矩形分带渲染");

    fixture_reset();
    memcpy(s_cfg_code, "9210D09E40", APP_FACTORY_CODE_LEN);
    _show_program_code();

    CHECK_MSG(s_render_calls == 1 && s_render_type == APP_RENDER_TYPE_TEXT,
              "无切分表时兜底整屏渲染一份 TEXT");
    CHECK_MSG(s_render_len == APP_FACTORY_CODE_LEN &&
                  memcmp(s_render_text, "9210D09E40", APP_FACTORY_CODE_LEN) == 0,
              "应显示工厂配置中的程序编码，实际 '%s'", s_render_text);
    CHECK_MSG(s_render_color == DEV_DISPLAY_COLOR_GREEN && s_render_w == 128U &&
                  s_render_h == 32U,
              "兜底渲染应使用逻辑屏几何与绿色");

    fixture_reset();
    memcpy(s_cfg_code, "ABCDEFGHIJ", APP_FACTORY_CODE_LEN);
    static const app_screen_card_t cards[2] = {
        {.addr = 1U, .x = 0U, .y = 0U, .w = 128U, .h = 32U},
        {.addr = 0U, .x = 0U, .y = 32U, .w = 128U, .h = 32U},
    };
    static const app_screen_layout_t layout = {
        .cards = cards,
        .count = 2U,
        .rows  = 128U,
        .cols  = 64U,
    };
    s_cards  = cards;
    s_layout = &layout;
    _show_program_code();

    CHECK_MSG(s_render_calls == 2, "两张卡应各渲染一份程序码，实际 %d 次", s_render_calls);
    CHECK_MSG(s_render_x == 0U && s_render_y == 32U && s_render_w == 128U &&
                  s_render_h == 32U,
              "最后一份应落在第二张卡的矩形，实际 (%u,%u %u×%u)", (unsigned)s_render_x,
              (unsigned)s_render_y, (unsigned)s_render_w, (unsigned)s_render_h);
    CHECK_MSG(s_render_len == APP_FACTORY_CODE_LEN &&
                  memcmp(s_render_text, "ABCDEFGHIJ", APP_FACTORY_CODE_LEN) == 0,
              "每份都应使用当前配置编码，实际 '%s'", s_render_text);
}

/* ================================================================ */

int main(void)
{
    printf("\n\033[36m出厂检测模式（显式模式/参数校验/老化游标/收尾）\033[0m\n");

    case_mode_validation_matrix();
    case_set_mode_pending_busy();
    case_rx_notify_and_interrupt();
    case_wait_event_priority();
    case_cleanup_paths();
    case_aging_cursor();
    case_show_program_code();

    printf("\n通过 %d，失败 %d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
