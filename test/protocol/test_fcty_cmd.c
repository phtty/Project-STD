/**
 * @file    test_fcty_cmd.c
 * @brief   FCTY 工厂测试协议族命令层 host 单测
 *
 * 覆盖：功能号分片路由（升级 0x00~0x0F / 工厂 0x20~0x25 / 其余忽略）、
 * 0x20 触发 TEST、0x21 亮度、0x22 最大亮度、0x23 测试模式、0x24/0x25 程序编码的
 * 线上校验与应答格式，以及协议层只通过 `app_factory_svc` 抽象访问业务实现。
 *
 * 手法：编译真实生产 TU `app_fcty_cmd.c`、`app_fcty_factory_cmd.c` 与
 * `app_factory_svc.c`；平台/升级依赖用记录型桩；业务侧通过注册假服务观察参数与
 * 返回值，不触及任何具体渲染/储能实现。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app_factory_svc.h"
#include "app_fcty.h"
#include "app_fcty_cmd.h"
#include "app_fcty_factory_cmd.h"
#include "app_dispatch.h"
#include "app_flash_cfg.h"
#include "app_screen.h"
#include "app_tcp_server.h"
#include "board.h"
#include "pl_crc.h"
#include "pl_iwdg.h"
#include "pl_net.h"
#include "pl_rtc.h"
#include "pl_sys.h"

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
 *  发送记录桩：抓取 app_ccb_send_to 的完整响应帧
 * ================================================================ */

#define RESP_MAX_WORDS (16U)

static int      s_resp_calls;
static uint32_t s_resp_cmd;
static uint32_t s_resp_seq;
static uint32_t s_resp_len;
static uint32_t s_resp_data[RESP_MAX_WORDS];
static uint32_t s_resp_crc;
static bool     s_resp_bcast;

static void resp_reset(void)
{
    s_resp_calls = 0;
    s_resp_cmd   = 0;
    s_resp_seq   = 0;
    s_resp_len   = 0;
    s_resp_crc   = 0;
    s_resp_bcast = false;
    memset(s_resp_data, 0, sizeof(s_resp_data));
}

int32_t app_ccb_send_to(app_ccb_t *ccb, const app_ccb_dst_t *dst, const uint8_t *data, uint16_t len)
{
    (void)ccb;
    const app_fcty_frame_t *f = (const app_fcty_frame_t *)data;
    s_resp_calls++;
    s_resp_cmd   = f->cmd;
    s_resp_seq   = f->seq;
    s_resp_len   = f->len;
    s_resp_crc   = f->data_crc[f->len];
    s_resp_bcast = (dst != NULL && dst->broadcast);
    for (uint32_t i = 0; i < f->len && i < RESP_MAX_WORDS; i++) s_resp_data[i] = f->data_crc[i];
    return (int32_t)len;
}

/* ================================================================
 *  平台/升级依赖桩（命令表会拖进升级子集处理函数，提供最小实现）
 * ================================================================ */

void pl_net_get_ip(uint8_t ip[4], uint8_t mask[4], uint8_t gw[4])
{
    memset(ip, 0, 4);
    memset(mask, 0, 4);
    memset(gw, 0, 4);
}
uint16_t app_tcp_server_get_port(void) { return 10011U; }
bool app_flash_cfg_get_net_cfg(app_flash_cfg_net_cfg_t *out)
{
    (void)out;
    return false;
}
static app_flash_cfg_sys_info_t s_iap_sys_info;
app_flash_cfg_sys_info_t *g_flash_cfg_sys_info = &s_iap_sys_info;
void app_flash_cfg_edit_config(app_flash_cfg_sys_info_t *info) { (void)info; }
void app_flash_cfg_sync_from_runtime(void) {}
pl_rtc_handle_t pl_rtc_get_handle(void) { return NULL; }
bool pl_rtc_bkup_write(pl_rtc_handle_t h, uint32_t reg, uint32_t value)
{
    (void)h;
    (void)reg;
    (void)value;
    return true;
}
pl_iwdg_handle_t pl_iwdg_get_handle(void) { return NULL; }
void pl_iwdg_refresh(pl_iwdg_handle_t h) { (void)h; }
void pl_system_reset(void) {}
void app_fcty_send_internal(uint32_t cmd, uint32_t seq, uint32_t len, const uint32_t *data)
{
    (void)cmd;
    (void)seq;
    (void)len;
    (void)data;
}
bool app_fcty_wait_internal_ack(uint32_t expect_cmd, uint32_t timeout_ms)
{
    (void)expect_cmd;
    (void)timeout_ms;
    return false;
}
void app_screen_status(app_screen_status_t *out) { memset(out, 0, sizeof(*out)); }

