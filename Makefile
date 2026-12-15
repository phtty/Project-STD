# Project_STD Makefile
# 参照 .eide/eide.yml Debug 目标配置生成

# ---- Toolchain ----
TOOLCHAIN ?= gcc

ifeq ($(TOOLCHAIN),gcc)
  CC       = arm-none-eabi-gcc
  LD       = arm-none-eabi-gcc
  TC_FLAGS =
  SPECS    = --specs=nano.specs --specs=nosys.specs
else
  CC       = clang
  LD       = arm-none-eabi-gcc
  TC_FLAGS = --target=arm-none-eabi --sysroot=/usr/arm-none-eabi
  SPECS    = --specs=nano.specs --specs=nosys.specs
endif

OBJCOPY = arm-none-eabi-objcopy
SIZE    = arm-none-eabi-size

# ---- Directories ----
CONFIG    ?= Debug
# 构建目录**必须按板分**：两块板的同名目标文件（如 main.o）内容不同，
# 共用一个目录会互相覆盖，链接出的是混合产物且不会有任何报错。
BUILD_DIR  = build/$(BOARD)/$(CONFIG)

# ---- 板级变体 ----
# 同一套 Kernel/Platform/Device/Application 共享代码，配不同板子编译。
# 该板专属的源与头都在 boards/$(BOARD)/ 下（CubeMX 产物、显示模组、板级外设、
# 板级通道）。新增一块板 = 复制一份 boards/<名字>/ 并改这一行。
BOARD     ?= 3833024
BOARD_DIR  = boards/$(BOARD)

# ---- MCU Flags ----
CPU       = -mcpu=cortex-m4
FPU       = -mfpu=fpv4-sp-d16
FLOAT-ABI = -mfloat-abi=hard
MCU_FLAGS = $(CPU) -mthumb $(FPU) $(FLOAT-ABI)

# ---- Common Flags ----
DEFINES = -DUSE_HAL_DRIVER -DSTM32F407xx

# 板级头按层分布，镜像主树：Platform/Inc、Device/Inc、Application/Inc 各管自己那层，
# board.h（纯板级配置，不分层）放板根。原来的 -I $(BOARD_DIR)/Inc 已拆成这四条。
INC_DIRS = \
	-I $(BOARD_DIR) \
	-I $(BOARD_DIR)/Platform/Inc \
	-I $(BOARD_DIR)/Device/Inc \
	-I $(BOARD_DIR)/Application/Inc \
	-I Application/Inc \
	-I Application/Inc/FCTY \
	-I Application/Inc/Factory \
	-I Application/Inc/Config \
	-I Application/Inc/LDI \
	-I Application/Inc/RLS \
	-I Application/Inc/AH \
	-I Application/Inc/Channel \
	-I Application/Inc/CASC \
	-I Application/Inc/Render \
	-I Application/Inc/BIST \
	-I Application/Inc/CDSTD \
	-I Application/Inc/CDSP \
	-I Application/Inc/GZZH \
	-I Application/Inc/P25RLS \
	-I Device/Inc \
	-I Device/Inc/Display \
	-I Device/Inc/IO \
	-I Device/Inc/Network \
	-I Device/Inc/Storage \
	-I Platform/Inc \
	-I Kernel/Inc \
	-I $(BOARD_DIR)/Core/Inc \
	-I Drivers/CMSIS/Include \
	-I Drivers/CMSIS/Device/ST/STM32F4xx/Include \
	-I Drivers/STM32F4xx_HAL_Driver/Inc \
	-I Middlewares/Third_Party/SEGGER_RTT \
	-I Middlewares/Third_Party/LwIP/src/include \
	-I Middlewares/Third_Party/LwIP/system \
	-I Middlewares/Third_Party/FreeRTOS/Source/include \
	-I Middlewares/Third_Party/FreeRTOS/Source/CMSIS_RTOS_V2 \
	-I Middlewares/Third_Party/FreeRTOS/Source/portable/GCC/ARM_CM4F \
	-I Compiler

# ---- C Flags ----
CFLAGS  = $(MCU_FLAGS) $(DEFINES) $(INC_DIRS) $(TC_FLAGS)
CFLAGS += -std=gnu23
CFLAGS += -Og -g
CFLAGS += -Wall -Wextra
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += -fno-common
CFLAGS += -fno-exceptions
CFLAGS += -fshort-enums
CFLAGS += -MMD -MP   # emit <obj>.d header deps (consumed by -include at EOF)

# ---- LDFLAGS ----
LDSCRIPT  = $(BOARD_DIR)/STM32F407XX_FLASH.ld
LDFLAGS  = $(MCU_FLAGS)
LDFLAGS += -T $(LDSCRIPT)
LDFLAGS += -Wl,-Map=$(BUILD_DIR)/Project_STD.map,--cref
LDFLAGS += -Wl,--gc-sections
LDFLAGS += $(SPECS)
LDFLAGS += -u _printf_float
LDFLAGS += -lm

# ---- Source Files ----
# CubeMX 产物（属板级：外设集、引脚、时钟、中断向量都随板子变）
SRC_CORE = \
	$(BOARD_DIR)/Core/Src/main.c \
	$(BOARD_DIR)/Core/Src/stm32f4xx_it.c \
	$(BOARD_DIR)/Core/Src/syscalls.c \
	$(BOARD_DIR)/Core/Src/sysmem.c \
	$(BOARD_DIR)/Core/Src/adc.c \
	$(BOARD_DIR)/Core/Src/dma.c \
	$(BOARD_DIR)/Core/Src/gpio.c \
	$(BOARD_DIR)/Core/Src/iwdg.c \
	$(BOARD_DIR)/Core/Src/rtc.c \
	$(BOARD_DIR)/Core/Src/spi.c \
	$(BOARD_DIR)/Core/Src/stm32f4xx_hal_msp.c \
	$(BOARD_DIR)/Core/Src/stm32f4xx_hal_timebase_tim.c \
	$(BOARD_DIR)/Core/Src/system_stm32f4xx.c \
	$(BOARD_DIR)/Core/Src/tim.c \
	$(BOARD_DIR)/Core/Src/usart.c \
	$(BOARD_DIR)/Core/Src/crc.c \

# LWIP
# STM32 HAL Driver
SRC_HAL = \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_adc.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_adc_ex.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_cortex.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_dma.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_dma_ex.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_eth.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_exti.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_flash.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_flash_ex.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_flash_ramfunc.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_gpio.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_iwdg.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_pwr.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_pwr_ex.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_rcc.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_rcc_ex.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_rtc.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_rtc_ex.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_spi.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_tim.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_tim_ex.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_uart.c \
	Drivers/STM32F4xx_HAL_Driver/Src/stm32f4xx_hal_crc.c

# BSP (旧协议层依赖 display/render/text_cvt，等协议迁移完成后移除)

# display/render 已迁移至 dev_display + app_render; text_cvt 已移至 Kernel

# BSP Protocol

# RTT
SRC_RTT = \
	Middlewares/Third_Party/SEGGER_RTT/SEGGER_RTT.c \
	Middlewares/Third_Party/SEGGER_RTT/SEGGER_RTT_printf.c \
	Middlewares/Third_Party/SEGGER_RTT/SEGGER_RTT_Syscalls_GCC.c

