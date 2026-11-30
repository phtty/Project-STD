/**
 * @file    dev_p20_16x16_1000001055.c
 * @brief   3833024 板 P20 16x16 模组显示驱动：HUB75 映射与刷新
 */

#include "dev_display.h"

#include <string.h>
#include "initcall.h"

/* ================================================================
 *  P20 模组参数
 * ================================================================ */

#define P20_MODULE_ROWS         (8U)  /* 每行模块数 */
#define P20_MODULE_COLS         (2U)  /* 每列模块数 */
#define P20_MODULE_PIXEL_ROW    (16U) /* 单模块每行像素数 */
#define P20_MODULE_PIXEL_COL    (16U) /* 单模块每列像素数 */
#define P20_CHANNELS_PER_MODULE (2U)  /* 每模块通道数（R1G1B1 + R2G2B2） */
#define P20_SCAN_LINES          (1U)  /* 静态扫描 */

/* ---- 派生参数（由模组参数计算，勿手动修改） ---- */
#define P20_SCREEN_ROWS    (P20_MODULE_ROWS * P20_MODULE_PIXEL_ROW)                                                  /* 16 */
#define P20_SCREEN_COLS    (P20_MODULE_COLS * P20_MODULE_PIXEL_COL)                                                  /* 16 */
#define P20_BUFFER_SIZE    (P20_SCREEN_ROWS * P20_SCREEN_COLS)                                                       /* 256 */
#define P20_TOTAL_CHANNELS (P20_MODULE_COLS * P20_CHANNELS_PER_MODULE)                                               /* 4 */
#define P20_CHANNEL_PIXELS (P20_MODULE_PIXEL_ROW * P20_MODULE_PIXEL_COL * P20_MODULE_ROWS / P20_CHANNELS_PER_MODULE) /* 64 */
#define P20_SCAN_LINE_PX   (P20_CHANNEL_PIXELS / P20_SCAN_LINES)                                                     /* 64 */

/* ================================================================
 *  hub75_buff 布局
 *
 * HUB75 协议以"组"为单位移位输出，每组 16 字节对应 4×4 像素块。
 * 屏幕 16×16 像素 → 4×4 组，每组覆盖 4 行 × 4 列。
 *
 * 每个组 16 字节 = 4 行 × 4 列，每组内布局：
 *   偏移  row%4  col: 0   1   2   3
 *   ───── ─────  ───────────────────
 *    0..3    0       6   4   2   0   ← 行镜像 (3 - col)
 *    4..7    1       7   5   3   1   ← 行镜像 + 偏移 1
 *    8..11   2       8  10  12  14   ← 行正序 + 偏移 9
 *   12..15   3       9  11  13  15   ← 行正序 + 偏移 8
 *
 * 每组 2 字节一组（对应 R/G/B 三色），每组内 4 行的偏移规律
 * 由 HUB75 驱动芯片的数据输入格式决定。
 * ================================================================ */

#define P20_GROUP_SIZE        (16U)                                        // 每组的像素个数
#define P20_GROUP_PER_ROW     (P20_MODULE_ROWS * P20_MODULE_PIXEL_ROW / 4) // 单行组数
#define P20_GROUP_PER_CHANNEL (P20_GROUP_PER_ROW * 4)                      // 单通道组数

/* ---- BSRR 预计算查表 ---- */
typedef struct {
    pl_hub75_bsrr_t r, g, b;
} module_bsrr_t;

[[gnu::section(".ccmram")]] static module_bsrr_t s_bsrr_table[P20_TOTAL_CHANNELS][8];

/* ---- P20 实例 ---- */
typedef struct {
    dev_display_t base;
} dev_display_module_t;

[[gnu::section(".ccmram")]] static uint8_t s_pixel_map[P20_BUFFER_SIZE];
[[gnu::section(".ccmram")]] static uint8_t s_hub75_buff[P20_BUFFER_SIZE];

static dev_display_module_t s_p20_dev = {
    .base = {
        .ops                 = nullptr, /* 由 dev_display_p20_init 设置 */
        .module_rows         = P20_MODULE_PIXEL_ROW,
        .module_cols         = P20_MODULE_PIXEL_COL,
        .channels_per_module = P20_CHANNELS_PER_MODULE,
        .modules_per_row     = P20_MODULE_ROWS,
        .modules_per_col     = P20_MODULE_COLS,
        .scan_lines          = P20_SCAN_LINES,
        /* P20 只有 R/G 灯珠：黑/红/绿/黄 4 色（去掉 B/紫/青/白）*/
        .supported_color_mask = DEV_DISPLAY_COLOR_ALL & ~(DEV_DISPLAY_COLOR_BIT(DEV_DISPLAY_COLOR_BLUE) | DEV_DISPLAY_COLOR_BIT(DEV_DISPLAY_COLOR_PURPLE) | DEV_DISPLAY_COLOR_BIT(DEV_DISPLAY_COLOR_CYAN) | DEV_DISPLAY_COLOR_BIT(DEV_DISPLAY_COLOR_WHITE)),
        .screen_rows          = P20_SCREEN_ROWS,
        .screen_cols          = P20_SCREEN_COLS,
        .total_channels       = P20_TOTAL_CHANNELS,
        .channel_pixels       = P20_CHANNEL_PIXELS,
        .scan_line_pixels     = P20_SCAN_LINE_PX,
        .buffer_size          = P20_BUFFER_SIZE,
        .pixel_map            = s_pixel_map,
        .hub75_buff           = s_hub75_buff,
        .light_level          = 1,
    },
};

