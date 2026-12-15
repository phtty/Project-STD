/**
 * @file    app_factory_cfg.c
 * @brief   工厂配置持久化实现 —— 程序编码 + 最大亮度（并入内部 Flash IAP 系统记录）
 */

#include "app_factory_cfg.h"

#include <stddef.h>
#include <string.h>
#include "cmsis_os2.h"
#include "initcall.h"
#include "app_flash_cfg.h"

static_assert(APP_FACTORY_CODE_LEN == APP_FLASH_CFG_FACTORY_CODE_LEN,
              "factory code length must match IAP record field");
static_assert(sizeof(APP_FACTORY_CODE_DEFAULT) == APP_FACTORY_CODE_LEN + 1U,
              "default program code length must match factory code length");
static_assert(sizeof(app_flash_cfg_factory_cfg_t) == 12U,
              "factory cfg field in IAP record must be 12 bytes");

static osMutexId_t      s_lock;
static char             s_program_code[APP_FACTORY_CODE_LEN + 1U] = APP_FACTORY_CODE_DEFAULT;
static volatile uint8_t s_max_brightness = APP_FACTORY_MAX_BRIGHTNESS_DEFAULT;

bool app_factory_cfg_is_valid_program_code(const char code[APP_FACTORY_CODE_LEN])
{
    if (code == NULL) return false;
    for (uint8_t i = 0; i < APP_FACTORY_CODE_LEN; i++) {
        const uint8_t ch = (uint8_t)code[i];
        if (ch < 0x21U || ch > 0x7EU) return false;
    }
    return true;
}

static void _factory_cfg_lock_acquire(void)
{
    if (s_lock) osMutexAcquire(s_lock, osWaitForever);
}

static void _factory_cfg_lock_release(void)
{
    if (s_lock) osMutexRelease(s_lock);
}

static void _factory_cfg_reset_defaults_locked(void)
{
    memcpy(s_program_code, APP_FACTORY_CODE_DEFAULT, APP_FACTORY_CODE_LEN);
    s_program_code[APP_FACTORY_CODE_LEN] = '\0';
    s_max_brightness                     = APP_FACTORY_MAX_BRIGHTNESS_DEFAULT;
}

/** @brief 从内部 Flash IAP 记录加载工厂配置（无效/空记录回落默认值） */
static void _factory_cfg_load(void)
{
    char                       code[APP_FACTORY_CODE_LEN + 1U];
    uint8_t                    max_level = APP_FACTORY_MAX_BRIGHTNESS_DEFAULT;
    bool                       loaded    = false;
    app_flash_cfg_factory_cfg_t rec;

    if (app_flash_cfg_get_factory_cfg(&rec) && rec.max_brightness <= 7U &&
        app_factory_cfg_is_valid_program_code(rec.program_code)) {
        memcpy(code, rec.program_code, APP_FACTORY_CODE_LEN);
        code[APP_FACTORY_CODE_LEN] = '\0';
        max_level                  = rec.max_brightness;
        loaded                     = true;
    }

    _factory_cfg_lock_acquire();
    if (loaded) {
        memcpy(s_program_code, code, APP_FACTORY_CODE_LEN + 1U);
        s_max_brightness = max_level;
    } else {
        _factory_cfg_reset_defaults_locked();
    }
    _factory_cfg_lock_release();
}

static void _factory_cfg_init(void)
{
    const osMutexAttr_t attr = {.name = "factory_cfg", .attr_bits = osMutexPrioInherit};
    s_lock                   = osMutexNew(&attr);
    _factory_cfg_load();
}
sw_app_initcall(_factory_cfg_init);

uint8_t app_factory_cfg_get_max_brightness(void)
{
    return s_max_brightness;
}

bool app_factory_cfg_set_max_brightness(uint8_t max_level)
{
    if (max_level > 7U) return false;

    _factory_cfg_lock_acquire();
    app_flash_cfg_factory_cfg_t rec;
    memcpy(rec.program_code, s_program_code, APP_FACTORY_CODE_LEN);
    rec.max_brightness = max_level;
    rec.reserved       = 0U;

    const bool ok = app_flash_cfg_update_factory_cfg(&rec);
    if (ok) s_max_brightness = max_level;
    _factory_cfg_lock_release();
    return ok;
}

void app_factory_cfg_get_program_code(char out[APP_FACTORY_CODE_LEN + 1U])
{
    if (out == NULL) return;
    _factory_cfg_lock_acquire();
    memcpy(out, s_program_code, APP_FACTORY_CODE_LEN + 1U);
    _factory_cfg_lock_release();
}

bool app_factory_cfg_set_program_code(const char code[APP_FACTORY_CODE_LEN])
{
    if (!app_factory_cfg_is_valid_program_code(code)) return false;

    _factory_cfg_lock_acquire();
    app_flash_cfg_factory_cfg_t rec;
    memcpy(rec.program_code, code, APP_FACTORY_CODE_LEN);
    rec.max_brightness = s_max_brightness;
    rec.reserved       = 0U;

    const bool ok = app_flash_cfg_update_factory_cfg(&rec);
    if (ok) {
        memcpy(s_program_code, code, APP_FACTORY_CODE_LEN);
        s_program_code[APP_FACTORY_CODE_LEN] = '\0';
    }
    _factory_cfg_lock_release();
    return ok;
}
