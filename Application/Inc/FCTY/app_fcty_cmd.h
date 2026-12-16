#pragma once

/**
 * @file    app_fcty_cmd.h
 * @brief   FCTY 协议族命令定义与分派（升级子集命令表 + 公共响应构造）
 */

#include <stdint.h>

#include "app_fcty.h"
#include "app_dispatch.h"
#include "app_flash_cfg.h"

#define FLAG_FORCE_UPDATE      (uint32_t)(0x0000DEADU) /**< 写进 RTC 备份寄存器、指示下次启动进入升级/Recovery 的标志 */
#define FIRMWARE_MAX_FRAME_NUM (768U)                  /**< 固件最大帧数（每帧 256 字节） */
#define FLASH_SECTOR_SIZE      (0x20000U)              /**< 一个 Flash 扇区字节数（128KB） */

#define FIRMWARE_MAXLEN        (FIRMWARE_MAX_FRAME_NUM * 256U) /**< 固件最大字节数 = 帧数 × 256 */
#define BITMAP_SIZE            (FIRMWARE_MAX_FRAME_NUM / 8)    /**< 固件帧到位位图字节数（1 bit/帧） */

/** @brief FCTY 返回命令码（回执帧的 cmd 字段取值） */
typedef enum {
    APP_FCTY_RTN_CMD_00 = (uint32_t)0x0000b400U, /**< 查询模式/能力应答 */
    APP_FCTY_RTN_CMD_01 = (uint32_t)0x0000b401U, /**< 报告当前 IP 配置 */
    APP_FCTY_RTN_CMD_02 = (uint32_t)0x0000b402U, /**< 强制改 IP（main app 中留桩，仅回执） */
    APP_FCTY_RTN_CMD_03 = (uint32_t)0x0000b403U, /**< 报告固件版本、大小、CRC32 与更新状态 */
    APP_FCTY_RTN_CMD_04 = (uint32_t)0x0000b404U, /**< 固件升级准备应答 */
    APP_FCTY_RTN_CMD_05 = (uint32_t)0x0000b405U, /**< 固件升级包下发应答 */
    APP_FCTY_RTN_CMD_06 = (uint32_t)0x0000b406U, /**< 进入 Recovery 模式应答 */
    APP_FCTY_RTN_CMD_07 = (uint32_t)0x0000b407U, /**< 软复位应答 */
    APP_FCTY_RTN_CMD_20 = (uint32_t)0x0000b420U, /**< 触发 TEST 键应答 */
    APP_FCTY_RTN_CMD_21 = (uint32_t)0x0000b421U, /**< 设置当前亮度应答 */
    APP_FCTY_RTN_CMD_22 = (uint32_t)0x0000b422U, /**< 设置最大亮度应答 */
    APP_FCTY_RTN_CMD_23 = (uint32_t)0x0000b423U, /**< 设置工厂测试模式应答 */
    APP_FCTY_RTN_CMD_24 = (uint32_t)0x0000b424U, /**< 写入程序编码应答 */
    APP_FCTY_RTN_CMD_25 = (uint32_t)0x0000b425U, /**< 读取程序编码应答 */
} app_fcty_rtn_cmd_t;

/** @brief FCTY 命令处理函数指针
 *  第一参数为来源通道，第二参数为指向 FCTY 帧的指针 */
typedef void (*app_fcty_cmd_handler_fn_t)(app_ccb_t *, app_fcty_frame_t *);

/** @brief 升级子集命令表条目数（覆盖 0x00~0x0F 固定分片） */
#define APP_FCTY_UPGRADE_CMD_COUNT (16U)

extern const app_fcty_cmd_handler_fn_t
    g_fcty_upgrade_cmd_table[APP_FCTY_UPGRADE_CMD_COUNT]; /**< 升级子集命令处理表，按功能号索引 */

/** @brief 构造并发送 FCTY 响应帧
 *
 *  帧头/CRC/广播意图都在这里统一处理，升级与工厂命令复用同一实现。
 *  @param ccb     来源通道（回复到本帧来源；01/02 按协议广播）
 *  @param seq     应答包序号（原样回带请求）
 *  @param rtn_cmd 应答命令码（0x0000B4xx）
 *  @param len     载荷 word 数
 *  @param data    载荷数据（len=0 时忽略） */
void app_fcty_cmd_send_response(app_ccb_t *ccb, uint32_t seq, uint32_t rtn_cmd, uint32_t len,
                                const uint32_t *data);

/** @brief 按功能号分片分派上位机命令
 *
 *  0x00~0x0F → 升级子集命令表；0x20~0x2F → 工厂测试子集分派；其余忽略。
 *  @param ccb   来源通道
 *  @param frame 完整 FCTY 帧 */
void app_fcty_cmd_dispatch(app_ccb_t *ccb, app_fcty_frame_t *frame);