/* ================================================================
 *  prepare: pixel_map → hub75_buff 像素重排
 *
 *  pixel_map[] 按行优先存储（y * screen_rows + x），
 *  hub75_buff[] 按"组"组织以匹配 HUB75 移位寄存器输入时序。
 *  此函数将像素值从逻辑坐标映射到硬件输出缓冲。
 * ================================================================ */

static void _p20_prepare(dev_display_t *dev)
{
    int32_t group_index = 0; /* 当前像素所属的"组"索引 */
    int32_t pixel_col   = 0; /* 像素列坐标 x */
    int32_t pixel_row   = 0; /* 像素行坐标 y */

    for (int32_t linear = 0; linear < (int32_t)dev->buffer_size; linear++) {
        pixel_col = linear % (int32_t)dev->screen_rows; /* 行优先: x先递增 */
        pixel_row = linear / (int32_t)dev->screen_rows;

        int32_t grow = pixel_row / 4;
        int32_t gcol = pixel_col / 4;

        /* 计算组索引*/
        group_index = gcol * 2 + (1 - grow % 2) + grow % 4 / 2 * (grow / 2 * 2 * P20_GROUP_PER_ROW) + (1 - grow % 4 / 2) * grow / 4 * P20_GROUP_PER_CHANNEL;

        /* 计算组内偏移*/
        dev->hub75_buff[pixel_row % 4 * 4 + pixel_col % 4 + group_index * P20_GROUP_SIZE] = dev->pixel_map[linear];
    }
}

/* ================================================================
 *  scan: 逐像素输出 — BSRR 查表 + CLK 脉冲
 *
 *  hub75_buff[] 存储的是颜色索引 (0~7)，扫描时查 s_bsrr_table
 *  得到该通道、该颜色的 R/G/B 三组 {port, BSRR_val}，直接 flush 输出。
 * ================================================================ */

static inline void _p20_scan(dev_display_t *dev, uint8_t line)
{
    for (uint16_t pixel = 0; pixel < dev->scan_line_pixels; pixel++) {
        /* 当前像素在所有通道中的起始偏移 */
        uint16_t pixel_base = (uint16_t)line * dev->scan_line_pixels + pixel;

        /* 同一像素位置同时输出所有通道的颜色数据 */
        for (uint8_t ch = 0; ch < dev->total_channels; ch++) {
            uint8_t color       = dev->hub75_buff[pixel_base + ch * dev->channel_pixels];
            module_bsrr_t *bsrr = &s_bsrr_table[ch][color];
            pl_hub75_bsrr_flush(&bsrr->r);
            pl_hub75_bsrr_flush(&bsrr->g);
            pl_hub75_bsrr_flush(&bsrr->b);
        }

        /* 锁存当前像素数据到移位寄存器 */
        pl_hub75_clock_pulse();
    }
}

/* ---- set_row: ABCD 行地址编码 (静态扫描无需切换行) ---- */
static void _p20_set_row(uint8_t row)
{
    pl_hub75_set_row(row);
}

/* ---- ops 虚表 ---- */
static const dev_display_ops_t s_p20_ops = {
    .prepare = _p20_prepare,
    .scan    = _p20_scan,
    .set_row = _p20_set_row,
};

/* ================================================================
 *  dev_p20_16x16_1000001055_init: 预计算 BSRR 查表 + 绑定 ops
 *
 *  s_bsrr_table[ch][c] 存储通道 ch 在颜色 c (0~7) 时的 R/G/B 引脚输出值。
 *  颜色 c 的 bit0→R, bit1→G, bit2→B:
 *    - R 亮: (c & 1) != 0 → BSRR 置位（高电平）
 *    - R 灭: (c & 1) == 0 → BSRR 复位（低电平）
 *    - G 亮: (c & 2) != 0,  B 亮: (c & 4) != 0
 *
 *  预计算避免扫描热路径中的分支判断。
 * ================================================================ */

void dev_p20_16x16_1000001055_init(void)
{
    s_p20_dev.base.ops = &s_p20_ops;
    dev_display_register(&s_p20_dev.base);

    for (uint8_t ch = 0; ch < s_p20_dev.base.total_channels; ch++) {
        for (uint8_t color = 0; color < 8; color++) {
            /* R 通道: color bit0 决定亮灭 */
            s_bsrr_table[ch][color].r.port = g_hub75_pin_r[ch].port;
            s_bsrr_table[ch][color].r.val  = (color & 1) ? (uint32_t)g_hub75_pin_r[ch].pin        /* 置位: 输出高 */
                                                         : (uint32_t)g_hub75_pin_r[ch].pin << 16; /* 复位: 输出低 */

            /* G 通道: color bit1 决定亮灭 */
            s_bsrr_table[ch][color].g.port = g_hub75_pin_g[ch].port;
            s_bsrr_table[ch][color].g.val  = (color & 2) ? (uint32_t)g_hub75_pin_g[ch].pin
                                                         : (uint32_t)g_hub75_pin_g[ch].pin << 16;

            /* B 通道: color bit2 决定亮灭 */
            s_bsrr_table[ch][color].b.port = g_hub75_pin_b[ch].port;
            s_bsrr_table[ch][color].b.val  = (color & 4) ? (uint32_t)g_hub75_pin_b[ch].pin
                                                         : (uint32_t)g_hub75_pin_b[ch].pin << 16;
        }
    }
}
hw_dev_initcall(dev_p20_16x16_1000001055_init);
