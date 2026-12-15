#pragma once

/**
 * @file    app_fcty_factory_cmd.h
 * @brief   FCTY 工厂测试子集命令分派（0x20~0x24）
 */

#include "app_fcty.h"

/** @brief 工厂测试子集起始功能号 */
#define APP_FCTY_FACTORY_CMD_BASE (0x20U)

/** @brief 工厂测试子集已实现命令数（0x20~0x24） */
#define APP_FCTY_FACTORY_CMD_COUNT (5U)

/** @brief 工厂测试子集命令分派
 *  @param ccb   来源通道
 *  @param frame 完整 FCTY 帧 */
void app_fcty_factory_cmd_dispatch(app_ccb_t *ccb, app_fcty_frame_t *frame);
