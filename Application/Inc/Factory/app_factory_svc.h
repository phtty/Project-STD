/**
 * @file    app_factory_svc.h
 * @brief   工厂测试服务抽象 —— FCTY 协议与具体业务模块之间的依赖倒置接口
 *
 * 协议层只依赖本接口，不直接认识渲染、光感或工厂测试任务；具体实现由应用层组合根
 * 通过 `app_factory_svc_register()` 注入，便于替换/测试，也避免协议与业务双向耦合。
 */

#pragma once

#include <stdint.h>

/** @brief 程序编码长度（字节，10 个可显示 ASCII 字符） */
#define APP_FACTORY_CODE_LEN (10U)

/** @brief 程序编码默认值：十位全零 */
#define APP_FACTORY_CODE_DEFAULT "0000000000"

/** @brief 全屏颜色编号上限（0=黑 ~ 7=白，与显示颜色枚举一致） */
#define APP_FACTORY_COLOR_MAX (7U)

/** @brief 工厂命令执行状态（与协议线上 status 码一致） */
typedef enum {
    APP_FACTORY_STATUS_OK      = 0, /**< 成功 */
    APP_FACTORY_STATUS_FAIL    = 1, /**< 执行失败（如落盘失败） */
    APP_FACTORY_STATUS_BUSY    = 2, /**< 忙 / 当前状态不允许 */
    APP_FACTORY_STATUS_INVALID = 3, /**< 参数非法 / 不支持 */
} app_factory_status_t;

/** @brief 亮度模式 */
typedef enum {
    APP_FACTORY_BRIGHTNESS_FIXED = 0, /**< 固定亮度档位 */
    APP_FACTORY_BRIGHTNESS_AUTO  = 1, /**< 自动亮度 */
} app_factory_brightness_mode_t;

/** @brief 工厂测试模式 */
typedef enum {
    APP_FACTORY_TEST_OFF   = 0, /**< 退出/停止工厂测试 */
    APP_FACTORY_TEST_COLOR = 1, /**< 全屏纯色 */
    APP_FACTORY_TEST_AGING = 2, /**< 老化测试 */
} app_factory_test_mode_t;

/** @brief 工厂测试服务虚表（协议层只依赖这组抽象操作） */
typedef struct {
    /** @brief 设置当前亮度（固定档位或自动），输出实际生效亮度
     *  @param mode           亮度模式（0 固定 / 1 自动）
     *  @param level          固定档位 0~7（自动模式忽略）
     *  @param[out] effective 实际生效亮度（受最大亮度夹紧）
     *  @return 执行状态 */
    app_factory_status_t (*set_brightness)(uint8_t mode, uint8_t level, uint8_t *effective);

    /** @brief 设置最大亮度上限并持久化
     *  @param max_level      最大亮度 0~7
     *  @param[out] effective 新上限生效后的实际亮度
     *  @return 执行状态（落盘失败为 FAIL 且原上限不变） */
    app_factory_status_t (*set_max_brightness)(uint8_t max_level, uint8_t *effective);

    /** @brief 设置工厂测试模式（退出 / 全屏纯色 / 老化）
     *  @param mode  测试模式
     *  @param param 颜色编号（仅 COLOR 模式使用 0~7，其余填 0）
     *  @return 执行状态 */
    app_factory_status_t (*set_test_mode)(uint8_t mode, uint8_t param);

    /** @brief 写入程序编码并持久化
     *  @param code 10 字节可显示 ASCII 字符
     *  @return 执行状态（落盘失败为 FAIL 且原值不变） */
    app_factory_status_t (*write_program_code)(const char code[APP_FACTORY_CODE_LEN]);

    /** @brief 读取当前程序编码
     *  @param[out] code 10 字节可显示 ASCII + NUL 结尾（至少 11 字节缓冲）
     *  @return 执行状态 */
    app_factory_status_t (*get_program_code)(char code[APP_FACTORY_CODE_LEN + 1U]);

    /** @brief 远程注入一次 TEST 按键事件 */
    void (*trigger_test)(void);

    /** @brief 查询当前实际生效亮度
     *  @return 亮度 0~7（关屏时为 0 且受最大亮度限制） */
    uint8_t (*get_brightness)(void);
} app_factory_svc_ops_t;

/** @brief 注册工厂测试服务实现（组合根调用；传 nullptr 可清除注册，供测试隔离）
 *  @param ops 服务虚表（生命周期须覆盖协议任务运行期） */
void app_factory_svc_register(const app_factory_svc_ops_t *ops);

/** @brief 取已注册的工厂测试服务；未注册返回 nullptr */
const app_factory_svc_ops_t *app_factory_svc_get(void);
