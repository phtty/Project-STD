/**
 * @file    test_flash_cfg.c
 * @brief   IAP 记录（内部 Flash Sector 1）的 host 单测
 *
 * 为什么需要这个测试：这条记录的两个缺陷都**只有在真机上极难构造的时序下**
 * 才现形 ——
 *
 *   ① 并发写不加锁时，两条任务的"擦除 + 编程整条记录"序列会逐 word 交错，
 *      拼出前几个 word 来自一方、后几个来自另一方的记录，CRC 必然对不上。
 *   ② 编程中途掉电会留下"既非空也非有效"的记录（magic 是第 0 个 word、
 *      config_crc 是最后一个，写一半掉电正好卡在中间）。原先的实现对损坏记录
 *      直接 return 且全工程没有别的修复入口 —— 现场唯一出路是整片重烧。
 *
 * 掉电时序没法在真机上复现，所以在 test/stubs/pl_flash_stub.c 里把内部 Flash
 * 换成了 RAM：擦到一半、写到第 N 个 word 掉电、两线程强制交错都成了可控输入。
 *
 * 被测代码是生产源码本体（Application/Src/Config/app_flash_cfg.c +
 * Device/Storage/dev_flash_int.c），不做任何替换；重定向只通过覆盖 g_flash_cfg_sys_info
 * 与存储实例的 base_addr 完成（见 flash_setup）。
 *
 * 构建与运行见 Makefile 的 test 目标。
 */

#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "app_flash_cfg.h"
#include "dev_flash_int.h"

static_assert(sizeof(app_flash_cfg_sys_info_t) == 52U, "IAP record must be 52 bytes");
static_assert(offsetof(app_flash_cfg_sys_info_t, factory_cfg) == 36U,
              "factory_cfg must start at offset 36");
static_assert(offsetof(app_flash_cfg_sys_info_t, config_crc) == 48U,
              "config_crc must be at offset 48");
static_assert(sizeof(app_flash_cfg_factory_cfg_t) == 12U,
              "factory_cfg field must be 12 bytes");
static_assert(offsetof(app_flash_cfg_factory_cfg_t, program_code) == 0U,
              "factory program_code must be at offset 0 of factory_cfg");
static_assert(offsetof(app_flash_cfg_factory_cfg_t, max_brightness) == 10U,
              "factory max_brightness must be at offset 10");

/* 直接 include 实现 TU：并发用例需要调用文件内 static 的 _flash_cfg_lock_init()。
 * host 上 sw_dev_initcall 不会被执行（initcall_run 只在固件里跑），s_lock 就一直是
 * NULL，各入口的空守卫等于没锁 —— 并发用例会（正确地）报出交错。生产代码不动，
 * 由测试显式补上这一步，与 test_cfg_sched.c 对 app_ldi_cfg.c 的做法一致。
 * 注意 Makefile 里**不能**再列 Application/Src/Config/app_flash_cfg.c，否则符号重定义。 */
#include "../../Application/Src/Config/app_flash_cfg.c"
/* _fcty_cmd_report_ip 是 static，要覆盖它只能把实现 TU 也 include 进来。
   这也把 app_fcty_cmd.c 挂进了"被测源码"——Makefile 里对应加了依赖行，否则改了它
   测试不重编、跑的是旧二进制（同本文件与 app_flash_cfg.c 的关系）。 */
#include "../../Application/Src/FCTY/app_fcty_cmd.c"

/* ---- pl_flash 替身的控制接口（test/stubs/pl_flash_stub.c）---- */
void pl_flash_stub_set_region(uint32_t base, uint32_t len);
void pl_flash_stub_reset(void);
void pl_flash_stub_fail_after(int n);
void pl_flash_stub_expect_words(int n);
void pl_flash_stub_set_yield_every(int n);
int  pl_flash_stub_erase_count(void);
int  pl_flash_stub_program_count(void);
bool pl_flash_stub_interleaved(void);

/* ---- 生产代码依赖、本测试不关心的接口 ----
 *
 * 运行态 IP 做成可设置的全局：_fcty_cmd_report_ip 在"记录无效/本板无记录"时必须
 * 回落运行态，用例要能把两者区分开（默认全 0，不影响其它用例）。 */
static uint8_t s_runtime_ip[4]   = {0, 0, 0, 0};
static uint8_t s_runtime_mask[4] = {0, 0, 0, 0};
static uint8_t s_runtime_gw[4]   = {0, 0, 0, 0};
static uint16_t s_runtime_port   = 9529;

/* _fcty_cmd_report_ip 的抓包：app_ccb_send_to 把响应帧的数据域抄进这里 */
static uint32_t s_resp_words[8];
static int      s_resp_nwords;
static uint32_t s_resp_cmd;

static void set_runtime_ip(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4])
{
    memcpy(s_runtime_ip, ip, 4);
    memcpy(s_runtime_mask, mask, 4);
    memcpy(s_runtime_gw, gw, 4);
}

void pl_net_get_ip(uint8_t ip[4], uint8_t mask[4], uint8_t gw[4])
{
    memcpy(ip, s_runtime_ip, 4);
    memcpy(mask, s_runtime_mask, 4);
    memcpy(gw, s_runtime_gw, 4);
}

/* ---- 上电应用记录网络时调用的 set_ip（就地改"运行态"，与真实现效果一致）---- */
static int s_set_ip_calls;

void pl_net_set_ip(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4])
{
    s_set_ip_calls++;
    set_runtime_ip(ip, mask, gw);
}
uint16_t app_tcp_server_get_port(void) { return s_runtime_port; }

