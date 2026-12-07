#pragma once

/**
 * @file    app_cdsp.h
 * @brief   CDSP：CDSTD 的 485 精简版（仅 A7/A8，逐卡直写实屏，不经画布/级联）
 *
 * 背景：CDSTD 原本只走 UDP、且与 LDI 二选一；本产品要求 LDI 与 CDSTD 运行期二选一，
 * CDSTD 改走 485，只保留 A7（图片显示）与 A8（图片固化）两条命令。
 *
 * 与 CDSTD 的关系：**线格式完全相同** —— 直接复用 `app_cdstd.h` 的帧结构与
 * `CDSTD_HEAD`，所以 CRC/长度/字段口径天然一致；但本模块不绑 UDP、没有配置记录。
 *
 * 三条关键设计：
 *   1. **逐卡门禁**：每张卡只处理"自己那一半"的帧（按切分表矩形的 y 判上下），
 *      主卡也一样。一条 A7 因此只有一个归属卡处理、只回一条 B7。
 *   2. **直写实屏，不写画布**：落屏走 `app_screen_commit_bitmap()`。级联的
 *      `_round_ready()` 以"画布被写过"为闸，不写画布就不会开轮、不会发带 ——
 *      从根上避开 1.4KB 图帧与 1.4KB 级联带在半双工总线上的冲突。
 *   3. **A7 不落盘、A8 落盘**：按文档语义，A7 是"显示"、A8 才是"固化"。
 *
 * 启用：产品板在 `board.h` 里 `#define BOARD_HAS_CDSP 1`。默认 0 时不注册 initcall，
 * 其余代码仍参与编译（`--gc-sections` 会把整段丢掉），便于持续做交叉编译检查。
 */

#include <stdint.h>

#include "board.h" /* **必须在默认值之前**：板级 BOARD_HAS_CDSP 优先 */

#include "app_cdstd.h" /* 复用帧结构与 CDSTD_HEAD：线格式只有一份 */
#include "app_dispatch.h"
#include "ring_buffer.h"

#ifndef BOARD_HAS_CDSP
#define BOARD_HAS_CDSP 0 /**< 1 = 本板启用 CDSP（产品板在 board.h 里置位） */
#endif

#define CDSP_PAYLOAD_MAX (1403U) /**< DATA 上限：A8 的 3 + 1400（与 CDSTD 相同） */
#define CDSP_FRAME_MAX   (sizeof(app_cdstd_frame_t) + CDSP_PAYLOAD_MAX + 2U)

/** @brief 命令码（**完整字节**，不做低 4 位截断）
 *
 *  CDSTD 的探针取 `cmd & 0x0F`，于是 B0~B8 应答会落回 A0~A8 的处理函数，
 *  在半双工总线上形成"应答→命令→再应答"的回灌。本模块按完整字节分派，
 *  B7 应答进不了命令分支。
 */
#define CDSP_CMD_PIC (0xA7U) /**< 图片显示（上/下半屏） */
#define CDSP_CMD_FIX (0xA8U) /**< 图片固化（两包，seq=1/2） */

typedef app_cdstd_frame_t app_cdsp_frame_t; /**< 与 CDSTD 同一线格式 */
