/**
 * @file    test_ldi_0ah.c
 * @brief   LDI 0AH（设备 IP 信息设置）跨两条记录的交互 —— host 单测
 *
 * 为什么需要这个测试：0AH 一次操作写**两条互不相干的记录** ——
 *
 *   · LDI 自己的配置，在 W25Qxx 尾部（走 app_cfg_sched → dev_cfg_record）
 *   · IAP 记录里的 net_cfg 镜像，在内部 Flash Sector 1（走 dev_flash_int）
 *
 * 两条记录各有测试（test_cfg_sched / test_flash_cfg），但**它们之间的关系**没有：
 * 谁先谁后、一个失败另一个还写不写、回执里的状态字节反映的是哪一条。
 * 这几个问题恰好是现场踩过的坑 —— 0AH 报"设置成功"而上位机重启后拿到旧 IP，
 * 就是因为回执取自 LDI 那条、而镜像那条没跟上。
 *
 * 覆盖清单（与 main() 的用例表一致；直烧板 5006048 只跑 ⑥/⑦ 与 EA 四条）：
 *   ① 0AH 的两条记录交互：两条都写 / LDI 写失败 → 回执 0x01 但镜像仍更新（RAM 原子）/
 *      镜像失败对上位机不可见（**已知取舍**，钉住它）/ 连续两次 0AH 两条都跟着走
 *   ② app_ldi_ctx_init：W25Qxx 无配置 → 采纳 IAP 记录并通知运行态；
 *      cfg_ok → Flash 只同步同类型条目的 index+vendor；额外类型忽略；无配置保持编译期默认表
 *   ③ 1AH 设备初始化：7 模块正常路径 / device_num 超帧内容纳数 → 夹取 / device_num=0 空请求
 *   ④ 1BH：E9 02H 清屏（FLAT 与变体2 各钉 FILL 颜色/区域）与 01H 显示控制的分派贯通；
 *      mod_len 下界（0/2 停止解析、3 → status=01H）与非法 func=0x00 不产生副作用；
 *      EA 变体2 的 00H/01H/02H 接线、拒绝路径、未声明 EA、非折叠保持 TODO
 *   ⑤ 0BH 增量 upsert（一条一个编码）：未知编码拒绝；被拒路径 RAM 逐字节不变
 *      （未知编码 / 截断 / device_num=0 / device_num 超上限 / 模块字节数少 1）
 *   ⑥ 记录读写：save 后 load 必须返回刚存的值（加载缓存失效）
 *   ⑦ 直烧板（BOARD_HAS_IAP_RECORD=0）：0AH 不碰内部 Flash（短路）；ctx_init 的 else
 *      分支仍通知运行态（"漏调通知"守卫）
 *
 * 被测代码是生产源码本体。三个实现 TU 直接 include（原因与 test_cfg_sched.c 一致：
 * 注册入口与另两个锁初始化都是 static、由 initcall 调用，host 上没有 initcall 段
 * 运行器，从外部无法触达）。Makefile 里因此**不能**再列这三个 .c。
 */

#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "app_cfg_sched.h"
#include "app_ldi.h"
#include "app_ldi_cfg.h"
#include "app_fold.h"
#include "app_vms_ctrl.h"
#include "app_render.h"
#include "dev_display.h" /* app_vms_ctrl 的帧接口桩要用到类型（test/stubs 的影子头） */
#include "dev_cfg_record.h"
#include "dev_flash_int.h"

#include "../../Application/Src/LDI/app_ldi_cfg.c" /* 静态注册入口 */
#include "../../Application/Src/Config/app_flash_cfg.c" /* _flash_cfg_lock_init */
#include "../../Application/Src/LDI/app_ldi_cmd.c" /* _ldi_cmd_set_ip 与 cmd_set_ip_t（后者在 .c 内定义） */

/* pl_flash 替身的控制接口（test/stubs/pl_flash_stub.c） */
void pl_flash_stub_set_region(uint32_t base, uint32_t len);
void pl_flash_stub_reset(void);
void pl_flash_stub_fail_after(int n);
int  pl_flash_stub_erase_count(void);

/* ================================================================
 *  断言
 * ================================================================ */

static int g_pass;
static int g_fail;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (cond) {                                                                                \
            g_pass++;                                                                              \
        } else {                                                                                   \
            g_fail++;                                                                              \
            printf("      \033[31m✘\033[0m %s:%d  %s\n", __FILE__, __LINE__, #cond);                \
        }                                                                                          \
    } while (0)

#define CHECK_MSG(cond, ...)                                                                       \
    do {                                                                                           \
        if (cond) {                                                                                \
            g_pass++;                                                                              \
        } else {                                                                                   \
            g_fail++;                                                                              \
            printf("      \033[31m✘\033[0m %s:%d  ", __FILE__, __LINE__);                           \
            printf(__VA_ARGS__);                                                                   \
            printf("\n");                                                                          \
        }                                                                                          \
    } while (0)

#define TEST_BEGIN(name) printf("\n\033[36m▶ %s\033[0m\n", name)

/* ================================================================
 *  外发帧捕获 —— 替代 app_dispatch.c 的 app_ccb_send（本用例不测发送路径）
 * ================================================================ */

static uint8_t  s_tx_buf[512];
static uint16_t s_tx_len;
static int      s_tx_count;

int32_t app_ccb_send(app_ccb_t *ccb, const uint8_t *data, uint16_t len)
{
    (void)ccb;
    s_tx_count++;
    s_tx_len = len <= sizeof(s_tx_buf) ? len : sizeof(s_tx_buf);
    if (data && s_tx_len) memcpy(s_tx_buf, data, s_tx_len);
    return (int32_t)len; /* 桩：装作发出去了 */
}

/** @brief 从捕获到的响应帧里取 status 字节
 *
 *  帧布局（_ldi_send_response）：stx(2) ver(1) seq(1) len(4) data[...] crc(2)。
 *  即 payload 从偏移 8 开始。**status 不是 payload 的首字节** ——
 *  ldi_status_rsp_t 是 { head; status; payload[] }，head 在前。
 *  （第一版就栽在这：直接读 s_tx_buf[8]，读到的 0xA0 是 head 里的命令码。） */
static int rsp_status(void)
{
    if (s_tx_count == 0) return -1;
    return s_tx_buf[8 + offsetof(ldi_status_rsp_t, status)];
}

/* ================================================================
 *  两块独立的假 Flash
 *
 *  · W25Qxx（LDI 记录）：普通 RAM 即可，cfg_sched 走的是偏移寻址
 *  · 内部 Flash（IAP 记录）：**必须落在 32 位可寻址区** ——
 *    dev_flash_int_t.base_addr 是 uint32_t，64 位宿主机上直接塞指针会被截断
 *    （同 test_flash_cfg.c 的说明）
 * ================================================================ */

#define FAKE_CAP (32U * 1024U * 1024U) /* 必须过 cfg_sched 的容量门槛 */
#define FAKE_SECTOR_SIZE 4096

static uint8_t      *s_w25;
static dev_storage_t s_w25_dev;
static uint8_t      *s_int;
static uint32_t      s_int_base;

static int32_t w25_read(dev_storage_t *d, uint32_t addr, uint8_t *buf, uint32_t len)
{
    (void)d;
    if ((uint64_t)addr + len > FAKE_CAP) return -1;
    memcpy(buf, s_w25 + addr, len);
    return 0;
}

/* NOR 语义：只能把 1 写成 0；要改的位已经非 0xFF 就先擦整扇区（与
   dev_w25qxx._write 的 RMW 同构）。桩比真硬件宽容的话会掩盖真缺陷。 */
static bool s_w25_fail_write; /* 用例注入"W25Qxx 写失败" */

static int32_t w25_write(dev_storage_t *d, uint32_t addr, const uint8_t *buf, uint32_t len)
{
    (void)d;
    if (s_w25_fail_write) return -1;
    if ((uint64_t)addr + len > FAKE_CAP) return -1;
    for (uint32_t i = 0; i < len; i++)
        if ((s_w25[addr + i] & buf[i]) != buf[i]) {
            memset(s_w25 + (addr & ~(uint32_t)0xFFF), 0xFF, 4096);
            break;
        }
    for (uint32_t i = 0; i < len; i++) s_w25[addr + i] &= buf[i];
    return 0;
}

static int32_t w25_erase(dev_storage_t *d, uint32_t addr, uint32_t len)
{
    (void)d;
    (void)addr;
    (void)len;
    return 0;
}
static uint32_t w25_capacity(dev_storage_t *d)
{
    (void)d;
    return FAKE_CAP;
}

static const dev_storage_ops_t w25_ops = {
    .read = w25_read, .write = w25_write, .erase = w25_erase, .capacity = w25_capacity};

dev_storage_t *dev_w25qxx_get(void) { return &s_w25_dev; }

/* ---- 生产代码依赖、本用例不关心的接口 ---- */
void          pl_net_get_ip(uint8_t ip[4], uint8_t mask[4], uint8_t gw[4])
{
    memset(ip, 0, 4);
    memset(mask, 0, 4);
    memset(gw, 0, 4);
}
uint16_t app_tcp_server_get_port(void) { return 9529; }

/* ---- app_ldi_ctx_init 的依赖 ----
 * 本用例直接调 app_ldi_ctx_init，--gc-sections 不再能把这段丢掉，故它引用的
 * TCP 客户端/服务端接口也得给全。都是本用例不关心的东西，最小实现即可。 */
void app_tcp_server_set_port(uint16_t port) { (void)port; }
void app_tcp_client_set_remote(const uint8_t ip[4], uint16_t port)
{
    (void)ip;
    (void)port;
}
uint8_t *app_tcp_client_get_host_ip(void)
{
    static uint8_t z[4];
    return z;
}
uint16_t app_tcp_client_get_host_port(void) { return 0; }

/* ---- 其余 11 个命令的依赖 ----
 * g_ldi_cmd_table[] 是非 static 全局，实测在本 TU 里**没有**被 gc-sections 丢掉，
 * 于是 12 个处理函数全被拉进来，它们的依赖也得给全。都是本用例不关心的东西，
 * 给最小实现即可 —— 注意别在这里写"看起来合理"的逻辑，那会让别的用例产生假信心。 */
pl_rtc_handle_t pl_rtc_get_handle(void) { return (pl_rtc_handle_t)&s_tx_buf; }
uint32_t        pl_rtc_get_timestamp(pl_rtc_handle_t h)
{
    (void)h;
    return 0;
}
bool pl_rtc_set_timestamp(pl_rtc_handle_t h, uint32_t ts)
{
    (void)h;
    (void)ts;
    return true;
}
void pl_system_reset(void) {}