/* CMSIS osDelay 由 test/stubs/os_stub.c 提供；本套件不主动延时。 */

/* ================================================================
 *  假工厂服务（依赖倒置的注入点）
 * ================================================================ */

typedef struct {
    app_factory_status_t next_status;
    uint8_t              effective;

    int                  set_brightness_calls;
    uint8_t              brightness_mode;
    uint8_t              brightness_level;

    int                  set_max_calls;
    uint8_t              max_level;

    int                  set_mode_calls;
    uint8_t              mode;
    uint8_t              mode_param;

    int                  write_code_calls;
    char                 code[APP_FACTORY_CODE_LEN + 1U];
    int                  get_code_calls;
    char                 code_return[APP_FACTORY_CODE_LEN + 1U];

    int                  trigger_calls;
    int                  get_brightness_calls;
} fake_service_t;

static fake_service_t s_fake;

static void fake_reset(void)
{
    memset(&s_fake, 0, sizeof(s_fake));
    s_fake.next_status = APP_FACTORY_STATUS_OK;
    s_fake.effective   = 4U;
    memcpy(s_fake.code_return, APP_FACTORY_CODE_DEFAULT, APP_FACTORY_CODE_LEN + 1U);
}

static app_factory_status_t fake_set_brightness(uint8_t mode, uint8_t level, uint8_t *effective)
{
    s_fake.set_brightness_calls++;
    s_fake.brightness_mode  = mode;
    s_fake.brightness_level = level;
    if (effective != NULL) *effective = s_fake.effective;
    return s_fake.next_status;
}

static app_factory_status_t fake_set_max_brightness(uint8_t max_level, uint8_t *effective)
{
    s_fake.set_max_calls++;
    s_fake.max_level = max_level;
    if (effective != NULL) *effective = s_fake.effective;
    return s_fake.next_status;
}

static app_factory_status_t fake_set_test_mode(uint8_t mode, uint8_t param)
{
    s_fake.set_mode_calls++;
    s_fake.mode       = mode;
    s_fake.mode_param = param;
    return s_fake.next_status;
}

static app_factory_status_t fake_write_program_code(const char code[APP_FACTORY_CODE_LEN])
{
    s_fake.write_code_calls++;
    memcpy(s_fake.code, code, APP_FACTORY_CODE_LEN);
    s_fake.code[APP_FACTORY_CODE_LEN] = '\0';
    return s_fake.next_status;
}

static app_factory_status_t fake_get_program_code(char code[APP_FACTORY_CODE_LEN + 1U])
{
    s_fake.get_code_calls++;
    memcpy(code, s_fake.code_return, APP_FACTORY_CODE_LEN + 1U);
    return s_fake.next_status;
}

static void fake_trigger_test(void) { s_fake.trigger_calls++; }

static uint8_t fake_get_brightness(void)
{
    s_fake.get_brightness_calls++;
    return s_fake.effective;
}

static const app_factory_svc_ops_t s_fake_ops = {
    .set_brightness     = fake_set_brightness,
    .set_max_brightness = fake_set_max_brightness,
    .set_test_mode      = fake_set_test_mode,
    .write_program_code = fake_write_program_code,
    .get_program_code   = fake_get_program_code,
    .trigger_test       = fake_trigger_test,
    .get_brightness     = fake_get_brightness,
};

/* ================================================================
 *  帧构造/分派夹具
 * ================================================================ */

static app_ccb_t s_ccb = {.name = "ut_ccb"};

static app_fcty_frame_t *build_frame(uint8_t fn, uint32_t len)
{
    static uint32_t buf[FCTY_FRAME_MAX_LEN] __attribute__((aligned(4)));
    memset(buf, 0, sizeof(buf));
    app_fcty_frame_t *f = (app_fcty_frame_t *)buf;
    f->head             = FCTY_FRAME_HEAD;
    f->seq              = 0x12345678U;
    f->cmd              = 0x00004B00U | (uint32_t)fn;
    f->len              = len;
    return f;
}

