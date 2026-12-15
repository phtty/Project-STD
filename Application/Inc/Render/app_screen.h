/**
 * @file    app_screen.h
 * @brief   整屏门面 —— 逻辑画布、渲染目标、落屏、亮度
 *
 * **它解决什么**：级联场景里主卡要画的"整屏"比它自己那块屏大（其余由从卡显示），
 * 也需要把同一份内容按卡切分下发。若不收出一个门面，协议模块就要直接摸
 * `dev_display_t`、`app_render`、切分表三样东西 —— 那是本设计明确要避免的耦合。
 *
 * 约定：**凡是影响整屏的动作都从本模块过**，`app_casc` 只认本模块。
 *   · 渲染   —— 本模块实现 `app_render_target_t`（定义在 app_render.h）并注册为渲染目标，
 *               渲染引擎一行都不复制（MSL 那版复制了 200 行排版逻辑，是本设计要避开的）
 *   · 调光   —— `app_screen_set_brightness()` 一处设本地 + 置"待下发"标志
 *   · 落屏   —— `app_screen_commit_bitmap()`，**主卡本地与从卡走同一个函数**
 *   · 显存持久化 —— 通过 `app_render_persist_hook_fn_t` 接管（画布比实屏大，直存实屏会错位）
 *
 * 实现分四个 TU：门面职责（切分表/几何、落屏、身份）在 app_screen.c；画布那一簇
 * （1bpp 缓冲/渲染目标/抽带/静默期提交/持久化）在 app_screen_canvas.c；卡片状态与
 * 整屏状态快照在 app_screen_status.c；亮度在 app_screen_brightness.c —— 四者只经
 * 本头文件的按钮面（含 `app_screen_canvas_*` 与 `app_screen_card_state_store`
 * 内部接缝）耦合。
 *
 * 画布是 **1bpp 位掩码**（`row_bytes = (宽+7)/8`、行优先、MSB-first、bit=1 上色），
 * 与 `dev_display_draw_bitmap` 和 `app_render_persist_t` 的位序约定**逐位一致** ——
 * 三处同一约定，所以"画布抽取出的位图"从卡可以直接吃，零转码。
 *
 * 颜色：画布只记亮/灭，颜色另行记着 —— `app_screen` 按**帧单元**记下各自用了哪个
 * **非黑**颜色（整屏算一个单元；折叠 1×2 时上/下半屏各一个），落屏/下发时按该卡所属
 * 单元取用，于是 LDI/RLS/VMS 传下来的颜色能生效、折叠两侧互不干扰。只有两种情况退回
 * **切分表给这张卡的颜色**：该单元混用了多种非黑颜色（1bpp 画布本来就表达不了多色），
 * 或该单元一次非黑都没写过。工厂测试的强制覆盖最优先（对所有单元统一）。
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

#include "board.h" /* BOARD_SCREEN_CANVAS / BOARD_CASC_* —— 本文件的 API 按它们开关 */

/* ================================================================
 *  切分表 —— 整屏怎么分给各张卡
 *
 *  **为什么放在整屏门面而不是级联协议里**：切分描述的是"整屏长什么样"，那是部署
 *  事实，与用哪种总线、哪个协议下发无关。放这里，光传感器、持久化、以及将来任何
 *  "只有主卡该做"的事都能读它，不必去依赖级联协议（依赖方向：协议 → 整屏）。
 * ================================================================ */

/** @brief 切分表最多几张卡（4 卡横排是已知的最大部署规模） */
#define APP_SCREEN_CARD_MAX (4U)

/** @brief 一张卡的**运行期**状态 —— 由枚举与轮次结果驱动
 *
 *  **MISSING 与 OFFLINE 必须分开**，因为现场处置完全不同：
 *   · MISSING = 表里有、**从未**应答过 → 多半是**配置错**（没上电 / 地址写重 / A-B 接反）
 *   · OFFLINE = 曾经在线、后连续失败被剔除 → 多半是**故障**（线松 / 供电 / 卡死）
 *  合成一个值的话，现场分不清该去查接线还是查配置 —— 而这两件事的代价差很远。 */
typedef enum {
    APP_SCREEN_CARD_STATE_MISSING = 0, /**< 建表初值；也可能是从卡根本没起来 */
    APP_SCREEN_CARD_STATE_ONLINE  = 1, /**< 应答正常 */
    APP_SCREEN_CARD_STATE_OFFLINE = 2, /**< 曾在线，后连续失败被剔除 */
} app_screen_card_state_t;

