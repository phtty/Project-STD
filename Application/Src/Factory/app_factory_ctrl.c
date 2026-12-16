/**
 * @file    app_factory_ctrl.c
 * @brief   工厂测试服务具体实现（组合根适配）—— 把抽象服务接口接到亮度/测试/配置模块
 */

#include "app_factory_svc.h"

#include <stddef.h>
#include "initcall.h"
#include "app_factory_cfg.h"
#include "app_factory_test.h"
#include "app_light_sensor.h"
#include "app_screen.h"

static app_factory_status_t _factory_ctrl_set_brightness(uint8_t mode, uint8_t level,
                                                         uint8_t *effective)
{
    if (mode > (uint8_t)APP_FACTORY_BRIGHTNESS_AUTO) return APP_FACTORY_STATUS_INVALID;

    if (mode == (uint8_t)APP_FACTORY_BRIGHTNESS_FIXED) {
        if (level > 7U) return APP_FACTORY_STATUS_INVALID;
        app_light_sensor_set_fixed(level);
    } else {
        app_light_sensor_resume(); /* 自动模式 level 忽略 */
    }

    if (effective) *effective = app_screen_get_brightness();
    return APP_FACTORY_STATUS_OK;
}

static app_factory_status_t _factory_ctrl_set_max_brightness(uint8_t max_level,
                                                              uint8_t *effective)
{
    if (max_level > 7U) return APP_FACTORY_STATUS_INVALID;
    if (!app_factory_cfg_set_max_brightness(max_level)) return APP_FACTORY_STATUS_FAIL;

    app_screen_set_max_brightness(max_level);
    if (effective) *effective = app_screen_get_brightness();
    return APP_FACTORY_STATUS_OK;
}

static app_factory_status_t _factory_ctrl_set_test_mode(uint8_t mode, uint8_t param)
{
    return app_factory_test_set_mode(mode, param);
}

static app_factory_status_t _factory_ctrl_write_program_code(const char code[APP_FACTORY_CODE_LEN])
{
    return app_factory_cfg_set_program_code(code) ? APP_FACTORY_STATUS_OK
                                                  : APP_FACTORY_STATUS_FAIL;
}

static app_factory_status_t _factory_ctrl_get_program_code(char code[APP_FACTORY_CODE_LEN + 1U])
{
    if (code == NULL) return APP_FACTORY_STATUS_FAIL;
    app_factory_cfg_get_program_code(code);
    return APP_FACTORY_STATUS_OK;
}

static void _factory_ctrl_trigger_test(void)
{
    app_factory_test_trigger();
}

static uint8_t _factory_ctrl_get_brightness(void)
{
    return app_screen_get_brightness();
}

static const app_factory_svc_ops_t s_factory_ctrl_ops = {
    .set_brightness     = _factory_ctrl_set_brightness,
    .set_max_brightness = _factory_ctrl_set_max_brightness,
    .set_test_mode      = _factory_ctrl_set_test_mode,
    .write_program_code = _factory_ctrl_write_program_code,
    .get_program_code   = _factory_ctrl_get_program_code,
    .trigger_test       = _factory_ctrl_trigger_test,
    .get_brightness     = _factory_ctrl_get_brightness,
};

static void _factory_ctrl_init(void)
{
    /* 配置加载在 sw_app 的 load_all 完成；这里在 sw_post 把上限施加到整屏门面，
       早于 app_boot 启动任何通信通道，因此不会出现"上限还没生效就收到命令"的窗口。 */
    app_screen_set_max_brightness(app_factory_cfg_get_max_brightness());
    app_factory_svc_register(&s_factory_ctrl_ops);
}
sw_post_initcall(_factory_ctrl_init);