/* ---- app_vms_ctrl：**链接生产实现**（Makefile 的 TEST_LDI_0AH_SRCS）----
 *
 * 本套件要覆盖"1BH 帧 → _ldi_cmd_ctrl → 清屏渲染真的发生"这条分派链路，所以不再
 * 用空的 app_vms_ctrl 替身：把渲染目标换成 capture、并给 app_vms_ctrl 依赖的最小桩
 * （整屏几何 / 折叠矩形 / 光传感器 / dev_display 帧接口 / 板级字库）。这样断言的是
 * **真实的** FILL 颜色与区域，而不是"替身被调用了"。 */
typedef struct {
    app_render_type_t   type;
    uint16_t            x, y, w, h;
    dev_display_color_t color;
    uint16_t            len;
} vms_render_rec_t;

#define VMS_REC_MAX (8)
static vms_render_rec_t s_vms_recs[VMS_REC_MAX];
static int              s_vms_rec_cnt;

void app_render(const app_render_cfg_t *cfg)
{
    if (s_vms_rec_cnt >= VMS_REC_MAX) return;
    vms_render_rec_t *r = &s_vms_recs[s_vms_rec_cnt++];
    r->type  = cfg->type;
    r->x     = cfg->x;
    r->y     = cfg->y;
    r->w     = cfg->w;
    r->h     = cfg->h;
    r->color = cfg->color;
    r->len   = (cfg->type == APP_RENDER_TYPE_TEXT) ? cfg->len : 0U;
}

/* 整屏几何 / 折叠上半矩形：02H 清屏的区域口径依赖它们 */
static uint16_t s_scr_w    = 48;
static uint16_t s_scr_h    = 32;
static uint16_t s_fold0_y  = 0;
static uint16_t s_fold0_h  = 16;

uint16_t app_screen_rows(void) { return s_scr_w; }
uint16_t app_screen_cols(void) { return s_scr_h; }

bool app_fold_rect(uint8_t half, uint16_t *x, uint16_t *y, uint16_t *w, uint16_t *h)
{
    if (half != 0U) return false; /* 本套件只需要上半 */
    if (x) *x = 0;
    if (y) *y = s_fold0_y;
    if (w) *w = s_scr_w;
    if (h) *h = s_fold0_h;
    return true;
}

uint8_t app_fold_split_lines(const char *text, uint16_t len, const char **line0, uint16_t *len0,
                             const char **line1, uint16_t *len1)
{
    if (line0) *line0 = text;
    if (len0) *len0 = len;
    if (line1) *line1 = text + len;
    if (len1) *len1 = 0;
    return 1;
}

void app_light_sensor_resume(void) {}
void app_light_sensor_set_fixed(uint8_t level) { (void)level; }

/* dev_display 帧接口：app_vms_ctrl 只用它压制"清+画"中间态，本套件不校验帧 */
dev_display_t *dev_display_get(void) { return nullptr; }
void           dev_display_frame_begin(dev_display_t *d) { (void)d; }
void           dev_display_frame_end(dev_display_t *d) { (void)d; }

/* 板级字库：app_vms_ctrl 的 _map_font_size 按 sizes[] 升序落档；给最小合成 */
static const app_font_size_t s_sizes[] = {APP_FONT_SIZE_16, APP_FONT_SIZE_32};

const app_font_lib_desc_t g_board_font_lib = {
    .lib            = nullptr,
    .lib_count      = 0,
    .sizes          = s_sizes,
    .size_count     = sizeof(s_sizes) / sizeof(s_sizes[0]),
    .asc_index_base = 0x20,
    .gb_index       = APP_FONT_IDX_KIND_GB2312,
    .total_bytes    = 0,
};

/* ---- 折叠模块替身（app_ldi_cmd.c 的 EA 分支会调）----
 *
 * app_fold.c 不参与本套件的链接：这里给 3 个可控替身，专门验证 1BH 分派层的**接线**
 * （哪条 Color 走哪个函数、结果如何落 CtlStatus）。app_fold_preset_show/lower_clear
 * 自身的绘制/校验逻辑由 test_fold.c 用生产实现覆盖 —— 两边各测一段，不重复。 */
static app_fold_mode_t s_fold_mode_stub = APP_FOLD_MODE_FLAT;
static int     s_lower_clear_calls;
static int     s_preset_show_calls;
static uint8_t s_preset_show_last_color;
static bool    s_lower_clear_ret = true;
static bool    s_preset_show_ret = true;

app_fold_mode_t app_fold_mode(void) { return s_fold_mode_stub; }
bool app_fold_lower_clear(void)
{
    s_lower_clear_calls++;
    return s_lower_clear_ret;
}
bool app_fold_preset_show(uint8_t color)
{
    s_preset_show_calls++;
    s_preset_show_last_color = color;
    return s_preset_show_ret;
}
void app_udp_broadcast(const uint8_t *data, uint16_t len)
{
    (void)data;
    (void)len;
}

/* 运行态改 IP 的入口。0AH **不应**调它（"下次上电生效"语义），用例据此断言。
   app_ldi_ctx_init 的 else 分支则**必须**调它（"漏调通知"缺陷的守卫），故同时
   记录最后一次调用的参数，供 else 分支用例比对采纳的地址。 */
static int     s_set_ip_calls;
static uint8_t s_set_ip_last[4];
static uint8_t s_set_ip_mask[4];
static uint8_t s_set_ip_gw[4];
void           pl_net_set_ip(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4])
{
    memcpy(s_set_ip_last, ip, 4);
    memcpy(s_set_ip_mask, mask, 4);
    memcpy(s_set_ip_gw, gw, 4);
    s_set_ip_calls++;
}

/* ================================================================
 *  环境搭建
 * ================================================================ */