static void dispatch(app_fcty_frame_t *f)
{
    app_fcty_cmd_dispatch(&s_ccb, f);
}

/* ================================================================
 *  用例
 * ================================================================ */

/** @brief 0x20 触发 TEST：调用抽象服务且响应保持无载荷 ACK */
static void case_trigger_test(void)
{
    TEST_BEGIN("0x20 触发 TEST：调用服务一次、应答无载荷");

    fake_reset();
    app_factory_svc_register(&s_fake_ops);
    resp_reset();

    dispatch(build_frame(0x20U, 0U));

    CHECK_MSG(s_fake.trigger_calls == 1, "应调用 trigger 一次，实际 %d", s_fake.trigger_calls);
    CHECK_MSG(s_resp_calls == 1 && s_resp_cmd == APP_FCTY_RTN_CMD_20,
              "应答应为 0xB420（调用 %d 次，cmd=0x%08X）", s_resp_calls, (unsigned)s_resp_cmd);
    CHECK_MSG(s_resp_len == 0U, "0x20 应答应无载荷，实际 len=%u", (unsigned)s_resp_len);
    CHECK_MSG(s_resp_seq == 0x12345678U, "应答 seq 应回带请求 seq，实际 0x%08X",
              (unsigned)s_resp_seq);
}

/** @brief 0x21 设置当前亮度：固定/自动参数透传、应答 [status, effective] */
static void case_set_brightness(void)
{
    TEST_BEGIN("0x21 设置亮度：固定与自动模式透传、应答返回有效亮度");

    fake_reset();
    app_factory_svc_register(&s_fake_ops);
    resp_reset();
    s_fake.effective = 4U;

    app_fcty_frame_t *f = build_frame(0x21U, 2U);
    f->data_crc[0] = 0U; /* 固定 */
    f->data_crc[1] = 5U;
    dispatch(f);

    CHECK_MSG(s_fake.set_brightness_calls == 1, "固定模式应调用服务一次");
    CHECK_MSG(s_fake.brightness_mode == 0U && s_fake.brightness_level == 5U,
              "服务参数应为 mode=0/level=5，实际 %u/%u", (unsigned)s_fake.brightness_mode,
              (unsigned)s_fake.brightness_level);
    CHECK_MSG(s_resp_calls == 1 && s_resp_cmd == APP_FCTY_RTN_CMD_21,
              "应答应为 0xB421");
    CHECK_MSG(s_resp_len == 2U && s_resp_data[0] == 0U && s_resp_data[1] == 4U,
              "应答应为 [0, 4]，实际 len=%u [%u,%u]", (unsigned)s_resp_len,
              (unsigned)s_resp_data[0], (unsigned)s_resp_data[1]);
    CHECK_MSG(!s_resp_bcast, "工厂应答不应带广播意图");

    fake_reset();
    resp_reset();
    s_fake.effective = 2U;
    f = build_frame(0x21U, 2U);
    f->data_crc[0] = 1U; /* 自动 */
    f->data_crc[1] = 0U;
    dispatch(f);

    CHECK_MSG(s_fake.set_brightness_calls == 1 && s_fake.brightness_mode == 1U,
              "自动模式应透传 mode=1（实际 mode=%u）", (unsigned)s_fake.brightness_mode);
    CHECK_MSG(s_resp_len == 2U && s_resp_data[0] == 0U && s_resp_data[1] == 2U,
              "自动应答应带有效亮度 2，实际 [%u,%u]", (unsigned)s_resp_data[0],
              (unsigned)s_resp_data[1]);
}

