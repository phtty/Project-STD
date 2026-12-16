#pragma once

/**
 * @file    app_flash_cfg.h
 * @brief   内部 Flash 系统配置记录（Sector 1）：布局常量、网络/工厂配置字段与读写接口
 */

#include <stdint.h>
#include <string.h>
#include "dev_storage.h"

// 地址与常量定义
#define ADDR_CONFIG_SECTOR  0x08004000 /**< IAP 配置记录所在扇区（Sector 1）基址 */
#define ADDR_RECOVERY_APP   0x08008000 /**< Recovery 应用映像基址 */
#define ADDR_MAIN_APP       0x08040000 /**< Main 应用映像基址 */

#define APP_FLASH_CFG_MAGIC 0x0d000721 /**< 配置记录有效时的魔数（v2：52B，含工厂配置；与 0x00 握手魔数统一） */

/** @brief 工厂程序编码长度（10 个可见 ASCII 字符） */
#define APP_FLASH_CFG_FACTORY_CODE_LEN (10U)
/** @brief 工厂程序编码默认值：十位全零 */
#define APP_FLASH_CFG_FACTORY_CODE_DEFAULT "0000000000"
/** @brief 工厂最大亮度默认值（7 = 不限制） */
#define APP_FLASH_CFG_FACTORY_MAX_BRIGHTNESS_DEFAULT (7U)

/** @brief 网络配置（IP / 掩码 / 网关 / 端口） */
__attribute__((aligned(4))) typedef struct {
    uint8_t ip[4];         /**< 设备 IP 地址 */
    uint8_t mask[4];       /**< 子网掩码 */
    uint8_t gw[4];         /**< 默认网关 */
    uint32_t port;         /**< 设备端口号 */
} app_flash_cfg_net_cfg_t; /**< 网络配置类型 */

/** @brief main app 固件信息（字节长度 / CRC32） */
__attribute__((aligned(4))) typedef struct {
    uint32_t size;         /**< Main App 字节长度 */
    uint32_t crc32;        /**< Main App CRC32 值 */
} app_flash_cfg_fw_info_t; /**< main app 固件信息类型 */

/** @brief 升级状态机 */
typedef enum {
    APP_FLASH_CFG_UPDATED  = 0, /**< 已更新完成 */
    APP_FLASH_CFG_UPDATING = 1, /**< 更新进行中 */
    APP_FLASH_CFG_FAILED   = 2, /**< 更新失败 */
} app_flash_cfg_update_status_t;

/** @brief 卡角色（进 Recovery 前写入 IAP 记录，Recovery 据此决定跑主卡还是从卡逻辑） */
typedef enum {
    APP_FLASH_CFG_ROLE_MASTER = 0, /**< 主卡：接网口，收主机固件并转发从卡 */
    APP_FLASH_CFG_ROLE_SLAVE  = 1, /**< 从卡：只应答内部 485 */
} app_flash_cfg_role_t;

/** @brief 工厂协议配置（并入 IAP 记录，12 字节） */
__attribute__((aligned(4))) typedef struct {
    char    program_code[APP_FLASH_CFG_FACTORY_CODE_LEN]; /**< 程序编码（10 个可见 ASCII） */
    uint8_t max_brightness; /**< 最大亮度 0~7 */
    uint8_t reserved;       /**< 对齐保留，写入固定为 0 */
} app_flash_cfg_factory_cfg_t; /**< 工厂配置类型 */

/** @brief IAP 系统信息记录（固化于 0x08004000，52 字节）
 *
 * magic | update_status | app_info | net_cfg | role | factory_cfg | config_crc
 * 工厂配置并入同一条记录，随程序刷写与 IAP 配置一起持久化。
 */
__attribute__((aligned(4))) typedef struct {
    uint32_t magic;                   /**< 魔数，判断配置区是否有效 */
    uint32_t update_status;           /**< 升级状态机 */
    app_flash_cfg_fw_info_t app_info; /**< main_app 状态（8 字节） */
    app_flash_cfg_net_cfg_t net_cfg;  /**< 网络配置（16 字节） */
    uint32_t role;                    /**< 卡角色，取值见 app_flash_cfg_role_t */
    app_flash_cfg_factory_cfg_t factory_cfg; /**< 工厂配置（12 字节） */
    uint32_t config_crc;              /**< 本结构体自身的 CRC32 校验 */
} app_flash_cfg_sys_info_t;           /**< IAP 系统信息记录类型 */

/** @brief 判断配置记录是否为从未写入的空记录
 *  @param info 记录指针（只读）
 *  @return true 表示 magic 与 CRC 均为 0xFFFFFFFF（Flash 擦除后未写入） */