static void env_setup(void)
{
    /* W25Qxx：MAP_SHARED 不必（本文件不做 fork 模拟重启） */
    if (!s_w25) s_w25 = mmap(NULL, FAKE_CAP, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (s_w25 == MAP_FAILED) { printf("w25 mmap 失败\n"); exit(2); }
    memset(s_w25, 0xFF, FAKE_CAP);
    s_w25_dev.ops      = &w25_ops;
    s_w25_dev.capacity = FAKE_CAP;

    /* 内部 Flash：必须 32 位可寻址 */
    if (!s_int) {
        void *p = mmap(NULL, FAKE_SECTOR_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
        if (p == MAP_FAILED) { printf("内部 Flash mmap(MAP_32BIT) 失败\n"); exit(2); }
        s_int = p;
    }
    memset(s_int, 0xFF, FAKE_SECTOR_SIZE);
    s_int_base = (uint32_t)(uintptr_t)s_int;

    dev_flash_int_t *st = (dev_flash_int_t *)app_flash_cfg_get_storage();
    st->base_addr       = s_int_base;
    st->base.ops          = &g_flash_int_ops;
    g_flash_cfg_sys_info            = (app_flash_cfg_sys_info_t *)(uintptr_t)s_int_base;

    pl_flash_stub_set_region(s_int_base, FAKE_SECTOR_SIZE);
    pl_flash_stub_reset();

    /* 补上固件里由 initcall 做的初始化（host 上不跑 initcall） */
    if (!s_lock) _flash_cfg_lock_init();
    _app_flash_ldi_cfg_register();

    /* g_ldi_ctx 来自 app_ldi.c —— 用真实的那一份，不自己造 */
    if (!g_ldi_ctx.tx_lock) {
        const osMutexAttr_t attr = {.name = "ldi_tx", .attr_bits = osMutexPrioInherit};
        g_ldi_ctx.tx_lock            = osMutexNew(&attr);
    }
    g_ldi_ctx.rsp_seq = 0x11;

    s_tx_count    = 0;
    s_tx_len      = 0;
    s_set_ip_calls = 0;
    memset(s_set_ip_last, 0, sizeof s_set_ip_last);
    memset(s_set_ip_mask, 0, sizeof s_set_ip_mask);
    memset(s_set_ip_gw, 0, sizeof s_set_ip_gw);
    s_w25_fail_write = false;
}

/** @brief 构造一条 0AH 请求载荷 */
static void make_0ah(cmd_set_ip_t *req, const uint8_t ip[4], const uint8_t mask[4],
                     const uint8_t gw[4], uint16_t port)
{
    memset(req, 0, sizeof(*req));
    memcpy(req->net.device_ip, ip, 4);
    memcpy(req->net.netmask, mask, 4);
    memcpy(req->net.gateway, gw, 4);
    req->net.device_port[0] = (uint8_t)(port >> 8);
    req->net.device_port[1] = (uint8_t)(port & 0xFF);
}

static const uint8_t IP_A[4]   = {10, 20, 30, 40};
static const uint8_t MASK[4]   = {255, 255, 255, 0};
static const uint8_t GW[4]     = {10, 20, 30, 1};
static const uint8_t IP_B[4]   = {10, 20, 30, 41};
#define PORT 9529

/** @brief 从 IAP 记录里读回 net_cfg 并比对 */
static bool iap_mirror_is(const uint8_t ip[4], uint16_t port)
{
    const app_flash_cfg_sys_info_t *r = (const app_flash_cfg_sys_info_t *)s_int;
    return memcmp(r->net_cfg.ip, ip, 4) == 0 && r->net_cfg.port == port;
}

/** @brief 从 LDI 记录里读回（重新加载，绕过 g_ldi_ctx 的 RAM 镜像） */
static bool ldi_record_is(const uint8_t ip[4], uint16_t port)
{
    app_flash_ldi_cfg_info_t got;
    memset(&got, 0, sizeof got);
    if (!app_flash_ldi_load_config(&got)) return false;
    return memcmp(got.device_ip, ip, 4) == 0 && got.device_port == port;
}

/* ================================================================
 *  看门狗（范式同 test_dispatch.c）
 *
 *  每个用例 fork 出独立进程：子进程若死锁，父进程的 waitpid 会**无限等** ——
 *  回归以"挂死"而非"失败"的形式出现，在 CI 里比失败更糟。父进程对每个用例单独
 *  计时（fork 后子进程不继承 alarm，见 fork(2)），超时先 SIGKILL 掉子进程
 *  （死锁者会攥着 CI 的 stdout 管道不放），再以 _exit(2) 明确失败。
 *  子进程自己那句 `_exit(g_fail == 0 ? 0 : 1)` 汇总**不动**。
 * ================================================================ */

#define TEST_TIMEOUT_S (20)

static volatile pid_t s_case_pid; /**< 当前用例的子进程；看门狗据此回收，避免留下孤儿 */

static void on_alarm(int sig)
{
    (void)sig;
    if (s_case_pid > 0) kill(s_case_pid, SIGKILL);
    static const char msg[] = "\n\033[31m✘ 测试超时（用例子进程疑似死锁）\033[0m\n";
    ssize_t r = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)r;
    _exit(2);
}

/** @brief 在子进程里跑一个用例，父进程带超时兜底；子进程内打印计数、父进程只看退出码 */
static bool run_case(void (*fn)(void))
{
    signal(SIGALRM, on_alarm); /* 幂等：两个 main 都靠这里装看门狗 */

    pid_t pid = fork();
    if (pid < 0) { /* fork 失败别把用例算成"通过" */
        printf("      \033[31m✘\033[0m fork 失败（资源不足）\n");
        return false;
    }
    if (pid == 0) {
        g_pass = g_fail = 0;
        fn();
        printf("    → 通过 %d，失败 %d\n", g_pass, g_fail);
        fflush(stdout);
        _exit(g_fail == 0 ? 0 : 1);
    }
    s_case_pid = pid;
    alarm(TEST_TIMEOUT_S); /* 单个用例的预算：子进程死锁时父进程不再无限等 */
    int st = 0;
    waitpid(pid, &st, 0);
    alarm(0);
    s_case_pid = 0;
    return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/* ================================================================
 *  1BH EA（雨棚信号灯）显示控制的接线用例
 *
 *  EA 是**折叠变体2 专属**：只有"几何折叠 ∧ 已声明 EA"才有"下半屏 = EA 预置图"。
 *  这些用例只验证 app_ldi_cmd.c 的分派接线与 CtlStatus 落值；app_fold_* 的真实
 *  行为在 test_fold.c。EA 不依赖 IAP 记录，故放在分板 #if 之外，两板都跑。
 * ================================================================ */

/** @brief 声明一块 EA（雨棚信号灯）模块 */
static void declare_ea_module(void)
{
    g_ldi_ctx.cfg.module_count = 2;
    memset(g_ldi_ctx.cfg.modules, 0, sizeof(g_ldi_ctx.cfg.modules));
    g_ldi_ctx.cfg.modules[0].device_type  = APP_LDI_DEVICE_VMS;
    g_ldi_ctx.cfg.modules[0].device_index = 1;
    g_ldi_ctx.cfg.modules[1].device_type  = APP_LDI_DEVICE_CANOPY_LIGHT;
    g_ldi_ctx.cfg.modules[1].device_index = 1;
}

/** @brief 构造一条 1BH 控制请求：单 module（EA）、显示控制 01H、颜色 color */
static uint8_t s_ctrl_buf[128];

static void make_ctrl_ea(uint8_t color)
{
    memset(s_ctrl_buf, 0, sizeof s_ctrl_buf);
    uint8_t *p = s_ctrl_buf + sizeof(app_ldi_ctrl_head_t); /* 头部内容不被读，留零即可 */
    *p++      = 1;                                         /* device_num */
    *p++      = 0;
    *p++      = 4; /* mod_len = type(1)+index(1)+func(1)+color(1) */
    *p++      = (uint8_t)APP_LDI_DEVICE_CANOPY_LIGHT;
    *p++      = 1;    /* device_index */
    *p++      = 0x01; /* device_func_type = 显示控制 */
    *p++      = color;
}

/** @brief 从捕获到的 B1H 响应里取该 module 的 CtlStatus
 *
 *  帧布局：stx(2) ver(1) seq(1) len(4) | ctrl_head(24) | device_num(1) | module[0](4)。
 *  status 是 module 的末字节。 */
static int ctrl_rsp_status(void)
{
    if (s_tx_count == 0) return -1;
    const uint16_t off = (uint16_t)(8 + sizeof(app_ldi_ctrl_head_t) + 1 +
                                    offsetof(ldi_ctrl_rsp_payload_t, status));
    return s_tx_buf[off];
}

/* ---- 1AH 初始化请求构造 / A1H 响应读取 ---- */

static uint8_t s_init_buf[128];

/** @brief 构造 1AH 请求：帧里声明 device_num 个模块，实际只写 n_in_buf 个（可制造"超出"） */
static void make_init(uint8_t device_num, const uint8_t *types, uint8_t n_in_buf)
{
    memset(s_init_buf, 0, sizeof s_init_buf);
    uint8_t *p = s_init_buf + sizeof(app_ldi_req_head_t);
    *p++       = device_num;
    for (uint8_t i = 0; i < n_in_buf; i++) {
        *p++ = types[i];    /* device_type */
        *p++ = (uint8_t)(i + 1); /* device_index */
        *p++ = 0x00;        /* version */
    }
}

/** @brief 请求 DATA 域的实际长度（head + device_num + n_in_buf×3B） */
static uint16_t init_buf_len(uint8_t n_in_buf)
{
    return (uint16_t)(sizeof(app_ldi_req_head_t) + 1U + (uint16_t)n_in_buf * 3U);
}

/** @brief 从捕获到的 A1H 响应里取 device_num（夹取后应回填实际处理数） */
static int init_rsp_device_num(void)
{
    if (s_tx_count == 0) return -1;
    return s_tx_buf[8 + sizeof(app_ldi_req_head_t)];
}

/** @brief 从捕获到的 A1H 响应里取第 i 个 module 的 status */
static int init_rsp_status(unsigned i)
{
    if (s_tx_count == 0) return -1;
    const uint16_t off = (uint16_t)(8 + sizeof(app_ldi_req_head_t) + 1 +
                                    i * sizeof(ldi_init_rsp_module_t) + offsetof(ldi_init_rsp_module_t, status));
    return s_tx_buf[off];
}

/** @brief 变体2：Color=00H → 清下半屏；Color=01H/02H → 取对应预置槽；CtlStatus=00H */
static void case_ctrl_ea_ok_paths(void)
{
    TEST_BEGIN("1BH EA：00H→lower_clear；01H/02H→preset_show，CtlStatus=00H");
    env_setup();
    declare_ea_module();
    s_fold_mode_stub = APP_FOLD_MODE_FOLD_E9_EA;
    s_lower_clear_ret = true;
    s_preset_show_ret = true;

    /* 00H → app_fold_lower_clear，不调 preset_show */
    s_lower_clear_calls = s_preset_show_calls = 0;
    s_tx_count = 0;
    make_ctrl_ea(0x00);
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, (uint16_t)(sizeof(app_ldi_ctrl_head_t) + 1U + 2U + 4U));
    CHECK_MSG(s_lower_clear_calls == 1, "00H 应调 app_fold_lower_clear 一次（%d）", s_lower_clear_calls);
    CHECK_MSG(s_preset_show_calls == 0, "00H 不得调 app_fold_preset_show");
    CHECK_MSG(ctrl_rsp_status() == 0x00, "成功时 CtlStatus 应 00H，实际 0x%02X", ctrl_rsp_status());

    /* 02H → app_fold_preset_show(2) */
    s_lower_clear_calls = s_preset_show_calls = 0;
    s_tx_count = 0;
    make_ctrl_ea(0x02);
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, (uint16_t)(sizeof(app_ldi_ctrl_head_t) + 1U + 2U + 4U));
    CHECK_MSG(s_preset_show_calls == 1, "02H 应调 app_fold_preset_show 一次（%d）",
              s_preset_show_calls);
    CHECK_MSG(s_preset_show_last_color == 0x02, "preset_show 应收到 Color=02H（得到 0x%02X）",
              s_preset_show_last_color);
    CHECK_MSG(s_lower_clear_calls == 0, "02H 不得调 app_fold_lower_clear");
    CHECK_MSG(ctrl_rsp_status() == 0x00, "成功时 CtlStatus 应 00H，实际 0x%02X", ctrl_rsp_status());
}

/** @brief 变体2：非法颜色 / 预置图拒画 → CtlStatus=01H，且不误调别的函数 */
static void case_ctrl_ea_reject(void)
{
    TEST_BEGIN("1BH EA：非法颜色 / 操作失败 → CtlStatus=01H");
    env_setup();
    declare_ea_module();
    s_fold_mode_stub = APP_FOLD_MODE_FOLD_E9_EA;

    /* 非法颜色（04H）→ 拒绝，两个 fold 函数都不调 */
    s_lower_clear_calls = s_preset_show_calls = 0;
    s_tx_count = 0;
    make_ctrl_ea(0x04);
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, (uint16_t)(sizeof(app_ldi_ctrl_head_t) + 1U + 2U + 4U));
    CHECK_MSG(s_lower_clear_calls == 0 && s_preset_show_calls == 0, "非法颜色不得调 fold 控制");
    CHECK_MSG(ctrl_rsp_status() == 0x01, "非法颜色时 CtlStatus 应 01H，实际 0x%02X",
              ctrl_rsp_status());

    /* 操作失败（preset_show 返回 false，如空槽/尺寸不符）→ CtlStatus=01H */
    s_lower_clear_calls = s_preset_show_calls = 0;
    s_preset_show_ret = false;
    s_tx_count = 0;
    make_ctrl_ea(0x01);
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, (uint16_t)(sizeof(app_ldi_ctrl_head_t) + 1U + 2U + 4U));
    CHECK_MSG(s_preset_show_calls == 1, "01H 应调 app_fold_preset_show（%d）", s_preset_show_calls);
    CHECK_MSG(ctrl_rsp_status() == 0x01, "操作失败时 CtlStatus 应 01H，实际 0x%02X",
              ctrl_rsp_status());
    s_preset_show_ret = true;
}

/** @brief 未声明 EA：即使分派层进了 switch，也必须再查一次 device_idx 而拒绝 */
static void case_ctrl_ea_unconfigured(void)
{
    TEST_BEGIN("1BH EA：未声明 EA → 不进处理，CtlStatus=01H");
    env_setup();
    /* **显式清空模块表**构造"未声明"场景，不依赖编译期默认表 —— 默认里 EA 开或关
       本用例都应绿（此前写死"默认不声明"的假设，默认一改就红）。 */
    memset(g_ldi_ctx.cfg.modules, 0, sizeof(g_ldi_ctx.cfg.modules));
    g_ldi_ctx.cfg.module_count = 0;
    /* 故意让 mode 替身谎报"变体2"：若实现只信 mode 而不查 device_idx，本用例会红 */
    s_fold_mode_stub = APP_FOLD_MODE_FOLD_E9_EA;

    s_lower_clear_calls = s_preset_show_calls = 0;
    s_tx_count = 0;
    make_ctrl_ea(0x01);
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, (uint16_t)(sizeof(app_ldi_ctrl_head_t) + 1U + 2U + 4U));
    CHECK_MSG(s_lower_clear_calls == 0 && s_preset_show_calls == 0,
              "未声明 EA 不得进入处理（lower=%d, preset=%d）", s_lower_clear_calls,
              s_preset_show_calls);
    CHECK_MSG(ctrl_rsp_status() == 0x01, "未声明 EA 时 CtlStatus 应 01H，实际 0x%02X",
              ctrl_rsp_status());
}

