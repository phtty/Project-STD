/**
 * @file    app_factory_cfg.h
 * @brief   工厂配置持久化（程序编码 + 最大亮度）—— 内部 Flash IAP 系统记录
 *
 * 工厂配置并入内部 Flash Sector 1 的 `app_flash_cfg_sys_info_t` 记录（`factory_cfg`
 * 字段），随 IAP 记录一起由 Bootloader/Recovery/main app 共享；掉电默认值：
 *   · 程序编码：`"0000000000"`（10 个 ASCII '0'）
 *   · 最大亮度：7（不限制）
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

#include "app_factory_svc.h"

/** @brief 默认最大亮度（不限制） */
#define APP_FACTORY_MAX_BRIGHTNESS_DEFAULT (7U)

/** @brief 程序编码字节是否合法：10 个可见 ASCII（0x21~0x7E） */
bool app_factory_cfg_is_valid_program_code(const char code[APP_FACTORY_CODE_LEN]);

/** @brief 当前最大亮度上限（0~7，上电加载或默认 7） */
uint8_t app_factory_cfg_get_max_brightness(void);

/** @brief 保存最大亮度上限（先落盘，成功才更新 RAM）
 *  @param max_level 0~7
 *  @return true = 已生效并持久化；false = 参数非法或落盘失败，原值不变 */
bool app_factory_cfg_set_max_brightness(uint8_t max_level);

/** @brief 取当前程序编码（写入 10 个字符 + NUL 结尾，供显示使用）
 *  @param[out] out 至少 11 字节缓冲 */
void app_factory_cfg_get_program_code(char out[APP_FACTORY_CODE_LEN + 1U]);

/** @brief 保存程序编码（先落盘，成功才更新 RAM）
 *  @param code 10 个可见 ASCII 字符
 *  @return true = 已生效并持久化；false = 参数非法或落盘失败，原值不变 */
bool app_factory_cfg_set_program_code(const char code[APP_FACTORY_CODE_LEN]);
