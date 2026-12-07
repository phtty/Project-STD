/**
 * @file    app_cdsp_cmd.c
 * @brief   CDSP 命令层：A7 图片显示 / A8 图片固化（逐卡半屏门禁 + 直写实屏）
 */

#include "app_cdsp_cmd.h"

#include <string.h>

#include "crc_utils.h"

#include "app_screen.h"
#include "app_render.h"

#include "dev_display.h"

/* ---- A7 的 DATA 布局：位置 + 颜色 + 1bpp 位图 ---- */
typedef struct [[gnu::packed]] {
    uint8_t pos;   /**< 1 = 上屏，2 = 下屏 */
    uint8_t color; /**< 0x30~0x37（0x30 黑 / 0x31 红 / 0x32 绿 / 0x33 黄 / …） */
    uint8_t bitmap[];
} app_cdsp_pic_t;

/* ---- A8 的 DATA 布局：包序号 + 固化编号 + 颜色 + 1400B 位图 ---- */
typedef struct [[gnu::packed]] {
    uint8_t seq;      /**< 1 = 上屏，2 = 下屏 */
    uint8_t keep_num; /**< 固化编号：协议未定义"按编号取图"，只解析不消费 */
    uint8_t color;    /**< 0x30~0x37 */
    uint8_t bitmap[1400];
} app_cdsp_keep_t;

static_assert(sizeof(app_cdsp_keep_t) == 1403, "A8 的 DATA 必须是 3 + 1400 字节");

/* ---- B7 应答帧（与 CDSTD 的 app_cdstd_reply_status_t 同布局）---- */
typedef struct [[gnu::packed]] {
    uint16_t head;
    uint8_t  ver;
    uint8_t  seq;
    uint8_t  reserved[2];
    uint8_t  len[2];
    uint8_t  cmd;
    uint8_t  status;
    uint8_t  crc[2];
} app_cdsp_reply_t;

static_assert(sizeof(app_cdsp_reply_t) == 12, "B7 应答应为 12 字节");

/** @brief 帧的"位置/包序号"是不是本卡那一半
 *
 *  判据全部来自切分表，**不看主从标志**：主卡可以在任意一格（现场默认主卡就在下半），
 *  用 `addr` 判会把"哪一帧归我"和"谁是主卡"绑死。
 *
 *  @param code 1 = 上屏，2 = 下屏
 *  @return 1 = 归本卡；0 = 不是本卡；-1 = 码非法 / 布局不支持
 */
static int _cdsp_half_owner(uint8_t code)
{
    if ((1U != code) && (2U != code)) return -1;

    const app_screen_layout_t *layout = app_screen_layout();
    const app_screen_card_t   *card   = app_screen_card(app_screen_self_index());
    if ((nullptr == layout) || (nullptr == card)) return -1;

    /* 单卡：一块屏里的上下两半，两半都归自己（按 y 偏移画） */
    if (layout->count <= 1U) return 1;

    /* 多卡只支持"上下拼"（折叠屏）。左右并排时"上/下屏"没有意义，
       退回 -1（A7 由主卡回 0x30、A8 静默），避免两块卡抢同一帧。 */
    if (2U != app_screen_fold_count()) return -1;

    const bool upper = (0U == card->y);
    return ((1U == code) == upper) ? 1 : 0;
}

/**
 * @brief 把一张半屏 1bpp 位图落到**本卡实屏**
 *
 * 多卡：本卡屏正好是一整块（224×50），走 `app_screen_commit_bitmap()`；
 *       它只写 `dev_display`，不碰画布 —— 级联因此不会开轮、不会发带。
 * 单卡：一块屏里的上/下半，按 y 偏移画（走 `dev_display_*` 的矩形版本，
 *       `commit_bitmap` 的"整屏长度"校验不适用）。
 *
 * @param bm    1bpp 位图（MSB-first，行字节 = ceil(w/8)）
 * @param len   位图字节数
 * @param color 输出颜色（已转成 dev_display_color_t 的值）
 * @param code  1 = 上屏，2 = 下屏
 * @return true = 已落屏；false = 几何不符 / 位图不够 / 无显示
 */
