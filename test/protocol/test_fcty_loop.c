/**
 * @file    test_fcty_loop.c
 * @brief   FCTY 协议本地收发贯通测试（原始字节流 → 分发引擎 → 探针 → 任务 → 命令层 → 应答帧）
 *
 * 与 test_probes / test_fcty_cmd 的分工：探针套件直接调探针函数，命令层套件直接调分派函数；
 * 本套件把整条线上路径串起来，喂的是**完整 FCTY 帧的原始字节**，抓的是通道 send 的**完整应答字节**：
 *   字节流 → app_ccb_dispatch → 真 app_dispatch_task → app_fcty_probe_frame
 *          → s_fcty_msg_queue → 真 app_fcty_task → 真命令层 → app_ccb_send_to → 抓包。
 *
 * 覆盖：分片到达 / 粘包 / 伪头与坏 CRC 重同步 / seq=0x5A 半帧 / RS485 与 UDP 来源区分 /
 * 升级子集 0x00~0x05 / 工厂子集 0x20~0x25 / 内部 0x4C 命令只在 RS485 生效 /
 * 接收事件监听的控制类命令过滤。
 *
 * 手法：TU-include 生产 app_fcty.c（拿到 static 的 _fcty_module_init 与任务队列），
 * app_dispatch.c / app_fcty_cmd.c / app_fcty_factory_cmd.c / app_factory_svc.c 原样编译；
 * 通道、平台、存储全是记录型桩。
 */

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "app_dispatch.h"
#include "app_factory_svc.h"
#include "app_fcty.h"
#include "app_fcty_cmd.h"
#include "app_flash_cfg.h"
#include "app_screen.h"
#include "app_tcp_server.h"
#include "board.h"
#include "cmsis_os2.h"
#include "pl_crc.h"
#include "pl_iwdg.h"
#include "pl_net.h"
#include "pl_rtc.h"
#include "pl_sys.h"

/* ================================================================
 *  断言与统计（A 型）
 * ================================================================ */

static int g_pass;
static int g_fail;

#define CHECK(cond)                                                                \
    do {                                                                           \
        if (cond) {                                                                \
            g_pass++;                                                              \
        } else {                                                                   \
            g_fail++;                                                              \
            printf("    \033[31m✘\033[0m %s:%d  %s\n", __FILE__, __LINE__, #cond); \
        }                                                                          \
    } while (0)

#define CHECK_MSG(cond, ...)                                                       \
    do {                                                                           \
        if (cond) {                                                                \
            g_pass++;                                                              \
        } else {                                                                   \
            g_fail++;                                                              \
            printf("    \033[31m✘\033[0m %s:%d  ", __FILE__, __LINE__);            \
            printf(__VA_ARGS__);                                                   \
            printf("\n");                                                          \
        }                                                                          \
    } while (0)

#define TEST_BEGIN(name) printf("\n\033[36m▶ %s\033[0m\n", name)

/* ================================================================
 *  通道发送抓包：一次响应 = 一段完整 FCTY 帧字节
 * ================================================================ */

#define CAP_MAX (4)

typedef struct {
    uint16_t len;
    bool broadcast;
    app_ccb_t *ccb;
    uint8_t bytes[FCTY_FRAME_MAX_LEN * 4U];
} capture_t;

static capture_t s_caps[CAP_MAX];
static int s_cap_cnt;
static pthread_mutex_t s_cap_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cap_cv = PTHREAD_COND_INITIALIZER;

static int32_t cap_send(app_ccb_t *ccb, const app_ccb_dst_t *dst, const uint8_t *data, uint16_t len)
{
    pthread_mutex_lock(&s_cap_mtx);
    if (s_cap_cnt < CAP_MAX) {
        capture_t *c = &s_caps[s_cap_cnt];
        c->len        = len;
        c->broadcast  = (dst != NULL && dst->broadcast);
        c->ccb        = ccb;
        if (len <= sizeof(c->bytes)) memcpy(c->bytes, data, len);
    }
    s_cap_cnt++;
    pthread_cond_broadcast(&s_cap_cv);
    pthread_mutex_unlock(&s_cap_mtx);
    return (int32_t)len;
}

static const app_ccb_ops_t s_cap_ops = {.send = cap_send};

static app_ccb_t s_rs485_ccb = {.name = "rs485", .ops = &s_cap_ops, .state = APP_CCB_STATE_UP};
static app_ccb_t s_udp_ccb   = {.name = "udp", .ops = &s_cap_ops, .state = APP_CCB_STATE_UP};

static void cap_reset(void)
{
    pthread_mutex_lock(&s_cap_mtx);
    s_cap_cnt = 0;
    memset(s_caps, 0, sizeof(s_caps));
    pthread_mutex_unlock(&s_cap_mtx);
}

static bool cap_wait(int need, uint32_t timeout_ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(timeout_ms / 1000U);
    ts.tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }

    pthread_mutex_lock(&s_cap_mtx);
    while (s_cap_cnt < need) {
        if (pthread_cond_timedwait(&s_cap_cv, &s_cap_mtx, &ts) == ETIMEDOUT) break;
    }
    bool ok = (s_cap_cnt >= need);
    pthread_mutex_unlock(&s_cap_mtx);
    return ok;
}

