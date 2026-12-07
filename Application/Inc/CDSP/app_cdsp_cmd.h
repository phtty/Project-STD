#pragma once

/**
 * @file    app_cdsp_cmd.h
 * @brief   CDSP 命令层：A7 图片显示 / A8 图片固化
 *
 * 两条命令都**只处理本卡那一半**，落屏直写实屏（`app_screen_commit_bitmap`），
 * 不经过画布。A7 回 B7（只有归属卡回）；A8 按协议无应答。
 */

#include "app_cdsp.h"

/**
 * @brief A7 图片显示
 *
 * DATA = 位置(1，1=上屏/2=下屏) + 颜色(1，0x30~0x37) + 1bpp 位图。
 * 位图必须够铺满本卡那一半（`ceil(w/8) * h`）；非本卡的半屏静默丢弃。
 *
 * @param ccb  帧来源通道
 * @param data DATA 域首字节
 * @param len  DATA 域长度
 */
void app_cdsp_pic_display(app_ccb_t *ccb, const uint8_t *data, uint16_t len);

/**
 * @brief A8 图片固化
 *
 * DATA = 包序号(1，1=上屏/2=下屏) + 固化编号(1，保留不用) + 颜色(1) + 1400B 位图。
 * 定长 1403；落屏后调 `app_render_save()`（"固化"），**无应答**（协议如此）。
 *
 * @param ccb  帧来源通道（本命令不使用）
 * @param data DATA 域首字节
 * @param len  DATA 域长度
 */
void app_cdsp_pic_fix(app_ccb_t *ccb, const uint8_t *data, uint16_t len);
