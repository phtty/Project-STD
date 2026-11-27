/**
 * @file    app_rs232.c
 * @brief   RS232 通道（RS232-0 = USART3/PL_UART3, RS232-1 = USART6/PL_UART6）
 *
 * 板级资源（DMA 缓冲区）由 Device 层 dev_rs232 提供，
 * 通道生命周期和收发任务循环全部在 Application 层实现。
 *
 * 两路共用同一套 ops 与任务循环，差异只在实例字段（UART 句柄、DMA 缓冲、
 * 接收通知队列属性、任务属性）—— 由各自的 start 函数在启动前填好。
 * 控制块为静态对象，协议绑定期间即有效。
 */

#include "app_rs232.h"
#include "initcall.h"
#include "app_dispatch.h"
#include "board.h" /* BOARD_RS232_1_BAUD */

#include "FreeRTOS.h"
#include "pl_uart.h"
#include "pl_mem.h"
#include "dev_rs232.h"
#include "app_dispatch.h"
#include "pl_task.h"

#define RS232_BUF_SIZE (2048U)

typedef struct {
    app_ccb_t base; /**< 第一个成员：container_of 还原 */
    pl_uart_handle_t uart;
    osMessageQueueId_t rx_queue;
    uint8_t *rx_buf;
    uint16_t rx_buf_size;
    const osMessageQueueAttr_t *rx_attr; /**< 本实例的接收通知队列属性（静态分配）*/
} rs232_ccb_t;

/* ---- ops（两路共用：目的地恒为本 UART 对端，无寻址概念） ---- */
static int32_t _rs232_send(app_ccb_t *ccb, const app_ccb_dst_t *dst, const uint8_t *data, uint16_t len)
{
    (void)dst;
    rs232_ccb_t *self = container_of(ccb, rs232_ccb_t, base);
    /* state 置 UP 的唯一位置在任务里、UART 与 DMA 接收就绪之后，
       因此它同时表达了"uart 已绑定"，无需再单独判空 */
    if (self->base.state != APP_CCB_STATE_UP) return -1;

    /* 与 RS485 同策略：能 DMA 就 DMA —— 轮询会把调用任务按在整帧的物理时间上
       （115200 下 50 字节约 4.3 ms，期间同级任务全部上不来）。
       缓冲落在 CCMRAM 时只能轮询：DMA 够不到 CCM 区（见 pl_mem.h），
       在这里先判，免得 pl_uart 每次打一条拒绝日志、帧被静默丢弃。 */
    if (pl_mem_is_dma_capable(data, len))
        return pl_uart_send_dma(self->uart, data, len, 100);
    return pl_uart_send(self->uart, data, len, 100);
}

static const app_ccb_ops_t s_rs232_ccb_ops = {.send = _rs232_send};

/* ---- 通道控制块（静态，协议绑定期间即可用） ---- */
static rs232_ccb_t s_rs232_0 = {
    .base = {.name = "rs232_0", .ops = &s_rs232_ccb_ops},
};
static rs232_ccb_t s_rs232_1 = {
    .base = {.name = "rs232_1", .ops = &s_rs232_ccb_ops},
};

app_ccb_t *app_rs232_0_ccb(void)
{
    return &s_rs232_0.base;
}

app_ccb_t *app_rs232_1_ccb(void)
{
    return &s_rs232_1.base;
}

/* ---- rs232_rx_queue 静态分配 ---- */
static StaticQueue_t s_rs232_0_rx_cb;
static uint16_t s_rs232_0_rx_buf[1];
static const osMessageQueueAttr_t s_rs232_0_rx_attr = {
    .name    = "rs232_0_rx",
    .cb_mem  = &s_rs232_0_rx_cb,
    .cb_size = sizeof(s_rs232_0_rx_cb),
    .mq_mem  = s_rs232_0_rx_buf,
    .mq_size = sizeof(s_rs232_0_rx_buf),
};

static StaticQueue_t s_rs232_1_rx_cb;
static uint16_t s_rs232_1_rx_buf[1];
static const osMessageQueueAttr_t s_rs232_1_rx_attr = {
    .name    = "rs232_1_rx",
    .cb_mem  = &s_rs232_1_rx_cb,
    .cb_size = sizeof(s_rs232_1_rx_cb),
    .mq_mem  = s_rs232_1_rx_buf,
    .mq_size = sizeof(s_rs232_1_rx_buf),
};

/* ---- rs232 task attr ---- */
static const osThreadAttr_t s_rs232_0_attr = {
    .name       = "rs232_0_task",
    .stack_size = 256 * 4,
    .priority   = osPriorityNormal,
};
static const osThreadAttr_t s_rs232_1_attr = {
    .name       = "rs232_1_task",
    .stack_size = 256 * 4,
    .priority   = osPriorityNormal,
};