static bool cap_quiet(uint32_t wait_ms)
{
    osDelay(wait_ms);
    pthread_mutex_lock(&s_cap_mtx);
    bool none = (s_cap_cnt == 0);
    pthread_mutex_unlock(&s_cap_mtx);
    return none;
}

static int cap_count(void)
{
    pthread_mutex_lock(&s_cap_mtx);
    int n = s_cap_cnt;
    pthread_mutex_unlock(&s_cap_mtx);
    return n;
}

static bool cap_copy(int idx, capture_t *out)
{
    pthread_mutex_lock(&s_cap_mtx);
    bool ok = (idx >= 0 && idx < s_cap_cnt && idx < CAP_MAX);
    if (ok) *out = s_caps[idx];
    pthread_mutex_unlock(&s_cap_mtx);
    return ok;
}

/* ================================================================
 *  通道与平台桩
 * ================================================================ */

app_ccb_t *app_rs485_ccb(void) { return &s_rs485_ccb; }
app_ccb_t *app_udp_ccb(void) { return &s_udp_ccb; }

static uint8_t s_net_valid;
static app_flash_cfg_net_cfg_t s_net_rec;
static uint8_t s_runtime_ip[4];
static uint8_t s_runtime_mask[4];
static uint8_t s_runtime_gw[4];
static uint16_t s_runtime_port;
static uint8_t s_screen_online_mask;
static bool s_screen_master;
static int s_reset_calls;
static int s_iwdg_calls;
static int s_rtc_calls;
static uint32_t s_rtc_value;
static int s_sync_calls;
static int s_edit_calls;
static app_flash_cfg_sys_info_t s_sys_info;
app_flash_cfg_sys_info_t *g_flash_cfg_sys_info = &s_sys_info;

bool app_flash_cfg_get_net_cfg(app_flash_cfg_net_cfg_t *out)
{
    if (!s_net_valid || out == NULL) return false;
    *out = s_net_rec;
    return true;
}

void app_flash_cfg_edit_config(app_flash_cfg_sys_info_t *info)
{
    s_edit_calls++;
    if (info != NULL) s_sys_info = *info;
}

void app_flash_cfg_sync_from_runtime(void) { s_sync_calls++; }

void pl_net_get_ip(uint8_t ip[4], uint8_t mask[4], uint8_t gw[4])
{
    memcpy(ip, s_runtime_ip, 4);
    memcpy(mask, s_runtime_mask, 4);
    memcpy(gw, s_runtime_gw, 4);
}

void pl_net_register_ip_listener(pl_net_ip_listener_fn_t listener) { (void)listener; }

uint16_t app_tcp_server_get_port(void) { return s_runtime_port; }

void app_screen_status(app_screen_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->online_mask = s_screen_online_mask;
}

bool app_screen_is_master(void) { return s_screen_master; }

pl_rtc_handle_t pl_rtc_get_handle(void) { return NULL; }
bool pl_rtc_bkup_write(pl_rtc_handle_t h, uint32_t reg, uint32_t value)
{
    (void)h;
    (void)reg;
    s_rtc_calls++;
    s_rtc_value = value;
    return true;
}

pl_iwdg_handle_t pl_iwdg_get_handle(void) { return NULL; }
void pl_iwdg_refresh(pl_iwdg_handle_t h)
{
    (void)h;
    s_iwdg_calls++;
}
void pl_system_reset(void) { s_reset_calls++; }

/* ================================================================
 *  假工厂服务（协议层通过 app_factory_svc 注入的接口）
 * ================================================================ */

typedef struct {
    int trigger_calls;
    int brightness_calls;
    int max_calls;
    int mode_calls;
    int code_calls;
    int code_get_calls;
    uint8_t brightness_mode;
    uint8_t brightness_level;
    uint8_t max_level;
    uint8_t test_mode;
    uint8_t test_param;
    uint8_t effective;
    char code[APP_FACTORY_CODE_LEN + 1U];
    char code_read[APP_FACTORY_CODE_LEN + 1U];
} fake_svc_t;

static fake_svc_t s_fake;

static void fake_reset(void)
{
    memset(&s_fake, 0, sizeof(s_fake));
    s_fake.effective = 4U;
    memcpy(s_fake.code_read, APP_FACTORY_CODE_DEFAULT, APP_FACTORY_CODE_LEN + 1U);
}

static app_factory_status_t fake_set_brightness(uint8_t mode, uint8_t level, uint8_t *effective)
{
    s_fake.brightness_calls++;
    s_fake.brightness_mode  = mode;
    s_fake.brightness_level = level;
    s_fake.effective        = 5U;
    if (effective != NULL) *effective = s_fake.effective;
    return APP_FACTORY_STATUS_OK;
}

static app_factory_status_t fake_set_max_brightness(uint8_t max_level, uint8_t *effective)
{
    s_fake.max_calls++;
    s_fake.max_level = max_level;
    s_fake.effective = 4U;
    if (effective != NULL) *effective = s_fake.effective;
    return APP_FACTORY_STATUS_OK;
}

static app_factory_status_t fake_set_test_mode(uint8_t mode, uint8_t param)
{
    s_fake.mode_calls++;
    s_fake.test_mode  = mode;
    s_fake.test_param = param;
    return APP_FACTORY_STATUS_OK;
}

