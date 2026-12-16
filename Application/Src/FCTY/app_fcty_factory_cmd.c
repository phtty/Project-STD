/**
 * @file    app_fcty_factory_cmd.c
 * @brief   FCTY 工厂测试子集命令处理（0x20~0x25）
 *
 * 本模块只做线上帧校验/应答与调用抽象服务接口 `app_factory_svc`，不认识具体
 * 渲染、光感、工厂测试任务或持久化实现 —— 具体由应用层组合根注入。
 */

#include "app_fcty_factory_cmd.h"

#include <stddef.h>

#include "app_fcty_cmd.h"
#include "app_factory_svc.h"

/** @brief 无服务实现时的状态应答 */
static app_factory_status_t _factory_cmd_service_status(void)
{
    return APP_FACTORY_STATUS_FAIL;
}

/** @brief 取当前生效亮度（服务未注册时回落 0） */
static uint8_t _factory_cmd_current_brightness(const app_factory_svc_ops_t *svc)
{
    if (svc != NULL && svc->get_brightness != NULL) return svc->get_brightness();
    return 0U;
}

/** @brief 发送单 status 应答（len=1） */
static void _factory_cmd_send_status(app_ccb_t *ccb, uint32_t seq, uint32_t rtn_cmd,
                                     app_factory_status_t status)
{
    const uint32_t data[1] = {(uint32_t)status};
    app_fcty_cmd_send_response(ccb, seq, rtn_cmd, 1U, data);
}

/** @brief 发送 [status, effective_level] 应答（len=2） */
static void _factory_cmd_send_status_level(app_ccb_t *ccb, uint32_t seq, uint32_t rtn_cmd,
                                           app_factory_status_t status, uint8_t level)
{
    const uint32_t data[2] = {(uint32_t)status, (uint32_t)level};
    app_fcty_cmd_send_response(ccb, seq, rtn_cmd, 2U, data);
}

/** @brief 0x20: 触发 TEST 键（远程注入一次按键事件，应答保持无载荷） */
static void _fcty_cmd_factory_trigger_test(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    const app_factory_svc_ops_t *svc = app_factory_svc_get();
    if (svc != NULL && svc->trigger_test != NULL) svc->trigger_test();
    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_20, 0U, NULL);
}

/** @brief 0x21: 设置当前亮度（固定 0~7 / 自动） */
static void _fcty_cmd_factory_set_brightness(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    const app_factory_svc_ops_t *svc = app_factory_svc_get();
    app_factory_status_t status     = APP_FACTORY_STATUS_OK;
    uint8_t effective               = _factory_cmd_current_brightness(svc);

    if (frame->len != 2U) {
        status = APP_FACTORY_STATUS_INVALID;
    } else if (svc == NULL || svc->set_brightness == NULL) {
        status = _factory_cmd_service_status();
    } else {
        const uint32_t mode_word  = frame->data_crc[0];
        const uint32_t level_word = frame->data_crc[1];
        if (mode_word > (uint32_t)APP_FACTORY_BRIGHTNESS_AUTO) {
            status = APP_FACTORY_STATUS_INVALID;
        } else if (mode_word == (uint32_t)APP_FACTORY_BRIGHTNESS_FIXED && level_word > 7U) {
            status = APP_FACTORY_STATUS_INVALID;
        } else {
            status = svc->set_brightness((uint8_t)mode_word, (uint8_t)level_word, &effective);
        }
    }

    _factory_cmd_send_status_level(ccb, frame->seq, APP_FCTY_RTN_CMD_21, status, effective);
}

/** @brief 0x22: 设置最大亮度（0~7，落盘成功后生效） */
static void _fcty_cmd_factory_set_max_brightness(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    const app_factory_svc_ops_t *svc = app_factory_svc_get();
    app_factory_status_t status     = APP_FACTORY_STATUS_OK;
    uint8_t effective               = _factory_cmd_current_brightness(svc);

    if (frame->len != 1U || frame->data_crc[0] > 7U) {
        status = APP_FACTORY_STATUS_INVALID;
    } else if (svc == NULL || svc->set_max_brightness == NULL) {
        status = _factory_cmd_service_status();
    } else {
        status = svc->set_max_brightness((uint8_t)frame->data_crc[0], &effective);
    }

    _factory_cmd_send_status_level(ccb, frame->seq, APP_FCTY_RTN_CMD_22, status, effective);
}

/** @brief 0x23: 设置工厂测试模式（退出 / 全屏颜色 / 老化） */
static void _fcty_cmd_factory_set_test_mode(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    const app_factory_svc_ops_t *svc = app_factory_svc_get();
    app_factory_status_t status     = APP_FACTORY_STATUS_OK;

    if (frame->len != 2U) {
        status = APP_FACTORY_STATUS_INVALID;
    } else {
        const uint32_t mode_word  = frame->data_crc[0];
        const uint32_t param_word = frame->data_crc[1];
        bool valid = true;
        if (mode_word > (uint32_t)APP_FACTORY_TEST_AGING) {
            valid = false;
        } else if (mode_word == (uint32_t)APP_FACTORY_TEST_COLOR) {
            if (param_word > (uint32_t)APP_FACTORY_COLOR_MAX) valid = false;
        } else if (param_word != 0U) {
            valid = false;
        }

        if (!valid) {
            status = APP_FACTORY_STATUS_INVALID;
        } else if (svc == NULL || svc->set_test_mode == NULL) {
            status = _factory_cmd_service_status();
        } else {
            status = svc->set_test_mode((uint8_t)mode_word, (uint8_t)param_word);
        }
    }

    _factory_cmd_send_status(ccb, frame->seq, APP_FCTY_RTN_CMD_23, status);
}