/** @brief 非折叠（FLAT）：保持引入折叠前的 TODO 行为 —— 不控制、状态按分派层 */
static void case_ctrl_ea_flat_untouched(void)
{
    TEST_BEGIN("1BH EA：非折叠 → 不控制（保持 TODO），状态按分派层");
    env_setup();
    declare_ea_module(); /* 声明了 EA，但几何非折叠 */
    s_fold_mode_stub = APP_FOLD_MODE_FLAT;

    s_lower_clear_calls = s_preset_show_calls = 0;
    s_tx_count = 0;
    make_ctrl_ea(0x01);
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, (uint16_t)(sizeof(app_ldi_ctrl_head_t) + 1U + 2U + 4U));
    CHECK_MSG(s_lower_clear_calls == 0 && s_preset_show_calls == 0, "非折叠不得调 fold 控制");
    CHECK_MSG(ctrl_rsp_status() == 0x00,
              "非折叠保持旧行为：声明了模块则状态按 found 给 00H，实际 0x%02X", ctrl_rsp_status());
}

/* ================================================================
 *  分板：本板有没有 IAP 记录区
 *
 *  下面四个用例都建立在"0AH 会把新值同时写进两条记录"之上。直烧板
 *  （BOARD_HAS_IAP_RECORD 0）的 0x08004000 落在固件映像内部，app_flash_cfg.c 的
 *  擦/写原语被整体短路 —— 镜像那条根本不存在，四个用例全部不成立。
 *
 *  本板要守的是短路**在 0AH 这条路径上**也成立：0AH 是写这条记录的两个入口之一
 *  （另一个是 IAP 任务的启动对账），少了短路就是"发一条 0AH 把固件擦了"。
 * ================================================================ */

#if !BOARD_HAS_IAP_RECORD

/** @brief 直烧板的 0AH 短路：只写 LDI 记录，内部 Flash 一个字节都不碰（否则一条命令擦掉固件） */
static void case_0ah_leaves_internal_flash_alone(void)
{
    TEST_BEGIN("直烧板：0AH 只写 LDI 记录，内部 Flash 一个字节都不碰");

    env_setup();

    /* 记录区先塞一份有效记录，让"若短路失效就会真的去擦写"成为可达路径 */
    app_flash_cfg_sys_info_t good;
    memset(&good, 0, sizeof good);
    good.magic      = APP_FLASH_CFG_MAGIC;
    good.update_status = APP_FLASH_CFG_UPDATED;
    good.config_crc = _flash_cfg_crc(&good);
    memcpy((void *)g_flash_cfg_sys_info, &good, sizeof good);
    pl_flash_stub_reset();

    cmd_set_ip_t req;
    make_0ah(&req, IP_A, MASK, GW, PORT);
    _ldi_cmd_set_ip(NULL, &req, (uint16_t)sizeof(req));

    CHECK_MSG(pl_flash_stub_erase_count() == 0, "0AH 擦了内部 Flash %d 次 —— 会擦掉固件自身",
              pl_flash_stub_erase_count());
    CHECK_MSG(memcmp((void *)g_flash_cfg_sys_info, &good, sizeof good) == 0, "0AH 改动了内部 Flash 内容");

    /* LDI 自己那条记录照常写 —— 短路不该把 0AH 整条路径带停 */
    CHECK_MSG(ldi_record_is(IP_A, PORT), "LDI 记录没写进去，短路把 0AH 也挡住了");
    CHECK_MSG(rsp_status() == 0x00, "回执 status 应为 0x00，实际 0x%02X", rsp_status());

    /* 运行态 IP 不变（"下次上电生效"语义），与有记录区的板一致 */
    CHECK_MSG(s_set_ip_calls == 0, "0AH 改了运行态 IP（应为下次上电生效）");
}

/* ================================================================
 *  app_ldi_ctx_init 的 else 分支：W25Qxx 无配置 → 必须调 pl_net_set_ip
 *
 *  "漏调通知"缺陷的守卫。直烧板上 IAP 记录区不存在（app_flash_cfg_get_net_cfg 恒 false），
 *  else 分支用运行态默认值，但**仍必须**把这个决定应用到运行态并触发 IP 变更监听，
 *  否则 LDI 报的 / 实际运行的 / IAP 记录三者漂移。
 *  反向验证：删掉 else 分支里的 pl_net_set_ip，本用例立刻变红（s_set_ip_calls 为 0）。
 * ================================================================ */
/** @brief 直烧板 else 分支的"漏调通知"守卫：无 Flash 配置时仍须把决定应用到运行态（三者不漂移） */
static void case_ctx_init_else_notifies_runtime(void)
{
    TEST_BEGIN("直烧板：W25Qxx 无配置 → app_ldi_ctx_init 仍通知运行态");
    env_setup();

    app_ldi_ctx_init(&g_ldi_ctx);

    CHECK_MSG(g_ldi_ctx.cfg_valid, "ctx_init 后 cfg_valid 应为 true");
    CHECK_MSG(s_set_ip_calls == 1, "else 分支漏调 pl_net_set_ip（调了 %d 次）", s_set_ip_calls);
}

int main(void)
{
    printf("\n\033[33m⚠ 本板 BOARD_HAS_IAP_RECORD = 0（直烧板），"
           "跨记录用例不适用，只跑 0AH 短路守卫\033[0m\n\n");
    fflush(stdout); /* run_case 会 fork —— 不先刷出去，子进程会把这段横幅再打一遍 */

    int failed = 0;
    if (!run_case(case_0ah_leaves_internal_flash_alone)) failed++;
    if (!run_case(case_ctx_init_else_notifies_runtime)) failed++;

    /* EA 显示控制的接线用例与 IAP 记录无关，两板都跑（见用例区说明） */
    if (!run_case(case_ctrl_ea_ok_paths)) failed++;
    if (!run_case(case_ctrl_ea_reject)) failed++;
    if (!run_case(case_ctrl_ea_unconfigured)) failed++;
    if (!run_case(case_ctrl_ea_flat_untouched)) failed++;

    printf("\n用例 6 个，失败 %d 个\n", failed);
    return failed ? 1 : 0;
}

#else /* BOARD_HAS_IAP_RECORD */

/* ================================================================
 *  用例
 * ================================================================ */

/** @brief 0AH 后两条记录都含新值：LDI 记录与 IAP 镜像缺一不可（只有一条时重启后 IP 回退） */
static void case_both_records_written(void)
{
    TEST_BEGIN("0AH 后两条记录都含新值");
    env_setup();

    cmd_set_ip_t req;
    make_0ah(&req, IP_A, MASK, GW, PORT);
    _ldi_cmd_set_ip(NULL, &req, (uint16_t)sizeof(req));

    CHECK_MSG(iap_mirror_is(IP_A, PORT), "IAP 记录里的 net_cfg 镜像没跟上 0AH");
    CHECK_MSG(ldi_record_is(IP_A, PORT), "LDI 记录没写进去");
    CHECK_MSG(rsp_status() == 0x00, "两条都成功，回执 status 应为 0x00，实际 0x%02X", rsp_status());
    CHECK_MSG(s_tx_count == 1, "0AH 应当只回一帧，实际 %d 帧", s_tx_count);

    /* "下次上电生效"语义：0AH 不得改运行态 IP */
    CHECK_MSG(s_set_ip_calls == 0, "0AH 调了 pl_net_set_ip %d 次 —— 与'下次上电生效'的语义不符",
              s_set_ip_calls);
}

/** @brief LDI 记录写失败不阻塞 IAP 镜像（互不短路），且 RAM 保持逐字节不变（原子提交） */
static void case_ldi_failure_does_not_block_mirror(void)
{
    TEST_BEGIN("LDI 记录写失败 → 回执报失败，IAP 镜像仍更新，RAM 原子不动");
    env_setup();

    /* 让 W25Qxx 侧写失败。
       不能改容量来制造失败 —— app_cfg_sched 绑定后会缓存结论（s_storage_bound），
       改 capacity 对它无效（第一版就是这么写错的，白跑一遍才发现）。 */
    s_w25_fail_write = true;

    app_flash_ldi_cfg_info_t snap = g_ldi_ctx.cfg; /* LDI 写失败 → RAM 不应被改 */

    cmd_set_ip_t req;
    make_0ah(&req, IP_B, MASK, GW, PORT);
    _ldi_cmd_set_ip(NULL, &req, (uint16_t)sizeof(req));

    CHECK_MSG(rsp_status() == 0x01, "LDI 那条没写成，回执 status 应为 0x01，实际 0x%02X",
              rsp_status());
    /* 这条是核心：镜像那一步不被前一步的失败短路 */
    CHECK_MSG(iap_mirror_is(IP_B, PORT), "LDI 记录写失败把 IAP 镜像也一起挡掉了");
    /* 同型原子性：落盘失败不得留下"RAM 改了、Flash 没改"的部分生效 */
    CHECK_MSG(memcmp(&g_ldi_ctx.cfg, &snap, sizeof snap) == 0,
              "LDI 写失败时 RAM 不应被改（0AH 应原子提交）");

    s_w25_fail_write = false;
}

/** @brief 镜像写失败对上位机不可见（**已知取舍**）：回执只反映 LDI 那条，钉住它以便改动时显式暴露 */
static void case_mirror_failure_is_invisible_to_host(void)
{
    TEST_BEGIN("IAP 镜像写失败 → 回执仍报成功（已知取舍，钉住它）");
    env_setup();

    /* 让内部 Flash 的编程全部失败（擦除照常） */
    pl_flash_stub_fail_after(0);

    cmd_set_ip_t req;
    make_0ah(&req, IP_B, MASK, GW, PORT);
    _ldi_cmd_set_ip(NULL, &req, (uint16_t)sizeof(req));

    CHECK_MSG(rsp_status() == 0x00, "LDI 那条是成功的，回执应为 0x00，实际 0x%02X", rsp_status());
    CHECK_MSG(!iap_mirror_is(IP_B, PORT), "本用例的前提是镜像确实没写成 —— 它居然写成了？");

    /* 本用例断言的就是"上位机看不出镜像失败"。这是取舍不是缺陷：
       app_ldi_cmd.c 的注释里写明了回执只反映 LDI 那条，改动时这里会红。 */
    pl_flash_stub_fail_after(-1);
}