/* ---- app_fcty_cmd.c 的其余依赖（g_fcty_upgrade_cmd_table 被保留时会拉进全部 8 个处理函数）---- */
int32_t app_ccb_send_to(app_ccb_t *ccb, const app_ccb_dst_t *dst, const uint8_t *data, uint16_t len)
{
    (void)ccb;
    (void)dst;
    const app_fcty_frame_t *f = (const app_fcty_frame_t *)data;
    s_resp_cmd                = f->cmd;
    s_resp_nwords             = (int)f->len;
    if (s_resp_nwords > (int)(sizeof(s_resp_words) / sizeof(s_resp_words[0])))
        s_resp_nwords = (int)(sizeof(s_resp_words) / sizeof(s_resp_words[0]));
    for (int i = 0; i < s_resp_nwords; i++) s_resp_words[i] = f->data_crc[i];
    return (int32_t)len;
}
pl_rtc_handle_t pl_rtc_get_handle(void) { return NULL; }
bool pl_rtc_bkup_write(pl_rtc_handle_t h, uint32_t reg, uint32_t value)
{
    (void)h;
    (void)reg;
    (void)value;
    return true;
}
pl_iwdg_handle_t pl_iwdg_get_handle(void) { return NULL; }
static int s_iwdg_refresh_cnt;
static int s_reset_cnt;
void pl_iwdg_refresh(pl_iwdg_handle_t h)
{
    (void)h;
    s_iwdg_refresh_cnt++;
}
void pl_system_reset(void) { s_reset_cnt++; }
void app_fcty_send_internal(uint32_t cmd, uint32_t seq, uint32_t len, const uint32_t *data)
{
    (void)cmd;
    (void)seq;
    (void)len;
    (void)data;
}
bool app_fcty_wait_internal_ack(uint32_t expect_cmd, uint32_t timeout_ms)
{
    (void)expect_cmd;
    (void)timeout_ms;
    return false;
}
void app_fcty_factory_cmd_dispatch(app_ccb_t *ccb, app_fcty_frame_t *frame)
{
    (void)ccb;
    (void)frame;
}
void app_screen_status(app_screen_status_t *out) { memset(out, 0, sizeof(*out)); }

/* ---- 极简断言 ---- */
static int g_failures;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                               \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

/* __VA_OPT__ 让本宏在"不带可变参数"时也能用（C23）。
   直接写 __VA_ARGS__ 的话，只给条件与格式串的调用会展开成 printf(..., ) —— 编译不过，
   而"只有一句结论、没有附加数值"恰恰是最常见的用法。 */
#define CHECK_MSG(cond, fmt, ...)                                                                  \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  FAIL %s:%d: " fmt "\n", __FILE__, __LINE__ __VA_OPT__(, ) __VA_ARGS__);     \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

/* ---- 假记录区 ----
 *
 * **必须落在 32 位可寻址区内**：dev_flash_int_t.base_addr 是 uint32_t，而 _read 是
 * `memcpy(buf, (void *)(self->base_addr + addr), len)` —— 在 64 位宿主机上，
 * 把普通指针塞进 uint32_t 会被截断，读到的是一块无关内存，测试会以"数据不对"
 * 的形式静默失败而不是报错。MAP_32BIT 拿到的地址 < 2^32，截断可逆。
 *
 * 代价：MAP_32BIT 是 Linux/x86-64 专有。换平台时这里会编译/运行失败，属可接受的
 * 失败方式（比静默读到错内存好）。生产代码的 uint32_t 在 32 位目标上是正确的，
 * 不要为了 host 测试把它改成 uintptr_t。 */
#define FAKE_SECTOR_SIZE 4096

static uint8_t *g_flash;

#define REC ((app_flash_cfg_sys_info_t *)(uintptr_t)(uint32_t)(uintptr_t)g_flash)

/** @brief 把记录区重定向到 RAM，并把存储实例指向同一块
 *
 *  生产代码里两者都是 0x08004000 —— g_flash_cfg_sys_info 走内存映射读、dev_flash_int 走
 *  base_addr 读，改完 ip 之后两条路径必须落到同一块内存，否则测试自欺。 */
static void flash_setup(void)
{
    if (!g_flash) {
        void *p = mmap(NULL, FAKE_SECTOR_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
        if (p == MAP_FAILED) {
            printf("mmap(MAP_32BIT) 失败 —— 本测试需要 32 位可寻址的假 Flash\n");
            exit(2);
        }
        g_flash = p;
    }
    memset(g_flash, 0xFF, FAKE_SECTOR_SIZE);

    uint32_t base = (uint32_t)(uintptr_t)g_flash; /* MAP_32BIT 保证不截断 */

    dev_flash_int_t *st = (dev_flash_int_t *)app_flash_cfg_get_storage();
    st->base_addr       = base;
    st->base.ops          = &g_flash_int_ops;

    g_flash_cfg_sys_info = (app_flash_cfg_sys_info_t *)(uintptr_t)base;

    pl_flash_stub_set_region(base, FAKE_SECTOR_SIZE);
    pl_flash_stub_reset();

    /* 补上固件里由 sw_dev_initcall 做的那一步（幂等） */
    if (!s_lock) _flash_cfg_lock_init();
    /* 一次完整写序列 = 记录的 word 数，交错检测据此判断序列边界 */
    pl_flash_stub_expect_words((int)(sizeof(app_flash_cfg_sys_info_t) / 4));
}

static const uint8_t IP_A[4]    = {10, 0, 0, 1};
static const uint8_t IP_B[4]    = {10, 0, 0, 2};
static const uint8_t MASK[4]    = {255, 255, 255, 0};
static const uint8_t GW[4]      = {10, 0, 0, 254};
#define PORT 9529

/* ================================================================
 *  _fcty_cmd_report_ip 的装置
 *
 *  这条路径此前没有守卫，也一直没有 host 用例 —— 它在直烧板上裸读固件映像，
 *  现场表现是"搜索时 IAP 广播的地址是一团乱码"。下面统一走真实处理函数、
 *  从抓到的响应帧里解出网络参数，断言"记录无效/无记录时绝不回传裸 Flash"。
 * ================================================================ */

/** @brief 调用真实的 _fcty_cmd_report_ip（cmd 0x01），响应被 app_ccb_send_to 抓进 s_resp_* */
static void report_ip(void)
{
    s_resp_cmd    = 0;
    s_resp_nwords = 0;
    app_fcty_frame_t req = {0};
    req.seq = 0x55AA;
    _fcty_cmd_report_ip(NULL, &req);
}

/** @brief 断言上一帧报告回传的正是给定的 ip/mask/gw/port */
static void expect_report(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4],
                          uint32_t port)
{
    uint32_t w0 = ((uint32_t)ip[0] << 24) | ((uint32_t)ip[1] << 16) | ((uint32_t)ip[2] << 8) | ip[3];
    uint32_t w1 = ((uint32_t)mask[0] << 24) | ((uint32_t)mask[1] << 16) | ((uint32_t)mask[2] << 8) | mask[3];
    uint32_t w2 = ((uint32_t)gw[0] << 24) | ((uint32_t)gw[1] << 16) | ((uint32_t)gw[2] << 8) | gw[3];

    CHECK_MSG(s_resp_cmd == APP_FCTY_RTN_CMD_01, "回包命令码应为 0x01，实际 0x%X", (unsigned)s_resp_cmd);
    CHECK_MSG(s_resp_nwords == 4, "报告 IP 应回 4 个字，实际 %d", s_resp_nwords);
    CHECK_MSG(s_resp_words[0] == w0, "IP 不符：回包 0x%08X 期望 0x%08X", (unsigned)s_resp_words[0],
              (unsigned)w0);
    CHECK_MSG(s_resp_words[1] == w1, "mask 不符：回包 0x%08X 期望 0x%08X",
              (unsigned)s_resp_words[1], (unsigned)w1);
    CHECK_MSG(s_resp_words[2] == w2, "gw 不符：回包 0x%08X 期望 0x%08X", (unsigned)s_resp_words[2],
              (unsigned)w2);
    CHECK_MSG(s_resp_words[3] == port, "port 不符：回包 %u 期望 %u", (unsigned)s_resp_words[3],
              (unsigned)port);
}