static app_factory_status_t fake_write_program_code(const char code[APP_FACTORY_CODE_LEN])
{
    s_fake.code_calls++;
    memcpy(s_fake.code, code, APP_FACTORY_CODE_LEN);
    s_fake.code[APP_FACTORY_CODE_LEN] = '\0';
    return APP_FACTORY_STATUS_OK;
}

static app_factory_status_t fake_get_program_code(char code[APP_FACTORY_CODE_LEN + 1U])
{
    s_fake.code_get_calls++;
    memcpy(code, s_fake.code_read, APP_FACTORY_CODE_LEN + 1U);
    return APP_FACTORY_STATUS_OK;
}

static void fake_trigger_test(void) { s_fake.trigger_calls++; }

static uint8_t fake_get_brightness(void) { return s_fake.effective; }

static const app_factory_svc_ops_t s_fake_ops = {
    .set_brightness     = fake_set_brightness,
    .set_max_brightness = fake_set_max_brightness,
    .set_test_mode      = fake_set_test_mode,
    .write_program_code = fake_write_program_code,
    .get_program_code   = fake_get_program_code,
    .trigger_test       = fake_trigger_test,
    .get_brightness     = fake_get_brightness,
};

static void fake_install(void)
{
    fake_reset();
    app_factory_svc_register(&s_fake_ops);
}

/* ================================================================
 *  TU-include 生产 app_fcty.c：拿 static 的 _fcty_module_init 与任务队列
 * ================================================================ */

#include "../../Application/Src/FCTY/app_fcty.c"

/* ================================================================
 *  组帧/喂字节/应答校验夹具
 * ================================================================ */

static uint32_t s_wire[FCTY_FRAME_MAX_LEN];
static uint32_t s_wire_b[FCTY_FRAME_MAX_LEN];

/** @brief 按线上布局构造一帧（帧头/seq/cmd/len/载荷/CRC，字段与线上 4 字节字一致） */
static uint16_t wire_build(uint32_t *out, uint32_t seq, uint32_t cmd, uint32_t len,
                           const uint32_t *data)
{
    const uint32_t total_words = 5U + len;
    memset(out, 0, total_words * sizeof(uint32_t));
    app_fcty_frame_t *f = (app_fcty_frame_t *)out;
    f->head             = FCTY_FRAME_HEAD;
    f->seq              = seq;
    f->cmd              = cmd;
    f->len              = len;
    if (len != 0U && data != NULL) memcpy(f->data_crc, data, len * sizeof(uint32_t));
    f->data_crc[len] =
        pl_crc32_calc(pl_crc_get_handle(), (const uint8_t *)out,
                      sizeof(app_fcty_frame_t) + len * sizeof(uint32_t));
    return (uint16_t)(sizeof(app_fcty_frame_t) + len * sizeof(uint32_t) + sizeof(uint32_t));
}

static void feed_bytes(app_ccb_t *ccb, const uint32_t *buf, uint16_t bytes)
{
    app_ccb_dispatch(ccb, NULL, (const uint8_t *)buf, bytes);
}

/** @brief 校验一段抓包字节是否是期望的 FCTY 响应（头/seq/cmd/len/载荷/CRC/总长） */
static bool resp_matches(const capture_t *c, uint32_t seq, uint32_t cmd, uint32_t len,
                         const uint32_t *data)
{
    if (c == NULL) return false;
    if (c->len != sizeof(app_fcty_frame_t) + len * sizeof(uint32_t) + sizeof(uint32_t))
        return false;
    const app_fcty_frame_t *f = (const app_fcty_frame_t *)c->bytes;
    if (f->head != FCTY_FRAME_HEAD || f->seq != seq || f->cmd != cmd || f->len != len)
        return false;
    const uint32_t expect_crc =
        pl_crc32_calc(pl_crc_get_handle(), c->bytes,
                      sizeof(app_fcty_frame_t) + len * sizeof(uint32_t));
    if (f->data_crc[len] != expect_crc) return false;
    for (uint32_t i = 0; data != NULL && i < len; i++)
        if (f->data_crc[i] != data[i]) return false;
    return true;
}

static bool resp_ok(int idx, uint32_t seq, uint32_t cmd, uint32_t len, const uint32_t *data)
{
    capture_t c;
    return cap_copy(idx, &c) && resp_matches(&c, seq, cmd, len, data);
}

/* ================================================================
 *  接收事件监听观察桩
 * ================================================================ */

static int s_listener_calls;
static uint32_t s_listener_cmd;
static char s_listener_proto[16];

static void rx_listener(const char *proto, uint32_t cmd)
{
    s_listener_calls++;
    s_listener_cmd = cmd;
    if (proto != NULL) {
        strncpy(s_listener_proto, proto, sizeof(s_listener_proto) - 1U);
        s_listener_proto[sizeof(s_listener_proto) - 1U] = '\0';
    }
}

/* ================================================================
 *  用例
 * ================================================================ */

/** @brief 0x00 查询握手：完整原始帧走通探测→任务→命令层→应答抓包，握手魔数与能力字段逐字核对 */
static void case_wire_query_handshake(void)
{
    TEST_BEGIN("原始字节收发：0x00 查询握手（应答帧 CRC/seq/cmd/载荷）");
    const uint32_t req[1] = {0x0D000721U};
    const uint32_t exp[4] = {0x0D000721U, 0U, BOARD_IAP_CAPS, BOARD_IAP_HW_ID};
    cap_reset();
    uint16_t n = wire_build(s_wire, 0xA1B2C3D4U, 0x00004B00U, 1U, req);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x00 查询无应答（链路未走通）");
    CHECK_MSG(resp_ok(0, 0xA1B2C3D4U, APP_FCTY_RTN_CMD_00, 4U, exp),
              "0x00 应答帧字段/CRC 不符");
    capture_t c;
    CHECK(cap_copy(0, &c) && !c.broadcast);
    CHECK_MSG(cap_copy(0, &c) && c.ccb == &s_rs485_ccb, "应答应沿来源通道 RS485 返回");
}