/** @brief 连续两次 0AH：两条记录都必须跟着走（后写的那条不许覆盖/回退） */
static void case_second_0ah_overwrites_both(void)
{
    TEST_BEGIN("连续两次 0AH：两条记录都跟着走");
    env_setup();

    cmd_set_ip_t req;
    make_0ah(&req, IP_A, MASK, GW, PORT);
    _ldi_cmd_set_ip(NULL, &req, (uint16_t)sizeof(req));
    make_0ah(&req, IP_B, MASK, GW, PORT + 1);
    _ldi_cmd_set_ip(NULL, &req, (uint16_t)sizeof(req));

    CHECK(iap_mirror_is(IP_B, PORT + 1));
    CHECK(ldi_record_is(IP_B, PORT + 1));
    CHECK(s_tx_count == 2);
}

/* ================================================================
 *  app_ldi_ctx_init 的 else 分支：W25Qxx 无配置 → 采纳 IAP 记录并通知运行态
 *
 *  "漏调通知"缺陷的守卫。env_setup 后 W25Qxx 是空的（不放 LDI 记录），
 *  load_config 返回 false 走 else 分支；在 IAP 记录区放一份有效记录作为采纳源。
 *  断言：① g_ldi_ctx.cfg 采纳了 IAP 的地址；② pl_net_set_ip 被调用且参数正确。
 *  反向验证：删掉 else 分支里的 pl_net_set_ip，s_set_ip_calls 保持 0，本用例变红。
 * ================================================================ */
/** @brief 无 W25Qxx 配置 → else 分支采纳 IAP 记录，并调 pl_net_set_ip（参数=采纳地址） */
static void case_ctx_init_else_adopts_iap_and_notifies(void)
{
    TEST_BEGIN("W25Qxx 无配置：app_ldi_ctx_init 采纳 IAP 记录并通知运行态");
    env_setup();

    /* 只写 IAP 记录，W25Qxx 保持空 → 逼出 else 分支 */
    app_flash_cfg_update_net_cfg(IP_A, MASK, GW, PORT);
    CHECK(iap_mirror_is(IP_A, PORT));

    app_ldi_ctx_init(&g_ldi_ctx);

    CHECK_MSG(g_ldi_ctx.cfg_valid, "ctx_init 后 cfg_valid 应为 true");
    CHECK_MSG(memcmp(g_ldi_ctx.cfg.device_ip, IP_A, 4) == 0, "else 分支没采纳 IAP 记录里的 IP");
    CHECK_MSG(s_set_ip_calls == 1, "else 分支漏调 pl_net_set_ip（调了 %d 次）—— 运行态与 IAP 镜像不会同步",
              s_set_ip_calls);
    CHECK_MSG(memcmp(s_set_ip_last, IP_A, 4) == 0, "pl_net_set_ip 收到的不是采纳的地址");
}

/* ================================================================
 *  app_ldi_ctx_init 的 cfg_ok 分支：**编译期表是类型来源，Flash 只同步同类型序号**
 *
 *  用户已定：产品变体（v1/v2）由编译期默认表那行开关决定（出两版固件）；Flash 记录
 *  只承载"这台设备被配过什么" —— 对编译期表里**同类型**的条目同步 device_index + vendor，
 *  记录里的额外类型被忽略。这些用例在 fork 出的独立进程里跑，s_load_done 缓存是干净的
 *  （save 在前、首次 load 在后）。
 * ================================================================ */

/** @brief 往 W25Qxx 写一份有效 LDI 配置（模块表由调用方给），供 ctx_init 的 cfg_ok 用 */
static void seed_ldi_cfg(const app_flash_ldi_module_cfg_t *mods, uint8_t count)
{
    app_flash_ldi_cfg_info_t cfg = {0};
    memcpy(cfg.device_ip, IP_A, 4);
    cfg.device_port = PORT;
    memcpy(cfg.netmask, MASK, 4);
    memcpy(cfg.gateway, GW, 4);
    cfg.module_count = count;
    for (uint8_t i = 0; i < count && i < APP_FLASH_LDI_MAX_MODULES; i++) cfg.modules[i] = mods[i];

    int32_t st = app_flash_ldi_save_config(&cfg);
    CHECK_MSG(st == 0, "seed：保存配置应成功，返回 %d", (int)st);
}

/** @brief Flash 同类型条目：同步 index + vendor 到编译期表；条数/类型集合不变 */
static void case_ctx_init_syncs_same_type(void)
{
    TEST_BEGIN("Flash 同类型：同步 index+vendor，编译期表条数/类型不变");
    env_setup();
    declare_ea_module(); /* 用例自带编译期表 {VMS, EA}，不依赖产品默认配置 */

    const uint8_t count_before = g_ldi_ctx.cfg.module_count;
    app_flash_ldi_module_cfg_t mods[2] = {
        {.device_type = APP_LDI_DEVICE_VMS, .device_index = 5, .vendor = {0x11, 0x22}},
        {.device_type = APP_LDI_DEVICE_CANOPY_LIGHT, .device_index = 2},
    };
    seed_ldi_cfg(mods, 2);

    app_ldi_ctx_init(&g_ldi_ctx);

    CHECK_MSG(g_ldi_ctx.cfg_valid, "cfg_valid 应为 true");
    CHECK_MSG(g_ldi_ctx.cfg.module_count == count_before, "module_count 应保持编译期的 %u，得到 %u",
              (unsigned)count_before, (unsigned)g_ldi_ctx.cfg.module_count);
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_VMS) == 5,
              "E9 的 index 应从记录同步为 5，得到 %u",
              (unsigned)app_ldi_get_device_idx(APP_LDI_DEVICE_VMS));
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_CANOPY_LIGHT) == 2,
              "EA 的 index 应从记录同步为 2，得到 %u",
              (unsigned)app_ldi_get_device_idx(APP_LDI_DEVICE_CANOPY_LIGHT));

    /* vendor 也同步（旧实现只同步 index） */
    bool vendor_ok = false;
    for (uint8_t i = 0; i < g_ldi_ctx.cfg.module_count; i++)
        if (g_ldi_ctx.cfg.modules[i].device_type == APP_LDI_DEVICE_VMS &&
            g_ldi_ctx.cfg.modules[i].vendor[0] == 0x11 && g_ldi_ctx.cfg.modules[i].vendor[1] == 0x22)
            vendor_ok = true;
    CHECK_MSG(vendor_ok, "同类型条目的 vendor 也应从记录同步");
}

/** @brief Flash 里编译期表没有的类型：忽略，不改变本机类型集合 */
static void case_ctx_init_ignores_extra_type(void)
{
    TEST_BEGIN("Flash 额外类型：忽略（类型集合由编译期决定）");
    env_setup();
    declare_ea_module(); /* 用例自带编译期表 {VMS, EA} */

    const uint8_t count_before = g_ldi_ctx.cfg.module_count;

    app_flash_ldi_module_cfg_t mods[2] = {
        {.device_type = APP_LDI_DEVICE_VMS, .device_index = 7},
        {.device_type = APP_LDI_DEVICE_DISPLAY, .device_index = 1}, /* 本机表里没有 */
    };
    seed_ldi_cfg(mods, 2);

    app_ldi_ctx_init(&g_ldi_ctx);

    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_VMS) == 7, "同类型 E9 仍应同步 index=7");
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_DISPLAY) == 0xFF,
              "记录里的额外类型不得进入本机表");
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_CANOPY_LIGHT) != 0xFF,
              "编译期表里的 EA 不该因记录没写它而消失");
    CHECK_MSG(g_ldi_ctx.cfg.module_count == count_before,
              "module_count 应保持编译期的 %u，得到 %u", (unsigned)count_before,
              (unsigned)g_ldi_ctx.cfg.module_count);
}

/** @brief 无有效配置：保持编译期默认模块表（用例自带 {VMS, EA}） */
static void case_ctx_init_no_cfg_keeps_default(void)
{
    TEST_BEGIN("无有效配置：保持编译期默认模块表");
    env_setup(); /* W25Qxx 为空 → cfg_ok=false，走 else 分支 */
    declare_ea_module();

    const uint8_t before_count = g_ldi_ctx.cfg.module_count;
    const uint8_t before_vms   = app_ldi_get_device_idx(APP_LDI_DEVICE_VMS);
    const uint8_t before_ea    = app_ldi_get_device_idx(APP_LDI_DEVICE_CANOPY_LIGHT);

    app_ldi_ctx_init(&g_ldi_ctx);

    CHECK_MSG(g_ldi_ctx.cfg_valid, "cfg_valid 应为 true");
    CHECK_MSG(g_ldi_ctx.cfg.module_count == before_count,
              "无有效配置时应保持编译期默认表的条数 %u，得到 %u", (unsigned)before_count,
              (unsigned)g_ldi_ctx.cfg.module_count);
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_VMS) == before_vms,
              "无有效配置时 VMS 的 index 应保持 %u，得到 %u", (unsigned)before_vms,
              (unsigned)app_ldi_get_device_idx(APP_LDI_DEVICE_VMS));
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_CANOPY_LIGHT) == before_ea,
              "无有效配置时 EA 的 index 应保持 %u，得到 %u", (unsigned)before_ea,
              (unsigned)app_ldi_get_device_idx(APP_LDI_DEVICE_CANOPY_LIGHT));
    CHECK_MSG(before_ea != 0xFF, "用例自带的编译期表应声明 EA");
}

/* ================================================================
 *  1AH 设备初始化：device_num 是帧内值 —— 必须夹取后才能当循环边界
 * ================================================================ */

/** @brief 正常路径：7 个模块逐个回 status，全注册 → state READY */
static void case_init_seven_modules(void)
{
    TEST_BEGIN("1AH 正常路径：7 个模块逐个回 status，全注册 → READY");
    env_setup();
    declare_ea_module();

    const uint8_t types[7] = {
        APP_LDI_DEVICE_VMS,          APP_LDI_DEVICE_CANOPY_LIGHT, APP_LDI_DEVICE_VMS,
        APP_LDI_DEVICE_VMS,          APP_LDI_DEVICE_CANOPY_LIGHT, APP_LDI_DEVICE_VMS,
        APP_LDI_DEVICE_CANOPY_LIGHT,
    };
    make_init(7, types, 7);
    s_tx_count = 0;
    _ldi_cmd_init(NULL, s_init_buf, init_buf_len(7));

    CHECK_MSG(init_rsp_device_num() == 7, "响应 device_num 应为 7，得到 %d", init_rsp_device_num());
    for (unsigned i = 0; i < 7; i++)
        CHECK_MSG(init_rsp_status(i) == 0x00, "第 %u 个模块 status 应为 0x00，得到 %d", i,
                  init_rsp_status(i));
    CHECK_MSG(g_ldi_ctx.state == APP_LDI_STATE_READY, "全模块注册应置 READY");
}