/**
 * @brief 0x07 重启：main app 必须也能重启
 *
 * 旧实现写死 `status = 2`（"状态不允许"），main app 下这条命令完全不可用；
 * 现场要远程重启只能断电。现在要求：回 status=0、刷新看门狗、真的复位。
 * 从卡是否在线不影响本卡复位（从卡只做尽力通知），这条在双卡板上同样成立。
 */
static void case_restart_command(void)
{
    s_resp_cmd    = 0;
    s_resp_nwords = 0;
    s_reset_cnt   = 0;
    s_iwdg_refresh_cnt = 0;

    CHECK_MSG(g_fcty_upgrade_cmd_table[0x07] == _fcty_cmd_restart, "命令表 0x07 未指向 _fcty_cmd_restart");

    app_fcty_frame_t req = {0};
    req.seq             = 0x77;
    _fcty_cmd_restart(NULL, &req);

    CHECK_MSG(s_resp_cmd == APP_FCTY_RTN_CMD_07, "回包命令码应为 0x07，实际 0x%X",
              (unsigned)s_resp_cmd);
    CHECK_MSG(s_resp_nwords == 1 && s_resp_words[0] == 0U,
              "main app 重启应回 status=0，实际 len=%d status=%u", s_resp_nwords,
              (unsigned)s_resp_words[0]);
    CHECK_MSG(s_reset_cnt == 1, "0x07 必须真的复位（reset=%d）", s_reset_cnt);
    CHECK_MSG(s_iwdg_refresh_cnt >= 1, "复位前应刷新看门狗（%d 次）", s_iwdg_refresh_cnt);
}

/* ================================================================
 *  看门狗（范式同 test_dispatch.c）
 *
 *  本套件有两条会**无限等**的路径：
 *    · 并发用例的 pthread_join：互斥量一旦没生效，两个写线程可以互相把对方钉住；
 *    · 其余用例本身是同步的，但覆盖的是 flash 驱动，挂死同样是"回归以挂死出现"。
 *  用 SIGALRM 把挂死转成明确的失败退出（exit 2），CI 里才能区分"失败"与"卡住"。
 * ================================================================ */

#define TEST_TIMEOUT_S (20)

static void on_alarm(int sig)
{
    (void)sig;
    static const char msg[] = "\n\033[31m✘ 测试超时（疑似死锁：并发写线程未完成）\033[0m\n";
    ssize_t r = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)r;
    _exit(2);
}

/* ================================================================
 *  分板：本板有没有 IAP 记录区
 *
 *  **下面那一整套用例只对"带 bootloader、Sector 1 是记录区"的板成立。**
 *  直烧板（BOARD_HAS_IAP_RECORD 0）的 0x08004000 落在固件映像内部，app_flash_cfg.c
 *  的擦/写两个最底层原语被整体短路，所有建立在"能擦能写"之上的用例在这块板上
 *  没有意义 —— 强行跑只会得到一片假失败。
 *
 *  本板真正要守的是**短路本身**：没有它，启动对账会判定"记录无效"→ 擦 Sector 1
 *  → 擦掉的正是正在执行的代码 → 每次上电必崩（上机 HardFault 过，见提交 8b39f37）。
 *
 *  这段 #if 一定要有：本套件按板级头分层的包含路径分板编译（-I $(BOARD_DIR)/&lt;层&gt;/Inc），少了它
 *  `make test BOARD=&lt;直烧板&gt;` 会红一片，而被当成"测试挂了"而不是"这套不适用"。
 * ================================================================ */

#if !BOARD_HAS_IAP_RECORD

/** @brief 直烧板的短路守卫：擦/写原语必须整体不碰 Flash，两个公开入口也要报错
 *
 *  没有短路时启动对账会擦掉正在执行的代码（Sector 1 落在固件映像内）——
 *  上机 HardFault 过一次，这里把它钉死。 */
static void case_write_path_is_short_circuited(void)
{
    flash_setup();

    /* 记录区里先塞一份**看起来完全有效**的记录：这样若短路失效，
       update_net_cfg 会认为"有效但内容不同"进而真的去擦写 —— 能被下面数出来。 */
    app_flash_cfg_sys_info_t good;
    memset(&good, 0, sizeof(good));
    good.magic      = APP_FLASH_CFG_MAGIC;
    good.update_status = APP_FLASH_CFG_UPDATED;
    good.config_crc = _flash_cfg_crc(&good);
    memcpy((void *)g_flash_cfg_sys_info, &good, sizeof(good));

    pl_flash_stub_reset();

    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);

    CHECK_MSG(pl_flash_stub_erase_count() == 0, "本板无记录区，却擦了 %d 次",
              pl_flash_stub_erase_count());
    CHECK_MSG(pl_flash_stub_program_count() == 0, "本板无记录区，却编程了 %d 次",
              pl_flash_stub_program_count());

    /* 记录内容必须原封不动 —— 短路是"什么都不做"，不是"写一份新的" */
    CHECK_MSG(memcmp((void *)g_flash_cfg_sys_info, &good, sizeof(good)) == 0, "短路径居然改动了记录区内容");

    /* 两个公开入口同样要报错而不是假装成功 */
    CHECK(0 != app_flash_cfg_erase_config());
    CHECK(0 != app_flash_cfg_write_config(&good));
    CHECK_MSG(pl_flash_stub_erase_count() == 0 && pl_flash_stub_program_count() == 0,
              "公开入口绕过了短路");
}

/* ================================================================
 *  报告 IP：本板无记录区 → 绝不回传裸 Flash（那团"乱码"的直源）
 *
 *  0x08004000 在本板上落在固件映像内部。这里把假记录区铺成一段可识别字节来
 *  模拟"代码字节"，若报告路径裸读它，回包就会是 0x5A5A5A5A。
 *  反向验证：把 _fcty_cmd_report_ip 改回裸读 ADDR_CONFIG_SECTOR，本用例立刻变红。
 * ================================================================ */