# LwIP Middleware
# LwIP Middleware
SRC_LWIP = \
	Middlewares/Third_Party/LwIP/system/OS/sys_arch.c \
	Middlewares/Third_Party/LwIP/src/api/api_lib.c \
	Middlewares/Third_Party/LwIP/src/api/api_msg.c \
	Middlewares/Third_Party/LwIP/src/api/err.c \
	Middlewares/Third_Party/LwIP/src/api/if_api.c \
	Middlewares/Third_Party/LwIP/src/api/netbuf.c \
	Middlewares/Third_Party/LwIP/src/api/netdb.c \
	Middlewares/Third_Party/LwIP/src/api/netifapi.c \
	Middlewares/Third_Party/LwIP/src/api/sockets.c \
	Middlewares/Third_Party/LwIP/src/api/tcpip.c \
	Middlewares/Third_Party/LwIP/src/core/altcp.c \
	Middlewares/Third_Party/LwIP/src/core/altcp_alloc.c \
	Middlewares/Third_Party/LwIP/src/core/altcp_tcp.c \
	Middlewares/Third_Party/LwIP/src/core/def.c \
	Middlewares/Third_Party/LwIP/src/core/dns.c \
	Middlewares/Third_Party/LwIP/src/core/inet_chksum.c \
	Middlewares/Third_Party/LwIP/src/core/init.c \
	Middlewares/Third_Party/LwIP/src/core/ip.c \
	Middlewares/Third_Party/LwIP/src/core/mem.c \
	Middlewares/Third_Party/LwIP/src/core/memp.c \
	Middlewares/Third_Party/LwIP/src/core/netif.c \
	Middlewares/Third_Party/LwIP/src/core/pbuf.c \
	Middlewares/Third_Party/LwIP/src/core/raw.c \
	Middlewares/Third_Party/LwIP/src/core/stats.c \
	Middlewares/Third_Party/LwIP/src/core/sys.c \
	Middlewares/Third_Party/LwIP/src/core/tcp.c \
	Middlewares/Third_Party/LwIP/src/core/tcp_in.c \
	Middlewares/Third_Party/LwIP/src/core/tcp_out.c \
	Middlewares/Third_Party/LwIP/src/core/timeouts.c \
	Middlewares/Third_Party/LwIP/src/core/udp.c \
	Middlewares/Third_Party/LwIP/src/core/ipv4/autoip.c \
	Middlewares/Third_Party/LwIP/src/core/ipv4/dhcp.c \
	Middlewares/Third_Party/LwIP/src/core/ipv4/etharp.c \
	Middlewares/Third_Party/LwIP/src/core/ipv4/icmp.c \
	Middlewares/Third_Party/LwIP/src/core/ipv4/igmp.c \
	Middlewares/Third_Party/LwIP/src/core/ipv4/ip4.c \
	Middlewares/Third_Party/LwIP/src/core/ipv4/ip4_addr.c \
	Middlewares/Third_Party/LwIP/src/core/ipv4/ip4_frag.c \
	Middlewares/Third_Party/LwIP/src/core/ipv6/dhcp6.c \
	Middlewares/Third_Party/LwIP/src/core/ipv6/ethip6.c \
	Middlewares/Third_Party/LwIP/src/core/ipv6/icmp6.c \
	Middlewares/Third_Party/LwIP/src/core/ipv6/inet6.c \
	Middlewares/Third_Party/LwIP/src/core/ipv6/ip6.c \
	Middlewares/Third_Party/LwIP/src/core/ipv6/ip6_addr.c \
	Middlewares/Third_Party/LwIP/src/core/ipv6/ip6_frag.c \
	Middlewares/Third_Party/LwIP/src/core/ipv6/mld6.c \
	Middlewares/Third_Party/LwIP/src/core/ipv6/nd6.c \
	Middlewares/Third_Party/LwIP/src/apps/mqtt/mqtt.c \
	Middlewares/Third_Party/LwIP/src/netif/bridgeif.c \
	Middlewares/Third_Party/LwIP/src/netif/bridgeif_fdb.c \
	Middlewares/Third_Party/LwIP/src/netif/ethernet.c \
	Middlewares/Third_Party/LwIP/src/netif/lowpan6.c \
	Middlewares/Third_Party/LwIP/src/netif/lowpan6_ble.c \
	Middlewares/Third_Party/LwIP/src/netif/lowpan6_common.c \
	Middlewares/Third_Party/LwIP/src/netif/slipif.c \
	Middlewares/Third_Party/LwIP/src/netif/zepif.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/auth.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/ccp.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/chap_ms.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/chap-md5.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/chap-new.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/demand.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/eap.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/ecp.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/eui64.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/fsm.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/ipcp.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/ipv6cp.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/lcp.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/magic.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/mppe.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/multilink.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/ppp.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/pppapi.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/pppcrypt.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/pppoe.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/pppol2tp.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/pppos.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/upap.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/utils.c \
	Middlewares/Third_Party/LwIP/src/netif/ppp/vj.c


# FreeRTOS
SRC_FREERTOS = \
	Middlewares/Third_Party/FreeRTOS/Source/croutine.c \
	Middlewares/Third_Party/FreeRTOS/Source/event_groups.c \
	Middlewares/Third_Party/FreeRTOS/Source/list.c \
	Middlewares/Third_Party/FreeRTOS/Source/queue.c \
	Middlewares/Third_Party/FreeRTOS/Source/stream_buffer.c \
	Middlewares/Third_Party/FreeRTOS/Source/tasks.c \
	Middlewares/Third_Party/FreeRTOS/Source/timers.c \
	Middlewares/Third_Party/FreeRTOS/Source/CMSIS_RTOS_V2/cmsis_os2.c \
	Middlewares/Third_Party/FreeRTOS/Source/portable/GCC/ARM_CM4F/port.c \
	Middlewares/Third_Party/FreeRTOS/Source/portable/MemMang/heap_4.c

# Startup
SRC_STARTUP = \
	Compiler/startup.c

# Kernel
SRC_KERNEL = \
	Kernel/Src/initcall.c \
	Kernel/Src/ring_buffer.c \
	Kernel/Src/bit_utils.c \
	Kernel/Src/crc_utils.c \
	Kernel/Src/bcc_utils.c \
	Kernel/Src/text_cvt.c

# Platform（仅含无冲突的文件，其他在 Phase 3 逐步加入）
SRC_PLATFORM = \
	Platform/Src/pl_gpio.c \
	Platform/Src/pl_rtt.c \
	Platform/Src/pl_task.c \
	Platform/Src/pl_exti.c \
	Platform/Src/pl_net.c \
	Platform/Src/pl_eth.c \
	Platform/Src/pl_crc.c \
	Platform/Src/pl_iwdg.c \
	Platform/Src/pl_dma.c \
	Platform/Src/pl_dwt.c \
	Platform/Src/pl_tim.c \
	Platform/Src/pl_rtc.c \
	Platform/Src/pl_sys.c \
	Platform/Src/pl_flash.c \
	Platform/Src/pl_adc.c \
	Platform/Src/pl_spi.c \
	Platform/Src/pl_uart.c

# ---- 板级源 ----
# 清单由板自己声明：boards/<板>/board.mk 定义 SRC_BOARD。
# 放在这里而不是写死在顶层，是因为"本板有哪些源文件"本身就是板级事实 ——
# 例如 3833024 有两路 RS232 和两路灯控 IO，5006048 一个都没有。
# 显示模组**同时只能编一个**：每个驱动自带一份 CCMRAM 帧缓冲，多编一份直接
# 把 CCMRAM 顶爆（实测多两份超 588B）。同目录下的其他驱动是可替换的面板选项，
# 换屏时改 board.mk 里那一行，而不是追加。
include $(BOARD_DIR)/board.mk


# Device (仅 Project_STD 新模块，resend dev_* 等 Phase 6 Platform 集成后加入)
SRC_DEVICE = \
	Device/IO/dev_key.c \
	Device/Display/dev_display.c \
	Device/IO/dev_light_sensor.c \
	Device/Storage/dev_w25qxx.c \
	Device/Storage/dev_flash_int.c \
	Device/Storage/dev_cfg_record.c \
	Device/Network/dev_dp83848.c \
	Device/Network/dev_eth.c

# Application (Project_STD 新模块，resend app_* 等 Phase 7 集成后加入)
SRC_APPLICATION = \
	Application/Src/BIST/app_test.c \
	Application/Src/app_boot.c \
	Application/Src/app_dispatch.c \
	Application/Src/Render/app_render.c \
	Application/Src/Config/app_cfg_sched.c \
	Application/Src/Render/app_screen.c \
	Application/Src/Render/app_screen_canvas.c \
	Application/Src/Render/app_screen_status.c \
	Application/Src/Render/app_screen_brightness.c \
	Application/Src/CASC/app_casc.c \
	Application/Src/BIST/app_diag.c \
	Application/Src/app_key.c \
	Application/Src/app_light_sensor.c \
	Application/Src/Config/app_flash_cfg.c \
	Application/Src/Factory/app_factory_svc.c \
	Application/Src/Factory/app_factory_cfg.c \
	Application/Src/Factory/app_factory_ctrl.c \
	Application/Src/Factory/app_factory_test.c \
	Application/Src/FCTY/app_fcty.c \
	Application/Src/FCTY/app_fcty_cmd.c \
	Application/Src/FCTY/app_fcty_factory_cmd.c \
	Application/Src/LDI/app_ldi.c \
	Application/Src/LDI/app_ldi_cmd.c \
	Application/Src/LDI/app_ldi_cfg.c \
	Application/Src/LDI/app_vms_ctrl.c \
	Application/Src/LDI/app_fold.c \
	Application/Src/RLS/app_rls.c \
	Application/Src/RLS/app_rls_cmd.c \
	Application/Src/RLS/app_rls_pic.c \
	Application/Src/GZZH/app_gzzh.c \
	Application/Src/GZZH/app_gzzh_cmd.c \
	Application/Src/P25RLS/app_p25rls.c \
	Application/Src/P25RLS/app_p25rls_cmd.c \
	Application/Src/P25RLS/app_p25rls_pic.c \
	Application/Src/CDSTD/app_cdstd.c \
	Application/Src/CDSTD/app_cdstd_cmd.c \
	Application/Src/CDSTD/app_cdstd_cfg.c \
	Application/Src/CDSP/app_cdsp.c \
	Application/Src/CDSP/app_cdsp_cmd.c \
	Application/Src/AH/app_ah.c \
	Application/Src/AH/app_ah_cfg.c \
	Application/Src/AH/app_ah_tcp.c \
	Application/Src/AH/app_ah_mqtt.c \
	Application/Src/AH/app_ah_mqtt_cmd.c \
	Application/Src/Channel/app_udp.c \
	Application/Src/Channel/app_tcp_server.c \
	Application/Src/Channel/app_tcp_client.c \
	Application/Src/Channel/app_mqtt.c \
	Application/Src/Channel/app_rs485.c

