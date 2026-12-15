/**
 * @file    test_factory_cfg.c
 * @brief   工厂配置持久化（程序编码 + 最大亮度）host 单测
 *
 * 重点：默认值（程序编码十位 0 / 最大亮度 7）、有效记录加载、空/损坏/字段非法回落、
 * 保存采用"先落盘成功再改 RAM"的原子语义、以及写入 IAP 记录时保留其他字段/保留位归零。
 * 内部 Flash IAP 记录由记录桩代替；被测 TU 为生产源码本体（TU-include 以触达 static
 * 加载回调与锁初始化）。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "app_factory_cfg.h"
#include "app_flash_cfg.h"

/* 生产实现 TU-include：加载回调、锁初始化与状态均为 static */
#include "../../Application/Src/Factory/app_factory_cfg.c"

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
 *  IAP 记录桩（工厂字段读取 / 读改写）
 * ================================================================ */

static bool                        s_get_ok;
static app_flash_cfg_factory_cfg_t s_get_cfg;
static int                         s_get_calls;

static bool                        s_update_ok;
static int                         s_update_calls;
static app_flash_cfg_factory_cfg_t s_update_cfg;

static void fake_reset(void)
{
    s_get_ok = false;
    memset(&s_get_cfg, 0, sizeof(s_get_cfg));
    s_get_calls = 0;

    s_update_ok = true;
    s_update_calls = 0;
    memset(&s_update_cfg, 0, sizeof(s_update_cfg));
}

bool app_flash_cfg_get_factory_cfg(app_flash_cfg_factory_cfg_t *out)
{
    s_get_calls++;
    if (!s_get_ok) return false;
    *out = s_get_cfg;
    return true;
}

bool app_flash_cfg_update_factory_cfg(const app_flash_cfg_factory_cfg_t *cfg)
{
    s_update_calls++;
    if (!s_update_ok) return false;
    s_update_cfg = *cfg;
    return true;
}

/* ================================================================
 *  夹具
 * ================================================================ */

#define REC_CODE_OFF (0U)
#define REC_MAX_OFF (APP_FACTORY_CODE_LEN)
#define REC_RSV_OFF (APP_FACTORY_CODE_LEN + 1U)

static void make_rec(app_flash_cfg_factory_cfg_t *rec, const char code[APP_FACTORY_CODE_LEN],
                     uint8_t max_level)
{
    memset(rec, 0, sizeof(*rec));
    memcpy(rec->program_code, code, APP_FACTORY_CODE_LEN);
    rec->max_brightness = max_level;
    rec->reserved       = 0U;
}

static void set_load_ok(const char code[APP_FACTORY_CODE_LEN], uint8_t max_level)
{
    s_get_ok = true;
    make_rec(&s_get_cfg, code, max_level);
}

static void expect_current(const char *code, uint8_t max_level)
{
    char got[APP_FACTORY_CODE_LEN + 1U] = {0};
    app_factory_cfg_get_program_code(got);
    CHECK_MSG(memcmp(got, code, APP_FACTORY_CODE_LEN) == 0, "程序编码应为 '%.*s'，实际 '%s'",
              (int)APP_FACTORY_CODE_LEN, code, got);
    CHECK_MSG(app_factory_cfg_get_max_brightness() == max_level,
              "最大亮度应为 %u，实际 %u", (unsigned)max_level,
              (unsigned)app_factory_cfg_get_max_brightness());
}

/* ================================================================
 *  用例
 * ================================================================ */

/** @brief 有效记录加载：IAP 记录里的工厂字段进入 RAM，编码末尾补 NUL */
static void case_load_valid(void)
{
    TEST_BEGIN("有效记录加载：编码/最大亮度回读，编码末尾补 NUL");

    fake_reset();
    set_load_ok("9210D09E40", 4U);

    _factory_cfg_load();
    expect_current("9210D09E40", 4U);
    CHECK(s_get_calls >= 1);

    char got[APP_FACTORY_CODE_LEN + 1U];
    memset(got, 0x5A, sizeof(got));
    app_factory_cfg_get_program_code(got);
    CHECK_MSG(got[APP_FACTORY_CODE_LEN] == '\0', "编码缓冲必须以 NUL 结尾，实际 0x%02X",
              (unsigned)(uint8_t)got[APP_FACTORY_CODE_LEN]);
}

/** @brief 空/损坏/字段非法记录一律回落默认（全 0 编码 + 最大亮度 7） */
static void case_load_invalid_falls_back(void)
{
    TEST_BEGIN("无效记录回落：空/损坏/上限越界/字符非法 → 默认值");

    for (uint32_t i = 0; i < 4U; i++) {
        fake_reset();
        set_load_ok("9210D09E40", 4U);
        _factory_cfg_load();

        switch (i) {
            case 0: s_get_ok = false; break; /* 空记录/无效记录 */
            case 1:
                make_rec(&s_get_cfg, "9210D09E40", 8U);
                break; /* 上限越界 */
            case 2:
                make_rec(&s_get_cfg, "9210D09E40", 4U);
                s_get_cfg.program_code[0] = 0x20U;
                break; /* 首字符 0x20 不可见 */
            case 3:
                make_rec(&s_get_cfg, "9210D09E40", 4U);
                s_get_cfg.program_code[APP_FACTORY_CODE_LEN - 1U] = 0x7FU;
                break; /* 末字符 0x7F 越界 */
            default: break;
        }

        _factory_cfg_load();

        CHECK_MSG(app_factory_cfg_get_max_brightness() == APP_FACTORY_MAX_BRIGHTNESS_DEFAULT,
                  "非法[%u]上限应回落 7，实际 %u", i,
                  (unsigned)app_factory_cfg_get_max_brightness());
        char got[APP_FACTORY_CODE_LEN + 1U] = {0};
        app_factory_cfg_get_program_code(got);
        CHECK_MSG(memcmp(got, APP_FACTORY_CODE_DEFAULT, APP_FACTORY_CODE_LEN) == 0,
                  "非法[%u]编码应回落全 0，实际 '%s'", i, got);
    }
}