/** @brief 直烧板报告 IP 必须回落运行态：0x08004000 在固件映像内部，裸读会回传代码字节
 *
 *  现场症状："搜索时 IAP 广播的地址是一团乱码"。假记录区铺成 0x5A 来模拟代码字节。 */
static void case_report_ip_falls_back_to_runtime(void)
{
    flash_setup();

    /* 模拟固件映像：整块填 0x5A（既不是有效记录，也不是 0xFF 空记录） */
    memset(g_flash, 0x5A, FAKE_SECTOR_SIZE);

    const uint8_t RT[4] = {10, 20, 30, 40};
    set_runtime_ip(RT, MASK, GW);
    s_runtime_port = 7777;

    report_ip();

    /* 必须回落运行态 */
    expect_report(RT, MASK, GW, 7777);
    /* 且绝不能是裸 Flash 的字节 */
    CHECK_MSG(s_resp_words[0] != 0x5A5A5A5AU, "报告 IP 回传了裸 Flash 里的字节（0x5A5A5A5A）");
    CHECK_MSG(s_resp_words[3] != 0x5A5A5A5AU, "报告 port 回传了裸 Flash 里的字节");
}

int main(void)
{
    signal(SIGALRM, on_alarm);
    alarm(TEST_TIMEOUT_S);

    printf("\n\033[33m⚠ 本板 BOARD_HAS_IAP_RECORD = 0（直烧板），"
           "记录读写用例不适用，只跑短路守卫\033[0m\n\n");

    int before = g_failures;
    printf("▶ 本板无记录区：擦/写一律不碰 Flash\n");
    case_write_path_is_short_circuited();
    printf("  %s（本用例失败 %d）\n", g_failures == before ? "通过" : "**失败**",
           g_failures - before);

    before = g_failures;
    printf("▶ 本板无记录区：报告 IP 回落运行态、不回传裸 Flash\n");
    case_report_ip_falls_back_to_runtime();
    printf("  %s（本用例失败 %d）\n", g_failures == before ? "通过" : "**失败**",
           g_failures - before);

    before = g_failures;
    printf("▶ 0x07 重启：main app 也必须真的复位\n");
    case_restart_command();
    printf("  %s（本用例失败 %d）\n", g_failures == before ? "通过" : "**失败**",
           g_failures - before);

    printf("\n用例 3 个，失败 %d 个\n", g_failures);
    return g_failures ? 1 : 0;
}

#else /* BOARD_HAS_IAP_RECORD */

/* ================================================================
 *  ① 空记录 → 播种有效骨架
 * ================================================================ */

/** @brief 空记录 → 播种有效骨架：首次写入必须把 magic/update_status/CRC 一次建成完整记录 */
static void case_empty_is_seeded(void)
{
    flash_setup();

    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);

    CHECK(REC->magic == APP_FLASH_CFG_MAGIC);
    CHECK(REC->update_status == APP_FLASH_CFG_UPDATED);
    CHECK(app_flash_cfg_is_config_valid(REC));
    CHECK(memcmp(REC->net_cfg.ip, IP_A, 4) == 0);
    CHECK(REC->net_cfg.port == PORT);
    CHECK(pl_flash_stub_erase_count() == 1);
    CHECK(memcmp(REC->factory_cfg.program_code, APP_FLASH_CFG_FACTORY_CODE_DEFAULT,
                 APP_FLASH_CFG_FACTORY_CODE_LEN) == 0);
    CHECK(REC->factory_cfg.max_brightness == APP_FLASH_CFG_FACTORY_MAX_BRIGHTNESS_DEFAULT);
    CHECK(REC->factory_cfg.reserved == 0U);
    CHECK(REC->role == APP_FLASH_CFG_ROLE_MASTER);
}

/* ================================================================
 *  ② 编程中途掉电 → 损坏 → 下次写入自动修复   ← 核心用例
 *
 *  反向验证：把 update_net_cfg 的损坏分支改回 `return`，本用例立刻变红
 *  （第二次写入会静默跳过，记录永远停在损坏态）。
 * ================================================================ */

/** @brief 编程中途掉电 → 记录损坏 → 下次写入必须自动修复（**核心用例**）
 *
 *  原先对损坏记录直接 return 且全工程没有别的修复入口 —— 现场唯一出路是整片重烧。
 *  反向验证：把 update_net_cfg 的损坏分支改回 `return`，本用例立刻变红。 */
static void case_power_loss_leaves_corrupt_and_is_repaired(void)
{
    flash_setup();

    /* 先有一条有效记录 */
    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);
    CHECK(app_flash_cfg_is_config_valid(REC));

    /* 再改一次 IP，但擦除完成后只写进第 0 个 word 就掉电 */
    pl_flash_stub_fail_after(1);
    app_flash_cfg_update_net_cfg(IP_B, MASK, GW, PORT);

    /* 中间态必须真的是"既非空也非有效" —— 否则这个测试没测到点子上 */
    CHECK_MSG(!app_flash_cfg_is_config_empty(REC), "掉电后记录被当成了空记录，本用例失去意义");
    CHECK_MSG(!app_flash_cfg_is_config_valid(REC), "掉电后记录居然还是有效的？");
    printf("       掉电中间态：magic=0x%08X config_crc=0x%08X（既非空也非有效）\n",
           (unsigned)REC->magic, (unsigned)REC->config_crc);

    /* 恢复供电，上位机重下发 / 上电对账再写一次 */
    pl_flash_stub_fail_after(-1);
    app_flash_cfg_update_net_cfg(IP_B, MASK, GW, PORT);

    CHECK(app_flash_cfg_is_config_valid(REC));
    CHECK(memcmp(REC->net_cfg.ip, IP_B, 4) == 0);
    CHECK(REC->magic == APP_FLASH_CFG_MAGIC);
    CHECK(REC->update_status == APP_FLASH_CFG_UPDATED);
}

/* ================================================================
 *  ③ 内容未变 → 不擦写（内部 Flash 擦除会硬停总线）
 * ================================================================ */

/** @brief 内容未变不擦写：内部 Flash 擦除会硬停总线，重复下发同一份配置必须零擦写 */
static void case_unchanged_skips_erase(void)
{
    flash_setup();

    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);
    int e1 = pl_flash_stub_erase_count();
    int p1 = pl_flash_stub_program_count();

    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT); /* 一模一样 */

    CHECK(pl_flash_stub_erase_count() == e1);
    CHECK(pl_flash_stub_program_count() == p1);

    /* 但换一个值就必须写 */
    app_flash_cfg_update_net_cfg(IP_B, MASK, GW, PORT);
    CHECK(pl_flash_stub_erase_count() == e1 + 1);
}