# ---- All Sources ----
SRC_ALL = \
	$(SRC_KERNEL) \
	$(SRC_PLATFORM) \
	$(SRC_DEVICE) \
	$(SRC_BOARD) \
	$(SRC_APPLICATION) \
	$(SRC_CORE) \
	$(SRC_HAL) \
	$(SRC_RTT) \
	$(SRC_LWIP) \
	$(SRC_FREERTOS) \
	$(SRC_STARTUP)

# ---- Object Files ----
# 工程级排除：AH 协议族已接入构建，但链路未激活（initcall 仍注释）。
# 若以后要整体排除，**必须与 eIDE 两个 target 的 excludeList 保持一致**，
# 否则同一份源码在两套构建下会产出不同的固件。
#
# P25RLS 默认不上任何产品：它与 RLS 共用帧头（FF FE）又都会挂 UDP 10011，
# 编在同一个板子上会互相抢帧、互不兼容——每个产品只选一个协议。
# 要上机验证时把下面三行删掉，同时**排除 RLS**（board.mk 或 eIDE 的 excludeList）。
SRC_EXCLUDE = \
	Application/Src/P25RLS/app_p25rls.c \
	Application/Src/P25RLS/app_p25rls_cmd.c \
	Application/Src/P25RLS/app_p25rls_pic.c

# 板级排除由 boards/<板>/board.mk 追加到 BOARD_SRC_EXCLUDE，在这里并入。
# **别让 board.mk 直接往 SRC_EXCLUDE 里 +=** —— board.mk 在 300 行就被 include，
# 而上面两行是覆盖式赋值，board.mk 的追加会被冲掉（曾经如此，且是静默失效）。
SRC_EXCLUDE += $(BOARD_SRC_EXCLUDE)

# 用 filter-out 而非让各板复制清单：排除项是少数、共享清单是多数，反过来的话
# 每加一个共享文件都要改每一块板。
# 必须放在 SRC_ALL **之后**：放前面的话 := 当场展开，那时 SRC_ALL 还是空的。
SRC_ALL := $(filter-out $(SRC_EXCLUDE),$(SRC_ALL))

OBJ_ALL = $(addprefix $(BUILD_DIR)/,$(SRC_ALL:.c=.o))

# ---- Targets ----
# 注意: test 必须列为 .PHONY —— 工程里已有一个同名 test/ 目录，
# 不加声明会被 make 当成"已存在且比依赖新"的文件而跳过配方。
.PHONY: all clean test

all: $(BUILD_DIR)/Project_STD.elf $(BUILD_DIR)/Project_STD.hex $(BUILD_DIR)/Project_STD.bin
	@echo "==== Build complete ===="
	@$(SIZE) $(BUILD_DIR)/Project_STD.elf

# $(MAKEFILE_LIST)（Makefile + boards/<板>/board.mk）必须列为依赖：从 OBJ_ALL 里
# **删**源文件（改 SRC_EXCLUDE / BOARD_SRC_EXCLUDE）只会少一个依赖，make 认为 .elf
# 仍然新鲜 —— 增量构建会静默留旧固件（"排掉了却还在链"就是这么来的）。
# 注意配方里用 $(OBJ_ALL) 而非 $^：后者会把链接脚本与 makefile 一起当输入文件喂给 ld。
$(BUILD_DIR)/Project_STD.elf: $(OBJ_ALL) $(LDSCRIPT) $(MAKEFILE_LIST)
	@echo "Linking $@"
	@mkdir -p $(dir $@)
	$(LD) $(LDFLAGS) -o $@ $(OBJ_ALL)

$(BUILD_DIR)/Project_STD.hex: $(BUILD_DIR)/Project_STD.elf
	$(OBJCOPY) -O ihex $< $@

$(BUILD_DIR)/Project_STD.bin: $(BUILD_DIR)/Project_STD.elf
	$(OBJCOPY) -O binary $< $@

# ---- Compile Rule ----
$(BUILD_DIR)/%.o: %.c
	@echo "Compiling $<"
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	@# compile_commands.json 由 EIDE 生成、.clangd 消费；删掉会让编辑器当场失去索引，
	@# clangd 退化成启发式猜测并刷满假诊断（甚至崩溃）。这里先挪出、清完再放回。
	@if [ -f $(BUILD_DIR)/compile_commands.json ]; then \
		cp $(BUILD_DIR)/compile_commands.json build/.ccdb.bak; \
		echo "保留 compile_commands.json（clangd 索引）"; \
	fi
	rm -rf $(BUILD_DIR) build/$(BOARD)/test
	@if [ -f build/.ccdb.bak ]; then \
		mkdir -p $(BUILD_DIR); \
		mv build/.ccdb.bak $(BUILD_DIR)/compile_commands.json; \
	fi

# ---- Host Unit Tests ----
# 用 test/stubs 下的替身（cmsis_os2 用 pthread 实现、FreeRTOS.h/main.h/dev_display.h
# 只给形状），让生产源码**不替换、不改写**原样在 host 上编译运行。
# ASan/UBSan 常开：缓冲区越界、未对齐访问这类缺陷在硬件上极难构造，在这里是必现的。
#
# -I test/stubs 排在最前：FreeRTOS.h / main.h / dev_display.h 靠它遮蔽真头文件
# （真头文件会拉进 HAL、LwIP、ARM 移植层，host 编不了）。
# cmsis_os2.h 不设替身 —— 直接用工程自带的 CMSIS-RTOS V2 头（纯声明，host 可编译），
# 测试因此与固件看到的是同一份 API；替身只实现被引用到的原语，其余在链接期失败。
#
# --gc-sections 是关键：协议源文件整份编译，但只有探针真正被引用，任务 / initcall
# 等未引用段会被丢弃，因此不必为它们准备桩。
HOSTCC       = cc
# 与 BUILD_DIR 同理，**必须按板分开**：两板的字库表、board.h 都不同，而且都参与
# 测试编译。共用目录时，切 BOARD 后 make 看到二进制比"本板源文件"还新（本板源文件
# 压根没动过），于是不重编 —— 直接跑另一块板编出来的二进制，且**退出码是 0**。
# 这正是固件那边踩过的坑（同名的 .o 在板间静默混用），测试侧同样适用。
TEST_BUILD   = build/$(BOARD)/test
TEST_INC     = \
	-I test/stubs \
	-I $(BOARD_DIR) \
	-I $(BOARD_DIR)/Platform/Inc \
	-I $(BOARD_DIR)/Device/Inc \
	-I $(BOARD_DIR)/Application/Inc \
	-I Application/Inc \
	-I Application/Inc/FCTY \
	-I Application/Inc/Factory \
	-I Application/Inc/Config \
	-I Application/Inc/LDI \
	-I Application/Inc/RLS \
	-I Application/Inc/CASC \
	-I Application/Inc/Channel \
	-I Application/Inc/Render \
	-I Application/Inc/BIST \
	-I Application/Inc/CDSTD \
	-I Application/Inc/CDSP \
	-I Application/Inc/GZZH \
	-I Application/Inc/P25RLS \
	-I Application/Inc/AH \
	-I Kernel/Inc \
	-I Platform/Inc \
	-I Device/Inc \
	-I Device/Inc/Display \
	-I Device/Inc/IO \
	-I Device/Inc/Network \
	-I Device/Inc/Storage \
	-I Middlewares/Third_Party/FreeRTOS/Source/CMSIS_RTOS_V2

TEST_CFLAGS  = -std=gnu23 -g -O1 -Wall -Wextra -fno-omit-frame-pointer \
               -ffunction-sections -fdata-sections \
               -fsanitize=address,undefined $(TEST_INC)

TEST_LDFLAGS = -fsanitize=address,undefined -lpthread -Wl,--gc-sections

# 套件一：ring_buffer（窥视路径的容量夹紧）
TEST_RB_SRCS = \
	Kernel/Src/ring_buffer.c \
	test/kernel/test_ring_buffer.c \
	test/stubs/os_stub.c

# 套件二：协议/通道分发引擎（真实 frame_dispatch_task 跑在 pthread 上）
TEST_DISPATCH_SRCS = \
	test/stubs/os_stub.c \
	test/dispatch/test_dispatch.c \
	Application/Src/app_dispatch.c \
	Platform/Src/pl_task.c \
	Kernel/Src/ring_buffer.c

# 套件三：协议探针（FCTY / LDI / RLS 真探针，各自独立 TU）
TEST_PROBES_SRCS = \
	test/stubs/os_stub.c \
	test/stubs/pl_crc_stub.c \
	test/dispatch/test_probes.c \
	Platform/Src/pl_task.c \
	Application/Src/FCTY/app_fcty.c \
	Application/Src/LDI/app_ldi.c \
	Application/Src/RLS/app_rls.c \
	Application/Src/GZZH/app_gzzh.c \
	Application/Src/P25RLS/app_p25rls.c \
	Kernel/Src/ring_buffer.c \
	Kernel/Src/crc_utils.c

