/**
 * @file    app_factory_test.h
 * @brief   出厂检测模式 — TEST 按键与显式模式驱动状态机
 *
 * 状态流程（按键）：IDLE ──[TEST]──▶ 旧版按键流程；显式模式由 0x23 命令设置。
 */

#pragma once

#include <stdint.h>

#include "app_factory_svc.h"

/** @brief 终止工厂测试模式（非工厂命令触发；协作式自退） */
void app_factory_mode_interrupt(void);

/** @brief 远程注入一次 TEST 按键事件（FCTY 0x20 调用） */
void app_factory_test_trigger(void);

/** @brief 设置显式工厂测试模式（异步交给工厂任务执行，参数先校验）
 *  @param mode  0=退出/停止；1=全屏纯色；2=老化
 *  @param param 颜色编号 0~7（仅 mode=1 使用；mode=0/2 必须为 0）
 *  @return 状态：0=已接受，2=有未消费请求，3=参数非法/模组不支持 */
app_factory_status_t app_factory_test_set_mode(uint8_t mode, uint8_t param);

/** @brief 接收事件监听入口：除协议声明的控制命令外的上位机有效帧触发退出 */
void app_factory_mode_rx_notify(const char *proto, uint32_t cmd);