/** @brief 越界：device_num=200 但帧里只有 2 个模块 → 夹到 2，不越界、不崩、响应自洽 */
static void case_init_device_num_overflow(void)
{
    TEST_BEGIN("1AH device_num 超出实际数据：夹到帧内容纳数（2），响应自洽");
    env_setup();
    declare_ea_module();

    /* 两个都必须在本机注册表里，判的才是"夹取"而不是"类型不存在" */
    const uint8_t types[2] = {APP_LDI_DEVICE_VMS, APP_LDI_DEVICE_CANOPY_LIGHT};
    make_init(200, types, 2); /* 声称 200，实际只写 2 个 → DATA 长度按 2 个算 */
    s_tx_count = 0;
    _ldi_cmd_init(NULL, s_init_buf, init_buf_len(2));

    CHECK_MSG(init_rsp_device_num() == 2,
              "应夹取为帧内容纳的 2，得到 %d（旧实现按 200 循环、越界读请求）",
              init_rsp_device_num());
    CHECK_MSG(init_rsp_status(0) == 0x00 && init_rsp_status(1) == 0x00,
              "被处理的两个模块应各有 status（0x00）");
    CHECK_MSG(g_ldi_ctx.state != APP_LDI_STATE_READY, "被夹取的请求不得判初始化成功");
}

/** @brief 1AH device_num=0（低位端点）：空请求不触发夹取 → 回 device_num=0 并按"成功"收尾
 *
 *  **为什么需要**：历史缺陷集中在"只判上界漏低位"；0 是低位的端点。按实现契约
 *  （`all_ok = (n == requested)`、循环不执行）空请求是"成功处理 0 个模块"，
 *  响应 device_num=0 且置 READY。钉住它：若哪天把 0 个模块改成拒帧，
 *  响应 device_num 与 state 必须一起改，本用例会先红 —— 而不是被默默改掉。
 *  反向验证：把最小合法值判成 1（如 `if (device_num == 0) return;`），
 *  本用例的两条断言立刻红。 */
static void case_init_device_num_zero(void)
{
    TEST_BEGIN("1AH device_num=0：空请求 → 回 device_num=0、status 自洽、READY");
    env_setup();

    make_init(0, NULL, 0); /* 无 module 字节，DATA = head + device_num */
    s_tx_count = 0;
    _ldi_cmd_init(NULL, s_init_buf, init_buf_len(0));

    CHECK_MSG(init_rsp_device_num() == 0, "空请求应回填 device_num=0，得到 %d",
              init_rsp_device_num());
    CHECK_MSG(g_ldi_ctx.state == APP_LDI_STATE_READY,
              "按实现契约 0==0 不触发夹取，应置 READY（state=%d）", (int)g_ldi_ctx.state);
}

/* ================================================================
 *  1BH E9（VMS）：分派层 → 渲染的完整链路
 *
 *  回归背景：`_ldi_cmd_ctrl` 曾用一刀切 `mod_len ≥ head+sizeof(vms)=8` 校验，
 *  把 02H 清屏（module 只有 4B）整条拒掉 → 现场清屏完全不响应。这里构造**真正的
 *  1BH 帧**走分派层，断言真实的 FILL 颜色/区域（不是替身参数）。
 * ================================================================ */

/** @brief 构造 1BH E9 module：mod_len / func / clear_type 都由调用方给（低位矩阵用）
 *  @return DATA 域（不含 LDI 帧头）的字节数 */
static uint16_t make_ctrl_vms_raw(uint16_t mod_len, uint8_t func, uint8_t clear_type)
{
    memset(s_ctrl_buf, 0, sizeof s_ctrl_buf);
    uint8_t *p = s_ctrl_buf + sizeof(app_ldi_ctrl_head_t);
    *p++       = 1; /* device_num */
    *p++       = (uint8_t)(mod_len >> 8);
    *p++       = (uint8_t)mod_len;
    *p++       = APP_LDI_DEVICE_VMS;
    *p++       = 1; /* device_index */
    *p++       = func;
    *p++       = clear_type;
    return (uint16_t)(sizeof(app_ldi_ctrl_head_t) + 1U + 2U + 4U);
}

/** @brief 构造 1BH E9 02H 清屏 module：head(2)+func(1)+clear_type(1)=4 */
static void make_ctrl_vms_clear(uint8_t clear_type)
{
    (void)make_ctrl_vms_raw(4, 0x02, clear_type);
}
#define CTRL_VMS_CLEAR_DATA_LEN (sizeof(app_ldi_ctrl_head_t) + 1U + 2U + 4U)

/** @brief 构造 1BH E9 01H 显示控制 module：head(2)+sizeof(vms)(6)+text；返回 DATA 长度 */
static uint16_t make_ctrl_vms_display(const char *text, uint8_t textlen)
{
    memset(s_ctrl_buf, 0, sizeof s_ctrl_buf);
    uint8_t *p       = s_ctrl_buf + sizeof(app_ldi_ctrl_head_t);
    uint16_t mod_len = (uint16_t)(sizeof(app_ldi_module_head_t) + sizeof(app_ldi_ctrl_vms_t) + textlen);
    *p++             = 1; /* device_num */
    *p++             = (uint8_t)(mod_len >> 8);
    *p++             = (uint8_t)mod_len;
    *p++             = APP_LDI_DEVICE_VMS;
    *p++             = 1;    /* device_index */
    *p++             = 0x01; /* func = 显示控制 */
    *p++             = 0x01; /* font_color 绿 */
    *p++             = 0x00; /* font_size 自适应 */
    *p++             = 0x00; /* font_line */
    *p++             = 0x00; /* keep_time 永久 */
    *p++             = 0x01; /* format 居中 */
    memcpy(p, text, textlen);
    return (uint16_t)(sizeof(app_ldi_ctrl_head_t) + 1U + 2U + mod_len);
}

/** @brief 02H 清屏走分派层（FLAT）：FILL=映射色、整屏语义、status=00H；含 clear_type=0x00
 *
 *  00H（文字清屏 = 黑）是映射表的低位端点：只测 02H/04H 会漏掉"低位被当成非法拒绝"
 *  或"下标回绕"这两类历史缺陷。 */
static void case_ctrl_vms_clear_flat_dispatch(void)
{
    TEST_BEGIN("1BH E9 02H 清屏走分派层（FLAT）：FILL=映射色、整屏、status=00H");
    env_setup();
    s_fold_mode_stub = APP_FOLD_MODE_FLAT;
    s_vms_rec_cnt    = 0;
    s_tx_count       = 0;

    make_ctrl_vms_clear(0x02); /* 02H → s_clear_color_map[2] = GREEN */
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, (uint16_t)CTRL_VMS_CLEAR_DATA_LEN);

    CHECK_MSG(ctrl_rsp_status() == 0x00, "02H 清屏 status 应 00H，得到 0x%02X", ctrl_rsp_status());
    CHECK_MSG(s_vms_rec_cnt == 1, "应恰好一次渲染，得到 %d", s_vms_rec_cnt);
    CHECK_MSG(s_vms_rec_cnt == 1 && s_vms_recs[0].type == APP_RENDER_TYPE_FILL, "应为一次 FILL");
    CHECK_MSG(s_vms_rec_cnt == 1 && s_vms_recs[0].color == DEV_DISPLAY_COLOR_GREEN,
              "clear_type=02H 应映射为绿，得到 %u",
              s_vms_rec_cnt ? (unsigned)s_vms_recs[0].color : 99U);
    CHECK_MSG(s_vms_rec_cnt == 1 && s_vms_recs[0].w == 0 && s_vms_recs[0].h == 0,
              "FLAT 清屏应为整屏（w=h=0 全屏语义）");

    /* 下界端点：00H = 文字清屏（黑），是映射表 [0] —— 低位回绕/越界的哨兵 */
    s_vms_rec_cnt = 0;
    s_tx_count    = 0;
    make_ctrl_vms_clear(0x00);
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, (uint16_t)CTRL_VMS_CLEAR_DATA_LEN);
    CHECK_MSG(ctrl_rsp_status() == 0x00, "clear_type=00H 应成功，status 得到 0x%02X",
              ctrl_rsp_status());
    CHECK_MSG(s_vms_rec_cnt == 1 && s_vms_recs[0].type == APP_RENDER_TYPE_FILL,
              "clear_type=00H 应产生一次 FILL，得到 %d", s_vms_rec_cnt);
    CHECK_MSG(s_vms_rec_cnt == 1 && s_vms_recs[0].color == DEV_DISPLAY_COLOR_BLACK,
              "clear_type=00H（文字清屏）应映射为黑，得到 %u",
              s_vms_rec_cnt ? (unsigned)s_vms_recs[0].color : 99U);
}

/** @brief 02H 清屏走分派层（变体2）：只清上半，颜色=映射色 */
static void case_ctrl_vms_clear_variant2_dispatch(void)
{
    TEST_BEGIN("1BH E9 02H 清屏走分派层（变体2）：只清上半、FILL=映射色");
    env_setup();
    s_fold_mode_stub = APP_FOLD_MODE_FOLD_E9_EA;
    s_scr_w = 48;
    s_scr_h = 32;
    s_fold0_y = 0;
    s_fold0_h = 16;
    s_vms_rec_cnt = 0;
    s_tx_count    = 0;

    make_ctrl_vms_clear(0x04); /* 04H → BLUE */
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, (uint16_t)CTRL_VMS_CLEAR_DATA_LEN);

    CHECK_MSG(ctrl_rsp_status() == 0x00, "02H 清屏 status 应 00H，得到 0x%02X", ctrl_rsp_status());
    CHECK_MSG(s_vms_rec_cnt == 1 && s_vms_recs[0].type == APP_RENDER_TYPE_FILL,
              "应为一次 FILL，得到 %d", s_vms_rec_cnt);
    CHECK_MSG(s_vms_rec_cnt == 1 && s_vms_recs[0].color == DEV_DISPLAY_COLOR_BLUE,
              "clear_type=04H 应映射为蓝，得到 %u",
              s_vms_rec_cnt ? (unsigned)s_vms_recs[0].color : 99U);
    CHECK_MSG(s_vms_rec_cnt == 1 && s_vms_recs[0].x == 0 && s_vms_recs[0].y == 0 &&
                  s_vms_recs[0].w == 48 && s_vms_recs[0].h == 16,
              "变体2 应只清上半 48x16@(0,0)");
}