/** @brief 一张卡在整屏里占的矩形 */
typedef struct {
    uint8_t  addr;  /**< 总线地址：0 = 主卡，1..0x1F = 从卡。
                     *   **与网格下标不是一回事**：主卡可以在任意一格（现场的拼法
                     *   就有"下面那块是主卡"），地址由 board.h 的
                     *   BOARD_CASC_MASTER_CELL 决定谁编 0。 */
    uint8_t  color; /**< 该卡的显示颜色（dev_display_color_t）—— 卡间可不同，见 design */
    uint16_t x;          /**< 矩形左上角 X（整屏逻辑坐标，像素） */
    uint16_t y;          /**< 矩形左上角 Y（整屏逻辑坐标，像素） */
    uint16_t w;          /**< 矩形宽。**本工程要求它 == 该卡自己的屏宽**（见下） */
    uint16_t h;          /**< 矩形高。**本工程要求它 == 该卡自己的屏高**（见下） */

    /* ---- 以下由运行期填（建表时是"表里的静态事实"，之后被枚举与轮次改写）---- */
    uint8_t state; /**< app_screen_card_state_t。建表初值 MISSING */
} app_screen_card_t;

/** @brief 切分表。
 *
 *  **矩形必须等于该卡的屏几何**（w×h == screen_rows×screen_cols）—— 本工程的每张卡
 *  各自带一整块屏，"卡要显示的那块"就是"它自己那块屏"。若将来要支持"多张卡分一块
 *  大屏的 HUB75 口"（矩形小于本卡屏），需要给落屏加一个偏移，那是另一期的事；
 *  现在不符会被 app_screen_commit_bitmap 的长度校验明确拒绝，不会静默错位。 */
typedef struct {
    const app_screen_card_t *cards; /**< 卡表（按切分表下标排列）*/
    uint8_t              count; /**< 卡数 */
    uint16_t             rows;  /**< **整屏**宽（= 各卡矩形并集宽） */
    uint16_t             cols;  /**< **整屏**高 */
} app_screen_layout_t;

/** @brief 本卡看到的切分表。**永远非空**（没有级联时是"单卡占满整屏"）。
 *  @return 切分表指针，永不为 nullptr */
const app_screen_layout_t *app_screen_layout(void);

/** @brief **逻辑屏**尺寸（= 整屏；单卡时等于本卡屏）
 *
 *  渲染调用点算"全屏矩形"要用这两个，**不要用 `dev_display_get()->screen_rows/cols`**。
 *  后者是**本卡那块屏**，级联时比逻辑屏小：用它算出来的矩形只覆盖整屏的一角，
 *  内容会整块跑到别的卡那半边去，而主卡自己那块全黑 —— 现象很像"发错了卡"，
 *  其实只是矩形算小了。
 *
 *  门面停用（显示未就绪/地址不在表里）时回落到 `dev_display_get()`，与加级联之前
 *  的行为一致。
 *  @return 逻辑屏行数 */
uint16_t app_screen_rows(void);
/** @brief 逻辑屏列数（含义见 app_screen_rows() 的说明）
 *  @return 逻辑屏列数 */
uint16_t app_screen_cols(void);

/* ---- 下标 与 地址 是两回事，别混 ----
 *
 * 切分表按**下标**索引（0..count-1，几何顺序），而协议按**地址**寻址。两者**顺序
 * 可以不同**：现场那个"上面一块、下面一块、下面那块是主卡"的拼法，
 * 下标 0 的 addr 是 1，下标 1 的 addr 是 0 —— 正好相反。
 *
 * 所以：**永远不要拿地址当下标**。要某张卡的矩形，先 `app_screen_index_of_addr()`
 * 换下标，或直接 `app_screen_card(下标)` 取那一项（地址与矩形在同一个结构体里，
 * 不可能对不上）。反过来，开轮时每帧的 `dst` 取的就是那一项的 `.addr`。
 *
 * 混了的表现：两块屏的内容**互换**，而 CRC / 长度 / 几何校验**全部通过** ——
 * 没有任何一处会报错。 */

