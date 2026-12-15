/**
 * @file    app_fcty_cmd.c
 * @brief   FCTY 协议族升级子集命令处理（0x00~0x0F）与命令分派
 *
 * main app 只实现：0x00 查询、0x01/0x02 IP、0x03 状态、0x06 进 Recovery、0x07 重启；
 * 0x04/0x05 返回“状态不允许”，真正的升级流程在 Recovery 里。0x0C 起的工厂测试
 * 命令已移至工厂测试子集 0x20~0x24。
 */

#include "app_fcty_cmd.h"

#include "board.h"
#include "app_screen.h"

#include "pl_crc.h"
#include "pl_net.h"
#include "pl_rtc.h"
#include "pl_iwdg.h"
#include "pl_sys.h"
#include "app_tcp_server.h"

#include "app_fcty_factory_cmd.h"

#include <string.h>

#define U8_LEN(x)  ((x) * sizeof(uint32_t))
#define U32_LEN(y) ((y) / sizeof(uint32_t))

#define FCTY_HS_MAGIC (0x0D000721U)

static void _fcty_cmd_query(app_ccb_t *ccb, app_fcty_frame_t *frame);
static void _fcty_cmd_report_ip(app_ccb_t *ccb, app_fcty_frame_t *frame);
static void _fcty_cmd_force_modify_ip(app_ccb_t *ccb, app_fcty_frame_t *frame);
static void _fcty_cmd_report_fw_status(app_ccb_t *ccb, app_fcty_frame_t *frame);
static void _fcty_cmd_prepare_upgrade(app_ccb_t *ccb, app_fcty_frame_t *frame);
static void _fcty_cmd_send_upgrade_pkg(app_ccb_t *ccb, app_fcty_frame_t *frame);
static void _fcty_cmd_enter_recovery(app_ccb_t *ccb, app_fcty_frame_t *frame);
static void _fcty_cmd_restart(app_ccb_t *ccb, app_fcty_frame_t *frame);
static void _fcty_cmd_reserved(app_ccb_t *ccb, app_fcty_frame_t *frame);

/* ================================================================
 *  升级子集命令表（按功能号 0x00~0x0F 索引）
 * ================================================================ */
const app_fcty_cmd_handler_fn_t g_fcty_upgrade_cmd_table[APP_FCTY_UPGRADE_CMD_COUNT] = {
    _fcty_cmd_query,           /* 0x00 */
    _fcty_cmd_report_ip,       /* 0x01 */
    _fcty_cmd_force_modify_ip, /* 0x02 */
    _fcty_cmd_report_fw_status,/* 0x03 */
    _fcty_cmd_prepare_upgrade, /* 0x04 */
    _fcty_cmd_send_upgrade_pkg,/* 0x05 */
    _fcty_cmd_enter_recovery,  /* 0x06 */
    _fcty_cmd_restart,         /* 0x07 */
    _fcty_cmd_reserved,        /* 0x08 */
    _fcty_cmd_reserved,        /* 0x09 */
    _fcty_cmd_reserved,        /* 0x0A */
    _fcty_cmd_reserved,        /* 0x0B */
    _fcty_cmd_reserved,        /* 0x0C（原触发 TEST，已迁至 0x20） */
    _fcty_cmd_reserved,        /* 0x0D */
    _fcty_cmd_reserved,        /* 0x0E */
    _fcty_cmd_reserved,        /* 0x0F */
};

/** @brief 构造 FCTY 响应帧并发送（公开给工厂测试子集复用） */
void app_fcty_cmd_send_response(app_ccb_t *ccb, uint32_t seq, uint32_t rtn_cmd, uint32_t len,
                                const uint32_t *data)
{
    static uint32_t resp_buf[FCTY_FRAME_MAX_LEN] = {0};

    app_fcty_frame_t *reply = (app_fcty_frame_t *)resp_buf;
    reply->head             = FCTY_FRAME_HEAD;
    reply->seq              = seq;
    reply->cmd              = rtn_cmd;
    reply->len              = len;

    if (len != 0U && data != NULL)
        memcpy(reply->data_crc, data, U8_LEN(len));

    reply->data_crc[len] =
        pl_crc32_calc(pl_crc_get_handle(), (uint8_t *)reply,
                      sizeof(app_fcty_frame_t) + U8_LEN(len));

    /* cmd00/cmd01/cmd02 回包走广播：以“目的地意图”表达，由通道各自翻译 ——
       UDP 译为 255.255.255.255（上位机与设备不在同一 IP 网段时也能收到搜索/查询应答），
       RS485/RS232/TCP 无广播概念则忽略该字段、退化为点对点。 */
    app_ccb_dst_t dst = {.broadcast = true};
    const bool is_bcast = (rtn_cmd == APP_FCTY_RTN_CMD_00 ||
                           rtn_cmd == APP_FCTY_RTN_CMD_01 || rtn_cmd == APP_FCTY_RTN_CMD_02);

    app_ccb_send_to(ccb, is_bcast ? &dst : NULL, (uint8_t *)reply,
                    sizeof(app_fcty_frame_t) + U8_LEN(len) + sizeof(uint32_t));
}