/** @brief 0x21 越界矩阵：长度/模式/档位非法 → status=3、零服务调用 */
static void case_set_brightness_bounds(void)
{
    TEST_BEGIN("0x21 越界矩阵：非法长度/模式/档位 → status=3 且零副作用");

    struct bad_req {
        uint32_t len;
        uint32_t mode;
        uint32_t level;
    };
    static const struct bad_req bad[] = {
        {0U, 0U, 0U},
        {1U, 0U, 0U},
        {3U, 0U, 5U},
        {2U, 2U, 0U},
        {2U, 0U, 8U},
    };

    fake_reset();
    app_factory_svc_register(&s_fake_ops);
    s_fake.effective = 6U;

    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        resp_reset();
        app_fcty_frame_t *f = build_frame(0x21U, bad[i].len);
        f->data_crc[0] = bad[i].mode;
        f->data_crc[1] = bad[i].level;
        dispatch(f);
        CHECK_MSG(s_resp_calls == 1 && s_resp_cmd == APP_FCTY_RTN_CMD_21,
                  "越界[%u]仍应回应答", i);
        CHECK_MSG(s_resp_len == 2U && s_resp_data[0] == APP_FACTORY_STATUS_INVALID &&
                      s_resp_data[1] == 6U,
                  "越界[%u]应回 [3, 当前亮度 6]，实际 [%u,%u]", i,
                  (unsigned)s_resp_data[0], (unsigned)s_resp_data[1]);
        CHECK_MSG(s_fake.set_brightness_calls == 0,
                  "越界[%u]不得调用服务（实际 %d 次）", i, s_fake.set_brightness_calls);
    }
}

/** @brief 0x22 设置最大亮度：参数透传、落盘失败映射 FAIL、越界零副作用 */
static void case_set_max_brightness(void)
{
    TEST_BEGIN("0x22 最大亮度：成功透传、失败状态透传、越界非法");

    fake_reset();
    app_factory_svc_register(&s_fake_ops);
    resp_reset();
    s_fake.effective = 4U;

    app_fcty_frame_t *f = build_frame(0x22U, 1U);
    f->data_crc[0] = 4U;
    dispatch(f);

    CHECK_MSG(s_fake.set_max_calls == 1 && s_fake.max_level == 4U,
              "应把上限 4 传给服务");
    CHECK_MSG(s_resp_len == 2U && s_resp_data[0] == 0U && s_resp_data[1] == 4U,
              "应答应为 [0,4]，实际 [%u,%u]", (unsigned)s_resp_data[0],
              (unsigned)s_resp_data[1]);

    fake_reset();
    resp_reset();
    s_fake.next_status = APP_FACTORY_STATUS_FAIL;
    s_fake.effective   = 3U;
    f = build_frame(0x22U, 1U);
    f->data_crc[0] = 5U;
    dispatch(f);
    CHECK_MSG(s_resp_len == 2U && s_resp_data[0] == APP_FACTORY_STATUS_FAIL &&
                  s_resp_data[1] == 3U,
              "失败应答应透传 status=1 与当前亮度 3，实际 [%u,%u]",
              (unsigned)s_resp_data[0], (unsigned)s_resp_data[1]);

    fake_reset();
    s_fake.effective = 7U;
    resp_reset();
    f = build_frame(0x22U, 1U);
    f->data_crc[0] = 8U;
    dispatch(f);
    CHECK_MSG(s_resp_calls == 1 && s_resp_data[0] == APP_FACTORY_STATUS_INVALID,
              "上限 8 应回 status=3，实际 %u", (unsigned)s_resp_data[0]);
    CHECK_MSG(s_fake.set_max_calls == 0, "上限越界不得调用服务");

    resp_reset();
    dispatch(build_frame(0x22U, 0U));
    CHECK_MSG(s_resp_data[0] == APP_FACTORY_STATUS_INVALID && s_fake.set_max_calls == 0,
              "长度 0 应回 status=3 且不调用服务");
}