/** @brief 第 card_idx 张卡（**切分表下标，不是总线地址**）；越界返回 nullptr。
 *
 *  返回的项同时带 `.addr` 与矩形，所以"发给谁"和"发哪块"从同一个来源取，不会错配。
 *  @return 第 card_idx 项；越界返回 nullptr */
const app_screen_card_t *app_screen_card(uint8_t card_idx);

/* ================================================================
 *  折叠几何 —— 上下半屏的几何门禁与矩形
 *
 *  「折叠屏」是**部署形状**（切开分表的几何），不是板名：逻辑屏被分成上下两块
 *  等高的卡。本模块只提供**几何判据**，变体语义（E9 两行 / E6 预置图）由消费方决定。
 * ================================================================ */

/** @brief 折叠块数：切分表恰是"上下两块等高、同 x 同宽、竖排拼满"时返回 2，否则 1
 *
 *  这是折叠特性的**几何门禁**：
 *   · 3833024 是 1×1 单卡 → 恒 1；
 *   · 2×1（左右并排）虽然也是两块等高同宽，但 x 不同 / y 相同 → 必须返回 1，不得误判。
 *  判据全部来自切分表，不引入"逻辑屏二分"之类与卡缝无关的几何。
 *  @return 2 = 折叠（上下两块）；1 = 不是折叠 */
uint8_t app_screen_fold_count(void);

/** @brief 取折叠的第 half 块矩形；非折叠时返回 false 且**不写**输出参数
 *
 *  `half=0` 是**上半**（y 较小那格）、`1` 是下半 —— **按 y 定上下，不按下标**：
 *  总线地址 ≠ 格子下标，现场主卡可以在下半（`master_cell=1`）。
 *  @param     half 0 = 上半，1 = 下半
 *  @param[out] x   接收矩形左上角 X
 *  @param[out] y   接收矩形左上角 Y
 *  @param[out] w   接收矩形宽
 *  @param[out] h   接收矩形高
 *  @return true = 取到（已写输出）；false = 非折叠（一个输出参数都不写） */
bool app_screen_fold_rect(uint8_t half, uint16_t *x, uint16_t *y, uint16_t *w, uint16_t *h);

/* ---- 内部接缝 ----
 *
 * 只给 app_screen.c（卡表持有者）与 app_screen_status.c（状态实现）之间用，
 * **不是对外 API**：卡表是 app_screen.c 的文件私有数据（§4.1），状态那一簇拆出去
 * 后仍要写它的 `.state` 字段，故由卡表持有者提供**唯一**写入点。这样两边的 static
 * 各归各自文件，不必用 extern 共享卡表。 */

/** @brief 改写一张卡的运行期状态（卡表在 app_screen.c，故写操作收在那里）
 *
 *  状态没变、或下标越界时什么都不做。
 *  @param card_idx 切分表下标（不是总线地址）
 *  @param st       新状态
 *  @param[out] addr_out 状态确实改变时写入该卡总线地址；未变时不写
 *  @return true = 状态确实变了；false = 越界或状态未变 */
bool app_screen_card_state_store(uint8_t card_idx, app_screen_card_state_t st, uint8_t *addr_out);

/** @brief 总线地址 → 切分表下标；表中没有该地址返回 0xFF
 *  @return 切分表下标；未找到返回 0xFF */
uint8_t app_screen_index_of_addr(uint8_t addr);

/* ================================================================
 *  卡片状态与整屏状态快照
 *
 *  归属在整屏门面而不是级联协议：状态描述的是"这张卡在不在"，与用哪种总线、
 *  哪个协议探活无关。协议只**驱动**它（收到应答 / 轮次成败），不拥有它。
 * ================================================================ */

/** @brief 某张卡的当前状态；下标越界返回 MISSING
 *  @return 该卡状态；越界返回 APP_SCREEN_CARD_STATE_MISSING */
app_screen_card_state_t app_screen_card_state(uint8_t card_idx);

/** @brief 改写某张卡的状态；**状态真的变了才会触发告警回调**
 *
 *  由驱动方（级联协议）在"收到应答""轮次成功/失败到阈值"时调用。 */
void app_screen_card_set_state(uint8_t card_idx, app_screen_card_state_t st);