# 套件四：配置调度器（记录读写 + W25Qxx 尾部配置区的块位扫描）
# os_stub 提供 osMutexNew/Acquire/Release（调度器里那把串行化 save 的锁；host 上
# _cfg_sched_init 未被执行，s_lock 为 NULL，调用点都带空守卫）。
# dev_w25qxx_get() 的桩与假 Flash 在测试文件里。
# 注意：**不要**把 Application/Src/LDI/app_ldi_cfg.c 列进来 —— 测试文件直接
# include 了它的实现 TU（为了触达 static 的注册入口，见测试文件顶部说明），
# 重复编译会符号重定义。
TEST_CFG_SCHED_SRCS = \
	test/stubs/os_stub.c \
	test/config/test_cfg_sched.c \
	Device/Storage/dev_cfg_record.c \
	Application/Src/Config/app_cfg_sched.c \
	Kernel/Src/crc_utils.c

# 套件五：IAP 记录（内部 Flash Sector 1）
# pl_flash_stub 把内部 Flash 换成 RAM —— 掉电时序在真机上构造不出来。
# os_stub 提供那把串行化用的互斥量（pthread 实现）。
# 注意：**不要**把 Application/Src/Config/app_flash_cfg.c 列进来 —— 测试文件直接
# include 了它的实现 TU（为了调用 static 的 _flash_cfg_lock_init，host 上
# sw_dev_initcall 不执行），重复编译会符号重定义。
TEST_FLASH_CFG_SRCS = \
	test/stubs/os_stub.c \
	test/stubs/pl_crc_stub.c \
	test/stubs/pl_flash_stub.c \
	test/config/test_flash_cfg.c \
	Device/Storage/dev_flash_int.c

# 被测试文件 #include 的实现 TU：**不参与编译，但必须参与依赖**。
# 它们不在任何 TEST_*_SRCS 里（列进去会符号重定义），于是 make 看不见它们 ——
# 改了被测源码测试不会重编，跑的还是旧二进制，"反向验证"会得到假的绿。
# 用单独的规则行把它们挂成依赖，配方里则显式列 SRCS（不能用 $^，那会把它们也编进去）。
# 目前两处：test_cfg_sched ← app_ldi_cfg.c、test_flash_cfg ← app_flash_cfg.c，
# 各自的依赖行分别写在对应的规则下面。

# 套件六：LDI 0AH 跨两条记录的交互
# 三个实现 TU 由测试文件直接 include（static 注册/锁初始化从外部够不到），
# 故这里都不列；依赖行在下面单独挂。
TEST_LDI_0AH_SRCS = \
	test/stubs/os_stub.c \
	test/stubs/pl_crc_stub.c \
	test/stubs/pl_flash_stub.c \
	test/config/test_ldi_0ah.c \
	Device/Storage/dev_flash_int.c \
	Device/Storage/dev_cfg_record.c \
	Application/Src/Config/app_cfg_sched.c \
	Application/Src/LDI/app_ldi.c \
	Application/Src/LDI/app_vms_ctrl.c \
	Kernel/Src/crc_utils.c \
	Kernel/Src/ring_buffer.c

# 套件七：ISR 在 initcall 之前的安全性（上机卡死过的那一类）
# 只编两个 Platform .c；HAL 由 test/stubs/stm32f4xx_hal.h 给形状，
# 板级表 g_pl_tim_board / g_pl_uart_board 由测试文件自己提供。
TEST_ISR_PREINIT_SRCS = \
	test/kernel/test_isr_preinit.c \
	test/stubs/os_stub.c \
	Platform/Src/pl_tim.c \
	Platform/Src/pl_uart.c

# 套件八：板级字库表（累加偏移必须逐条等于实物映像基址）
# 只编板级表本身 —— app_render.c 的依赖太重（W25Qxx / RTOS / 配置调度器），
# 它的消费逻辑由本套件的结构性断言与 _render_init 的运行期校验共同覆盖。
# 按 BOARD 分板编译：两版字库的字号集合、字符集、单元顺序都不同。
TEST_FONT_LIB_SRCS = \
	test/display/test_font_lib.c \
	$(BOARD_DIR)/Application/Src/app_font_lib_board.c

# 套件九：整屏画布（经画布渲染必须与直写实屏逐像素相等）
# 用例直接 TU-include app_screen.c 与 app_screen_canvas.c（sink 是 static），并自己
# 提供 dev_display 原语作为独立参考实现 —— 两个生产 .c 都不列进 SRCS，
# Device/Display/dev_display.c 同样不列（否则符号重复）。
TEST_SCREEN_CANVAS_SRCS = \
	test/display/test_screen_canvas.c \
	test/stubs/os_stub.c

# 套件十九：整屏门面 · 亮度与屏开关（开关与亮度分离 / 关屏缓存 / 级联有效值）
# 用例 TU-include app_screen_brightness.c（开关/期望值/待下发都是 file-static），
# 并把 dev_display_set_brightness 换成记录桩 —— 生产 .c 不列进 SRCS，否则符号重复。
TEST_SCREEN_BRIGHTNESS_SRCS = \
	test/display/test_screen_brightness.c

# 套件十二：切分表与抽带（画布上的矩形 → 1bpp 位图，必须与独立参考逐位相等）
# 同套件九：用例 TU-include app_screen.c、app_screen_canvas.c 与 app_screen_status.c
# （sink 与抽带都是 static，状态快照也在这里覆盖），并自带一套 1B/px 帧缓冲作为
# 独立参考 —— 三个生产 .c 都不列进 SRCS，dev_display.c 同样不列。本套件的本卡
# 地址被钉成 1（非原点矩形），故与套件九不重复。
TEST_SCREEN_LAYOUT_SRCS = \
	test/display/test_screen_layout.c \
	test/stubs/os_stub.c

# 套件十三：级联图传 · 从卡侧（分片暂存 / 陈旧分片 / 短分片 / 缺片应答 / NACK）
# 用例 include app_casc.c（探针与分派表都是 static），用真探针 + 真分派表，
# 只把总线与 app_screen 换成替身。
TEST_CASC_ROUND_SRCS = \
	test/protocol/test_casc_round.c \
	test/stubs/pl_crc_stub.c \
	Kernel/Src/ring_buffer.c \
	test/stubs/os_stub.c

# 套件十四：级联图传 · 主卡侧（开轮、分片下发、结算、定向重传、本地提交门控）
# 同套件十三：用例 include app_casc.c。总线那头坐着一个**假从卡**，
# 它收到的分片经真探针 + 真队列喂回主卡 —— 分帧、探针、等待循环都是真的。
TEST_CASC_MASTER_SRCS = \
	test/protocol/test_casc_master.c \
	test/stubs/pl_crc_stub.c \
	Kernel/Src/ring_buffer.c \
	test/stubs/os_stub.c

# 套件十：硬件 CRC32 封装（任意长度/对齐都要算全，不得截断）
# 链接**真的** Platform/Src/pl_crc.c —— 桩会掩盖这类缺陷，测真文件才有意义。
TEST_CRC_SRCS = \
	test/kernel/test_crc.c \
	Platform/Src/pl_crc.c \
	test/stubs/os_stub.c

# 套件十一：级联协议探针（四态 / 地址过滤 / 长度域 / 与既有协议互不毒化）
# 用例 include app_casc.c（探针是 static）；除探针真正用到的 rb 与 CRC 外，
# 其余符号都要给桩 —— 探针只窥视，不碰通道与队列。
TEST_CASC_FRAME_SRCS = \
	test/protocol/test_casc_frame.c \
	test/stubs/pl_crc_stub.c \
	Kernel/Src/ring_buffer.c \
	test/stubs/os_stub.c

# 套件十五：RS485 收包槽位（环回拆帧 / 投递失败不漏槽）
# 用例 include app_rs485.c（rs485_isr_cb 与槽位都是 static），只把 HAL 替身接上；
# 队列用**生产的那份属性**，所以深度与缓冲定容写错也会被发现。
TEST_RS485_SLOTS_SRCS = \
	test/channel/test_rs485_slots.c \
	test/stubs/os_stub.c \
	Kernel/Src/ring_buffer.c

# 套件十六：文字渲染区域契约（白盒：TU-include app_render.c）
# 用例直接 include 生产源码本体（s_line_widths / s_render_font 等是 file-static），
# 渲染目标换成套件内的 capture 目标（记录每次 fill/bitmap 的几何）。
# text_cvt.c 供 UTF8→GBK 转换；os_stub 供持久化路径引用的互斥量原语。
TEST_RENDER_SRCS = \
	test/display/test_render.c \
	test/stubs/os_stub.c \
	Kernel/Src/text_cvt.c

# 套件十七：折叠屏（模式判定 / 变体1 E9 两行各限半屏）
# 用例 TU-include app_vms_ctrl.c（_vms_display_ctrl 是 static），app_render 换成
# 套件内的 capture 桩；app_fold.c 与 app_ldi.c 作为普通 TU 编译 —— 后者提供**真实的**
# g_ldi_ctx 与 app_ldi_get_device_idx，故三态判定走真实访问器而非复制的逻辑。
# app_vms_ctrl.c / app_render.c 都不列进 SRCS（前者被 include，后者是桩）。
TEST_FOLD_SRCS = \
	test/display/test_fold.c \
	test/stubs/os_stub.c \
	test/stubs/pl_crc_stub.c \
	Application/Src/LDI/app_fold.c \
	Application/Src/LDI/app_ldi.c \
	Kernel/Src/ring_buffer.c \
	Kernel/Src/crc_utils.c