/** @brief 校验 10 字节程序编码字符 */
static bool _factory_cmd_code_valid(const char code[APP_FACTORY_CODE_LEN])
{
    for (uint8_t i = 0; i < APP_FACTORY_CODE_LEN; i++) {
        const uint8_t ch = (uint8_t)code[i];
        if (ch < 0x21U || ch > 0x7EU) return false;
    }
    return true;
}

/** @brief 0x24: 写入程序编码（10 个 ASCII，高字节在前打包） */
static void _fcty_cmd_factory_write_program_code(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    const app_factory_svc_ops_t *svc = app_factory_svc_get();
    app_factory_status_t status     = APP_FACTORY_STATUS_OK;

    if (frame->len != 3U) {
        status = APP_FACTORY_STATUS_INVALID;
    } else {
        const uint32_t w0 = frame->data_crc[0];
        const uint32_t w1 = frame->data_crc[1];
        const uint32_t w2 = frame->data_crc[2];
        char code[APP_FACTORY_CODE_LEN];
        code[0] = (char)(w0 >> 24);
        code[1] = (char)(w0 >> 16);
        code[2] = (char)(w0 >> 8);
        code[3] = (char)(w0);
        code[4] = (char)(w1 >> 24);
        code[5] = (char)(w1 >> 16);
        code[6] = (char)(w1 >> 8);
        code[7] = (char)(w1);
        code[8] = (char)(w2 >> 24);
        code[9] = (char)(w2 >> 16);

        if ((w2 & 0xFFFFU) != 0U || !_factory_cmd_code_valid(code)) {
            status = APP_FACTORY_STATUS_INVALID;
        } else if (svc == NULL || svc->write_program_code == NULL) {
            status = _factory_cmd_service_status();
        } else {
            status = svc->write_program_code(code);
        }
    }

    _factory_cmd_send_status(ccb, frame->seq, APP_FCTY_RTN_CMD_24, status);
}

/** @brief 0x25: 读取程序编码（无载荷；应答 [status, w0, w1, w2]） */
static void _fcty_cmd_factory_read_program_code(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    const app_factory_svc_ops_t *svc = app_factory_svc_get();
    app_factory_status_t status     = APP_FACTORY_STATUS_OK;
    uint32_t data[4]                = {0U, 0U, 0U, 0U};

    if (frame->len != 0U) {
        status = APP_FACTORY_STATUS_INVALID;
    } else if (svc == NULL || svc->get_program_code == NULL) {
        status = _factory_cmd_service_status();
    } else {
        char code[APP_FACTORY_CODE_LEN + 1U] = {0};
        status = svc->get_program_code(code);
        if (status == APP_FACTORY_STATUS_OK) {
            if (!_factory_cmd_code_valid(code)) {
                status = APP_FACTORY_STATUS_FAIL;
            } else {
                data[1] = ((uint32_t)(uint8_t)code[0] << 24) |
                          ((uint32_t)(uint8_t)code[1] << 16) |
                          ((uint32_t)(uint8_t)code[2] << 8) |
                          (uint32_t)(uint8_t)code[3];
                data[2] = ((uint32_t)(uint8_t)code[4] << 24) |
                          ((uint32_t)(uint8_t)code[5] << 16) |
                          ((uint32_t)(uint8_t)code[6] << 8) |
                          (uint32_t)(uint8_t)code[7];
                data[3] = ((uint32_t)(uint8_t)code[8] << 24) |
                          ((uint32_t)(uint8_t)code[9] << 16);
            }
        }
    }

    data[0] = (uint32_t)status;
    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_25, 4U, data);
}

/* ================================================================
 *  工厂测试子集命令表（按 0x20 起的功能号索引）
 * ================================================================ */
static const app_fcty_cmd_handler_fn_t s_factory_cmd_table[APP_FCTY_FACTORY_CMD_COUNT] = {
    _fcty_cmd_factory_trigger_test,       /* 0x20 */
    _fcty_cmd_factory_set_brightness,     /* 0x21 */
    _fcty_cmd_factory_set_max_brightness, /* 0x22 */
    _fcty_cmd_factory_set_test_mode,      /* 0x23 */
    _fcty_cmd_factory_write_program_code, /* 0x24 */
    _fcty_cmd_factory_read_program_code,  /* 0x25 */
};

void app_fcty_factory_cmd_dispatch(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    if (ccb == NULL || frame == NULL) return;

    const uint8_t fn = (uint8_t)(frame->cmd & 0xFFU);
    if (fn < APP_FCTY_FACTORY_CMD_BASE ||
        (uint32_t)(fn - APP_FCTY_FACTORY_CMD_BASE) >= APP_FCTY_FACTORY_CMD_COUNT)
        return;

    const app_fcty_cmd_handler_fn_t handler = s_factory_cmd_table[fn - APP_FCTY_FACTORY_CMD_BASE];
    if (handler != NULL) handler(ccb, frame);
}