/** @brief 整屏状态快照 —— **轮询式，取数据不产生任何副作用**
 *
 *  给"上位机主动来问"的产品用：它自己取快照塞进自己的应答里。
 *  地址位序：位 i 对应**地址 i+1**（地址 0 是本卡，不进掩码）。 */
typedef struct {
    uint8_t  seq_lo;      /**< 最近一轮的序号低 8 位，供日志对照 */
    uint8_t  online_mask; /**< 位 i = 地址 i+1 在线 */
    uint16_t retrans_cnt; /**< 累计定向重传次数 */
    uint8_t  evict_cnt;   /**< 累计剔除次数 */
    uint8_t  last_alarm;  /**< 最近一次状态跳变的卡地址；0 = 尚未有过 */
} app_screen_status_t;

/** @brief 取一份整屏状态快照
 *  @param[out] out 接收快照 */
void app_screen_status(app_screen_status_t *out);

/** @brief 状态跳变时的告警回调；**不注册 = 完全静默，一个字节都不产生**
 *
 *  **故障处理与故障上报是两件事**：重传 / 本轮放弃 / 剔除是本协议必须自己做完的，
 *  不做则同步显示本身不成立；而上报是**可选的** —— 有的上位机根本不问，
 *  出问题静默即可。所以这里只暴露状态，不决定去向，也不依赖任何上层协议。 */
typedef void (*app_screen_alarm_fn_t)(uint8_t card_addr, uint8_t new_st);

/** @brief 注册状态跳变告警回调（传 nullptr 取消注册）*/
void app_screen_register_alarm(app_screen_alarm_fn_t fn);

/** @brief 记一次定向重传（计数器，供状态快照用） */
void app_screen_note_retrans(void);

/** @brief 记一轮的序号（供状态快照用） */
void app_screen_note_round(uint16_t seq);

/** @brief 本卡在切分表里的下标；本卡地址不在表中返回 0xFF（配置错误）
 *  @return 本卡下标；不在表中返回 0xFF */
uint8_t app_screen_self_index(void);

/** @brief 第 card_idx 张卡（**切分表下标**）矩形的 1bpp 位图长度（字节）；越界返回 0
 *  @return 位图字节数；越界返回 0 */
uint16_t app_screen_card_bm_len(uint8_t card_idx);

#if BOARD_SCREEN_CANVAS

/** @brief 把第 card_idx 张卡（**切分表下标，不是总线地址**）的矩形从画布抽成 1bpp 位图
 *
 *  位图格式与 `dev_display_draw_bitmap` / `app_render_persist_t` **逐位一致**：
 *  `(w+7)/8` 行字节、行优先、MSB-first、bit=1 为上色 —— 所以抽出来的东西从卡
 *  可以直接吃，零转码。
 *
 *  **末字节的补位一律归零**（w 不是 8 的倍数时），这样"抽出来的位图"是唯一确定的
 *  一串字节，可以直接比对、可以直接当协议载荷。
 *
 *  @param[out] buf 接收 1bpp 位图（长度 = 该卡矩形的 bm_len）
 *  @return false = card_idx 越界 / buf 装不下 / 矩形超出画布（都不写 buf） */
bool app_screen_extract(uint8_t card_idx, uint8_t *buf, uint16_t cap);

/** @brief 把本卡那块画布矩形抽出来落到本地实屏
 *
 *  主卡本地提交走这条 —— 与"抽出来发给从卡"是同一个 `app_screen_extract`，
 *  所以主卡屏上的内容与从卡收到的是同一份（这正是同步显示要保证的）。
 *  @return false = 本卡不在切分表里，或抽带缓冲不够大 */
bool app_screen_commit_self(void);

/** @brief 画布有未落屏的内容、且已过静默期 → 返回 true 并清掉"待落屏"标志
 *
 *  单卡时由 app_screen 自己的任务消费；级联主卡由开轮的那个任务消费 ——
 *  **两者只能有一个**，谁消费谁负责把内容落下去。
 *  @return true = 有未落屏内容且已过静默期（并已清标志）*/
bool app_screen_take_pending_settled(void);

/** @brief 显式提交：立刻把画布内容落到本地屏（不必等静默期）
 *
 *  默认不需要调 —— 静默期会自动提交，现有渲染调用点一行都不用改。
 *  只在"必须立即生效"的场合用（如某条协议要求看到即时反馈）。 */
void app_screen_flush(void);