# 套件十八：CDSTD 协议（折叠屏创迪标准）
# 用例 TU-include app_cdstd.c（探针是 non-static、任务与模块资源是 static，外部够不着），
# 命令表整个换成记录桩（生产表全是空桩，观察不到分派）；os_stub + pl_task 让真实任务
# 跑在 pthread 上。app_cdstd_cmd.c **不列进 SRCS** —— 表由用例定义，链进去会重定义。
TEST_CDSTD_SRCS = \
	test/protocol/test_cdstd.c \
	test/stubs/os_stub.c \
	Platform/Src/pl_task.c \
	Kernel/Src/ring_buffer.c \
	Kernel/Src/crc_utils.c

# 套件：CDSP（485 精简版 CDSTD，仅 A7/A8）
# 用例 TU-include app_cdsp.c（探针/任务/资源都是 static）与 app_cdsp_cmd.c（命令层跑真的）；
# os_stub + pl_task 让真实任务跑在 pthread 上。本套件**不提供任何画布桩** ——
# 生产源码一旦引用画布 API 就会在链接期失败，这是"不写画布"的编译期守门。
TEST_CDSP_SRCS = \
	test/protocol/test_cdsp.c \
	test/stubs/os_stub.c \
	Platform/Src/pl_task.c \
	Kernel/Src/ring_buffer.c \
	Kernel/Src/crc_utils.c

# 套件：AH 纯函数（主题前缀 / Client ID / 通知号）
# 只链生产 TU app_ah.c；输入是手工构造的 cfg，不碰 Flash/任务。
TEST_AH_SRCS = \
	test/protocol/test_ah.c \
	Application/Src/AH/app_ah.c

# 套件：AH 参数配置（默认值 / 校验 / ah_cfg 记录读写）
# 用例 TU-include app_ah_cfg.c（static 加载回调与 RAM 镜像要从外部够到），
# 故实现 TU **不列进 SRCS**，只在下面单挂依赖行。
TEST_AH_CFG_SRCS = \
	test/protocol/test_ah_cfg.c

# 套件：AH/TCP 参数口（探针四态 / 0AH 设置 / 0BH 采集）
# 用例 TU-include app_ah_tcp.c（0AH/0BH 处理函数与组帧是 static），
# 故实现 TU **不列进 SRCS**，只在下面单挂依赖行。
# 发送、配置层、RTC、网络、TCP 实例全部是桩；探针走真实 rb_*。
TEST_AH_TCP_SRCS = \
	test/protocol/test_ah_tcp.c \
	test/stubs/os_stub.c \
	Kernel/Src/ring_buffer.c \
	Kernel/Src/crc_utils.c

# 套件：AH/MQTT 上电装配（主题/ClientID/凭据/订阅/探针）
# 用例 TU-include app_ah_mqtt.c（装配函数是 static）；通道、任务、RTC 是桩，
# 主题纯函数走真实 app_ah.c，探针走真实 rb_*。
TEST_AH_MQTT_SRCS = \
	test/protocol/test_ah_mqtt.c \
	test/stubs/os_stub.c \
	Application/Src/AH/app_ah.c \
	Kernel/Src/ring_buffer.c

# 套件：AH/MQTT 命令层（显示分派/清屏/重启/对时）
# 用例 TU-include app_ah_mqtt_cmd.c；渲染/屏幕/RTC/复位/发送是桩。
TEST_AH_MQTT_CMD_SRCS = \
	test/protocol/test_ah_mqtt_cmd.c \
	test/stubs/os_stub.c \
	Application/Src/AH/app_ah.c

# 套件二十：P15 64×8 静态扫描的映射（老 lamp_scan 的位流当参照）
# 用例 TU-include 板级驱动 .c（BSRR 表 / 通道表都是 static）。
# **包含路径与别的套件不同**：本套件要真的 dev_display.h（带 ops 虚表）与板级
# main.h / pl_hub75.h 的 host 替身（test/stubs/host_p15）。把 test/stubs 换掉、并把真
# dev_display.h 的目录提到前面 —— test/stubs 里的 dev_display.h 是没有 ops 的
# 精简影子，驱动编不过。只换本套件的包含路径，不动别的套件的 TEST_CFLAGS。
TEST_P15MAP_CFLAGS = $(subst -I test/stubs,-I test/stubs/host_p15 -I Device/Inc/Display,$(TEST_CFLAGS))
TEST_P15MAP_SRCS   = test/display/test_p15_mapping.c

# 套件：RLS 协议命令层（分派矩阵 / 回显规则 / 显示与图片槽 / 开关 / 修改 IP / 搜索应答）
# 生产 TU **照原样编译**（不 TU-include）：命令表与处理函数都是外部可见的，
# 副作用用套件内的记录桩（渲染 / 光感 / IAP / 网络 / 发送 / 图片槽）观察。
# 进程不阻塞（任务与队列都在被 --gc-sections 丢弃的初始化段里），无需 SIGALRM 保护。
TEST_RLS_SRCS = \
	test/protocol/test_rls.c \
	Application/Src/RLS/app_rls.c \
	Application/Src/RLS/app_rls_cmd.c \
	Kernel/Src/bcc_utils.c \
	Kernel/Src/ring_buffer.c \
	test/stubs/os_stub.c

# 套件：GZZH 协议命令层（贵州地标：故障查询 / 文字 / 清屏 / 全屏纯色 / 设置 IP）
# 生产 TU **照原样编译**；副作用用套件内的记录桩（渲染 / IAP 记录 / 发送）观察。
# 帧探测在 test_probes，本套件从"一帧完整帧"往里测。
TEST_GZZH_SRCS = \
	test/protocol/test_gzzh.c \
	Application/Src/GZZH/app_gzzh.c \
	Application/Src/GZZH/app_gzzh_cmd.c \
	Kernel/Src/ring_buffer.c \
	test/stubs/os_stub.c

# 套件：P25RLS 协议命令层（P25 可变信息板：图片显示/存图 / 设置 IP / 查询 IP /
# 全屏纯色 / 文字 / 清屏 / 波特率）。生产 TU **照原样编译**；副作用用套件内的记录桩
# （渲染 / 亮度 / IAP 记录 / 图片槽 / 发送）观察。帧探测在 test_probes。
TEST_P25RLS_SRCS = \
	test/protocol/test_p25rls.c \
	Application/Src/P25RLS/app_p25rls.c \
	Application/Src/P25RLS/app_p25rls_cmd.c \
	Kernel/Src/bcc_utils.c \
	Kernel/Src/ring_buffer.c \
	test/stubs/os_stub.c

# 套件：P25RLS 图片槽（3 槽双平面位图 / 配置记录 / 三色绘制 / 上电重放）
# 用例 TU-include Application/Src/P25RLS/app_p25rls_pic.c（s_rec 与加载回调都是 static）。
TEST_P25RLS_PIC_SRCS = test/protocol/test_p25rls_pic.c test/stubs/os_stub.c

# 套件：FCTY 工厂测试协议族命令层（功能号分片 / 0x20~0x24 / 抽象服务注入）
# 真实生产 TU 为 app_fcty_cmd.c、app_fcty_factory_cmd.c 与 Factory/app_factory_svc.c；
# 升级子集与平台依赖用记录型桩；业务侧由套件注册假服务观察参数。
TEST_FCTY_CMD_SRCS = \
	test/stubs/os_stub.c \
	test/stubs/pl_crc_stub.c \
	test/protocol/test_fcty_cmd.c \
	Application/Src/Factory/app_factory_svc.c \
	Application/Src/FCTY/app_fcty_cmd.c \
	Application/Src/FCTY/app_fcty_factory_cmd.c

# 套件：FCTY 协议收发贯通（原始字节 → 分发引擎 → 探针 → 任务 → 命令层 → 应答帧）
# 用例 TU-include app_fcty.c（init/任务队列/探针是 static，外部够不着），
# 其余生产 TU（app_dispatch / 命令层 / 服务抽象）原样编译；只替身通道与平台/存储依赖。
TEST_FCTY_LOOP_SRCS = \
	test/stubs/os_stub.c \
	test/stubs/pl_crc_stub.c \
	test/protocol/test_fcty_loop.c \
	Platform/Src/pl_task.c \
	Kernel/Src/ring_buffer.c \
	Application/Src/app_dispatch.c \
	Application/Src/FCTY/app_fcty_cmd.c \
	Application/Src/FCTY/app_fcty_factory_cmd.c \
	Application/Src/Factory/app_factory_svc.c