static bool _cdsp_draw(const uint8_t *bm, uint16_t len, uint8_t color, uint8_t code)
{
    dev_display_t *d = dev_display_get();
    if ((nullptr == d) || (nullptr == bm)) return false;

    const app_screen_layout_t *layout = app_screen_layout();
    if (nullptr == layout) return false;

    const uint16_t row_bytes = (uint16_t)((d->screen_rows + 7U) / 8U);

    if (layout->count > 1U) {
        const uint16_t need = (uint16_t)(row_bytes * d->screen_cols);
        if ((0U == need) || (len < need)) return false;
        app_screen_commit_bitmap(bm, need, color);
        return true;
    }

    /* 单卡：一屏两半 */
    const uint16_t half = (uint16_t)(d->screen_cols / 2U);
    if (0U == half) return false;

    const uint16_t need = (uint16_t)(row_bytes * half);
    if (len < need) return false;

    const uint16_t y = (1U == code) ? 0U : half;
    dev_display_frame_begin(d);
    dev_display_fill(d, 0, y, d->screen_rows, half, DEV_DISPLAY_COLOR_BLACK);
    dev_display_draw_bitmap(d, 0, y, d->screen_rows, half, bm, (dev_display_color_t)color);
    dev_display_frame_end(d);
    return true;
}

/**
 * @brief 回一条 B7 状态帧（A7 专用；A8 协议无应答）
 *
 * @param ccb    帧来源通道
 * @param status 0x30 = 失败，0x31 = 成功
 */
static void _cdsp_reply(app_ccb_t *ccb, uint8_t status)
{
    if (nullptr == ccb) return;

    app_cdsp_reply_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.head   = 0xFFFFU;
    frame.len[1] = 0x02U;
    frame.cmd    = 0xB7U;
    frame.status = status;

    const uint16_t crc = crc16_xmodem((const uint8_t *)&frame + 2U, sizeof(frame) - 4U);
    frame.crc[0]       = (uint8_t)(crc >> 8);
    frame.crc[1]       = (uint8_t)crc;

    (void)app_ccb_send(ccb, (const uint8_t *)&frame, (uint16_t)sizeof(frame));
}

/** @brief 颜色码 0x30~0x37 → dev_display_color_t；越界返回 false */
static bool _cdsp_color(uint8_t code, uint8_t *out)
{
    if ((code < 0x30U) || (code > 0x37U)) return false;
    *out = (uint8_t)(code - 0x30U);
    return true;
}

void app_cdsp_pic_display(app_ccb_t *ccb, const uint8_t *data, uint16_t len)
{
    if ((nullptr == data) || (0U == len)) return;

    /* 先判归属：不是本卡的那一帧连校验都不做，静默丢弃（总线上每张卡都会收到两条） */
    const int own = _cdsp_half_owner(data[0]);
    if (own < 0) {
        /* 位置码非法：只由主卡回 0x30 —— 否则要么无人应答（主机超时），要么双应答撞车 */
        if (app_screen_is_master()) _cdsp_reply(ccb, 0x30U);
        return;
    }
    if (0 == own) return;

    const app_cdsp_pic_t *ctx = (const app_cdsp_pic_t *)data;
    if (len < (uint16_t)(sizeof(app_cdsp_pic_t) + 1U)) { /* 位图至少 1 字节 */
        _cdsp_reply(ccb, 0x30U);
        return;
    }

    uint8_t color = 0;
    if (!_cdsp_color(ctx->color, &color)) {
        _cdsp_reply(ccb, 0x30U);
        return;
    }

    const uint16_t bm_len = (uint16_t)(len - sizeof(app_cdsp_pic_t));
    if (!_cdsp_draw(ctx->bitmap, bm_len, color, ctx->pos)) {
        _cdsp_reply(ccb, 0x30U);
        return;
    }

    /* A7 是"显示"，不落盘（省 flash 擦写；固化由 A8 负责） */
    _cdsp_reply(ccb, 0x31U);
}

void app_cdsp_pic_fix(app_ccb_t *ccb, const uint8_t *data, uint16_t len)
{
    (void)ccb; /* 协议 4.9 明确"无反馈"：本命令不回帧（非法帧也静默丢弃） */

    if ((nullptr == data) || (len != sizeof(app_cdsp_keep_t))) return;

    const app_cdsp_keep_t *ctx = (const app_cdsp_keep_t *)data;
    if (1 != _cdsp_half_owner(ctx->seq)) return;

    uint8_t color = 0;
    if (!_cdsp_color(ctx->color, &color)) return;

    if (!_cdsp_draw(ctx->bitmap, (uint16_t)sizeof(ctx->bitmap), color, ctx->seq)) return;

    /* "固化"：本卡刚落到实屏的内容写进持久化记录（A8 的语义就是掉电不忘） */
    app_render_save();
}