/** @brief 本上电周期内画布**被渲染过**没有（持久化恢复不算）
 *
 *  级联用它闸开轮：上电时画布上只有本卡那一块是从记录恢复来的，这时候开轮会把
 *  一张**不全的画布**推下去、把从卡刚恢复的内容刷黑。
 *  @return true = 本上电周期内画布被渲染过 */
bool app_screen_canvas_touched(void);

/* ---- 内部接缝 ----
 *
 * 只给 app_screen.c（门面）与 app_screen_canvas.c（画布实现）之间用，
 * **不是对外 API**：不导出画布状态，也不让别处直接摸缓冲。这样拆 TU 之后
 * 两边的 static 仍归各自文件（§4.1），不必用 extern 共享变量。 */

/** @brief 装画布几何并清空画布（池容不够返回 false）
 *
 *  **先做池容校验、再 memset**：池子小了先清就是直接写穿调用方以外的内存。
 *  校验通过才按 rows/cols 算 stride 并清零，同时作废上一帧的颜色主张。
 *  @param rows 整屏逻辑宽（像素）
 *  @param cols 整屏逻辑高（像素）
 *  @return false = 整屏放不进 BOARD_SCREEN_CANVAS_MAX（此时不动画布） */
bool app_screen_canvas_attach(uint16_t rows, uint16_t cols);

/** @brief 把画布注册为渲染目标并挂上持久化钩子（主卡）
 *
 *  渲染目标几何取整屏 rows×cols（排版/换行/居中判的是它，不是本卡实屏），
 *  并按"新身份的画布是新的"清掉待落屏与"被渲染过"的闩。
 *  @param rows 整屏逻辑宽，作为渲染目标几何
 *  @param cols 整屏逻辑高，作为渲染目标几何 */
void app_screen_canvas_enable(uint16_t rows, uint16_t cols);

/** @brief 撤销渲染目标与持久化钩子，并清掉待落屏与"被渲染过"的闩（从卡/停用）
 *
 *  从卡的屏是整屏的一块窗口，内容由主卡下发；本地画布渲染没有意义，故不注册。 */
void app_screen_canvas_disable(void);

#endif /* BOARD_SCREEN_CANVAS */

/** @brief 把一张整屏 1bpp 位图落到本地实屏（主卡本地提交与从卡落屏共用的唯一路径）
 *
 *  `len` 必须等于 `ceil(屏宽/8) × 屏高`，不符直接返回（换模组后的旧内容不适用）。
 *
 *  内部用 `dev_display_frame_begin/end` 把 `fill(BLACK)` + `draw_bitmap` 当成一帧：
 *  中间那段 `dirty` 为假，`_scan_task` 的 prepare 不跑，屏上不会闪出全黑帧 ——
 *  这个手法在 `app_factory_test.c` 已有先例。 */
void app_screen_commit_bitmap(const uint8_t *bm, uint16_t len, uint8_t color);

/** @brief 把**所有卡**的输出颜色临时统一成这一个（`0xFF` = 取消覆盖）
 *
 *  只给工厂逐色老化用。为什么需要它：画布是 **1bpp**（只记亮/灭），而颜色在协议里
 *  是**逐卡**给的（`app_casc_image_t.color`，来自切分表）—— 不覆盖的话，整屏轮流点亮
 *  红/绿/蓝这种测试在级联下只能显示成"每块屏各自的颜色"（现场：十色全绿）。
 *  正常运行时不要调用它。 */
void app_screen_set_color_override(uint8_t color);

/** @brief 第 card_idx 张卡最终输出用的颜色：有覆盖用覆盖，否则用**该卡所属帧单元**的内容色
 *
 *  画布按帧单元（整屏算一个；折叠 1×2 时上/下半屏各一个）分别记内容色，这里按该卡
 *  落在哪个单元取色；该单元没定色或混色 → 回落 `card_color`（切分表给这张卡的色）。
 *  非折叠只有 1 个单元，任何卡都归它 —— 行为与按整屏单色记账时一致。
 *
 *  @param card_idx   切分表下标（**不是**总线地址），用于定位所属帧单元
 *  @param card_color 切分表给这张卡的颜色（该单元无内容色/混色时回落）
 *  @return 输出颜色（dev_display_color_t）*/
uint8_t app_screen_output_color(uint8_t card_idx, uint8_t card_color);