/** @brief 按功能号分片分派上位机命令 */
void app_fcty_cmd_dispatch(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    if (ccb == NULL || frame == NULL) return;

    const uint8_t fn = (uint8_t)(frame->cmd & 0xFFU);
    if (fn <= FCTY_FN_UPGRADE_MAX) {
        const app_fcty_cmd_handler_fn_t handler = g_fcty_upgrade_cmd_table[fn];
        if (handler != NULL) handler(ccb, frame);
        return;
    }
    if (fn >= FCTY_FN_FACTORY_MIN && fn <= FCTY_FN_FACTORY_MAX)
        app_fcty_factory_cmd_dispatch(ccb, frame);
}

/* ---- Command handlers (0x00 ~ 0x07) ---- */

/** @brief 0x00: 查询模式/能力 */
static void _fcty_cmd_query(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    if (frame->len < 1U || frame->data_crc[0] != FCTY_HS_MAGIC) return;

    uint32_t data[4] = {FCTY_HS_MAGIC, 0U /* main app */, BOARD_IAP_CAPS, BOARD_IAP_HW_ID};
    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_00, U32_LEN(sizeof(data)), data);
}

/** @brief 0x01: Report current IP config
 *
 *  优先回传 IAP 记录的 net_cfg 镜像；**本板无记录区或记录无效时绝不裸读 Flash**，
 *  改为回落到运行态（pl_net_get_ip + app_tcp_server_get_port）。
 *
 *  为什么必须守：0x08004000 在直烧板（5006048，BOARD_HAS_IAP_RECORD=0）上落在
 *  固件映像内部，裸读出来是代码字节 —— 这就是现场“搜索”时广播的地址变成
 *  一团乱码的直接来源；记录为空/损坏（擦-写中途掉电）时裸读则是 255.255.255.255
 *  或陈旧值。运行态才是设备“当前实际在用”的地址，也是 IAP 记录本应镜像的对象。
 *
 *  选回落运行态而非返回“无配置”错误码：① 不改回包长度/命令码（§13 禁改），上位机
 *  解析逻辑无需变动；② 记录区在直烧板上根本不存在，“无配置”不是一个可恢复的错误，
 *  而运行态地址始终有效；③ 与 app_flash_cfg_sync_from_runtime() 取源一致。 */
static void _fcty_cmd_report_ip(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    uint8_t  ip[4] = {0}, mask[4] = {0}, gw[4] = {0};
    uint32_t port  = app_tcp_server_get_port();

    app_flash_cfg_net_cfg_t rec;
    if (app_flash_cfg_get_net_cfg(&rec)) {
        memcpy(ip, rec.ip, 4);
        memcpy(mask, rec.mask, 4);
        memcpy(gw, rec.gw, 4);
        port = rec.port;
    } else {
        pl_net_get_ip(ip, mask, gw);
    }

    uint32_t data[4] = {0};
    data[0] = (uint32_t)ip[0] << 24 | (uint32_t)ip[1] << 16 | (uint32_t)ip[2] << 8 | ip[3];
    data[1] = (uint32_t)mask[0] << 24 | (uint32_t)mask[1] << 16 | (uint32_t)mask[2] << 8 | mask[3];
    data[2] = (uint32_t)gw[0] << 24 | (uint32_t)gw[1] << 16 | (uint32_t)gw[2] << 8 | gw[3];
    data[3] = port;

    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_01, U32_LEN(sizeof(data)), data);
}

/** @brief 0x02: 强制改 IP —— main app 中留桩，仅回执
 *
 *  强制改 IP 在 main app 中不实现，避免与具备 IP 配置能力的协议（如 LDI 0AH）
 *  争夺“谁说了算”。分工约定：
 *    - 有配置能力的协议：由其自己的设置命令与上电加载管理 IP
 *    - 无配置能力的协议：由 Recovery app 的 0x02 写 IAP 记录，
 *      该协议上电时读取 IAP 记录（app_flash_cfg_is_config_valid）应用
 *  本处理器仅回执，不做任何修改。 */