# 套件：TCP 服务器通道（实例 API / 发送门禁 / conn 生命周期 / manage 循环）
# app_tcp_server.c 依赖 LwIP 的 netconn/netbuf 与 struct tcp_pcb 字段（keepalive 契约），
# 所以本套件用**真的 LwIP 头文件**，只把 netconn 的行为换成脚本（见测试文件内的替身）。
# 线程是真的：manage/conn 任务跑在 pthread 上，无限循环由脚本里的 pthread_exit 收尾。
TEST_CHANNEL_CFLAGS = $(TEST_CFLAGS) \
	-I Middlewares/Third_Party/LwIP/src/include \
	-I Middlewares/Third_Party/LwIP/system \
	-I Middlewares/Third_Party/FreeRTOS/Source/include
TEST_TCP_SERVER_SRCS = test/channel/test_tcp_server.c
# 套件：TCP 客户端通道（远端配置 / 4s 连接超时 / conn 生命周期 / 断线重连）
# 与 server 同一手法：真 LwIP 头 + 脚本化 netconn；osDelay/时钟是假的（不真睡 4 秒）。
# 链接 app_tcp_server.c 只为拿 `g_tcp_ccb_ops`（客户端的 send 复用 server 的虚表）。
# 套件：显示设备基类（注册/颜色能力/裁剪/帧纪律/扫描任务）
# 用例 TU-include Device/Display/dev_display.c，要真的 dev_display.h（ops 虚表）；
# HUB75 用 test/stubs/display_base 的替身（真头是位带直写，host 编不了）。
TEST_DISPLAY_BASE_CFLAGS = $(subst -I test/stubs,-I test/stubs/display_base -I Device/Inc/Display,$(TEST_CFLAGS))
TEST_DISPLAY_BASE_SRCS   = test/display/test_display_base.c

# 套件：MQTT 通道（订阅/凭据/连接回调/收发回调/任务重连）
TEST_MQTT_SRCS = test/channel/test_mqtt.c
# 套件：UDP 通道（端口 / 广播 / 来源回包 / 收包生命周期 / bind 循环）
TEST_UDP_SRCS = test/channel/test_udp.c
TEST_TCP_CLIENT_SRCS = \
	test/channel/test_tcp_client.c \
	Application/Src/Channel/app_tcp_server.c

# 套件：RLS 图片槽（SV/DS 的 3 槽存储 / 配置记录加载落盘 / 几何门禁 / SW1~SW3 干接点）
# 用例 TU-include app_rls_pic.c（槽镜像、加载回调、按键任务都是 static）；
# 配置调度器 / 渲染 / 屏几何 / 显示门面 / 按键 / 任务创建都是本套件的记录桩。
TEST_RLS_PIC_SRCS = \
	test/protocol/test_rls_pic.c \
	test/stubs/os_stub.c

# 套件：工厂配置持久化（程序编码 + 最大亮度；TU-include 生产实现，调度器为记录桩）
TEST_FACTORY_CFG_SRCS = \
	test/factory/test_factory_cfg.c \
	test/stubs/os_stub.c

# 套件：出厂检测模式（显式颜色/老化/退出 + 参数校验/老化游标/收尾；TU-include 生产实现）
TEST_FACTORY_TEST_SRCS = \
	test/stubs/os_stub.c \
	test/factory/test_factory_test.c

# 注意：新加套件时**必须同时**加进上面的依赖列表**和**下面的运行段。
# 只加依赖的话 make 会编它但永远不跑 —— 看起来像覆盖了，实际一条断言都没执行。
# 这两处由 lint（R1）机器检查：三处登记不一致会直接报违规，别再靠人记。

# ---- 结构规则检查（测试的第一道闸）----
# 套件骨架 / 断言宏 / 用例纪律 / 登记完整性 / 例外表对账由脚本机器强制（规则 R1~R11，
# 正文见 docs/测试约定.md；检查器自身有 --list-rules 与 --list-exceptions）。
# 挂成 test 的依赖而不是只做独立目标：靠人"记得跑 lint"迟早会忘，
# `make test` 必须先过这一关；有违规时脚本退出 1，make 随之失败。
lint:
	python3 test/check_conventions.py

# ---- 变异测试（第二道闸，手动跑）----
# 故意往生产源码里注入缺陷，看套件能否发现（见 test/mutate.py 文件头的不变量）。
# 它会**临时改写** Application/** 下的生产源码再还原，不要与并行构建同时跑。
# 已登记套件：test_flash_cfg（IAP/Flash）、test_cdstd（CDSTD A1/A3）；默认 test_flash_cfg。
# 参数透传示例：make mutate MUT_ARGS="--suite test_cdstd --fail-on-alive"
mutate:
	python3 test/mutate.py $(MUT_ARGS)

.PHONY: lint mutate

test: lint $(TEST_BUILD)/test_ring_buffer $(TEST_BUILD)/test_dispatch $(TEST_BUILD)/test_probes \
      $(TEST_BUILD)/test_cfg_sched $(TEST_BUILD)/test_flash_cfg $(TEST_BUILD)/test_ldi_0ah \
      $(TEST_BUILD)/test_isr_preinit $(TEST_BUILD)/test_font_lib \
      $(TEST_BUILD)/test_screen_canvas $(TEST_BUILD)/test_crc \
      $(TEST_BUILD)/test_casc_frame $(TEST_BUILD)/test_screen_layout \
      $(TEST_BUILD)/test_screen_brightness \
      $(TEST_BUILD)/test_casc_round $(TEST_BUILD)/test_casc_master \
      $(TEST_BUILD)/test_rs485_slots $(TEST_BUILD)/test_render $(TEST_BUILD)/test_fold \
      $(TEST_BUILD)/test_cdstd $(TEST_BUILD)/test_cdsp \
      $(TEST_BUILD)/test_ah $(TEST_BUILD)/test_ah_cfg \
      $(TEST_BUILD)/test_ah_tcp $(TEST_BUILD)/test_ah_mqtt $(TEST_BUILD)/test_ah_mqtt_cmd \
      $(TEST_BUILD)/test_p15_mapping $(TEST_BUILD)/test_rls \
      $(TEST_BUILD)/test_rls_pic $(TEST_BUILD)/test_gzzh \
      $(TEST_BUILD)/test_p25rls $(TEST_BUILD)/test_p25rls_pic \
      $(TEST_BUILD)/test_fcty_cmd $(TEST_BUILD)/test_fcty_loop \
      $(TEST_BUILD)/test_factory_cfg $(TEST_BUILD)/test_factory_test \
      $(TEST_BUILD)/test_tcp_server \
      $(TEST_BUILD)/test_tcp_client $(TEST_BUILD)/test_udp $(TEST_BUILD)/test_mqtt \
      $(TEST_BUILD)/test_display_base
	@echo "──── ring_buffer ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_ring_buffer
	@echo ""
	@echo "──── 分发引擎 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_dispatch
	@echo ""
	@echo "──── 协议探针 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_probes
	@echo ""
	@echo "──── FCTY 命令层 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_fcty_cmd
	@echo ""
	@echo "──── FCTY 协议收发贯通 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_fcty_loop
	@echo ""
	@echo "──── 工厂配置持久化 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_factory_cfg
	@echo ""
	@echo "──── 出厂检测模式 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_factory_test
	@echo ""
	@echo "──── 配置调度器 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_cfg_sched
	@echo ""
	@echo "──── IAP 记录 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_flash_cfg
	@echo ""
	@echo "──── LDI 0AH 跨记录 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_ldi_0ah
	@echo ""
	@echo "──── ISR 在 initcall 之前 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_isr_preinit
	@echo ""
	@echo "──── 板级字库表 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_font_lib
	@echo ""
	@echo "──── 整屏画布 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_screen_canvas
	@echo ""
	@echo "──── 整屏亮度与屏开关 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_screen_brightness
	@echo ""
	@echo "──── 硬件 CRC32 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_crc
	@echo ""
	@echo "──── 级联协议探针 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_casc_frame
	@echo ""
	@echo "──── 切分表与抽带 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_screen_layout
	@echo ""
	@echo "──── 级联图传 · 从卡侧 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_casc_round
	@echo ""
	@echo "──── 级联图传 · 主卡侧 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_casc_master
	@echo ""
	@echo "──── RS485 收包槽位 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_rs485_slots
	@echo ""
	@echo "──── 文字渲染区域契约 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_render
	@echo ""
	@echo "──── 折叠屏 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_fold
	@echo ""
	@echo "──── CDSTD 协议 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_cdstd
	@echo ""
	@echo "──── CDSP 协议（485 精简版，仅 A7/A8）────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_cdsp
	@echo ""
	@echo "──── AH 纯函数 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_ah
	@echo ""
	@echo "──── AH 参数配置 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_ah_cfg
	@echo ""
	@echo "──── AH/TCP 参数口 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_ah_tcp
	@echo ""
	@echo "──── AH/MQTT 装配 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_ah_mqtt
	@echo ""
	@echo "──── AH/MQTT 命令层 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_ah_mqtt_cmd
	@echo ""
	@echo "──── P15 映射（老 lamp_scan 参照） ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_p15_mapping
	@echo ""
	@echo "──── RLS 协议命令层 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_rls
	@echo ""
	@echo "──── RLS 图片槽 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_rls_pic
	@echo ""
	@echo "──── GZZH 协议命令层 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_gzzh
	@echo ""
	@echo "──── P25RLS 协议命令层 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_p25rls
	@echo ""
	@echo "──── P25RLS 图片槽 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_p25rls_pic
	@echo ""
	@echo "──── TCP 服务器通道 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_tcp_server
	@echo ""
	@echo "──── TCP 客户端通道 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_tcp_client
	@echo ""
	@echo "──── UDP 通道 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_udp
	@echo ""
	@echo "──── MQTT 通道 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_mqtt
	@echo ""
	@echo "──── 显示设备基类 ────"
	@ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1 $(TEST_BUILD)/test_display_base