/** @brief 声明矩形 `[x, x+w) × [y, y+h)` 开始一帧新内容：作废它覆盖到的帧单元的颜色账
 *
 *  **换色必须走这里**：帧单元的颜色账只在"整单元纯色填充 / 整单元纯色位图"时自动复位；
 *  文字帧是逐字形的小位图，永远盖不满单元 —— 上一帧的颜色会残留，新颜色不同就被判成
 *  "混色"并回落到切分表给的卡片色。现场症状（5006048 卡片色是绿）：绿改红/黄/蓝都停在
 *  绿，而其他色"切回绿"看起来正常 —— 其实回落的正是绿。
 *
 *  协议层在每次"这一帧替换这些区域"之前调一次、再渲染；只声明不绘制（复位本身不写像素）。
 *  没有画布（单卡直写实屏）时是空操作 —— 直写实屏没有逐单元颜色账。
 *
 *  @param x 区域左上角 X
 *  @param y 区域左上角 Y
 *  @param w 区域宽（**尺寸**，不是右边界）
 *  @param h 区域高（**尺寸**，不是下边界） */
void app_screen_color_frame_begin(uint16_t x, uint16_t y, uint16_t w, uint16_t h);

/** @brief 设置屏亮度等级（0~7）—— 记的是**期望值**，关屏时只缓存、不下发
 *
 *  级联下由主卡统一分发 —— 从卡若有自己的光传感器，两张卡会各调各的，屏上出现
 *  亮度接缝。故本函数是**唯一**的亮度入口，光传感器也走它。
 *
 *  **开关与亮度分离**：屏已关时本函数只更新期望值（即"关屏缓存"本身），施加到硬件的
 *  亮度恒为 0，不会把屏点亮；开屏后由 `app_screen_oe_enable()` 恢复到该值。
 *
 *  **最大亮度上限**：实际施加值 = `min(期望值, app_screen_get_max_brightness())`；
 *  上限由工厂协议设置，自动光感、协议命令与级联施加在这里统一夹紧。 */
void app_screen_set_brightness(uint8_t level);

/** @brief 当前亮度等级（读的是**硬件有效值**：关屏时为 0；受最大亮度限制）
 *  @return 亮度等级 (0~7) */
uint8_t app_screen_get_brightness(void);

/** @brief 设置整屏最大亮度上限（0~7，>7 按 7 夹紧）
 *
 *  自动调光与所有 `app_screen_set_brightness()` 调用方都受此上限约束；上限独立于
 *  期望亮度保存，上限提高后原期望值自动恢复显示。立即重新施加并置级联待下发。
 *  @param max_level 最大亮度（0~7） */
void app_screen_set_max_brightness(uint8_t max_level);

/** @brief 取整屏最大亮度上限
 *  @return 最大亮度 (0~7)，上电默认 7 或由持久化配置加载 */
uint8_t app_screen_get_max_brightness(void);

/** @brief 开屏：使能面板输出（**开关与亮度分离**：亮度期望值原样保留）
 *
 *  **关屏 ≠ 设亮度 0**：若用"设亮度 0"实现关屏，关屏前的档位就永久丢了。故开关与
 *  亮度是两个独立状态：本函数只改开关，`app_screen_set_brightness()` 只改期望值；
 *  实际施加到硬件的亮度 = 输出使能 ? 期望值 : 0。协议层（CDSTD A0H）用本函数、A2H 用
 *  亮度函数，二者互不覆盖。
 *
 *  **OE = output enable（面板输出使能）**：关屏时 OE 恒消隐，但**扫描任务与定时器
 *  仍在跑，不省电** —— 它不是电源开关。
 *
 *  **关屏期间**任何亮度来源（光敏 / 命令 / 级联）都只更新期望值，不会把屏点亮 ——
 *  它们最终都走 `app_screen_set_brightness()`，那里统一门控。
 *
 *  **不冻结亮度**：开关只切输出，亮度期望值与光敏跟随都**不动** —— 关屏期间
 *  自动跟随照常更新期望值（硬件仍是 0），开屏就用"当时的亮度与当时的模式"
 *  （自动还是自动、固定还是固定）。这样才不会出现"自动跟随下关屏、再开屏回不到自动"。 */
void app_screen_oe_enable(void);