/* ================================================================
 *  ④ 损坏记录不被去重短路
 *
 *  若把去重判定写在损坏判定之前，net_cfg 恰好一致时就会直接返回 ——
 *  记录永远修不好，且没有任何报错。
 * ================================================================ */

/** @brief 损坏记录不被去重短路：去重判定若排在损坏判定之前，记录永远修不好且无报错 */
static void case_corrupt_is_not_deduped(void)
{
    flash_setup();

    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);
    CHECK(app_flash_cfg_is_config_valid(REC));

    /* 只把 magic 抹掉模拟损坏，net_cfg 保持原样 */
    REC->magic = 0xFFFFFFFF;
    CHECK(!app_flash_cfg_is_config_valid(REC));

    int e1 = pl_flash_stub_erase_count();

    /* 传入的 net_cfg 与记录里现有的完全一致 */
    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);

    CHECK_MSG(pl_flash_stub_erase_count() == e1 + 1, "损坏记录被去重短路了，没有重写");
    CHECK(app_flash_cfg_is_config_valid(REC));
    CHECK(REC->magic == APP_FLASH_CFG_MAGIC);
}

/* ================================================================
 *  ⑤ CRC32 覆盖范围
 *
 *  _flash_cfg_crc 的覆盖范围（整条记录除去 config_crc 自身）原先在本文件里
 *  写了三遍，收成一处时最容易犯的错就是范围写窄。改动任何一个被覆盖的字段
 *  都必须让校验失败。
 * ================================================================ */

#define CHECK_FIELD_COVERED(name, stmt)                                                            \
    do {                                                                                           \
        flash_setup();                                                                             \
        app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);                                        \
        CHECK(app_flash_cfg_is_config_valid(REC));                                                 \
        stmt;                                                                                      \
        CHECK_MSG(!app_flash_cfg_is_config_valid(REC),                                             \
                  "改动 %s 后校验仍通过 —— CRC 覆盖范围漏了该字段", name);                         \
    } while (0)

/** @brief CRC32 覆盖整条记录（除去 config_crc 自身）：漏掉任一字段都会让"改了却不报错" */
static void case_crc_covers_every_field(void)
{
    CHECK_FIELD_COVERED("update_status",    REC->update_status = APP_FLASH_CFG_FAILED);
    CHECK_FIELD_COVERED("app_info.size", REC->app_info.size ^= 1U);
    CHECK_FIELD_COVERED("app_info.crc32", REC->app_info.crc32 ^= 1U);
    CHECK_FIELD_COVERED("role",          REC->role ^= 1U);
    CHECK_FIELD_COVERED("net_cfg.ip",    REC->net_cfg.ip[0] ^= 1U);
    CHECK_FIELD_COVERED("net_cfg.mask",  REC->net_cfg.mask[0] ^= 1U);
    CHECK_FIELD_COVERED("net_cfg.gw",    REC->net_cfg.gw[0] ^= 1U);
    CHECK_FIELD_COVERED("net_cfg.port",  REC->net_cfg.port ^= 1U);
    CHECK_FIELD_COVERED("factory_cfg.program_code", REC->factory_cfg.program_code[0] ^= 1U);
    CHECK_FIELD_COVERED("factory_cfg.max_brightness", REC->factory_cfg.max_brightness ^= 1U);
    CHECK_FIELD_COVERED("factory_cfg.reserved", REC->factory_cfg.reserved ^= 1U);
}

/* ================================================================
 *  ⑥ 并发写不出现"擦除打断未完成的编程序列"
 *
 *  反向验证：去掉 app_flash_cfg.c 里的 s_lock，本用例应立刻变红 ——
 *  桩每编程一个 word 就让出一次 CPU，两个线程必然交错。
 * ================================================================ */

#define CONCURRENT_WRITES 40

static pthread_barrier_t g_barrier;

static void *writer_thread(void *arg)
{
    const uint8_t *ip = (const uint8_t *)arg;
    pthread_barrier_wait(&g_barrier);
    for (int i = 0; i < CONCURRENT_WRITES; i++)
        app_flash_cfg_update_net_cfg(ip, MASK, GW, PORT);
    return NULL;
}

/** @brief 并发写必须串行：缺锁时两个"擦除 + 编程整条记录"会逐 word 交错，拼出 CRC 必坏的记录
 *
 *  反向验证：去掉 app_flash_cfg.c 的 s_lock，本用例立刻变红（桩每个 word 让出一次 CPU）。 */
static void case_concurrent_writes_are_serialized(void)
{
    flash_setup();
    pl_flash_stub_set_yield_every(1); /* 每个 word 都让出 → 不加锁必交错 */

    pthread_barrier_init(&g_barrier, NULL, 3);
    pthread_t ta, tb;
    int       ra = pthread_create(&ta, NULL, writer_thread, (void *)IP_A);
    int       rb = pthread_create(&tb, NULL, writer_thread, (void *)IP_B);
    CHECK_MSG(ra == 0, "writer_thread（IP_A）创建失败：pthread_create 返回 %d", ra);
    CHECK_MSG(rb == 0, "writer_thread（IP_B）创建失败：pthread_create 返回 %d", rb);

    if (ra == 0 && rb == 0) {
        pthread_barrier_wait(&g_barrier); /* 两个线程同时起跑 */
        pthread_join(ta, NULL);
        pthread_join(tb, NULL);
        pthread_barrier_destroy(&g_barrier);
    } else {
        /* 只 join 创建成功的线程：对失败的 pthread_t 调 join 是未定义行为。
           此时 barrier 少一个到达者，存活线程会停在 barrier 上 —— 不 join 它会让
           它继续并发写（下面几条断言失去确定性），join 它会由 SIGALRM 看门狗
           以 _exit(2) 收尾；失败已由上面两条 CHECK 记录，这里选"行为确定"。 */
        if (ra == 0) pthread_join(ta, NULL);
        if (rb == 0) pthread_join(tb, NULL);
    }

    CHECK_MSG(!pl_flash_stub_interleaved(),
              "观察到 %d 次擦除、%d 次编程：有擦除打断未完成的编程序列",
              pl_flash_stub_erase_count(), pl_flash_stub_program_count());
    CHECK(app_flash_cfg_is_config_valid(REC));
    CHECK(pl_flash_stub_erase_count() >= 1);
}