/** @brief 错误握手魔数与坏 CRC 的帧不得产生应答；随后的有效帧仍能被重新同步并处理 */
static void case_wire_query_reject_and_resync(void)
{
    TEST_BEGIN("原始字节收发：错误魔数/坏 CRC 静默丢弃，后续有效帧可重同步");
    const uint32_t bad_magic[1] = {0x12345678U};
    cap_reset();
    uint16_t n = wire_build(s_wire, 1U, 0x00004B00U, 1U, bad_magic);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_quiet(150U), "握手魔数错误不应有应答");

    const uint32_t req[1] = {0x0D000721U};
    cap_reset();
    n = wire_build(s_wire, 2U, 0x00004B00U, 1U, req);
    s_wire[5] ^= 0x00000001U; /* 破坏 CRC 尾（载荷仍是合法握手魔数） */
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_quiet(150U), "CRC 错误的帧不应有应答");

    cap_reset();
    n = wire_build(s_wire, 3U, 0x00004B00U, 1U, req);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "坏 CRC 后未能重同步出后续有效帧");
    const uint32_t exp[4] = {0x0D000721U, 0U, BOARD_IAP_CAPS, BOARD_IAP_HW_ID};
    CHECK_MSG(resp_ok(0, 3U, APP_FCTY_RTN_CMD_00, 4U, exp), "重同步后的应答帧不符");
}