/** @brief 关屏：关闭面板输出（硬件施加 0，亮度期望值保留；详见 `app_screen_oe_enable`） */
void app_screen_oe_disable(void);

/** @brief 面板输出是否使能（与亮度期望值无关）
 *  @return true = 屏是开的（上电默认）；false = 已关屏 */
bool app_screen_is_oe_enabled(void);

/** @brief 取走"亮度已变、待下发"的标志 —— 级联协议用它把每秒可能变多次的亮度
 *         攒成一次广播。返回 true 时 *level 给出新等级。
 *
 *  为什么要有这个：光传感器每秒都可能改，而广播要走总线。攒成一次比每次改都发
 *  省得多，且亮度是渐变量、晚几十毫秒下发不可见。
 *
 *  **给出的是有效值（关屏时为 0），不是缓存的期望值** —— 级联靠它把"关屏"同步给
 *  从卡；若广播期望值，从卡会照常点亮，主卡这边灭了、从卡还亮着。
 *  @param[out] level 取走标志时写入新亮度等级（关屏时为 0）
 *  @return true = 有新的待下发亮度 */
bool app_screen_brightness_take_pending(uint8_t *level);

/** @brief 本卡总线地址。0 = 主卡。
 *
 *  **身份属于整屏，不属于某个协议** —— 所以放在这里而不是 app_casc：否则
 *  光传感器、以及将来任何"只有主卡该做"的事，都得去依赖级联协议。
 *
 *  运行期事实：由拨码（3833024）或 `casc_id` 记录决定（按键认领会写记录、掉电不忘），
 *  board.h 的编译期常量只是**出厂默认** —— 同型号板子可以是 2/3/4 卡部署，
 *  那是**部署期事实**，不可能写死。
 *  @return 本卡总线地址；0 = 主卡 */
uint8_t app_screen_self_addr(void);

/** @brief 本卡是否主卡（地址 0）
 *  @return true = 本卡是主卡 */
bool app_screen_is_master(void);

/** @brief 改写本机地址：**只改值，不落盘、不重应用**
 *
 *  持久化与重应用是调用方的事（见 app_casc.c 的身份解析与 SET_ADDR 处理）。
 *  改完必须调一次 `app_screen_reinit_identity()`，否则门面还按旧身份装着。 */
void app_screen_set_addr(uint8_t addr);

/** @brief 按当前地址**重装**整屏门面：重算几何、定位本卡、清画布、
 *         按主/从注册或撤销渲染目标与持久化钩子
 *
 *  上电（`_screen_init`）与运行期换身份（按键认领 / 收到识别帧）走**同一条路**，
 *  避免"上电装对了、运行期漏装一样"的漂移。必须在**任务上下文**调用。 */
void app_screen_reinit_identity(void);

/** @brief 应用身份（地址 + **主卡格**）：一个都没变就什么都不做
 *
 *  **主卡格是运行期事实**（出厂默认来自 `BOARD_CASC_MASTER_CELL`）：它 + 网格形状
 *  决定整张切分表（主卡格编 addr 0，其余按格序编 1..N）。编译期钉死会怎样：
 *  "谁被按谁主卡"改成的是**地址**，而"我在哪一格"没跟着走 —— 被按的那张卡于是
 *  按老规矩渲染**另一块屏**那一格，两块屏的上下半幅当场对调。
 *
 *  两件事一次做完（而不是分开的 set_addr + reinit）：Caller 很容易只做一半，
 *  而"地址变了、格没变"在屏上没有任何报错。 */
void app_screen_apply_identity(uint8_t addr, uint8_t master_cell);

/** @brief 当前认定的主卡格（哪一格编 addr 0）
 *  @return 主卡格号 */
uint8_t app_screen_master_cell(void);

/** @brief 格号 ↔ 地址：整张切分表就这一条规则
 *
 *  纯函数、不依赖当前表 —— 认领时要同时算"旧表里你在哪"与"新表里你去哪"，
 *  而表在那一刻只能有一份。
 *  @return 该格对应的总线地址 */
uint8_t app_screen_addr_of_cell(uint8_t cell, uint8_t master_cell);

/** @brief 地址 → 格号（app_screen_addr_of_cell 的反向）
 *  @return 该地址所在的格号 */
uint8_t app_screen_cell_of_addr(uint8_t addr, uint8_t master_cell);