bool app_flash_cfg_is_config_empty(volatile const app_flash_cfg_sys_info_t *info);

/** @brief 校验配置记录是否有效（magic 匹配且 CRC32 一致）
 *  @param info 记录指针（只读）
 *  @return true 表示记录完整可用 */
bool app_flash_cfg_is_config_valid(volatile const app_flash_cfg_sys_info_t *info);

/** @brief 初始化配置：置 magic + 默认网络参数(192.168.114.200:9528) + 空固件信息，写入 Flash
 *  @param[out] info 待填充并落盘的记录
 *  @note 本板无 IAP 记录区时写路径整体短路，函数变为无操作 */
void app_flash_cfg_init_config(app_flash_cfg_sys_info_t *info);

/** @brief 修改配置：更新 CRC32 → 擦除 → 写入
 *  @param[in,out] info 记录；函数会就地刷新其 config_crc 字段 */
void app_flash_cfg_edit_config(app_flash_cfg_sys_info_t *info);

/** @brief 擦除 Sector 1（0x08004000，16KB）
 *  @return 0 成功，负值错误码 */
int32_t app_flash_cfg_erase_config(void);

/** @brief 写入 app_flash_cfg_sys_info_t 到 Flash
 *  @param info 待写入的记录（只读，不修改其内容）
 *  @return 0 成功，负值错误码 */
int32_t app_flash_cfg_write_config(app_flash_cfg_sys_info_t *info);

/** @brief 同步设备网络配置到内部 Flash（读-改-net_cfg-写，不碰其他字段）
 *
 *  三种情形：空记录 → 以有效骨架初始化后覆盖（见下）；损坏记录 → 拒绝覆盖；
 *  内容未变 → 跳过擦除。
 *
 *  **空记录那条是修过的 bug**：旧版对空记录直接走进来，把 `info`（整块 0xFF）
 *  连同改过的 net_cfg 写回去，magic 仍为 0xFFFFFFFF —— 产出的是"非空但无效"的
 *  记录，Bootloader 下次上电可能判定不进入主程序。全新设备收到一次 0AH 就会中招。
 *
 *  @param ip   设备 IP 地址（4 字节）
 *  @param mask 子网掩码（4 字节）
 *  @param gw   默认网关（4 字节）
 *  @param port 设备端口号 */
void app_flash_cfg_update_net_cfg(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4],
                                  uint32_t port);

/** @brief 镜像同步：把运行态的网络参数写进 IAP 记录（供 Recovery 上报）
 *
 *  IAP 记录 net_cfg 的唯一职责就是**镜像 main app 当前使用的网络参数**。
 *  由 pl_net 的 IP 变更监听触发，以及上电对账一次。 */
void app_flash_cfg_sync_from_runtime(void);

/** @brief 获取 IAP Flash 存储句柄（内部使用）
 *  @return 存储设备句柄 */
dev_storage_t *app_flash_cfg_get_storage(void);

/** @brief 取 IAP 记录的网段配置（IP / 掩码 / 网关 / 端口）
 *  @param[out] out 接收网络配置
 *  @return true = 记录有效并已填充 out；false = 记录无效（out 不写）
 *  @note 本板无记录区（直接烧写、无 IAP bootloader）时恒返回 false 且不读裸 Flash ——
 *        0x08004000 在那种板上落在固件映像内部，读出来是代码字节。调用方据此回落运行态。 */
bool app_flash_cfg_get_net_cfg(app_flash_cfg_net_cfg_t *out);

/** @brief 取 IAP 记录里的工厂配置
 *  @param[out] out 接收工厂配置
 *  @return true = 记录有效并已填充 out；false = 记录无效，out 不写 */
bool app_flash_cfg_get_factory_cfg(app_flash_cfg_factory_cfg_t *out);

/** @brief 更新 IAP 记录里的工厂配置（保留其他字段，整条重算 CRC 后擦写）
 *
 *  记录无效/为空时先以默认骨架重建再写入（update_status=UPDATED）；
 *  内容相同时跳过擦写；参数非法、无记录区或擦写失败返回 false。
 *  @param cfg 程序编码（10 个可见 ASCII）+ 最大亮度（0~7）
 *  @return true = 已落盘；false = 参数非法或无记录区/擦写失败 */
bool app_flash_cfg_update_factory_cfg(const app_flash_cfg_factory_cfg_t *cfg);

/** @brief IAP 记录区内存映射指针 (0x08004000)
 *
 *  仅本模块与白盒测试使用；跨模块请走 app_flash_cfg_get_net_cfg()（§4.7）。 */
extern app_flash_cfg_sys_info_t *g_flash_cfg_sys_info;