static void _fcty_cmd_force_modify_ip(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_02, 0, NULL);
}

/** @brief 0x03: 主卡 + 从卡状态
 *
 *  main app 不知道从卡固件细节，只能给出级联层看得到的在线状态；其它字段填
 *  unknown（mode=2、update=3），升级进度以 Recovery 的 0x03 为准。 */
static void _fcty_cmd_report_fw_status(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    app_flash_cfg_sys_info_t config_info = *g_flash_cfg_sys_info;

    app_screen_status_t st = {0};
    app_screen_status(&st);
    bool slave_online = (st.online_mask & 0x01U) != 0U;

    uint32_t data[8] = {0};
    data[0]          = config_info.app_info.size;
    data[1]          = config_info.app_info.crc32;
    data[2]          = config_info.update_status;
    data[3]          = slave_online ? 1U : 0U;
    data[4]          = 2U; /* unknown */
    data[5]          = 0U;
    data[6]          = 0U;
    data[7]          = 3U; /* unknown */

    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_03, U32_LEN(sizeof(data)), data);
}

/** @brief 0x04: 准备升级 —— main app 不处理，返回“状态不允许” */
static void _fcty_cmd_prepare_upgrade(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    uint32_t status = 2U;
    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_04, 1, &status);
}

/** @brief 0x05: 发送升级包 —— main app 忽略 */
static void _fcty_cmd_send_upgrade_pkg(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    (void)ccb;
    (void)frame;
}

/** @brief 0x06: 进入 Recovery —— 先让从卡也进去，再复位自己 */
static void _fcty_cmd_enter_recovery(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    /* 先把角色落盘：Recovery 靠它区分主/从 */
    app_flash_cfg_sys_info_t cfg = *g_flash_cfg_sys_info;
    cfg.role                     = APP_FLASH_CFG_ROLE_MASTER;
    app_flash_cfg_edit_config(&cfg);

    /* 从卡还在 main app：内部 0x14 让它落角色 + 置标志 + 复位。
       这里不等 ACK —— 主卡马上也要复位，主机在 Recovery 里用 0x03 复核从卡；
       没有应答时主卡仍可自己复位，必要时主机重发 0x06（Recovery 里会补发）。 */
    if ((BOARD_IAP_CAPS & 0x01U) != 0U) {
        app_fcty_send_internal(0x00014C14U, 0, 0, NULL);
        (void)app_fcty_wait_internal_ack(0x0000BC14U, 300U);
    }

    /* 复位进 Recovery 前强制对账一次镜像：保证 Recovery 读到的 net_cfg 就是
       main app 此刻在用的 IP，消除“上电对账还没跑到就被复位”的滞后窗口 */
    app_flash_cfg_sync_from_runtime();
    pl_rtc_bkup_write(pl_rtc_get_handle(), 0 /* RTC 备份寄存器 0 */, FLAG_FORCE_UPDATE);

    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_06, 0, NULL);

    osDelay(100);
    pl_iwdg_refresh(pl_iwdg_get_handle());
    pl_system_reset();
}

/** @brief 0x07: 重启 —— main app 也支持（协议 2.1 起；2.0 曾限定仅 Recovery）
 *
 * main app 同样需要远程重启（应用新 IP / 维护），所以这里不再回“状态不允许”。
 *
 * 与 Recovery 的区别：**本卡复位不依赖从卡应答**。从卡离线时主卡仍要能重启，
 * 否则现场只能断电；从卡在线时先发内部 0x15（带 delay），两卡尽量同时复位。
 * 应答放在复位之前发，主机先收到 status=0 再等设备重启。 */
static void _fcty_cmd_restart(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    uint32_t status = 0U;

    if ((BOARD_IAP_CAPS & 0x01U) != 0U) {
        uint32_t delay_ms = 100U;
        app_fcty_send_internal(0x00014C15U, 0, 1U, &delay_ms);
        (void)app_fcty_wait_internal_ack(0x0000BC15U, 300U); /* 尽力而为，不阻塞本卡复位 */
    }

    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_07, 1, &status);

    osDelay(100);
    pl_iwdg_refresh(pl_iwdg_get_handle());
    pl_system_reset();
}

/** @brief 升级子集保留功能号（含已迁走的原 0x0C）：忽略 */
static void _fcty_cmd_reserved(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    (void)ccb;
    (void)frame;
}