/** @brief 0x23 工厂测试模式：三种合法模式透传，越界矩阵零副作用 */
static void case_set_test_mode(void)
{
    TEST_BEGIN("0x23 测试模式：退出/纯色/老化透传，非法矩阵零副作用");

    struct good_req {
        uint32_t mode;
        uint32_t param;
    };
    static const struct good_req good[] = {
        {0U, 0U},
        {1U, 3U},
        {2U, 0U},
    };

    fake_reset();
    app_factory_svc_register(&s_fake_ops);

    for (uint32_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        resp_reset();
        app_fcty_frame_t *f = build_frame(0x23U, 2U);
        f->data_crc[0]       = good[i].mode;
        f->data_crc[1]       = good[i].param;
        dispatch(f);
        CHECK_MSG(s_resp_calls == 1 && s_resp_cmd == APP_FCTY_RTN_CMD_23 && s_resp_len == 1U &&
                      s_resp_data[0] == 0U,
                  "合法模式[%u]应回 status=0", i);
        CHECK_MSG(s_fake.set_mode_calls == (int)i + 1 &&
                      s_fake.mode == good[i].mode && s_fake.mode_param == good[i].param,
                  "合法模式[%u]服务参数不符（实际 mode=%u param=%u）", i,
                  (unsigned)s_fake.mode, (unsigned)s_fake.mode_param);
    }

    fake_reset();
    struct bad_req {
        uint32_t len;
        uint32_t mode;
        uint32_t param;
    };
    static const struct bad_req bad[] = {
        {1U, 1U, 1U},
        {3U, 1U, 1U},
        {2U, 3U, 0U},
        {2U, 1U, 8U},
        {2U, 0U, 1U},
        {2U, 2U, 1U},
    };
    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        resp_reset();
        app_fcty_frame_t *f = build_frame(0x23U, bad[i].len);
        f->data_crc[0]       = bad[i].mode;
        f->data_crc[1]       = bad[i].param;
        dispatch(f);
        CHECK_MSG(s_resp_calls == 1 && s_resp_cmd == APP_FCTY_RTN_CMD_23 &&
                      s_resp_len == 1U && s_resp_data[0] == APP_FACTORY_STATUS_INVALID,
                  "非法模式[%u]应回 status=3", i);
        CHECK_MSG(s_fake.set_mode_calls == 0, "非法模式[%u]不得调用服务", i);
    }
}

/** @brief 0x24 写入程序编码：高字节在前解包、透传服务与响应 */
static void case_write_program_code(void)
{
    TEST_BEGIN("0x24 写程序编码：10 字节高字节在前解包并透传服务");

    fake_reset();
    app_factory_svc_register(&s_fake_ops);
    resp_reset();

    app_fcty_frame_t *f = build_frame(0x24U, 3U);
    f->data_crc[0]      = 0x39323130U; /* "9210" */
    f->data_crc[1]      = 0x44303945U; /* "D09E" */
    f->data_crc[2]      = 0x34300000U; /* "40" + 补 0 */
    dispatch(f);

    CHECK_MSG(s_fake.write_code_calls == 1, "应调用服务一次，实际 %d", s_fake.write_code_calls);
    CHECK_MSG(strcmp(s_fake.code, "9210D09E40") == 0, "解包编码应为 9210D09E40，实际 '%s'",
              s_fake.code);
    CHECK_MSG(s_resp_calls == 1 && s_resp_cmd == APP_FCTY_RTN_CMD_24 && s_resp_len == 1U &&
                  s_resp_data[0] == 0U,
              "应答应为 0xB424 [0]");

    fake_reset();
    s_fake.next_status = APP_FACTORY_STATUS_FAIL;
    resp_reset();
    f = build_frame(0x24U, 3U);
    f->data_crc[0] = 0x39323130U;
    f->data_crc[1] = 0x44303945U;
    f->data_crc[2] = 0x34300000U;
    dispatch(f);
    CHECK_MSG(s_resp_data[0] == APP_FACTORY_STATUS_FAIL, "落盘失败应透传 status=1，实际 %u",
              (unsigned)s_resp_data[0]);
}