/* ================================================================
 *  ⑦ magic 检查：CRC 自洽但 magic 不是本协议 —— 必须判为无效
 *
 *  变异测试暴露的缺口：把 is_config_valid 的 magic 检查整个删掉，全套用例仍全绿
 *  （CRC 的覆盖范围包含 magic，"CRC 对"近乎蕴含"magic 对"）。
 *  但 magic 检查不是为了兜 CRC —— 它是为了挡住**别的格式写进来的记录**：
 *  布局碰巧自洽、CRC 也算得对，只是不属于本协议。这里显式构造一条。
 * ================================================================ */

/** @brief 异格式 magic（CRC 自洽）被拒：layout 碰巧自洽但不属于本协议的记录不能认
 *
 *  CRC 对近乎蕴含 magic 对，但 magic 检查的作用是挡住"别的格式写进来的记录"
 *  （变异测试暴露：删掉 magic 检查全套仍全绿，故显式构造一条）。 */
static void case_foreign_magic_is_rejected(void)
{
    flash_setup();
    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);

    /* 改成"别的格式"的 magic，并把 CRC 重算成自洽的 */
    REC->magic       = 0xDEADBEEF;
    REC->config_crc  = _flash_cfg_crc(REC); /* 测试 include 了实现 TU，可用 static 函数 */

    CHECK_MSG(!app_flash_cfg_is_config_valid(REC), "CRC 自洽但 magic 不对，仍被判为有效");
}

/* ================================================================
 *  ⑧ 写失败必须上报（dev_flash_int._write 的返回值传递）
 *
 *  变异测试暴露的缺口：把 _write 里 `r = -1` 去掉（回到"丢弃编程返回值"的旧写法），
 *  全套用例仍全绿。而调用方正是靠这个返回值判定"配置没落盘"。
 * ================================================================ */

/** @brief 写失败必须上报：调用方靠这个返回值判定"配置没落盘"，丢弃它等于静默丢配置 */
static void case_write_failure_is_reported(void)
{
    flash_setup();

    pl_flash_stub_fail_after(0); /* 从下一次编程起全部失败 */
    app_flash_cfg_sys_info_t info;
    memset(&info, 0, sizeof info);
    info.magic = APP_FLASH_CFG_MAGIC;

    int32_t r = app_flash_cfg_write_config(&info);
    CHECK_MSG(r != 0, "编程全部失败，写接口却报了成功（返回 %d）", (int)r);

    pl_flash_stub_fail_after(-1);
    CHECK_MSG(app_flash_cfg_write_config(&info) == 0, "正常情况下的写应该返回 0");
}

/* ================================================================
 *  ⑨ dev_storage_ops 的"0 = 成功"约定
 *
 *  变异测试暴露的缺口：把 _read 的 `return 0` 改成 `return len`（返回字节数），
 *  全套用例仍全绿。约定不钉住的话，下次有人按"返回字节数"理解就会出问题。
 * ================================================================ */

/** @brief dev_storage 的"0 = 成功"约定：改成返回字节数会让所有 `!= 0` 判定当场反转 */
static void case_storage_returns_zero_on_success(void)
{
    flash_setup();
    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);

    dev_storage_t *st = app_flash_cfg_get_storage();

    uint8_t buf[16];
    CHECK_MSG(dev_storage_read(st, 0, buf, sizeof buf) == 0, "读成功应返回 0（不返回字节数）");
    CHECK(memcmp(buf, REC, sizeof buf) == 0);

    /* 未擦除就写入"需要把 0 位写回 1"的内容 —— NOR 下必须失败。
       原样写回则不算失败：不需要改变任何位，是合法的空操作。 */
    buf[0] = 0xFF;
    CHECK_MSG(dev_storage_write(st, 0, buf, sizeof buf) != 0,
              "NOR 上把 0 位写回 1 应该失败，写接口却报了成功");
}

/* ================================================================
 *  ⑩ 跨模块访问器 app_flash_cfg_get_net_cfg()（§4.7）
 *
 *  §4.7 要求 LDI 不再直接解引用 IAP 的 g_flash_cfg_sys_info，改走此访问器。
 *  这里钉住两端契约：无效记录返回 false 且**不写 out**（否则调用方会把残留值
 *  当成配置用）；有效记录返回 true 且 ip/mask/gw/port 与写入记录逐字节一致。
 * ================================================================ */

/** @brief 跨模块访问器 app_flash_cfg_get_net_cfg()（§4.7）：无效记录返回 false **且不写 out**
 *
 *  调用方会把 out 里的残留值当配置用 —— 所以"不写"与"返回 false"必须同时成立。 */
static void case_net_cfg_accessor_contract(void)
{
    flash_setup();

    /* ① 空记录（0xFF）→ 无效：返回 false，out 必须原封不动 */
    app_flash_cfg_net_cfg_t out;
    memset(&out, 0xA5, sizeof out); /* 哨兵：被写就能看出来 */
    app_flash_cfg_net_cfg_t sentinel = out;

    CHECK_MSG(!app_flash_cfg_get_net_cfg(&out), "空记录却返回了 true");
    CHECK_MSG(memcmp(&out, &sentinel, sizeof out) == 0, "记录无效时访问器改写了 out");

    /* ② 有效记录 → 返回 true，四字段与写入记录一致 */
    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);
    CHECK(app_flash_cfg_is_config_valid(REC));

    memset(&out, 0xA5, sizeof out);
    CHECK_MSG(app_flash_cfg_get_net_cfg(&out), "有效记录却返回了 false");
    CHECK(memcmp(out.ip, IP_A, 4) == 0);
    CHECK(memcmp(out.mask, MASK, 4) == 0);
    CHECK(memcmp(out.gw, GW, 4) == 0);
    CHECK_MSG(out.port == PORT, "port 不一致：%u != %u", (unsigned)out.port, (unsigned)PORT);
}

/* ================================================================
 *  跨模块访问器 / 更新器：内部 Flash 记录里的工厂配置
 * ================================================================ */