/** @brief 0x01 上报 IP：有记录时回记录镜像并广播；无记录时回落运行态，保证线上地址不裸读 Flash */
static void case_wire_report_ip(void)
{
    TEST_BEGIN("原始字节收发：0x01 IP 上报（记录镜像/运行态回落 + 广播意图）");
    s_net_valid          = 1U;
    s_net_rec.ip[0]      = 192; s_net_rec.ip[1] = 168; s_net_rec.ip[2] = 114; s_net_rec.ip[3] = 200;
    s_net_rec.mask[0]    = 255; s_net_rec.mask[1] = 255; s_net_rec.mask[2] = 255; s_net_rec.mask[3] = 0;
    s_net_rec.gw[0]      = 192; s_net_rec.gw[1] = 168; s_net_rec.gw[2] = 114; s_net_rec.gw[3] = 1;
    s_net_rec.port       = 9528U;
    cap_reset();
    uint16_t n = wire_build(s_wire, 0x11U, 0x00004B01U, 0U, NULL);
    feed_bytes(&s_udp_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x01 记录镜像查询无应答");
    const uint32_t exp_rec[4] = {0xC0A872C8U, 0xFFFFFF00U, 0xC0A87201U, 9528U};
    CHECK_MSG(resp_ok(0, 0x11U, APP_FCTY_RTN_CMD_01, 4U, exp_rec), "0x01 记录镜像载荷不符");
    capture_t c;
    CHECK(cap_copy(0, &c) && c.broadcast);
    CHECK_MSG(cap_copy(0, &c) && c.ccb == &s_udp_ccb, "经 UDP 来的查询应回 UDP 来源");

    s_net_valid          = 0U;
    s_runtime_ip[0]      = 10; s_runtime_ip[1] = 0; s_runtime_ip[2] = 0; s_runtime_ip[3] = 5;
    s_runtime_mask[0]    = 255; s_runtime_mask[1] = 255; s_runtime_mask[2] = 255; s_runtime_mask[3] = 0;
    s_runtime_gw[0]      = 10; s_runtime_gw[1] = 0; s_runtime_gw[2] = 0; s_runtime_gw[3] = 1;
    s_runtime_port       = 9529U;
    cap_reset();
    n = wire_build(s_wire, 0x12U, 0x00004B01U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x01 运行态回落查询无应答");
    const uint32_t exp_run[4] = {0x0A000005U, 0xFFFFFF00U, 0x0A000001U, 9529U};
    CHECK_MSG(resp_ok(0, 0x12U, APP_FCTY_RTN_CMD_01, 4U, exp_run), "0x01 运行态回落载荷不符");
}

/** @brief 0x03 状态上报：8 word 应答由配置记录与屏幕状态快照组装，线上字段顺序固定 */
static void case_wire_report_status(void)
{
    TEST_BEGIN("原始字节收发：0x03 状态上报（8 word 载荷）");
    memset(&s_sys_info, 0, sizeof(s_sys_info));
    s_sys_info.app_info.size      = 0x00123456U;
    s_sys_info.app_info.crc32     = 0x89ABCDEFU;
    s_sys_info.update_status      = APP_FLASH_CFG_UPDATED;
    s_screen_online_mask          = 1U;
    const uint32_t exp[8]         = {0x00123456U, 0x89ABCDEFU, APP_FLASH_CFG_UPDATED, 1U, 2U, 0U, 0U, 3U};
    cap_reset();
    uint16_t n = wire_build(s_wire, 0x31U, 0x00004B03U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x03 状态查询无应答");
    CHECK_MSG(resp_ok(0, 0x31U, APP_FCTY_RTN_CMD_03, 8U, exp), "0x03 状态应答载荷不符");
}

/** @brief 升级子集非业务命令：0x04 回“状态不允许”；0x05/保留 0x0C/未分配 0x26 静默丢弃 */
static void case_wire_upgrade_status_and_silence(void)
{
    TEST_BEGIN("原始字节收发：0x04 状态不允许，0x05/0x0C/0x26 静默");
    cap_reset();
    uint16_t n = wire_build(s_wire, 0x41U, 0x00004B04U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x04 应回应答");
    const uint32_t st[1] = {2U};
    CHECK_MSG(resp_ok(0, 0x41U, APP_FCTY_RTN_CMD_04, 1U, st), "0x04 应回 status=2");

    cap_reset();
    n = wire_build(s_wire, 0x42U, 0x00004B05U, 1U, st);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_quiet(150U), "0x05 在 main app 应静默");

    const uint32_t magic[1] = {0x0D000721U};
    cap_reset();
    n = wire_build(s_wire, 0x43U, 0x00004B0CU, 1U, magic);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_quiet(150U), "0x0C 旧命令应静默（已迁到 0x20）");

    cap_reset();
    n = wire_build(s_wire, 0x44U, 0x00004B26U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_quiet(150U), "未分配功能号 0x26 应静默");
}

/** @brief 0x02 强制改 IP 在 main app 只回广播空回执，不写任何配置（避免抢配置协议的所有权） */
static void case_wire_force_ip_stub(void)
{
    TEST_BEGIN("原始字节收发：0x02 强制改 IP 只回广播空回执、无副作用");
    s_edit_calls = 0;
    cap_reset();
    uint16_t n = wire_build(s_wire, 0x49U, 0x00004B02U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x02 应回应答");
    CHECK_MSG(resp_ok(0, 0x49U, APP_FCTY_RTN_CMD_02, 0U, NULL), "0x02 应答应为空载荷回执");
    capture_t c;
    CHECK(cap_copy(0, &c) && c.broadcast);
    CHECK_MSG(s_edit_calls == 0, "0x02 在 main app 不应修改配置记录");
}

/** @brief 0x06 进入 Recovery：写主卡角色、置强制升级标志并回 ACK 后复位（从卡板额外发内部 0x14） */
static void case_wire_enter_recovery(void)
{
    TEST_BEGIN("原始字节收发：0x06 进入 Recovery（角色落盘/标志/应答/复位）");
    memset(&s_sys_info, 0, sizeof(s_sys_info));
    s_edit_calls = 0;
    s_rtc_calls  = 0;
    s_iwdg_calls = 0;
    s_reset_calls = 0;
    cap_reset();
    uint16_t n = wire_build(s_wire, 0x4AU, 0x00004B06U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
#if (BOARD_IAP_CAPS & 0x01U) != 0U
    CHECK_MSG(cap_wait(2, 2500), "0x06 应产生内部 0x14 请求与 0xB406 应答（得到 %d 条）",
              cap_count());
    CHECK_MSG(resp_ok(0, 0U, 0x00014C14U, 0U, NULL), "0x06 应先向内部 485 发 0x14 请求");
    int resp_idx = 1;
#else
    CHECK_MSG(cap_wait(1, 2000), "0x06 应回应答");
    int resp_idx = 0;
#endif
    CHECK_MSG(resp_ok(resp_idx, 0x4AU, APP_FCTY_RTN_CMD_06, 0U, NULL), "0x06 应答不符");
    CHECK_MSG(s_edit_calls == 1 && s_sys_info.role == APP_FLASH_CFG_ROLE_MASTER,
              "0x06 应把主卡角色写入记录");
    CHECK_MSG(s_rtc_calls >= 1 && s_rtc_value == FLAG_FORCE_UPDATE, "0x06 应写强制升级标志");
    osDelay(150U);
    CHECK_MSG(s_iwdg_calls >= 1 && s_reset_calls == 1, "0x06 应喂狗并复位（wdg=%d reset=%d）",
              s_iwdg_calls, s_reset_calls);
}

/** @brief 0x07 重启：回 status=0 后喂狗复位；从卡板先发内部 0x15 通知（带 delay） */
static void case_wire_restart(void)
{
    TEST_BEGIN("原始字节收发：0x07 重启（status=0/喂狗/复位）");
    s_iwdg_calls  = 0;
    s_reset_calls = 0;
    memset(&s_sys_info, 0, sizeof(s_sys_info));
    cap_reset();
    uint16_t n = wire_build(s_wire, 0x4BU, 0x00004B07U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
#if (BOARD_IAP_CAPS & 0x01U) != 0U
    CHECK_MSG(cap_wait(2, 2500), "0x07 应产生内部 0x15 请求与 0xB407 应答（得到 %d 条）",
              cap_count());
    const uint32_t delay_w[1] = {100U};
    CHECK_MSG(resp_ok(0, 0U, 0x00014C15U, 1U, delay_w), "0x07 应先向内部 485 发 0x15(100ms)");
    int resp_idx = 1;
#else
    CHECK_MSG(cap_wait(1, 2000), "0x07 应回应答");
    int resp_idx = 0;
#endif
    const uint32_t st[1] = {0U};
    CHECK_MSG(resp_ok(resp_idx, 0x4BU, APP_FCTY_RTN_CMD_07, 1U, st), "0x07 应回 status=0");
    osDelay(150U);
    CHECK_MSG(s_iwdg_calls >= 1 && s_reset_calls == 1, "0x07 应喂狗并复位（wdg=%d reset=%d）",
              s_iwdg_calls, s_reset_calls);
}

/** @brief 0x20 触发 TEST：原始帧经任务触发假服务并回空载荷 ACK，不广播 */
static void case_wire_factory_trigger(void)
{
    TEST_BEGIN("原始字节收发：0x20 触发 TEST → 服务被调 + 空载荷 ACK");
    fake_install();
    cap_reset();
    uint16_t n = wire_build(s_wire, 0x51U, 0x00004B20U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x20 无应答");
    CHECK_MSG(resp_ok(0, 0x51U, APP_FCTY_RTN_CMD_20, 0U, NULL), "0x20 应答应为空载荷 ACK");
    CHECK_MSG(s_fake.trigger_calls == 1, "触发服务调用次数=%d", s_fake.trigger_calls);
    capture_t c;
    CHECK(cap_copy(0, &c) && !c.broadcast);
}

/** @brief 0x21/0x22 亮度命令：线上两字/一字载荷解包后交给服务，应答带回实际生效值 */
static void case_wire_factory_brightness(void)
{
    TEST_BEGIN("原始字节收发：0x21 当前亮度 / 0x22 最大亮度（参数解包 + 回执）");
    fake_install();
    const uint32_t req21[2] = {0U, 3U};
    cap_reset();
    uint16_t n = wire_build(s_wire, 0x61U, 0x00004B21U, 2U, req21);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x21 无应答");
    const uint32_t exp21[2] = {0U, 5U};
    CHECK_MSG(resp_ok(0, 0x61U, APP_FCTY_RTN_CMD_21, 2U, exp21), "0x21 应答载荷不符");
    CHECK_MSG(s_fake.brightness_calls == 1 && s_fake.brightness_mode == 0U &&
                  s_fake.brightness_level == 3U,
              "0x21 解包参数不符（mode=%u level=%u）", s_fake.brightness_mode,
              s_fake.brightness_level);

    const uint32_t req22[1] = {4U};
    cap_reset();
    n = wire_build(s_wire, 0x62U, 0x00004B22U, 1U, req22);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x22 无应答");
    const uint32_t exp22[2] = {0U, 4U};
    CHECK_MSG(resp_ok(0, 0x62U, APP_FCTY_RTN_CMD_22, 2U, exp22), "0x22 应答载荷不符");
    CHECK_MSG(s_fake.max_calls == 1 && s_fake.max_level == 4U, "0x22 上限参数不符（%u）",
              s_fake.max_level);
}

/** @brief 0x23 测试模式与 0x24/0x25 程序编码：模式/颜色逐字节解包，10 字节编码按高字节在前还原 */
static void case_wire_factory_mode_and_code(void)
{
    TEST_BEGIN("原始字节收发：0x23 测试模式 / 0x24 写程序编码 / 0x25 读程序编码");
    fake_install();
    const uint32_t req23[2] = {1U, 2U};
    cap_reset();
    uint16_t n = wire_build(s_wire, 0x71U, 0x00004B23U, 2U, req23);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x23 无应答");
    const uint32_t st[1] = {0U};
    CHECK_MSG(resp_ok(0, 0x71U, APP_FCTY_RTN_CMD_23, 1U, st), "0x23 应回 status=0");
    CHECK_MSG(s_fake.mode_calls == 1 && s_fake.test_mode == 1U && s_fake.test_param == 2U,
              "0x23 模式/参数不符（mode=%u param=%u）", s_fake.test_mode, s_fake.test_param);

    /* "9210D09E40"：w0='9''2''1''0'、w1='D''0''9''E'、w2='4''0' + 补位 0 */
    const uint32_t req24[3] = {0x39323130U, 0x44303945U, 0x34300000U};
    cap_reset();
    n = wire_build(s_wire, 0x72U, 0x00004B24U, 3U, req24);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x24 无应答");
    CHECK_MSG(resp_ok(0, 0x72U, APP_FCTY_RTN_CMD_24, 1U, st), "0x24 应回 status=0");
    CHECK_MSG(s_fake.code_calls == 1 && strcmp(s_fake.code, "9210D09E40") == 0,
              "0x24 编码还原不符（得到 '%s'）", s_fake.code);

    memcpy(s_fake.code_read, "9210D09E40", APP_FACTORY_CODE_LEN + 1U);
    const uint32_t exp25[4] = {0U, 0x39323130U, 0x44303945U, 0x34300000U};
    cap_reset();
    n = wire_build(s_wire, 0x73U, 0x00004B25U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "0x25 无应答");
    CHECK_MSG(resp_ok(0, 0x73U, APP_FCTY_RTN_CMD_25, 4U, exp25), "0x25 读取程序编码应答不符");
    CHECK_MSG(s_fake.code_get_calls == 1, "0x25 应调用读取服务一次");
}

/** @brief 工厂命令线上校验失败时回 INVALID 且不触碰服务实现（零副作用） */
static void case_wire_factory_reject_bad_request(void)
{
    TEST_BEGIN("原始字节收发：工厂命令参数越界 → status=3 且零服务副作用");
    fake_install();
    const uint32_t bad_max[1] = {9U};
    cap_reset();
    uint16_t n = wire_build(s_wire, 0x81U, 0x00004B22U, 1U, bad_max);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "越界 0x22 无应答");
    const uint32_t exp[2] = {APP_FACTORY_STATUS_INVALID, 4U};
    CHECK_MSG(resp_ok(0, 0x81U, APP_FCTY_RTN_CMD_22, 2U, exp), "0x22 越界应回 INVALID");
    CHECK_MSG(s_fake.max_calls == 0, "0x22 越界不应调用服务（调用 %d 次）", s_fake.max_calls);

    const uint32_t bad_len[2] = {1U, 2U};
    cap_reset();
    n = wire_build(s_wire, 0x82U, 0x00004B21U, 1U, bad_len);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "坏长度 0x21 无应答");
    CHECK_MSG(s_fake.brightness_calls == 0, "0x21 长度非法不应调用服务");
}

/** @brief 分段到达的半帧必须等待补齐（含 seq=0x5A 造成的连续 0x5A 头），补齐后才处理 */
static void case_wire_fragmented_frame(void)
{
    TEST_BEGIN("原始字节收发：半帧跨多次写入累积（seq=0x5A 不被误判帧头）");
    fake_install();
    const uint32_t seq = 0x5A5A5A5AU;
    const uint32_t req[3] = {0x39323130U, 0x44303945U, 0x34300000U};
    cap_reset();
    uint16_t n = wire_build(s_wire, seq, 0x00004B24U, 3U, req);
    feed_bytes(&s_rs485_ccb, s_wire, 8U);
    CHECK_MSG(cap_quiet(100U), "只收到半帧不应产生应答");
    feed_bytes(&s_rs485_ccb, s_wire + 2U, (uint16_t)(n - 8U));
    CHECK_MSG(cap_wait(1, 2000), "补齐后的帧未被处理");
    const uint32_t st[1] = {0U};
    CHECK_MSG(resp_ok(0, seq, APP_FCTY_RTN_CMD_24, 1U, st), "分片补齐后的应答不符");
    CHECK_MSG(s_fake.code_calls == 1, "分片帧应恰好执行一次命令");
}

/** @brief 一次写入粘着两条完整帧：分发引擎按序拆出两帧、任务逐条处理并各回一帧 */
static void case_wire_coalesced_frames(void)
{
    TEST_BEGIN("原始字节收发：一次写入粘两条帧 → 两条应答按序返回");
    fake_install();
    const uint32_t req[1] = {0x0D000721U};
    uint16_t n1 = wire_build(s_wire, 0x91U, 0x00004B00U, 1U, req);
    uint16_t n2 = wire_build(s_wire_b, 0x92U, 0x00004B00U, 1U, req);
    static uint8_t stream[FCTY_FRAME_MAX_LEN * 8U] __attribute__((aligned(4)));
    memcpy(stream, s_wire, n1);
    memcpy(stream + n1, s_wire_b, n2);
    cap_reset();
    app_ccb_dispatch(&s_rs485_ccb, NULL, stream, (uint16_t)(n1 + n2));
    CHECK_MSG(cap_wait(2, 2000), "粘包两帧未产生两条应答（得到 %d 条）", cap_count());
    const uint32_t exp[4] = {0x0D000721U, 0U, BOARD_IAP_CAPS, BOARD_IAP_HW_ID};
    CHECK_MSG(resp_ok(0, 0x91U, APP_FCTY_RTN_CMD_00, 4U, exp), "粘包第 1 条应答不符");
    CHECK_MSG(resp_ok(1, 0x92U, APP_FCTY_RTN_CMD_00, 4U, exp), "粘包第 2 条应答不符");
    CHECK_MSG(cap_count() == 2, "粘包只应产生两条应答（得到 %d 条）", cap_count());
}

/** @brief 垃圾字节与坏 CRC 帧之后仍能识别出流中的有效帧（探针逐字节重同步的端到端回归） */
static void case_wire_resync_after_garbage(void)
{
    TEST_BEGIN("原始字节收发：垃圾字节 + 坏 CRC 帧后仍能同步到有效帧");
    fake_install();
    const uint32_t req[1] = {0x0D000721U};
    uint16_t bad_n = wire_build(s_wire, 0xAAU, 0x00004B00U, 1U, req);
    s_wire[5] ^= 0x00010000U; /* 破坏 CRC 尾，载荷仍是合法握手魔数 */
    uint16_t ok_n = wire_build(s_wire_b, 0xABU, 0x00004B00U, 1U, req);
    static uint8_t stream[FCTY_FRAME_MAX_LEN * 8U] __attribute__((aligned(4)));
    size_t off = 0;
    stream[off++] = 0x11U;
    stream[off++] = 0x22U;
    memcpy(stream + off, s_wire, bad_n);
    off += bad_n;
    memcpy(stream + off, s_wire_b, ok_n);
    off += ok_n;
    cap_reset();
    app_ccb_dispatch(&s_rs485_ccb, NULL, stream, (uint16_t)off);
    CHECK_MSG(cap_wait(1, 2000), "坏帧后未同步到有效帧");
    const uint32_t exp[4] = {0x0D000721U, 0U, BOARD_IAP_CAPS, BOARD_IAP_HW_ID};
    CHECK_MSG(resp_ok(0, 0xABU, APP_FCTY_RTN_CMD_00, 4U, exp), "重同步后的应答帧不符");
    CHECK_MSG(cap_count() == 1, "垃圾/坏帧不应产生应答（共 %d 条）", cap_count());
}

/** @brief 内部 0x4C 命令：只在 RS485 来源生效并回 0xBC 应答；UDP 伪造与错方向/地址一律静默 */
static void case_wire_internal_direction_gate(void)
{
    TEST_BEGIN("原始字节收发：内部 0x4C 仅 RS485 生效，错方向/地址静默");
    memset(&s_sys_info, 0, sizeof(s_sys_info));
    s_sys_info.app_info.size  = 0x00001000U;
    s_sys_info.app_info.crc32 = 0xDEADBEEFU;
    s_sys_info.update_status  = APP_FLASH_CFG_UPDATED;
    s_screen_master           = false;

    cap_reset();
    uint16_t n = wire_build(s_wire, 0xB1U, 0x00014C10U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_wait(1, 2000), "RS485 内部 0x10 查询无应答");
    const uint32_t exp[4] = {0U, 0x1000U, 0xDEADBEEFU, APP_FLASH_CFG_UPDATED};
    CHECK_MSG(resp_ok(0, 0xB1U, 0x0000BC10U, 4U, exp), "内部 0x10 应答载荷不符");

    cap_reset();
    feed_bytes(&s_udp_ccb, s_wire, n);
    CHECK_MSG(cap_quiet(150U), "UDP 伪造内部 0x4C 命令不应有应答");

    const uint32_t magic[1] = {0x0D000721U};
    cap_reset();
    uint16_t n2 = wire_build(s_wire, 0xB2U, 0x00014B00U, 1U, magic);
    feed_bytes(&s_rs485_ccb, s_wire, n2);
    CHECK_MSG(cap_quiet(150U), "地址非 0 的 0x4B 命令不应有应答");

    cap_reset();
    n = wire_build(s_wire, 0xB3U, 0x00004C10U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK_MSG(cap_quiet(150U), "地址非 1 的 0x4C 命令不应有应答");
}

/** @brief 接收事件监听：升级命令触发一次；工厂控制命令与内部命令不触发（is_control_cmd 贯通） */
static void case_wire_listener_control_filter(void)
{
    TEST_BEGIN("原始字节收发：接收监听对工厂/内部命令过滤");
    const uint32_t req[1] = {0x0D000721U};
    s_listener_calls = 0;
    s_listener_cmd   = 0;
    s_listener_proto[0] = '\0';
    cap_reset();
    uint16_t n = wire_build(s_wire, 0xC1U, 0x00004B00U, 1U, req);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK(cap_wait(1, 2000));
    CHECK_MSG(s_listener_calls == 1 && s_listener_cmd == 0x00004B00U &&
                  strcmp(s_listener_proto, "fcty") == 0,
              "升级 0x00 应触发一次监听（calls=%d cmd=%08X proto=%s）", s_listener_calls,
              (unsigned)s_listener_cmd, s_listener_proto);

    fake_install();
    s_listener_calls = 0;
    cap_reset();
    n = wire_build(s_wire, 0xC2U, 0x00004B20U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK(cap_wait(1, 2000));
    CHECK_MSG(s_listener_calls == 0, "工厂控制命令 0x20 不应触发监听（calls=%d）",
              s_listener_calls);

    s_listener_calls = 0;
    cap_reset();
    n = wire_build(s_wire, 0xC3U, 0x00014C10U, 0U, NULL);
    feed_bytes(&s_rs485_ccb, s_wire, n);
    CHECK(cap_wait(1, 2000));
    CHECK_MSG(s_listener_calls == 0, "内部命令不应触发监听（calls=%d）", s_listener_calls);
}

/* ================================================================
 *  入口
 * ================================================================ */

#define TEST_TIMEOUT_S (20)

static void on_alarm(int sig)
{
    (void)sig;
    static const char msg[] = "\n\033[31m✘ 测试超时（疑似任务死锁/未处理）\033[0m\n";
    ssize_t r = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)r;
    _exit(2);
}

int main(void)
{
    signal(SIGALRM, on_alarm);
    alarm(TEST_TIMEOUT_S);

    printf("\n\033[36mFCTY 协议收发贯通测试\033[0m\n");

    memset(&s_sys_info, 0, sizeof(s_sys_info));
    s_runtime_port = 9528U;
    app_dispatch_init();
    app_dispatch_register_rx_listener(rx_listener);
    _fcty_module_init();

    case_wire_query_handshake();
    case_wire_query_reject_and_resync();
    case_wire_report_ip();
    case_wire_report_status();
    case_wire_upgrade_status_and_silence();
    case_wire_force_ip_stub();
    case_wire_enter_recovery();
    case_wire_restart();
    case_wire_factory_trigger();
    case_wire_factory_brightness();
    case_wire_factory_mode_and_code();
    case_wire_factory_reject_bad_request();
    case_wire_fragmented_frame();
    case_wire_coalesced_frames();
    case_wire_resync_after_garbage();
    case_wire_internal_direction_gate();
    case_wire_listener_control_filter();

    printf("\n通过 %d，失败 %d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