/** @brief 01H 显示控制走分派层（FLAT）：文本长度正确传出、渲染出 TEXT、status=00H */
static void case_ctrl_vms_display_dispatch(void)
{
    TEST_BEGIN("1BH E9 01H 显示控制走分派层：TEXT 渲染、status=00H");
    env_setup();
    s_fold_mode_stub = APP_FOLD_MODE_FLAT;
    s_vms_rec_cnt    = 0;
    s_tx_count       = 0;

    uint16_t data_len = make_ctrl_vms_display("AB", 2);
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, data_len);

    CHECK_MSG(ctrl_rsp_status() == 0x00, "01H 显示控制 status 应 00H，得到 0x%02X", ctrl_rsp_status());
    bool text_ok = false;
    for (int i = 0; i < s_vms_rec_cnt; i++)
        if (s_vms_recs[i].type == APP_RENDER_TYPE_TEXT && s_vms_recs[i].len == 2) text_ok = true;
    CHECK_MSG(text_ok, "应渲染出一笔 len=2 的 TEXT（文本长度按 mod_len 正确传出）");
}

/** @brief 从捕获到的 B1H 响应里取 device_num（实现回填的是**实际处理数** processed） */
static int ctrl_rsp_device_num(void)
{
    if (s_tx_count == 0) return -1;
    return s_tx_buf[8 + sizeof(app_ldi_ctrl_head_t)];
}

/** @brief 1BH mod_len 的低位盲区：<3（连 module 头都装不下）停止解析；3（≥下限但装不下 02H 清屏的 4）→ status=01H 不渲染
 *
 *  **为什么需要**：mod_len 是帧内取来的 16 位值，历次缺陷都出在"只判上界漏低位" ——
 *  用回绕/越界的长度去读子帧，轻则读到帧外，重则按巨量文本排版。这里钉住两个低位端点：
 *    · mod_len = 0 / 2（< LDI_CTRL_MODULE_MIN=3）：不能按它推进，直接停止解析，
 *      响应 device_num 回填 0、零渲染；
 *    · mod_len = 3（过了下限、但装不下 head(2)+func(1)+clear_type(1)=4）：
 *      该 module 回 status=01H，且**不得**调 render。
 *  期望值按被测实现的实际契约取值（停止解析 vs 单模块失败），不是"应该拒帧"的假设。 */
static void case_ctrl_mod_len_low_bounds(void)
{
    TEST_BEGIN("1BH mod_len 低位：0/2 停止解析（device_num=0）、3 → status=01H 不渲染");
    env_setup();
    s_fold_mode_stub = APP_FOLD_MODE_FLAT;

    /* mod_len = 0：剩余字节够读长度域，但子帧声明为空 → 停止解析，不产生 module 回包 */
    s_vms_rec_cnt = 0;
    s_tx_count    = 0;
    make_ctrl_vms_raw(0, 0x02, 0x02); /* 帧里另有 4 字节，但 mod_len 声称 0 */
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, CTRL_VMS_CLEAR_DATA_LEN);
    CHECK_MSG(ctrl_rsp_device_num() == 0, "mod_len=0 应停止解析、回填 device_num=0，得到 %d",
              ctrl_rsp_device_num());
    CHECK_MSG(s_vms_rec_cnt == 0, "mod_len=0 不得渲染（calls=%d）", s_vms_rec_cnt);

    /* mod_len = 2（< 3）：同理 */
    s_vms_rec_cnt = 0;
    s_tx_count    = 0;
    make_ctrl_vms_raw(2, 0x02, 0x02);
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, CTRL_VMS_CLEAR_DATA_LEN);
    CHECK_MSG(ctrl_rsp_device_num() == 0, "mod_len=2 应停止解析、回填 device_num=0，得到 %d",
              ctrl_rsp_device_num());
    CHECK_MSG(s_vms_rec_cnt == 0, "mod_len=2 不得渲染（calls=%d）", s_vms_rec_cnt);

    /* mod_len = 3：过了全局下限，但 02H 清屏至少需要 4 → 该 module status=01H，不渲染 */
    s_vms_rec_cnt = 0;
    s_tx_count    = 0;
    make_ctrl_vms_raw(3, 0x02, 0x02);
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, CTRL_VMS_CLEAR_DATA_LEN);
    CHECK_MSG(ctrl_rsp_device_num() == 1, "mod_len=3 是「处理但失败」，应回填 device_num=1，得到 %d",
              ctrl_rsp_device_num());
    CHECK_MSG(ctrl_rsp_status() == 0x01, "mod_len=3 应回 status=01H，得到 0x%02X", ctrl_rsp_status());
    CHECK_MSG(s_vms_rec_cnt == 0, "mod_len=3 不得渲染（calls=%d）", s_vms_rec_cnt);

    /* func = 0x00（低于 01H 基址）：payload 定长查表返回 0 → 拒绝，且不得按 text_len 排版 */
    s_vms_rec_cnt = 0;
    s_tx_count    = 0;
    make_ctrl_vms_raw(4, 0x00, 0x02);
    _ldi_cmd_ctrl(NULL, s_ctrl_buf, CTRL_VMS_CLEAR_DATA_LEN);
    CHECK_MSG(ctrl_rsp_status() == 0x01, "func=0x00 应回 status=01H，得到 0x%02X", ctrl_rsp_status());
    CHECK_MSG(s_vms_rec_cnt == 0, "func=0x00 不得渲染（calls=%d）", s_vms_rec_cnt);
}

/* ================================================================
 *  0BH 设备参数配置：**增量 upsert**（与上位机软件方的既定约定：一条一个编码）
 * ================================================================ */

static uint8_t s_cfg_buf[128];

/** @brief 构造一条 0BH 请求：n 个 module（type/index 由数组给，vendor 填图案）
 *  @return 请求 DATA 域实际长度 */
static uint16_t make_0bh(const uint8_t *types, const uint8_t *indices, uint8_t n)
{
    memset(s_cfg_buf, 0, sizeof s_cfg_buf);
    app_ldi_req_head_t *head = (app_ldi_req_head_t *)s_cfg_buf;
    head->lane_code[0]       = 0x12; /* 顺带验证 head 被持久化 */
    head->cert_info[0]       = 0x34;

    uint8_t *p = s_cfg_buf + sizeof(app_ldi_req_head_t);
    *p++       = n;
    for (uint8_t i = 0; i < n; i++) {
        *p++             = types[i];
        *p++             = indices[i];
        uint8_t mod_size = _ldi_cfg_module_size((app_ldi_device_t)types[i]);
        uint8_t vendor_len = (mod_size > sizeof(app_ldi_module_head_t))
                                 ? (uint8_t)(mod_size - sizeof(app_ldi_module_head_t))
                                 : 0U;
        for (uint8_t v = 0; v < vendor_len; v++) *p++ = (uint8_t)(0xA0U + i);
    }
    return (uint16_t)(p - s_cfg_buf);
}

/** @brief 0BH 增量 upsert：先配 {E9} 再配 {EA} → 两者都在、序号各自更新、条数不变 */
static void case_set_config_incremental_upsert(void)
{
    TEST_BEGIN("0BH 增量 upsert：先配 E9 再配 EA → 两者都在，序号各自更新");
    env_setup();
    declare_ea_module(); /* 用例自带编译期表 {VMS, EA} */

    const uint8_t count_before = g_ldi_ctx.cfg.module_count;

    /* ① 配 E9（index=3） */
    uint8_t types[1] = {APP_LDI_DEVICE_VMS};
    uint8_t idxs[1]  = {3};
    s_tx_count       = 0;
    uint16_t len     = make_0bh(types, idxs, 1);
    _ldi_cmd_set_config(NULL, s_cfg_buf, len);
    CHECK_MSG(rsp_status() == 0x00, "配 E9 应成功，status=0x%02X", rsp_status());
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_VMS) == 3, "E9 index 应为 3");
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_CANOPY_LIGHT) != 0xFF,
              "增量配 E9 不得把 EA 抹掉");

    /* ② 再配 EA（index=4）→ 先配的 E9 仍在 */
    types[0]   = APP_LDI_DEVICE_CANOPY_LIGHT;
    idxs[0]    = 4;
    s_tx_count = 0;
    len        = make_0bh(types, idxs, 1);
    _ldi_cmd_set_config(NULL, s_cfg_buf, len);
    CHECK_MSG(rsp_status() == 0x00, "配 EA 应成功，status=0x%02X", rsp_status());
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_CANOPY_LIGHT) == 4, "EA index 应为 4");
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_VMS) == 3, "先配的 E9 应仍在且 index=3");
    CHECK_MSG(g_ldi_ctx.cfg.module_count == count_before, "条数不变（编译期 %u），得到 %u",
              (unsigned)count_before, (unsigned)g_ldi_ctx.cfg.module_count);

    /* RAM 与 Flash 一致 */
    app_flash_ldi_cfg_info_t got = {0};
    CHECK_MSG(app_flash_ldi_load_config(&got), "应能读回记录");
    CHECK_MSG(got.module_count == count_before, "记录条数应为 %u，得到 %u",
              (unsigned)count_before, (unsigned)got.module_count);
    CHECK_MSG(got.lane_hex[0] == 0x12 && got.cert[0] == 0x34, "lane/cert 应落盘");
}

/** @brief 0BH 未知编码：不采纳（不进表），响应 status=01H，表不变 */
static void case_set_config_unknown_type_rejected(void)
{
    TEST_BEGIN("0BH 未知编码：不采纳、status=01H、表不变");
    env_setup();
    declare_ea_module();

    const uint8_t before_vms   = app_ldi_get_device_idx(APP_LDI_DEVICE_VMS);
    const uint8_t before_ea    = app_ldi_get_device_idx(APP_LDI_DEVICE_CANOPY_LIGHT);
    const uint8_t count_before = g_ldi_ctx.cfg.module_count;

    uint8_t types[1] = {APP_LDI_DEVICE_DISPLAY}; /* 本机编译期表里没有 */
    uint8_t idxs[1]  = {1};
    s_tx_count       = 0;
    uint16_t len     = make_0bh(types, idxs, 1);
    _ldi_cmd_set_config(NULL, s_cfg_buf, len);

    CHECK_MSG(rsp_status() == 0x01, "未知编码应回 01H，得到 0x%02X", rsp_status());
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_DISPLAY) == 0xFF, "未知编码不得进表");
    CHECK_MSG(app_ldi_get_device_idx(APP_LDI_DEVICE_VMS) == before_vms &&
                  app_ldi_get_device_idx(APP_LDI_DEVICE_CANOPY_LIGHT) == before_ea,
              "表应保持不变");
    CHECK_MSG(g_ldi_ctx.cfg.module_count == count_before, "条数不变");
}