/** @brief 工厂配置访问器空记录契约 + 默认字段：无效记录返回 false 且不写 out */
static void case_factory_cfg_accessor_contract(void)
{
    flash_setup();

    app_flash_cfg_factory_cfg_t out;
    memset(&out, 0xA5, sizeof(out));
    const app_flash_cfg_factory_cfg_t sentinel = out;
    CHECK_MSG(!app_flash_cfg_get_factory_cfg(&out), "空记录却返回了 true");
    CHECK_MSG(memcmp(&out, &sentinel, sizeof(out)) == 0, "记录无效时访问器改写了 out");
    CHECK_MSG(!app_flash_cfg_get_factory_cfg(NULL), "NULL 输出参数应安全返回 false");

    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);
    CHECK(app_flash_cfg_is_config_valid(REC));

    memset(&out, 0xA5, sizeof(out));
    CHECK_MSG(app_flash_cfg_get_factory_cfg(&out), "有效记录却返回了 false");
    CHECK(memcmp(out.program_code, APP_FLASH_CFG_FACTORY_CODE_DEFAULT,
                 APP_FLASH_CFG_FACTORY_CODE_LEN) == 0);
    CHECK(out.max_brightness == APP_FLASH_CFG_FACTORY_MAX_BRIGHTNESS_DEFAULT);
    CHECK(out.reserved == 0U);
}

/** @brief 更新工厂配置：保留 IAP 其他字段、去重、保留位归零、非法/失败不改记录 */
static void case_factory_cfg_update_preserves_other_fields(void)
{
    flash_setup();

    app_flash_cfg_sys_info_t base = {0};
    base.magic                     = APP_FLASH_CFG_MAGIC;
    base.update_status             = APP_FLASH_CFG_UPDATING;
    base.app_info.size             = 0x1234U;
    base.app_info.crc32            = 0x5678U;
    memcpy(base.net_cfg.ip, IP_A, 4);
    memcpy(base.net_cfg.mask, MASK, 4);
    memcpy(base.net_cfg.gw, GW, 4);
    base.net_cfg.port = PORT;
    base.role         = APP_FLASH_CFG_ROLE_SLAVE;
    memcpy(base.factory_cfg.program_code, "ABCDEFGHIJ", APP_FLASH_CFG_FACTORY_CODE_LEN);
    base.factory_cfg.max_brightness = 6U;
    base.factory_cfg.reserved       = 0U;
    app_flash_cfg_edit_config(&base);
    CHECK(app_flash_cfg_is_config_valid(REC));

    app_flash_cfg_factory_cfg_t want;
    memset(&want, 0, sizeof(want));
    memcpy(want.program_code, "9210D09E40", APP_FLASH_CFG_FACTORY_CODE_LEN);
    want.max_brightness = 5U;
    want.reserved       = 0xABU; /* 调用方脏保留位应被归零 */

    const int e0 = pl_flash_stub_erase_count();
    CHECK_MSG(app_flash_cfg_update_factory_cfg(&want), "合法工厂配置更新应成功");
    CHECK_MSG(pl_flash_stub_erase_count() == e0 + 1, "更新工厂配置应擦写一次");
    CHECK(app_flash_cfg_is_config_valid(REC));
    CHECK(memcmp(REC->factory_cfg.program_code, "9210D09E40", APP_FLASH_CFG_FACTORY_CODE_LEN) == 0);
    CHECK(REC->factory_cfg.max_brightness == 5U);
    CHECK_MSG(REC->factory_cfg.reserved == 0U, "保留位应归一为 0，实际 0x%02X",
              (unsigned)REC->factory_cfg.reserved);

    /* 其他字段原样保留 */
    CHECK(REC->update_status == APP_FLASH_CFG_UPDATING);
    CHECK(REC->app_info.size == 0x1234U && REC->app_info.crc32 == 0x5678U);
    CHECK(memcmp(REC->net_cfg.ip, IP_A, 4) == 0 && REC->net_cfg.port == PORT);
    CHECK(REC->role == APP_FLASH_CFG_ROLE_SLAVE);

    /* 内容相同 → 去重不擦写 */
    want.reserved = 0U;
    const int e1  = pl_flash_stub_erase_count();
    CHECK(app_flash_cfg_update_factory_cfg(&want));
    CHECK_MSG(pl_flash_stub_erase_count() == e1, "相同工厂配置不应重复擦写");

    /* 参数非法 → false 且零擦写 */
    app_flash_cfg_factory_cfg_t bad = want;
    bad.max_brightness = 8U;
    CHECK(!app_flash_cfg_update_factory_cfg(&bad));
    bad = want;
    bad.program_code[0] = 0x20U;
    CHECK(!app_flash_cfg_update_factory_cfg(&bad));
    bad = want;
    bad.program_code[APP_FLASH_CFG_FACTORY_CODE_LEN - 1U] = 0x7FU;
    CHECK(!app_flash_cfg_update_factory_cfg(&bad));
    CHECK(!app_flash_cfg_update_factory_cfg(NULL));
    CHECK_MSG(pl_flash_stub_erase_count() == e1, "非法工厂配置不得触发擦写");
    CHECK(memcmp(REC->factory_cfg.program_code, "9210D09E40", APP_FLASH_CFG_FACTORY_CODE_LEN) == 0);

    /* 落盘失败必须上报且值不变（记录区仍保留旧值） */
    pl_flash_stub_fail_after(0);
    bad = want;
    bad.max_brightness = 2U;
    CHECK_MSG(!app_flash_cfg_update_factory_cfg(&bad), "擦写失败应返回 false");
    pl_flash_stub_fail_after(-1);
}

/** @brief 空记录更新工厂配置：先播种有效骨架，再写入请求的编码/最大亮度 */
static void case_factory_cfg_rebuilds_empty_record(void)
{
    flash_setup();

    app_flash_cfg_factory_cfg_t want;
    memset(&want, 0, sizeof(want));
    memcpy(want.program_code, "9210D09E40", APP_FLASH_CFG_FACTORY_CODE_LEN);
    want.max_brightness = 4U;

    CHECK_MSG(app_flash_cfg_update_factory_cfg(&want), "空记录更新工厂配置应重建成功");
    CHECK(app_flash_cfg_is_config_valid(REC));
    CHECK(REC->magic == APP_FLASH_CFG_MAGIC);
    CHECK(REC->update_status == APP_FLASH_CFG_UPDATED);
    CHECK(REC->role == APP_FLASH_CFG_ROLE_MASTER);
    CHECK(memcmp(REC->factory_cfg.program_code, "9210D09E40", APP_FLASH_CFG_FACTORY_CODE_LEN) == 0);
    CHECK(REC->factory_cfg.max_brightness == 4U);

    app_flash_cfg_factory_cfg_t out;
    CHECK(app_flash_cfg_get_factory_cfg(&out));
    CHECK(memcmp(out.program_code, "9210D09E40", APP_FLASH_CFG_FACTORY_CODE_LEN) == 0);
    CHECK(out.max_brightness == 4U);
}