$(TEST_BUILD)/test_tcp_server: $(TEST_TCP_SERVER_SRCS) \
	Application/Src/Channel/app_tcp_server.c \
	Application/Inc/Channel/app_tcp_server.h Application/Inc/app_dispatch.h \
	Platform/Inc/pl_net_adapt.h Platform/Inc/lwipopts.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CHANNEL_CFLAGS) -o $@ $(TEST_TCP_SERVER_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_tcp_client: $(TEST_TCP_CLIENT_SRCS) \
	Application/Src/Channel/app_tcp_client.c \
	Application/Inc/Channel/app_tcp_client.h Application/Inc/app_dispatch.h \
	Platform/Inc/pl_net_adapt.h Platform/Inc/lwipopts.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CHANNEL_CFLAGS) -o $@ $(TEST_TCP_CLIENT_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_udp: $(TEST_UDP_SRCS) \
	Application/Src/Channel/app_udp.c Application/Inc/Channel/app_udp.h \
	Application/Inc/app_dispatch.h Platform/Inc/pl_net_adapt.h Platform/Inc/pl_net.h \
	Platform/Inc/pl_net_diag.h Platform/Inc/lwipopts.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CHANNEL_CFLAGS) -o $@ $(TEST_UDP_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_mqtt: $(TEST_MQTT_SRCS) \
	Application/Src/Channel/app_mqtt.c Application/Inc/Channel/app_mqtt.h \
	Application/Inc/app_dispatch.h Platform/Inc/pl_net_adapt.h Platform/Inc/lwipopts.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CHANNEL_CFLAGS) -o $@ $(TEST_MQTT_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_display_base: $(TEST_DISPLAY_BASE_SRCS) \
	Device/Display/dev_display.c Device/Inc/Display/dev_display.h \
	Platform/Inc/pl_tim.h Platform/Inc/pl_task.h \
	test/stubs/display_base/pl_hub75.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_DISPLAY_BASE_CFLAGS) -o $@ $(TEST_DISPLAY_BASE_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_ring_buffer: $(TEST_RB_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $^ $(TEST_LDFLAGS)

$(TEST_BUILD)/test_dispatch: $(TEST_DISPATCH_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $^ $(TEST_LDFLAGS)

$(TEST_BUILD)/test_probes: $(TEST_PROBES_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $^ $(TEST_LDFLAGS)

$(TEST_BUILD)/test_cfg_sched: $(TEST_CFG_SCHED_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_CFG_SCHED_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_cfg_sched: Application/Src/LDI/app_ldi_cfg.c

$(TEST_BUILD)/test_font_lib: $(TEST_FONT_LIB_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_FONT_LIB_SRCS) $(TEST_LDFLAGS)

# 换板换字库时必须重编本套件（期望表是按板 #if 选的）
$(TEST_BUILD)/test_font_lib: $(BOARD_DIR)/board.h

$(TEST_BUILD)/test_screen_canvas: $(TEST_SCREEN_CANVAS_SRCS) \
	Application/Src/Render/app_screen.c Application/Src/Render/app_screen_canvas.c \
	test/display/dev_display_ref.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_SCREEN_CANVAS_SRCS) $(TEST_LDFLAGS)

# 用例 TU-include 了 app_screen_brightness.c（不在 SRCS 里），必须单独挂依赖 ——
# 否则改了被测源码测试不重编、跑的是旧二进制。
$(TEST_BUILD)/test_screen_brightness: $(TEST_SCREEN_BRIGHTNESS_SRCS) \
	Application/Src/Render/app_screen_brightness.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_SCREEN_BRIGHTNESS_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_crc: $(TEST_CRC_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_CRC_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_casc_frame: $(TEST_CASC_FRAME_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_CASC_FRAME_SRCS) $(TEST_LDFLAGS)

# **必须单独挂依赖**：用例 TU-include 了 app_casc.c，它不在 SRCS 里，
# make 看不见 —— 不挂这行的话改了被测源码测试不重编，跑的是旧二进制。
# （同 test_cfg_sched / test_flash_cfg / test_ldi_0ah / test_screen_canvas 的那几条。）
$(TEST_BUILD)/test_casc_frame: Application/Src/CASC/app_casc.c

# 同上：用例 TU-include 了 app_screen.c、app_screen_canvas.c、app_screen_status.c
# 与板级 board.h，都不在 SRCS 里。
$(TEST_BUILD)/test_screen_layout: $(TEST_SCREEN_LAYOUT_SRCS) \
	Application/Src/Render/app_screen.c Application/Src/Render/app_screen_canvas.c \
	Application/Src/Render/app_screen_status.c test/display/dev_display_ref.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_SCREEN_LAYOUT_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_screen_layout: Application/Src/Render/app_screen.c \
	Application/Src/Render/app_screen_canvas.c Application/Src/Render/app_screen_status.c \
	test/display/dev_display_ref.h $(BOARD_DIR)/board.h

# 同上：用例 TU-include 了 app_casc.c。
$(TEST_BUILD)/test_casc_round: $(TEST_CASC_ROUND_SRCS) Application/Src/CASC/app_casc.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_CASC_ROUND_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_casc_round: Application/Src/CASC/app_casc.c \
	Application/Inc/CASC/app_casc.h $(BOARD_DIR)/board.h

# test_casc_master 把 app_screen 整套换成用例内的桩（stub 定义在 test_casc_master.c，
# 地址/亮度/extract/commit_self 都是假的），**不**TU-include app_screen.c 或
# app_screen_canvas.c —— 所以依赖里只挂真正被 include 的 app_casc.c。
$(TEST_BUILD)/test_casc_master: $(TEST_CASC_MASTER_SRCS) Application/Src/CASC/app_casc.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_CASC_MASTER_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_casc_master: Application/Src/CASC/app_casc.c \
	Application/Inc/CASC/app_casc.h $(BOARD_DIR)/board.h

# 同理：用例 TU-include 了 app_rs485.c，它不在 SRCS 里，必须单独挂依赖。
$(TEST_BUILD)/test_rs485_slots: $(TEST_RS485_SLOTS_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_RS485_SLOTS_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_rs485_slots: Application/Src/Channel/app_rs485.c

# 用例 TU-include 了 app_render.c 与 app_rls_cmd.c，它们都不在 SRCS 里，必须单独挂
# 依赖 —— 否则改了被测源码测试不重编、跑的是旧二进制。
$(TEST_BUILD)/test_render: $(TEST_RENDER_SRCS) Application/Src/Render/app_render.c
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_RENDER_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_render: Application/Src/Render/app_render.c \
	Application/Inc/Render/app_render.h Application/Src/RLS/app_rls_cmd.c \
	Application/Inc/RLS/app_rls_cmd.h

# 用例 TU-include 了 app_vms_ctrl.c（它不在 SRCS 里），必须单独挂依赖 ——
# 否则改了被测源码测试不重编、跑的是旧二进制。app_fold.c 在 SRCS 里，无需再挂。
$(TEST_BUILD)/test_fold: $(TEST_FOLD_SRCS) Application/Src/LDI/app_vms_ctrl.c \
	Application/Inc/LDI/app_fold.h Application/Inc/LDI/app_vms_ctrl.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_FOLD_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_fold: Application/Src/LDI/app_fold.c Application/Src/LDI/app_ldi.c \
	Application/Inc/LDI/app_fold.h Application/Inc/LDI/app_ldi.h $(BOARD_DIR)/board.h

# 用例 TU-include 了 app_cdstd.c（它不在 SRCS 里），必须单独挂依赖 ——
# 否则改了被测源码测试不重编、跑的是旧二进制。
$(TEST_BUILD)/test_cdstd: $(TEST_CDSTD_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_CDSTD_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_cdstd: Application/Src/CDSTD/app_cdstd.c \
	Application/Src/CDSTD/app_cdstd_cmd.c \
	Application/Inc/CDSTD/app_cdstd.h Application/Inc/CDSTD/app_cdstd_cmd.h \
	Application/Inc/CDSTD/app_cdstd_cfg.h Application/Inc/Config/app_flash_cfg.h

# 同上：用例 TU-include 了 app_cdsp.c / app_cdsp_cmd.c，改源码必须重编。
$(TEST_BUILD)/test_cdsp: $(TEST_CDSP_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_CDSP_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_cdsp: Application/Src/CDSP/app_cdsp.c \
	Application/Src/CDSP/app_cdsp_cmd.c \
	Application/Inc/CDSP/app_cdsp.h Application/Inc/CDSP/app_cdsp_cmd.h \
	Application/Inc/CDSTD/app_cdstd.h

$(TEST_BUILD)/test_ah: $(TEST_AH_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $^ $(TEST_LDFLAGS)

$(TEST_BUILD)/test_ah: Application/Src/AH/app_ah.c Application/Inc/AH/app_ah.h \
	Application/Inc/AH/app_ah_cfg.h

$(TEST_BUILD)/test_ah_cfg: $(TEST_AH_CFG_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_AH_CFG_SRCS) $(TEST_LDFLAGS)

# 用例 TU-include 实现 TU：不参与编译，但必须挂依赖（否则改源码不重编，跑旧二进制）
$(TEST_BUILD)/test_ah_cfg: Application/Src/AH/app_ah_cfg.c Application/Inc/AH/app_ah.h \
	Application/Inc/AH/app_ah_cfg.h Application/Inc/Config/app_cfg_sched.h

$(TEST_BUILD)/test_ah_tcp: $(TEST_AH_TCP_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_AH_TCP_SRCS) $(TEST_LDFLAGS)

# 用例 TU-include 了 app_ah_tcp.c（它不在 SRCS 里），必须挂依赖 ——
# 否则改了被测源码测试不重编、跑的是旧二进制。
$(TEST_BUILD)/test_ah_tcp: Application/Src/AH/app_ah_tcp.c Application/Inc/AH/app_ah_tcp.h \
	Application/Inc/AH/app_ah_cfg.h Application/Inc/AH/app_ah.h $(BOARD_DIR)/board.h

$(TEST_BUILD)/test_ah_mqtt: $(TEST_AH_MQTT_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_AH_MQTT_SRCS) $(TEST_LDFLAGS)

# 用例 TU-include 了 app_ah_mqtt.c（它不在 SRCS 里），必须挂依赖 ——
# 否则改了被测源码测试不重编、跑的是旧二进制。
$(TEST_BUILD)/test_ah_mqtt: Application/Src/AH/app_ah_mqtt.c Application/Inc/AH/app_ah_mqtt.h \
	Application/Inc/AH/app_ah_mqtt_cmd.h Application/Inc/AH/app_ah_cfg.h \
	Application/Inc/Channel/app_mqtt.h

$(TEST_BUILD)/test_ah_mqtt_cmd: $(TEST_AH_MQTT_CMD_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_AH_MQTT_CMD_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_ah_mqtt_cmd: Application/Src/AH/app_ah_mqtt_cmd.c \
	Application/Inc/AH/app_ah_mqtt.h Application/Inc/AH/app_ah_mqtt_cmd.h \
	Application/Inc/Render/app_render.h Application/Inc/Render/app_screen.h

$(TEST_BUILD)/test_rls: $(TEST_RLS_SRCS) Application/Src/RLS/app_rls_cmd.c \
	Application/Src/RLS/app_rls.c Application/Inc/RLS/app_rls.h \
	Application/Inc/RLS/app_rls_cmd.h Application/Inc/RLS/app_rls_pic.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_RLS_SRCS) $(TEST_LDFLAGS)

# 用例 TU-include 了 app_rls_pic.c（不在 SRCS 里），必须单挂依赖。
$(TEST_BUILD)/test_rls_pic: $(TEST_RLS_PIC_SRCS) Application/Src/RLS/app_rls_pic.c \
	Application/Inc/RLS/app_rls_pic.h Application/Inc/Config/app_cfg_sched.h \
	Device/Inc/IO/dev_key.h Device/Inc/Storage/dev_cfg_record.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_RLS_PIC_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_gzzh: $(TEST_GZZH_SRCS) \
	Application/Inc/GZZH/app_gzzh.h Application/Inc/GZZH/app_gzzh_cmd.h \
	Application/Inc/Render/app_render.h Application/Inc/Render/app_screen.h \
	Application/Inc/Config/app_flash_cfg.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_GZZH_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_p25rls: $(TEST_P25RLS_SRCS) \
	Application/Inc/P25RLS/app_p25rls.h Application/Inc/P25RLS/app_p25rls_cmd.h \
	Application/Inc/P25RLS/app_p25rls_pic.h \
	Application/Inc/Render/app_render.h Application/Inc/Render/app_screen.h \
	Application/Inc/Config/app_flash_cfg.h Application/Inc/app_light_sensor.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_P25RLS_SRCS) $(TEST_LDFLAGS)

# 用例 TU-include 了 app_p25rls_pic.c（不在 SRCS 里），必须单挂依赖 ——
# 否则改了被 TU-include 的生产文件，测试不重编，跑的是旧二进制。
$(TEST_BUILD)/test_p25rls_pic: $(TEST_P25RLS_PIC_SRCS) Application/Src/P25RLS/app_p25rls_pic.c \
	Application/Inc/P25RLS/app_p25rls_pic.h Application/Inc/Config/app_cfg_sched.h \
	Device/Inc/Storage/dev_cfg_record.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_P25RLS_PIC_SRCS) $(TEST_LDFLAGS)

# 用例 TU-include 了板级驱动 .c（不在 SRCS 里）与板级 main.h，必须单独挂依赖 ——
# 否则改了被测源码/引脚表测试不重编，跑的是旧二进制。
# 注意用 TEST_P15MAP_CFLAGS（换掉了 test/stubs），不要用通用的 TEST_CFLAGS。
$(TEST_BUILD)/test_p15_mapping: $(TEST_P15MAP_SRCS) \
	boards/5006048/Device/Src/dev_p15_64x8_1000001090.c \
	boards/5006048/Core/Inc/main.h \
	test/stubs/host_p15/main.h test/stubs/host_p15/pl_hub75.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_P15MAP_CFLAGS) -o $@ $(TEST_P15MAP_SRCS) $(TEST_LDFLAGS)

# ---- Header Dependencies ----
# -MMD writes <obj>.d next to each object; -MP adds phony targets so deleting a
# header does not break the build. Without this, editing a header does not
# trigger recompilation and "it builds" refers to a stale binary.
-include $(OBJ_ALL:.o=.d)

$(TEST_BUILD)/test_fcty_cmd: $(TEST_FCTY_CMD_SRCS) \
	Application/Inc/FCTY/app_fcty.h Application/Inc/FCTY/app_fcty_cmd.h \
	Application/Inc/FCTY/app_fcty_factory_cmd.h \
	Application/Inc/Factory/app_factory_svc.h Application/Inc/Config/app_flash_cfg.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_FCTY_CMD_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_fcty_loop: $(TEST_FCTY_LOOP_SRCS) \
	Application/Src/FCTY/app_fcty.c Application/Inc/FCTY/app_fcty.h \
	Application/Inc/FCTY/app_fcty_cmd.h Application/Inc/FCTY/app_fcty_factory_cmd.h \
	Application/Inc/Factory/app_factory_svc.h Application/Inc/Config/app_flash_cfg.h \
	Application/Inc/app_dispatch.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_FCTY_LOOP_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_factory_cfg: $(TEST_FACTORY_CFG_SRCS) \
	Application/Src/Factory/app_factory_cfg.c Application/Inc/Factory/app_factory_cfg.h \
	Application/Inc/Factory/app_factory_svc.h Application/Inc/Config/app_flash_cfg.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_FACTORY_CFG_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_factory_test: $(TEST_FACTORY_TEST_SRCS) \
	Application/Src/Factory/app_factory_test.c Application/Inc/Factory/app_factory_test.h \
	Application/Inc/Factory/app_factory_svc.h Application/Inc/Factory/app_factory_cfg.h \
	Application/Inc/Render/app_screen.h Application/Inc/Render/app_render.h \
	Device/Inc/Display/dev_display.h Device/Inc/IO/dev_key.h
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_FACTORY_TEST_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_flash_cfg: $(TEST_FLASH_CFG_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_FLASH_CFG_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_flash_cfg: Application/Src/Config/app_flash_cfg.c

$(TEST_BUILD)/test_flash_cfg: Application/Inc/Config/app_flash_cfg.h

# 用例 TU-include 了 app_fcty_cmd.c（为覆盖 static 的 _fcty_cmd_report_ip），
# 同样必须单独挂依赖，否则改了它测试不重编、跑的是旧二进制。
$(TEST_BUILD)/test_flash_cfg: Application/Src/FCTY/app_fcty_cmd.c

$(TEST_BUILD)/test_ldi_0ah: $(TEST_LDI_0AH_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_LDI_0AH_SRCS) $(TEST_LDFLAGS)

$(TEST_BUILD)/test_ldi_0ah: Application/Src/LDI/app_ldi_cfg.c Application/Src/Config/app_flash_cfg.c \
                           Application/Src/LDI/app_ldi_cmd.c Application/Inc/LDI/app_fold.h

$(TEST_BUILD)/test_isr_preinit: $(TEST_ISR_PREINIT_SRCS)
	@mkdir -p $(dir $@)
	$(HOSTCC) $(TEST_CFLAGS) -o $@ $(TEST_ISR_PREINIT_SRCS) $(TEST_LDFLAGS)