/** @brief 0x24 越界矩阵：长度/可见 ASCII/补位非法 → status=3 且零服务调用 */
static void case_write_program_code_bounds(void)
{
    TEST_BEGIN("0x24 越界矩阵：长度、字符范围、补位非 0 → status=3 且不调用服务");

    struct bad_code {
        uint32_t len;
        uint32_t w0;
        uint32_t w1;
        uint32_t w2;
    };
    static const struct bad_code bad[] = {
        {2U, 0x39323130U, 0x44303945U, 0x00000000U}, /* 长度不足 */
        {4U, 0x39323130U, 0x44303945U, 0x34300000U}, /* 长度过长 */
        {3U, 0x20323130U, 0x44303945U, 0x34300000U}, /* 首字符 0x20 非法 */
        {3U, 0x39323130U, 0x44303945U, 0x34300001U}, /* 低 16 位补位非 0 */
        {3U, 0x7F323130U, 0x44303945U, 0x34300000U}, /* 字符 0x7F 非法 */
    };

    fake_reset();
    app_factory_svc_register(&s_fake_ops);

    for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        resp_reset();
        app_fcty_frame_t *f = build_frame(0x24U, bad[i].len);
        f->data_crc[0]      = bad[i].w0;
        f->data_crc[1]      = bad[i].w1;
        f->data_crc[2]      = bad[i].w2;
        dispatch(f);
        CHECK_MSG(s_resp_calls == 1 && s_resp_cmd == APP_FCTY_RTN_CMD_24 &&
                      s_resp_len == 1U && s_resp_data[0] == APP_FACTORY_STATUS_INVALID,
                  "越界[%u]应回 status=3", i);
        CHECK_MSG(s_fake.write_code_calls == 0, "越界[%u]不得调用服务", i);
    }
}

/** @brief 0x25 读取程序编码：无载荷请求，应答 [status, w0, w1, w2] */
static void case_read_program_code(void)
{
    TEST_BEGIN("0x25 读程序编码：高字节在前打包 + status；坏长度/服务失败处理");

    fake_reset();
    app_factory_svc_register(&s_fake_ops);
    memcpy(s_fake.code_return, "9210D09E40", APP_FACTORY_CODE_LEN + 1U);
    resp_reset();

    dispatch(build_frame(0x25U, 0U));

    CHECK_MSG(s_fake.get_code_calls == 1, "应调用服务一次，实际 %d", s_fake.get_code_calls);
    CHECK_MSG(s_resp_calls == 1 && s_resp_cmd == APP_FCTY_RTN_CMD_25 && s_resp_len == 4U &&
                  s_resp_seq == 0x12345678U,
              "应答应为 0xB425 [status,w0,w1,w2]");
    CHECK_MSG(s_resp_data[0] == 0U && s_resp_data[1] == 0x39323130U &&
                  s_resp_data[2] == 0x44303945U && s_resp_data[3] == 0x34300000U,
              "0x25 编码打包不符：[%08X %08X %08X %08X]", (unsigned)s_resp_data[0],
              (unsigned)s_resp_data[1], (unsigned)s_resp_data[2], (unsigned)s_resp_data[3]);

    /* 非 0 长度 → INVALID，不调用服务 */
    fake_reset();
    resp_reset();
    dispatch(build_frame(0x25U, 1U));
    CHECK_MSG(s_resp_calls == 1 && s_resp_data[0] == APP_FACTORY_STATUS_INVALID &&
                  s_resp_data[1] == 0U && s_resp_data[2] == 0U && s_resp_data[3] == 0U,
              "0x25 非 0 长度应回 status=3 且编码清零");
    CHECK_MSG(s_fake.get_code_calls == 0, "0x25 长度非法不得调用服务");

    /* 服务返回失败 → 透传 status，编码清零 */
    fake_reset();
    s_fake.next_status = APP_FACTORY_STATUS_FAIL;
    resp_reset();
    dispatch(build_frame(0x25U, 0U));
    CHECK_MSG(s_resp_calls == 1 && s_resp_data[0] == APP_FACTORY_STATUS_FAIL &&
                  s_resp_data[1] == 0U && s_resp_data[2] == 0U && s_resp_data[3] == 0U,
              "0x25 服务失败应回 status=1 且编码清零");
}