/** @brief 保存最大亮度：写入记录保留程序编码与保留位；落盘失败不改 RAM/原值 */
static void case_save_max_preserves_code(void)
{
    TEST_BEGIN("保存最大亮度：载荷保留编码、落盘失败原值不变");

    fake_reset();
    set_load_ok("9210D09E40", 7U);
    _factory_cfg_load();

    s_update_ok = true;
    CHECK_MSG(app_factory_cfg_set_max_brightness(5U), "保存上限 5 应成功");
    CHECK_MSG(s_update_calls == 1, "应写 IAP 记录一次，实际 %d", s_update_calls);
    CHECK_MSG(memcmp(s_update_cfg.program_code, "9210D09E40", APP_FACTORY_CODE_LEN) == 0,
              "保存上限不应改动程序编码");
    CHECK_MSG(s_update_cfg.max_brightness == 5U && s_update_cfg.reserved == 0U,
              "写入字段应为 max=5/rsv=0，实际 %u/%u", (unsigned)s_update_cfg.max_brightness,
              (unsigned)s_update_cfg.reserved);
    expect_current("9210D09E40", 5U);

    s_update_ok = false;
    CHECK_MSG(!app_factory_cfg_set_max_brightness(3U), "落盘失败应返回 false");
    CHECK_MSG(s_update_calls == 2, "失败路径仍应尝试写记录一次");
    expect_current("9210D09E40", 5U); /* 原值不变 */

    CHECK_MSG(!app_factory_cfg_set_max_brightness(8U), "上限 8 应被拒绝");
    CHECK_MSG(s_update_calls == 2, "参数非法不得触碰 IAP 记录");
}

/** @brief 保存程序编码：写入记录保留最大亮度；非法字符/落盘失败不改 RAM */
static void case_save_code_preserves_max(void)
{
    TEST_BEGIN("保存程序编码：载荷保留最大亮度、非法或失败不改原值");

    fake_reset();
    set_load_ok("0000000000", 3U);
    _factory_cfg_load();

    s_update_ok = true;
    static const char new_code[APP_FACTORY_CODE_LEN] = {
        'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J'};
    CHECK_MSG(app_factory_cfg_set_program_code(new_code), "保存合法编码应成功");
    CHECK_MSG(s_update_calls == 1, "应写 IAP 记录一次，实际 %d", s_update_calls);
    CHECK_MSG(memcmp(s_update_cfg.program_code, new_code, APP_FACTORY_CODE_LEN) == 0,
              "写入字段应包含新编码");
    CHECK_MSG(s_update_cfg.max_brightness == 3U && s_update_cfg.reserved == 0U,
              "保存编码不应改动最大亮度/保留位");
    expect_current("ABCDEFGHIJ", 3U);

    static const char bad_codes[3][APP_FACTORY_CODE_LEN] = {
        {' ', '1', '2', '3', '4', '5', '6', '7', '8', '9'}, /* 0x20 不可见 */
        {'1', '2', '3', '4', '5', '6', '7', '8', '9', '\177'}, /* 0x7F 越界 */
        {'1', '2', '3', '4', '5', '6', '7', '8', '\0', '9'}, /* 内嵌 NUL */
    };
    for (uint32_t i = 0; i < 3U; i++) {
        CHECK_MSG(!app_factory_cfg_set_program_code(bad_codes[i]), "非法编码[%u]应被拒绝", i);
    }
    CHECK_MSG(s_update_calls == 1, "非法编码不得触碰 IAP 记录");

    s_update_ok = false;
    CHECK_MSG(!app_factory_cfg_set_program_code("ZZZZZZZZZZ"), "落盘失败应返回 false");
    CHECK_MSG(s_update_calls == 2, "失败路径仍应尝试写记录一次");
    expect_current("ABCDEFGHIJ", 3U);
}

/* ================================================================ */

int main(void)
{
    printf("\n\033[36m工厂配置持久化（内部 Flash IAP 记录 · 程序编码 + 最大亮度）\033[0m\n");

    static_assert(offsetof(app_flash_cfg_factory_cfg_t, program_code) == REC_CODE_OFF,
                  "factory code offset mismatch");
    static_assert(offsetof(app_flash_cfg_factory_cfg_t, max_brightness) == REC_MAX_OFF,
                  "factory max brightness offset mismatch");
    static_assert(offsetof(app_flash_cfg_factory_cfg_t, reserved) == REC_RSV_OFF,
                  "factory reserved offset mismatch");

    _factory_cfg_init(); /* 补上固件 sw_app initcall：建锁并从 IAP 记录加载 */

    case_load_valid();
    case_load_invalid_falls_back();
    case_save_max_preserves_code();
    case_save_code_preserves_max();

    printf("\n通过 %d，失败 %d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