/* ---- ISR → 任务通知 ---- */
static void _rs232_isr_fn(uint8_t *data, uint16_t len, void *ctx)
{
    (void)data;
    rs232_ccb_t *self = (rs232_ccb_t *)ctx;
    osMessageQueuePut(self->rx_queue, &len, 0, 0);
}

/* ---- 任务循环（两路共用） ---- */
static void _rs232_task(void *argument)
{
    rs232_ccb_t *self = (rs232_ccb_t *)argument;

    self->rx_queue = osMessageQueueNew(1, sizeof(uint16_t), self->rx_attr);
    if (self->rx_queue == NULL) {
        osThreadExit();
        return;
    }

    pl_uart_set_rx_fn(self->uart, _rs232_isr_fn, self);
    pl_uart_start_rx(self->uart, self->rx_buf, self->rx_buf_size);
    self->base.state = APP_CCB_STATE_UP;

    for (;;) {
        uint16_t rx_len = 0;
        osMessageQueueGet(self->rx_queue, &rx_len, 0, osWaitForever);
        app_ccb_dispatch(&self->base, nullptr, self->rx_buf, rx_len);
    }
}

/* ---- 公开 API ---- */

static osThreadId_t _rs232_start(rs232_ccb_t *self, pl_uart_handle_t uart, uint8_t buf_index,
                                const osThreadAttr_t *attr, const osMessageQueueAttr_t *rx_attr)
{
    self->uart        = uart;
    self->rx_buf      = dev_rs232_get_buf(buf_index);
    self->rx_buf_size = RS232_BUF_SIZE;
    self->rx_attr     = rx_attr;
    return pl_task_new(_rs232_task, self, attr);
}

osThreadId_t app_rs232_start(void)
{
    return _rs232_start(&s_rs232_0, pl_uart_get_handle(PL_UART3), 0, &s_rs232_0_attr,
                       &s_rs232_0_rx_attr);
}

osThreadId_t app_rs232_1_start(void)
{
    return _rs232_start(&s_rs232_1, pl_uart_get_handle(PL_UART6), 1, &s_rs232_1_attr,
                       &s_rs232_1_rx_attr);
}

/* ---- 自注册启动 ----
 * 这一路是 3833024 独有的（B 板没有 RS232），所以启动调用点留在本文件里，
 * 由 initcall 自动挂上；共享的 app_boot.c 因此不需要知道 RS232 存在，
 * 也就不需要条件编译。用 sw_post(4)：让 app_dispatch_init（sw_app=3）
 * 先建好框架，通道任务再往里投帧。
 *
 * 对照：RS485 的 app_rs485_start() 仍由 app_boot.c 直接调用 —— 它在两块板上
 * 都有（app_rs485.c 是共享通道），不属于板级差异。
 *
 * 绑定顺序：本函数只把通道**交出去**（offer），协议在自己初始化时登记名字，
 * 框架配对 —— 两边谁先谁后都行（先交的通道会记账，等协议登记时补绑，见
 * app_dispatch.h）。所以这里既不引用任何协议符号，也不依赖链接顺序。
 *
 * 为什么用 sw_post(4)：让 app_dispatch_init（sw_app=3）先建好框架，通道任务
 * 再往里投帧。本函数只建任务、不阻塞；_rs232_task 是 Normal 优先级、而
 * _init_task 是 High，新任务不会抢占它，所以 initcall_run_sw 一定跑完。 */
static void _rs232_channels_start(void)
{
    /* 本文件只管通道，**不认识任何具体协议**：把两路交出去，并说明"这路留给谁"
       （板级事实见 board.h 的 BOARD_RS232_x_PROTO）。协议在自己初始化时登记名字，
       由 app_dispatch 配对；某个协议没编进构建时，这里只是少一条配对 —— 照样编得过。 */
    (void)app_dispatch_offer_ccb(app_rs232_0_ccb(), BOARD_RS232_0_PROTO);
    (void)app_dispatch_offer_ccb(app_rs232_1_ccb(), BOARD_RS232_1_PROTO);

    /* RS232-1 按现场要求降到 9600 8N1（BOARD_RS232_1_BAUD）。
       改波特率必须在通道任务开始收之前 —— 重配会把外设复位一次，接收若已在跑
       就会静默断掉（见 pl_uart_set_baud 的说明）。此刻任务刚建、还没排到，
       而本函数跑在 _init_task（High）里，因此这个顺序是确定的。 */
    (void)pl_uart_set_baud(pl_uart_get_handle(PL_UART6), BOARD_RS232_1_BAUD);

    app_rs232_start();
    app_rs232_1_start();
}
sw_post_initcall(_rs232_channels_start);