/* ================================================================
 *  ⑪ 报告 IP：记录无效/损坏 → 回落运行态；记录有效 → 回传记录
 *
 *  缺陷 b 的回归守卫：此前 _fcty_cmd_report_ip 原样解引用 ADDR_CONFIG_SECTOR，
 *  记录空时报 255.255.255.255、损坏时报 0xFF/陈旧值。现在一律经
 *  app_flash_cfg_get_net_cfg() 判有效，无效则回落运行态。
 * ================================================================ */

/** @brief 报告 IP 绝不回传裸 Flash：空/损坏记录回落运行态，有效记录回传记录值
 *
 *  缺陷 b 的回归守卫：此前裸读 ADDR_CONFIG_SECTOR，空记录报 255.255.255.255、
 *  损坏时报 0xFF/陈旧值。 */
static void case_report_ip_never_returns_raw_flash(void)
{
    flash_setup();

    const uint8_t RT[4] = {192, 168, 1, 50};
    set_runtime_ip(RT, MASK, GW);
    s_runtime_port = 1234; /* 与记录 port 区分开，验证"回落时端口也取自运行态" */

    /* ① 空记录（flash_setup 把记录区清成 0xFF）→ 回落运行态 */
    CHECK(app_flash_cfg_is_config_empty(REC));
    report_ip();
    expect_report(RT, MASK, GW, 1234);

    /* ② 损坏记录（magic 已写、CRC 未写：擦-写中途掉电的中间态）→ 回落运行态 */
    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);
    REC->config_crc = 0xFFFFFFFF;
    CHECK_MSG(!app_flash_cfg_is_config_empty(REC) && !app_flash_cfg_is_config_valid(REC),
              "构造的中间态应为既非空也非有效");
    report_ip();
    expect_report(RT, MASK, GW, 1234);

    /* ③ 记录有效 → 回传记录值（而非运行态） */
    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);
    CHECK(app_flash_cfg_is_config_valid(REC));
    report_ip();
    expect_report(IP_A, MASK, GW, PORT);
}

/* ================================================================
 *  上电应用记录里的网络（RLS"修改 IP"生效的那一环）
 * ================================================================ */

/**
 * @brief 上电应用记录网络：有效记录且与运行态不同才 set，相同不去重触发，空记录不动
 *
 * RLS 的"修改 IP"只写这条记录、不在运行态生效，重启后必须由本函数应用 —— 所以
 * "地址真的被 set 出去"和"值没变就不 set"（避免每次上电白触发一次监听器与记录写）
 * 都要钉住。直烧板没有记录区，get_net_cfg 恒 false，本用例在那种构建下不编译。
 */
static void case_boot_applies_record_net(void)
{
    flash_setup();

    const uint8_t DEF[4] = {192, 168, 1, 100};
    set_runtime_ip(DEF, MASK, GW);

    /* ① 空记录 → 不动运行态 */
    s_set_ip_calls = 0;
    _flash_cfg_apply_net();
    CHECK_MSG(s_set_ip_calls == 0, "空记录时不得调 set_ip（%d 次）", s_set_ip_calls);

    /* ② 有效记录且与运行态不同 → set 成记录里的值 */
    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);
    s_set_ip_calls = 0;
    _flash_cfg_apply_net();
    CHECK_MSG(s_set_ip_calls == 1, "有效记录应 set 一次，得到 %d 次", s_set_ip_calls);
    CHECK_MSG(memcmp(s_runtime_ip, IP_A, 4) == 0, "运行态 IP 应变成记录里的 10.0.0.1，得到 %u.%u.%u.%u",
              (unsigned)s_runtime_ip[0], (unsigned)s_runtime_ip[1], (unsigned)s_runtime_ip[2],
              (unsigned)s_runtime_ip[3]);

    /* ③ 已经一致 → 不再 set（否则每次上电都白触发一次监听器与记录写） */
    s_set_ip_calls = 0;
    _flash_cfg_apply_net();
    CHECK_MSG(s_set_ip_calls == 0, "记录与运行态一致时不得再 set（%d 次）", s_set_ip_calls);

    /* ④ 换成 IP_B → 再应用一次应跟到新值 */
    app_flash_cfg_update_net_cfg(IP_B, MASK, GW, PORT);
    s_set_ip_calls = 0;
    _flash_cfg_apply_net();
    CHECK_MSG(s_set_ip_calls == 1 && memcmp(s_runtime_ip, IP_B, 4) == 0,
              "记录改成 10.0.0.2 后应跟到新值（set=%d 次）", s_set_ip_calls);
}

/* ================================================================ */

int main(void)
{
    signal(SIGALRM, on_alarm);
    alarm(TEST_TIMEOUT_S);

    struct {
        const char *name;
        void (*fn)(void);
    } cases[] = {
        {"空记录 → 播种有效骨架", case_empty_is_seeded},
        {"编程中途掉电 → 损坏 → 自动修复", case_power_loss_leaves_corrupt_and_is_repaired},
        {"内容未变 → 不擦写", case_unchanged_skips_erase},
        {"损坏记录不被去重短路", case_corrupt_is_not_deduped},
        {"CRC32 覆盖全部字段", case_crc_covers_every_field},
        {"并发写不交错", case_concurrent_writes_are_serialized},
        {"异格式 magic（CRC 自洽）被拒", case_foreign_magic_is_rejected},
        {"写失败必须上报", case_write_failure_is_reported},
        {"存储接口 0 = 成功的约定", case_storage_returns_zero_on_success},
        {"跨模块访问器 app_flash_cfg_get_net_cfg()", case_net_cfg_accessor_contract},
        {"工厂配置访问器空记录契约/默认值", case_factory_cfg_accessor_contract},
        {"工厂配置更新保留其他字段/去重/失败", case_factory_cfg_update_preserves_other_fields},
        {"空记录更新工厂配置自动重建骨架", case_factory_cfg_rebuilds_empty_record},
        {"报告 IP 绝不回传裸 Flash", case_report_ip_never_returns_raw_flash},
        {"上电应用记录里的网络", case_boot_applies_record_net},
        {"0x07 重启：main app 也必须真的复位", case_restart_command},
    };

    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int before = g_failures;
        printf("\n▶ %s\n", cases[i].name);
        cases[i].fn();
        printf("  %s（本用例失败 %d）\n", g_failures == before ? "通过" : "**失败**",
               g_failures - before);
    }

    printf("\n用例 %zu 个，失败 %d 个\n", sizeof(cases) / sizeof(cases[0]), g_failures);
    return g_failures ? 1 : 0;
}

#endif /* BOARD_HAS_IAP_RECORD */