/** @brief 功能号分片路由：升级 0x00 可达、0x0C/0x26/0x30 被忽略、0x10~0x1F 不分配 */
static void case_namespace_routing(void)
{
    TEST_BEGIN("功能号分片路由：升级/工厂/保留区间互不串扰");

    fake_reset();
    app_factory_svc_register(&s_fake_ops);

    resp_reset();
    app_fcty_frame_t *f = build_frame(0x00U, 1U);
    f->data_crc[0]      = 0x0D000721U;
    dispatch(f);
    CHECK_MSG(s_resp_calls == 1 && s_resp_cmd == APP_FCTY_RTN_CMD_00 && s_resp_len == 4U,
              "0x00 查询应走升级子集并回 0xB400，实际 cmd=0x%08X len=%u",
              (unsigned)s_resp_cmd, (unsigned)s_resp_len);
    CHECK_MSG(s_resp_data[2] == BOARD_IAP_CAPS && s_resp_data[3] == BOARD_IAP_HW_ID,
              "0x00 应答应带本板 caps/hw_id");

    resp_reset();
    f = build_frame(0x0CU, 1U); /* 原触发 TEST 已迁走；即使带握手魔数也不应答 */
    f->data_crc[0] = 0x0D000721U;
    dispatch(f);
    CHECK_MSG(s_resp_calls == 0 && s_fake.trigger_calls == 0,
              "0x0C 不应答、也不应触发 TEST");

    static const uint8_t ignored[] = {0x10U, 0x1FU, 0x26U, 0x2FU, 0x30U};
    for (uint32_t i = 0; i < sizeof(ignored); i++) {
        resp_reset();
        dispatch(build_frame(ignored[i], 0U));
        CHECK_MSG(s_resp_calls == 0, "未分配功能号 0x%02X 不应应答", (unsigned)ignored[i]);
    }
}

/** @brief 服务未注册：工厂业务命令返回 FAIL，0x20 仍安全回 ACK，不得空指针崩溃 */
static void case_service_missing(void)
{
    TEST_BEGIN("服务未注册：业务命令回 FAIL、触发 TEST 安全 ACK");

    app_factory_svc_register(NULL);

    resp_reset();
    app_fcty_frame_t *f = build_frame(0x21U, 2U);
    f->data_crc[0]      = 0U;
    f->data_crc[1]      = 3U;
    dispatch(f);
    CHECK_MSG(s_resp_calls == 1 && s_resp_len == 2U &&
                  s_resp_data[0] == APP_FACTORY_STATUS_FAIL && s_resp_data[1] == 0U,
              "0x21 无服务应回 [1,0]，实际 [%u,%u]", (unsigned)s_resp_data[0],
              (unsigned)s_resp_data[1]);

    resp_reset();
    f = build_frame(0x22U, 1U);
    f->data_crc[0] = 4U;
    dispatch(f);
    CHECK_MSG(s_resp_calls == 1 && s_resp_len == 2U && s_resp_data[0] == APP_FACTORY_STATUS_FAIL,
              "0x22 无服务应回 status=1");

    resp_reset();
    f = build_frame(0x23U, 2U);
    f->data_crc[0] = 1U;
    f->data_crc[1] = 1U;
    dispatch(f);
    CHECK_MSG(s_resp_calls == 1 && s_resp_len == 1U && s_resp_data[0] == APP_FACTORY_STATUS_FAIL,
              "0x23 无服务应回 status=1");

    resp_reset();
    f = build_frame(0x24U, 3U);
    f->data_crc[0] = 0x39323130U;
    f->data_crc[1] = 0x44303945U;
    f->data_crc[2] = 0x34300000U;
    dispatch(f);
    CHECK_MSG(s_resp_calls == 1 && s_resp_len == 1U && s_resp_data[0] == APP_FACTORY_STATUS_FAIL,
              "0x24 无服务应回 status=1");

    resp_reset();
    dispatch(build_frame(0x25U, 0U));
    CHECK_MSG(s_resp_calls == 1 && s_resp_len == 4U && s_resp_data[0] == APP_FACTORY_STATUS_FAIL &&
                  s_resp_data[1] == 0U && s_resp_data[2] == 0U && s_resp_data[3] == 0U,
              "0x25 无服务应回 status=1 且编码清零");

    resp_reset();
    dispatch(build_frame(0x20U, 0U));
    CHECK_MSG(s_resp_calls == 1 && s_resp_cmd == APP_FCTY_RTN_CMD_20 && s_resp_len == 0U,
              "0x20 无服务仍应安全回空载荷 ACK");
}

int main(void)
{
    printf("\n\033[36mFCTY 工厂测试协议族命令层\033[0m\n");

    case_trigger_test();
    case_set_brightness();
    case_set_brightness_bounds();
    case_set_max_brightness();
    case_set_test_mode();
    case_write_program_code();
    case_write_program_code_bounds();
    case_read_program_code();
    case_namespace_routing();
    case_service_missing();

    printf("\n通过 %d，失败 %d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