/** @brief 覆盖 0BH 请求头里的 lane/cert 首字节（用于检测"被拒还改了 RAM"） */
static void set_0bh_head_ids(uint8_t lane0, uint8_t cert0)
{
    app_ldi_req_head_t *h = (app_ldi_req_head_t *)s_cfg_buf;
    h->lane_code[0]       = lane0;
    h->cert_info[0]       = cert0;
}

/** @brief 构造只有 head+device_num、没有 module 字节的 0BH 请求（造截断/非法 device_num） */
static uint16_t make_0bh_raw(uint8_t device_num)
{
    memset(s_cfg_buf, 0, sizeof s_cfg_buf);
    uint8_t *p = s_cfg_buf + sizeof(app_ldi_req_head_t);
    *p++       = device_num;
    return (uint16_t)(sizeof(app_ldi_req_head_t) + 1U);
}

/** @brief 0BH 被拒路径必须**原子**：短帧 / device_num 非法 / 未知编码 / 截断都不得改 RAM */
static void case_set_config_reject_is_atomic(void)
{
    TEST_BEGIN("0BH 被拒（未知编码/截断/device_num 0 与超限/模块短 1 字节）→ RAM 逐字节不变");
    env_setup();

    /* 基线：先成功配一次 E9 index=3，让 RAM 有非默认内容 */
    uint8_t  t[1]  = {APP_LDI_DEVICE_VMS};
    uint8_t  ix[1] = {3};
    s_tx_count     = 0;
    uint16_t len   = make_0bh(t, ix, 1);
    _ldi_cmd_set_config(NULL, s_cfg_buf, len);
    CHECK_MSG(rsp_status() == 0x00, "基线配置应成功，status=0x%02X", rsp_status());
    app_flash_ldi_cfg_info_t snap = g_ldi_ctx.cfg;

    /* ① 未知编码：lane/cert 用不同值（0xAA/0xBB）—— 若被拒还改了 RAM 就能抓到 */
    uint8_t dt[1] = {APP_LDI_DEVICE_DISPLAY}; /* 本机编译期表里没有 */
    uint8_t di[1] = {1};
    s_tx_count    = 0;
    len           = make_0bh(dt, di, 1);
    set_0bh_head_ids(0xAA, 0xBB);
    _ldi_cmd_set_config(NULL, s_cfg_buf, len);
    CHECK_MSG(rsp_status() == 0x01, "未知编码应 01H，得到 0x%02X", rsp_status());
    CHECK_MSG(memcmp(&g_ldi_ctx.cfg, &snap, sizeof snap) == 0,
              "未知编码被拒后 RAM 应逐字节不变（含 lane/cert）");

    /* ② 截断：device_num=1 但 DATA 只有 head+device_num（无 module 字节） */
    s_tx_count = 0;
    len        = make_0bh_raw(1);
    set_0bh_head_ids(0xAA, 0xBB);
    _ldi_cmd_set_config(NULL, s_cfg_buf, len);
    CHECK_MSG(rsp_status() == 0x01, "截断帧应 01H，得到 0x%02X", rsp_status());
    CHECK_MSG(memcmp(&g_ldi_ctx.cfg, &snap, sizeof snap) == 0, "截断被拒后 RAM 应逐字节不变");

    /* ③ device_num 非法（7 > 上限 6） */
    s_tx_count = 0;
    len        = make_0bh_raw(7);
    set_0bh_head_ids(0xAA, 0xBB);
    _ldi_cmd_set_config(NULL, s_cfg_buf, len);
    CHECK_MSG(rsp_status() == 0x01, "device_num 非法应 01H，得到 0x%02X", rsp_status());
    CHECK_MSG(memcmp(&g_ldi_ctx.cfg, &snap, sizeof snap) == 0,
              "device_num 非法被拒后 RAM 应逐字节不变");

    /* ④ device_num = 0（低位端点，显式拒收）：历史缺陷集中在"只判上界漏低位" */
    s_tx_count = 0;
    len        = make_0bh_raw(0);
    set_0bh_head_ids(0xAA, 0xBB);
    _ldi_cmd_set_config(NULL, s_cfg_buf, len);
    CHECK_MSG(rsp_status() == 0x01, "device_num=0 应 01H（不得当空操作静默收下），得到 0x%02X",
              rsp_status());
    CHECK_MSG(memcmp(&g_ldi_ctx.cfg, &snap, sizeof snap) == 0,
              "device_num=0 被拒后 RAM 应逐字节不变");

    /* ⑤ 模块字节数少 1：E9 的 module 定长 12B（head 2 + vendor 10），len-1 后只剩 11B →
       拒绝而不是按 mod_size=12 多读 1 字节（那是帧外的字节） */
    s_tx_count = 0;
    len        = make_0bh(t, ix, 1);
    set_0bh_head_ids(0xAA, 0xBB);
    _ldi_cmd_set_config(NULL, s_cfg_buf, (uint16_t)(len - 1));
    CHECK_MSG(rsp_status() == 0x01, "模块声明长度内少 1 字节应 01H，得到 0x%02X", rsp_status());
    CHECK_MSG(memcmp(&g_ldi_ctx.cfg, &snap, sizeof snap) == 0, "短 1 字节被拒后 RAM 应逐字节不变");
}

/** @brief ① 写后读：save 成功必须失效加载缓存，否则 load 返回保存前的旧值 */
static void case_save_then_load_returns_new(void)
{
    TEST_BEGIN("app_flash_ldi_*：save 后 load 必须返回刚存的值（缓存失效）");
    env_setup();

    /* 先触发一次加载把缓存填上（W25Qxx 为空 → false，缓存记为"无有效配置"）——
       修复前 save 不失效缓存，第二次 load 会直接返回这份空缓存。 */
    app_flash_ldi_cfg_info_t before = {0};
    (void)app_flash_ldi_load_config(&before);

    app_flash_ldi_cfg_info_t cfg = {0};
    memcpy(cfg.device_ip, IP_A, 4);
    cfg.device_port             = PORT;
    cfg.module_count            = 1;
    cfg.modules[0].device_type  = APP_LDI_DEVICE_VMS;
    cfg.modules[0].device_index = 9;
    CHECK_MSG(app_flash_ldi_save_config(&cfg) == 0, "保存应成功");

    app_flash_ldi_cfg_info_t got = {0};
    CHECK_MSG(app_flash_ldi_load_config(&got), "save 后 load 应成功（缓存已失效、重读 Flash）");
    CHECK_MSG(got.modules[0].device_index == 9, "save→load 应返回刚存的值，得到 %u",
              (unsigned)got.modules[0].device_index);
    CHECK_MSG(memcmp(got.device_ip, IP_A, 4) == 0, "IP 也应为刚存的值");
}

/* ================================================================ */

/** @brief 在子进程里跑一个用例
 *
 *  fork 的父子各自有独立的 g_pass/g_fail（写时复制），所以**计数必须在子进程里
 *  打印**，父进程只能从退出码知道成败。第一版忘了这点：父进程拿自己的计数器去
 *  比对，既漏统计又重复记失败，输出全是"子进程异常退出"。
 *  fflush 是必须的 —— _exit 不刷 stdio 缓冲，管道下子进程的输出会被整个丢掉。 */

int main(void)
{
    /* 每个用例 fork 独立进程：注册表 / 块位表 / g_ldi_ctx 都是文件级静态且无重置接口，
       与 test_cfg_sched.c 同一处理方式。 */
    struct {
        const char *name;
        void (*fn)(void);
    } cases[] = {
        {"0AH 后两条记录都含新值", case_both_records_written},
        {"LDI 写失败不阻塞 IAP 镜像", case_ldi_failure_does_not_block_mirror},
        {"IAP 镜像失败对上位机不可见", case_mirror_failure_is_invisible_to_host},
        {"连续两次 0AH 两条都跟着走", case_second_0ah_overwrites_both},
        {"app_flash_ldi：save→load 返回新值", case_save_then_load_returns_new},
        {"W25Qxx 无配置：ctx_init 采纳 IAP 并通知运行态", case_ctx_init_else_adopts_iap_and_notifies},
        {"Flash 同类型：同步 index+vendor", case_ctx_init_syncs_same_type},
        {"Flash 额外类型：忽略（类型由编译期决定）", case_ctx_init_ignores_extra_type},
        {"无有效配置：保持编译期默认表", case_ctx_init_no_cfg_keeps_default},
        {"0BH 增量 upsert：先配 E9 再配 EA 两者都在", case_set_config_incremental_upsert},
        {"0BH 未知编码：不采纳、status=01H", case_set_config_unknown_type_rejected},
        {"0BH 被拒：RAM 逐字节不变（原子）", case_set_config_reject_is_atomic},
        {"1AH：7 个模块逐个回 status", case_init_seven_modules},
        {"1AH：device_num 超出实际数据 → 夹取", case_init_device_num_overflow},
        {"1AH：device_num=0 空请求 → 回 0、READY", case_init_device_num_zero},
        {"EA 显示控制：00H/01H/02H 接线与 CtlStatus", case_ctrl_ea_ok_paths},
        {"EA 显示控制：拒绝路径 → CtlStatus=01H", case_ctrl_ea_reject},
        {"EA 显示控制：未声明 EA 不进处理", case_ctrl_ea_unconfigured},
        {"E9 02H 清屏走分派层（FLAT）", case_ctrl_vms_clear_flat_dispatch},
        {"E9 02H 清屏走分派层（变体2 只清上半）", case_ctrl_vms_clear_variant2_dispatch},
        {"E9 01H 显示控制走分派层", case_ctrl_vms_display_dispatch},
        {"1BH mod_len/func 低位盲区", case_ctrl_mod_len_low_bounds},
        {"EA 显示控制：非折叠不动作（保持 TODO）", case_ctrl_ea_flat_untouched},
    };

    int failed = 0;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        (void)cases[i].name; /* 用例自己用 TEST_BEGIN 打印标题 */
        if (!run_case(cases[i].fn)) failed++;
    }

    printf("\n用例 %zu 个，失败 %d 个\n", sizeof(cases) / sizeof(cases[0]), failed);
    return failed ? 1 : 0;
}

#endif /* BOARD_HAS_IAP_RECORD */
