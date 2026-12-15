#!/usr/bin/env python3
"""变异测试 —— 故意往被测代码里注入缺陷，看测试套件能否发现。

    python3 test/mutate.py                       # 默认套件 test_flash_cfg（IAP 记录 + 内部 Flash）
    python3 test/mutate.py --dry-run             # 只校验基线 + 检查每个变异体模式能否匹配，不施加
    python3 test/mutate.py --check-only          # 只查模式匹配（不编译、不跑基线），最快
    python3 test/mutate.py --target Device/Storage/dev_flash_int.c   # 只跑该目标上的变异体
    python3 test/mutate.py --suite test_cdstd --fail-on-alive        # CDSTD 命令层（A1/A3 断言）
    python3 test/mutate.py --fail-on-alive       # 有未登记的存活项 → 退出 1（可接 CI）
    python3 test/mutate.py --allow-alive C9      # 登记等价变异体：存活但不计入失败

为什么值得做：本仓库的 IAP 记录套件在"反向验证"时差点全员通过 —— 因为被测试文件
#include 的实现 TU 不在 TEST_*_SRCS 里，改了源码 make 不重编，跑的仍是旧二进制。
没有基线守卫与逐变异体重编，这套工具本身就会骗人。

四条不变量（缺一条结果就无意义）：
  1. **基线守卫** —— 套件本身必须是绿的，否则每个变异体都"被杀死"（其实是套件本来就红）。
     这个坑真实发生过：脚本曾引用旧布局（build/test/…）的二进制，基线红/绿都是错的。
  2. **每个变异体都重编** —— 否则测的是上一个变异体的二进制。
  3. **异常也还原** —— 脚本被信号打断时源文件会停在变异状态。本仓库发生过一次：
     VSCode 崩溃后 app_flash_cfg.c 里少了一行 memcpy，当时没人知道源码正被改写。
     finally + 信号处理都要有，另外启动时若发现上次遗留的 .mutbak 也要先还原。
  4. **还原后 touch 源文件** —— 还原回来的 mtime 是"做备份那一刻"，早于用它编译出的
     那个二进制；make 会认为目标最新而不重编，之后所有运行（包括 make test）跑的
     都是**变异后的二进制**。防住了"还原"不等于防住了"重编"。

另外：**"存活"不等于测试有缺口**，也可能是等价变异体（语义与原代码相同）。
本文件里就写错过一个 —— 注入 `else if (0) { } else if (...)` 与原链完全等价。
报出存活前先读一遍那个变异体，确认它真的改变了行为；确认等价后用 --allow-alive 登记。

退出码：
    0  跑完（可能有存活项；未开 --fail-on-alive 时不视为失败）
    1  预检失败（模式匹配不到/无效变异体），或 --fail-on-alive 且有未登记存活项
    2  用法/文件/编译/基线错误（基线红是致命的前置条件）
    3  被 SIGINT/SIGTERM 打断（源码已还原）
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import signal
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RUN_TIMEOUT_S = 120
DEFAULT_SUITE = "test_flash_cfg"
DEFAULT_BOARD = "3833024"

# 套件 → 变异体集合。每项：(目标文件（相对仓库根）, 名字, 原文, 替换文本)。
# 名字的首 token（C1 / F2 …）是稳定编号，--allow-alive 用它登记等价变异体。
# 加新套件：在这里加一组，并保证 Makefile 里能 `make build/<board>/test/<套件名>`。
SUITES: dict[str, list[tuple[str, str, str, str]]] = {
    "test_flash_cfg": [
        ("Application/Src/Config/app_flash_cfg.c",
         "C1  magic 检查删掉",
         "    if (info->magic != APP_FLASH_CFG_MAGIC) return false;\n\n", ""),
        ("Application/Src/Config/app_flash_cfg.c",
         "C2  crc 比较取反",
         "return info->config_crc == _flash_cfg_crc", "return info->config_crc != _flash_cfg_crc"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C3  empty 的 && 改 ||",
         "info->magic == 0xFFFFFFFF && info->config_crc", "info->magic == 0xFFFFFFFF || info->config_crc"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C4  CRC 范围含自身",
         "sizeof(app_flash_cfg_sys_info_t) - sizeof(info->config_crc));", "sizeof(app_flash_cfg_sys_info_t));"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C5  CRC 范围少 4 字节",
         "- sizeof(info->config_crc));", "- sizeof(info->config_crc) - 4);"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C6  播种 update_status=FAILED",
         "        _seed_defaults_unlocked(&info, APP_FLASH_CFG_UPDATED);",
         "        _seed_defaults_unlocked(&info, APP_FLASH_CFG_FAILED);"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C7  播种不设 magic",
         "    info->magic         = APP_FLASH_CFG_MAGIC;\n",
         "    info->magic         = 0U;\n"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C8  去重判定取反",
         "memcmp(info.net_cfg.ip, ip, 4) == 0", "memcmp(info.net_cfg.ip, ip, 4) != 0"),
        # C9 是**等价变异体**（`if (0)` 空分支后仍走原条件），存活属预期；
        # 跑本套件时加 `--allow-alive C9`。
        ("Application/Src/Config/app_flash_cfg.c",
         "C9  去掉去重分支",
         "    } else if (memcmp(info.net_cfg.ip, ip, 4) == 0",
         "    } else if (0) { } else if (memcmp(info.net_cfg.ip, ip, 4) == 0"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C10 写记录漏掉 gw",
         "    memcpy(info.net_cfg.gw, gw, 4);\n", ""),
        ("Application/Src/Config/app_flash_cfg.c",
         "C11 早退不释放锁",
         "        if (s_lock) osMutexRelease(s_lock);\n        return; /* 内容未变",
         "        return; /* 内容未变"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C12 编程前不擦除",
         "    int32_t rc = _erase_config_unlocked();\n    if (rc != 0) return rc;\n    return _write_config_unlocked(info);",
         "    return _write_config_unlocked(info);"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C13 擦除后不编程",
         "    int32_t rc = _erase_config_unlocked();\n    if (rc != 0) return rc;\n    return _write_config_unlocked(info);",
         "    return _erase_config_unlocked();"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C14 写入长度截短 4 字节",
         "0, (uint8_t *)info, sizeof(*info));", "0, (uint8_t *)info, sizeof(*info) - 4);"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C15 更新工厂配置不写入字段",
         "    info.factory_cfg = want;\n",
         "    (void)want;\n"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C16 工厂配置去重判定取反",
         "    if (valid && memcmp(&info.factory_cfg, &want, sizeof(want)) == 0) {",
         "    if (valid && memcmp(&info.factory_cfg, &want, sizeof(want)) != 0) {"),
        ("Application/Src/Config/app_flash_cfg.c",
         "C17 工厂配置校验漏最大亮度",
         "    if (cfg == NULL || cfg->max_brightness > 7U) return false;",
         "    if (cfg == NULL) return false;"),
        ("Device/Storage/dev_flash_int.c",
         "F1  编程失败不上报",
         "        if (pl_flash_program_word(abs_addr + i * 4, tmp[i]) != 0)\n"
         "            r = -1; /* 编程失败必须上报：调用方据此判定配置未落盘 */",
         "        pl_flash_program_word(abs_addr + i * 4, tmp[i]);"),
        ("Device/Storage/dev_flash_int.c",
         "F2  写入地址偏移错位",
         "uint32_t abs_addr     = self->base_addr + addr;",
         "uint32_t abs_addr     = self->base_addr + addr + 4;"),
        ("Device/Storage/dev_flash_int.c",
         "F3  _read 返回字节数",
         "return 0; /* 约定: 0 = 成功（不返回字节数） */", "return (int32_t)len;"),
        # IAP 0x07 重启（main app）—— 断言见 test/config/test_flash_cfg.c 的 case_restart_command
        ("Application/Src/FCTY/app_fcty_cmd.c",
         "I1  main app 重启回 status=2（旧限制）",
         "static void _fcty_cmd_restart(app_ccb_t *ccb, app_fcty_frame_t *frame)\n{\n    uint32_t status = 0U;",
         "static void _fcty_cmd_restart(app_ccb_t *ccb, app_fcty_frame_t *frame)\n{\n    uint32_t status = 2U;"),
        ("Application/Src/FCTY/app_fcty_cmd.c",
         "I2  0x07 只回应答、不复位",
         "    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_07, 1, &status);\n\n    osDelay(100);\n    pl_iwdg_refresh(pl_iwdg_get_handle());\n    pl_system_reset();",
         "    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_07, 1, &status);"),
        ("Application/Src/FCTY/app_fcty_cmd.c",
         "I3  0x07 复位前不喂狗",
         "    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_07, 1, &status);\n\n    osDelay(100);\n    pl_iwdg_refresh(pl_iwdg_get_handle());\n    pl_system_reset();",
         "    app_fcty_cmd_send_response(ccb, frame->seq, APP_FCTY_RTN_CMD_07, 1, &status);\n\n    osDelay(100);\n    pl_system_reset();"),
    ],
    "test_factory_cfg": [
        ("Application/Src/Factory/app_factory_cfg.c",
         "FC1 上限落盘成功但不更新 RAM",
         "    if (ok) s_max_brightness = max_level;",
         "    if (ok) { }"),
        ("Application/Src/Factory/app_factory_cfg.c",
         "FC2 编码落盘失败仍更新 RAM",
         "    const bool ok = app_flash_cfg_update_factory_cfg(&rec);\n    if (ok) {\n        memcpy(s_program_code, code, APP_FACTORY_CODE_LEN);",
         "    const bool ok = app_flash_cfg_update_factory_cfg(&rec);\n    if (ok || true) {\n        memcpy(s_program_code, code, APP_FACTORY_CODE_LEN);"),
        ("Application/Src/Factory/app_factory_cfg.c",
         "FC3 加载不校验最大亮度范围",
         "    if (app_flash_cfg_get_factory_cfg(&rec) && rec.max_brightness <= 7U &&",
         "    if (app_flash_cfg_get_factory_cfg(&rec) && true &&"),
        ("Application/Src/Factory/app_factory_cfg.c",
         "FC4 加载不校验编码字符范围",
         "        app_factory_cfg_is_valid_program_code(rec.program_code)) {",
         "        true) {"),
        ("Application/Src/Factory/app_factory_cfg.c",
         "FC5 保存上限不拒绝越界值",
         "    if (max_level > 7U) return false;",
         "    if (false) return false;"),
        ("Application/Src/Factory/app_factory_cfg.c",
         "FC6 无效记录不回落默认编码",
         "    memcpy(s_program_code, APP_FACTORY_CODE_DEFAULT, APP_FACTORY_CODE_LEN);\n",
         ""),
        ("Application/Src/Factory/app_factory_cfg.c",
         "FC7 保存编码不拒绝非法字符",
         "    if (!app_factory_cfg_is_valid_program_code(code)) return false;",
         "    if (false) return false;"),
    ],
    "test_fcty_cmd": [
        ("Application/Src/FCTY/app_fcty_factory_cmd.c",
         "T1  0x20 不调用触发服务",
         "    if (svc != NULL && svc->trigger_test != NULL) svc->trigger_test();",
         "    (void)svc;"),
        ("Application/Src/FCTY/app_fcty_factory_cmd.c",
         "T2  0x21 模式上界放宽到 2",
         "        if (mode_word > (uint32_t)APP_FACTORY_BRIGHTNESS_AUTO) {",
         "        if (mode_word > 2U) {"),
        ("Application/Src/FCTY/app_fcty_factory_cmd.c",
         "T3  0x21 固定档位上界放宽到 8",
         "        } else if (mode_word == (uint32_t)APP_FACTORY_BRIGHTNESS_FIXED && level_word > 7U) {",
         "        } else if (mode_word == (uint32_t)APP_FACTORY_BRIGHTNESS_FIXED && level_word > 8U) {"),
        ("Application/Src/FCTY/app_fcty_factory_cmd.c",
         "T4  0x22 上限上界放宽到 8",
         "    if (frame->len != 1U || frame->data_crc[0] > 7U) {",
         "    if (frame->len != 1U || frame->data_crc[0] > 8U) {"),
        ("Application/Src/FCTY/app_fcty_factory_cmd.c",
         "T5  0x23 退出/老化保留位不校验",
         "        } else if (param_word != 0U) {\n            valid = false;",
         "        } else if (false) {\n            valid = false;"),
        ("Application/Src/FCTY/app_fcty_factory_cmd.c",
         "T6  0x24 补位低 16 位不校验",
         "        if ((w2 & 0xFFFFU) != 0U || !_factory_cmd_code_valid(code)) {",
         "        if (!_factory_cmd_code_valid(code)) {"),
        ("Application/Src/FCTY/app_fcty_factory_cmd.c",
         "T7  0x24 字符下界 0x21 放宽到 0x20",
         "        if (ch < 0x21U || ch > 0x7EU) return false;",
         "        if (ch < 0x20U || ch > 0x7EU) return false;"),
        ("Application/Src/FCTY/app_fcty_factory_cmd.c",
         "T8  0x24 首字符解包错位",
         "        code[0] = (char)(w0 >> 24);",
         "        code[0] = (char)(w0 >> 16);"),
        ("Application/Src/FCTY/app_fcty_cmd.c",
         "T9  0x0C 不再被当作保留命令（误走 0x00 查询）",
         "    _fcty_cmd_reserved,        /* 0x0C（原触发 TEST，已迁至 0x20） */",
         "    _fcty_cmd_query,           /* 0x0C 原触发 TEST，已迁至 0x20 */"),
    ],
    "test_fcty_loop": [
        ("Application/Src/FCTY/app_fcty.c",
         "L1  探针 CRC 校验恒通过",
         "    if (crc != ptemp->data_crc[ptemp->len])",
         "    if (false)"),
        ("Application/Src/FCTY/app_fcty.c",
         "L2  任务路由忽略地址字段",
         "        if (dir == 0x4BU && addr == 0U) {",
         "        if (dir == 0x4BU) {"),
        ("Application/Src/FCTY/app_fcty.c",
         "L3  内部 0x4C 不再限定 RS485 来源",
         "            if (msg->ccb == app_rs485_ccb())",
         "            if (true)"),
        ("Application/Src/FCTY/app_fcty.c",
         "L4  工厂命令不再标记为控制类命令",
         "    return (fn >= FCTY_FN_FACTORY_MIN && fn <= FCTY_FN_FACTORY_MAX);",
         "    return false;"),
        ("Application/Src/FCTY/app_fcty_cmd.c",
         "L5  应答不回带请求 seq",
         "    reply->seq              = seq;",
         "    reply->seq              = 0U;"),
        ("Application/Src/FCTY/app_fcty_cmd.c",
         "L6  应答 CRC 写 0",
         "    reply->data_crc[len] =\n"
         "        pl_crc32_calc(pl_crc_get_handle(), (uint8_t *)reply,\n"
         "                      sizeof(app_fcty_frame_t) + U8_LEN(len));",
         "    reply->data_crc[len] = 0U;"),
        ("Application/Src/FCTY/app_fcty_cmd.c",
         "L7  IP 应答不再带广播意图",
         "    const bool is_bcast = (rtn_cmd == APP_FCTY_RTN_CMD_01 || rtn_cmd == APP_FCTY_RTN_CMD_02);",
         "    const bool is_bcast = false;"),
    ],
    "test_factory_test": [
        ("Application/Src/Factory/app_factory_test.c",
         "FT1 颜色校验忽略模组颜色能力",
         "        if (!dev_display_supports_color(dev_display_get(), (dev_display_color_t)param))",
         "        if (false)"),
        ("Application/Src/Factory/app_factory_test.c",
         "FT2 模式上界放宽到 3",
         "    if (mode > (uint8_t)APP_FACTORY_TEST_AGING) return APP_FACTORY_STATUS_INVALID;",
         "    if (mode > 3U) return APP_FACTORY_STATUS_INVALID;"),
        ("Application/Src/Factory/app_factory_test.c",
         "FT3 退出/老化保留位不校验",
         "    return (param == 0U) ? APP_FACTORY_STATUS_OK : APP_FACTORY_STATUS_INVALID;",
         "    return APP_FACTORY_STATUS_OK;"),
        ("Application/Src/Factory/app_factory_test.c",
         "FT4 重复模式请求不返回 BUSY",
         "    if (s_mode_req_pending) return APP_FACTORY_STATUS_BUSY;",
         "    if (false) return APP_FACTORY_STATUS_BUSY;"),
        ("Application/Src/Factory/app_factory_test.c",
         "FT5 投递请求不置 pending",
         "    s_mode_req_pending = true;\n    return APP_FACTORY_STATUS_OK;",
         "    s_mode_req_pending = false;\n    return APP_FACTORY_STATUS_OK;"),
        ("Application/Src/Factory/app_factory_test.c",
         "FT6 中止请求不置 abort 位",
         "    s_factory_abort_req = true;\n}\n\n/** @brief 远程注入一次 TEST 事件",
         "    s_factory_abort_req = false;\n}\n\n/** @brief 远程注入一次 TEST 事件"),
        ("Application/Src/Factory/app_factory_test.c",
         "FT7 收尾不清颜色覆盖",
         "    app_screen_set_color_override(0xFF);        /* 幂等：正常路径此处已复位过 */",
         "    (void)0;"),
        ("Application/Src/Factory/app_factory_test.c",
         "FT8 老化字号门禁恒通过",
         "        if (s_aging_sizes[st->size_idx] <= rows && s_aging_sizes[st->size_idx] <= cols)",
         "        if (true)"),
        ("Application/Src/Factory/app_factory_test.c",
         "FT9 程序码显示长度只取 1",
         "            .len       = APP_FACTORY_CODE_LEN,\n            .font_size = APP_FONT_SIZE_16,",
         "            .len       = 1,\n            .font_size = APP_FONT_SIZE_16,"),
        ("Application/Src/Factory/app_factory_test.c",
         "FT10 接收监听不再转发中止请求",
         "    (void)cmd;\n    app_factory_mode_interrupt();",
         "    (void)cmd;"),
    ],
    "test_rls": [
        ("Application/Src/RLS/app_rls_cmd.c",
         "R1  颜色越界守卫放宽到 8", "    if (v > (uint8_t)DEV_DISPLAY_COLOR_WHITE) return false;",
         "    if (v > 8U) return false;"),
        ("Application/Src/RLS/app_rls_cmd.c",
         "R2  位图长度门禁恒真", "    if (have >= need) return true;",
         "    if (have >= 0U) return true;"),
        ("Application/Src/RLS/app_rls_cmd.c",
         "R3  亮度上界钳制改成归零", "    if (level > 31U) level = 31U;",
         "    if (level > 31U) level = 0U;"),
        ("Application/Src/RLS/app_rls_cmd.c",
         "R4  SV 也回显", "        case APP_RLS_CMD_TYPE_DISPLAY_SAVE: return false;",
         "        case APP_RLS_CMD_TYPE_DISPLAY_SAVE: return true;"),
        ("Application/Src/RLS/app_rls.c",
         "R5  分派表 SV/DS 顺序互换",
         "    APP_RLS_CMD_TYPE_DISPLAY_SAVE,\n    APP_RLS_CMD_TYPE_DISPLAY_PIC,",
         "    APP_RLS_CMD_TYPE_DISPLAY_PIC,\n    APP_RLS_CMD_TYPE_DISPLAY_SAVE,"),
        ("Application/Src/RLS/app_rls_cmd.c",
         "R6  SV 图片编号边界放宽",
         "    if (display_ctx->pic_num >= RLS_PIC_SLOT_COUNT) {\n        printf(\"[rls] 图片编号 %u 超出槽数 %u，整帧丢弃",
         "    if (display_ctx->pic_num > RLS_PIC_SLOT_COUNT) {\n        printf(\"[rls] 图片编号 %u 超出槽数 %u，整帧丢弃"),
        ("Application/Src/RLS/app_rls_cmd.c",
         "R7  DS 短帧守卫失效",
         "    if (data_len < need) {\n        printf(\"[rls] 显示已存储图片帧长度",
         "    if (data_len < 1U) {\n        printf(\"[rls] 显示已存储图片帧长度"),
        ("Application/Src/RLS/app_rls_cmd.c",
         "R8  开关 0x30/0x31 接反",
         "        case 0x31: app_screen_oe_enable(); break;  /* '1' 打开显示 */\n        case 0x30: app_screen_oe_disable(); break; /* '0' 关闭显示 */",
         "        case 0x31: app_screen_oe_disable(); break;\n        case 0x30: app_screen_oe_enable(); break;"),
        ("Application/Src/RLS/app_rls_cmd.c",
         "R9  修改 IP 不再沿用记录端口", "    if (app_flash_cfg_get_net_cfg(&rec)) port = rec.port;",
         "    if (false && app_flash_cfg_get_net_cfg(&rec)) port = rec.port;"),
        ("Application/Src/RLS/app_rls_cmd.c",
         "R10 搜索应答 BCC 只算数据域", "    frame[18] = bcc_calc(frame, 18U);",
         "    frame[18] = bcc_calc(frame, 12U);"),
        # 期望值若也调 bcc_calc（自证），这条**必然存活**：算法错了两边一起错。
        ("Kernel/Src/bcc_utils.c",
         "R11 BCC 初值非 0", "    uint8_t bcc = 0;", "    uint8_t bcc = 1;"),
    ],
    # GZZH（贵州地标）—— 断言见 test/protocol/test_gzzh.c（命令层）与
    # test/dispatch/test_probes.c（帧探测）。线上字段语义没有抓包可对照，
    # 这批变异体钉的正是"错一位就换一种现场表现"的那些点。
    "test_gzzh": [
        ("Application/Src/GZZH/app_gzzh_cmd.c",
         "G1  RGB 颜色优先级接错（红落到绿）",
         "    if (rgb[0]) return DEV_DISPLAY_COLOR_RED;",
         "    if (rgb[0]) return DEV_DISPLAY_COLOR_GREEN;"),
        ("Application/Src/GZZH/app_gzzh_cmd.c",
         "G2  \"顺手修好\"参考实现的字体名倒置（宋体→宋体）",
         "    if (0 == memcmp(name, s_gzzh_font_song, sizeof(s_gzzh_font_song))) return APP_FONT_TYPE_HT;",
         "    if (0 == memcmp(name, s_gzzh_font_song, sizeof(s_gzzh_font_song))) return APP_FONT_TYPE_ST;"),
        ("Application/Src/GZZH/app_gzzh_cmd.c",
         "G3  字号码 16 映射成 24",
         "        case 16: return APP_FONT_SIZE_16;",
         "        case 16: return APP_FONT_SIZE_24;"),
        ("Application/Src/GZZH/app_gzzh_cmd.c",
         "G4  0x10 应答少发 1 字节",
         "    if (app_ccb_send(ccb, s_gzzh_no_fault, (uint16_t)sizeof(s_gzzh_no_fault)) < 0)",
         "    if (app_ccb_send(ccb, s_gzzh_no_fault, (uint16_t)sizeof(s_gzzh_no_fault) - 1U) < 0)"),
        ("Application/Src/GZZH/app_gzzh_cmd.c",
         "G5  文字载荷门禁放宽（允许零文本）",
         "    if (payload_len <= sizeof(app_gzzh_text_t)) {",
         "    if (payload_len < sizeof(app_gzzh_text_t)) {"),
        ("Application/Src/GZZH/app_gzzh_cmd.c",
         "G6  坐标门禁从 >= 放宽到 >",
         "    if ((x >= rows) || (y >= cols)) {",
         "    if ((x > rows) || (y >= cols)) {"),
        ("Application/Src/GZZH/app_gzzh_cmd.c",
         "G7  端口按小端拼（该字段是大端）",
         "    const uint32_t port = ((uint32_t)net_cfg->port[0] << 8) | (uint32_t)net_cfg->port[1];",
         "    const uint32_t port = ((uint32_t)net_cfg->port[1] << 8) | (uint32_t)net_cfg->port[0];"),
        ("Application/Src/GZZH/app_gzzh_cmd.c",
         "G8  应答长度域写成载荷长度（少 17）",
         "    reply->length[0] = (uint8_t)(GZZH_REPORT_IP_BYTES & 0xFFU);\n"
         "    reply->length[1] = (uint8_t)((GZZH_REPORT_IP_BYTES >> 8) & 0xFFU);",
         "    reply->length[0] = (uint8_t)(sizeof(app_gzzh_net_cfg_t) & 0xFFU);\n"
         "    reply->length[1] = 0;"),
        ("Application/Src/GZZH/app_gzzh_cmd.c",
         "G9  纯黑也落盘（清屏归档）",
         "    _gzzh_fill_screen(color, (color != DEV_DISPLAY_COLOR_BLACK));",
         "    _gzzh_fill_screen(color, true);"),
    ],
    # P25RLS（P25 可变信息板）命令层 —— 断言见 test/protocol/test_p25rls.c。
    # 这批变异体钉的是"线上字节对、行为不对"的那几个点：命令字字节序、亮度映射、
    # 颜色码、应答帧长度域/BCC、以及"改 IP 时端口沿用记录"这条会让设备失联的约定。
    "test_p25rls": [
        ("Application/Src/P25RLS/app_p25rls.c",
         "V1  命字按大端拼（一条命令都不响应）",
         "    const uint16_t wire = (uint16_t)((uint16_t)p25_frame->cmd[0] |\n"
         "                                     ((uint16_t)p25_frame->cmd[1] << 8));",
         "    const uint16_t wire = (uint16_t)(((uint16_t)p25_frame->cmd[0] << 8) |\n"
         "                                     (uint16_t)p25_frame->cmd[1]);"),
        ("Application/Src/P25RLS/app_p25rls_cmd.c",
         "V2  亮度不再抬到最暗 1（0 落到硬件全灭）",
         "    const uint8_t hw = (uint8_t)(1U + (uint16_t)((uint16_t)level * 6U + 15U) / 31U);",
         "    const uint8_t hw = (uint8_t)((uint16_t)((uint16_t)level * 6U + 15U) / 31U);"),
        ("Application/Src/P25RLS/app_p25rls_cmd.c",
         "V3  亮度越界不夹（40 落到 9 级）",
         "    if (level > 31U) level = 31U;",
         "    if (false) level = 31U;"),
        ("Application/Src/P25RLS/app_p25rls_cmd.c",
         "V4  颜色码 1/2 互换（红绿颠倒）",
         "        case 1: *out = DEV_DISPLAY_COLOR_RED; return true;",
         "        case 1: *out = DEV_DISPLAY_COLOR_GREEN; return true;"),
        ("Application/Src/P25RLS/app_p25rls_cmd.c",
         "V5  点阵大小 1 档落到 16（不是 24）",
         "        case 1: return APP_FONT_SIZE_24;",
         "        case 1: return APP_FONT_SIZE_16;"),
        ("Application/Src/P25RLS/app_p25rls_cmd.c",
         "V6  SV 载荷门禁放宽（短帧也按 576B 读位图）",
         "    if (payload_len < P25RLS_DISPLAY_PAYLOAD_BYTES) {",
         "    if (payload_len < P25RLS_DISPLAY_PAYLOAD_BYTES - 100U) {"),
        ("Application/Src/P25RLS/app_p25rls_cmd.c",
         "V7  图片编号边界 >= 放宽到 >（槽号越界）",
         "    if (ctx->pic_num >= P25RLS_PIC_SLOT_COUNT) {",
         "    if (ctx->pic_num > P25RLS_PIC_SLOT_COUNT) {"),
        ("Application/Src/P25RLS/app_p25rls_cmd.c",
         "V8  先显示后存（存失败会留下错误画面）",
         "    (void)p25rls_pic_save(ctx->pic_num, ctx->bitmap);\n"
         "    p25rls_pic_show(ctx->pic_num);",
         "    p25rls_pic_show(ctx->pic_num);\n"
         "    (void)p25rls_pic_save(ctx->pic_num, ctx->bitmap);"),
        ("Application/Src/P25RLS/app_p25rls_cmd.c",
         "V9  改 IP 不沿用记录端口（重启后失联）",
         "    if (app_flash_cfg_get_net_cfg(&rec)) port = rec.port;",
         "    if (false) port = rec.port;"),
        ("Application/Src/P25RLS/app_p25rls_cmd.c",
         "V10 应答长度域写成数据段长度（少 9）",
         "    frame[3] = (uint8_t)P25RLS_REPORT_IP_BYTES; /* 21：高字节恒 0，线上是高字节在前 */",
         "    frame[3] = (uint8_t)P25RLS_NET_CFG_BYTES;"),
        ("Application/Src/P25RLS/app_p25rls_cmd.c",
         "V11 应答 BCC 只覆盖帧头 6 字节",
         "    frame[18] = bcc_calc(frame, 18U); /* 帧头 → 数据域末尾，不含 BCC 自身 */",
         "    frame[18] = bcc_calc(frame, 6U);"),
        ("Application/Src/P25RLS/app_p25rls_cmd.c",
         "V12 文字固定字型改成黑体",
         "        .font_type = APP_FONT_TYPE_ST, /* 协议无字型字段，固定宋体 */",
         "        .font_type = APP_FONT_TYPE_HT, /* 协议无字型字段，固定宋体 */"),
    ],
    # P25RLS 图片槽 —— 断言见 test/protocol/test_p25rls_pic.c（两平面 → 三色掩码、
    # 记录加载/落盘、上电重放）。槽布局与掩码是"抓包看不出错"的两处：字节全对，
    # 但颜色错、上电花屏。
    "test_p25rls_pic": [
        ("Application/Src/P25RLS/app_p25rls_pic.c",
         "W1  红遍不剔除绿（黄被红盖掉一半）",
         "            s_mask[i] = (pass == 0U) ? (uint8_t)(r & (uint8_t)~g)",
         "            s_mask[i] = (pass == 0U) ? (uint8_t)(r)"),
        ("Application/Src/P25RLS/app_p25rls_pic.c",
         "W2  黄遍写成并集（红绿都当黄）",
         "                                       : (uint8_t)(r & g);",
         "                                       : (uint8_t)(r | g);"),
        ("Application/Src/P25RLS/app_p25rls_pic.c",
         "W3  存图不记最后显示槽（上电不重放）",
         "    memcpy(s_rec.slot[slot].bitmap, bitmap, P25RLS_BITMAP_BYTES);\n"
         "    s_rec.valid_mask |= (uint8_t)(1U << slot);\n"
         "    s_rec.last_shown = slot;",
         "    memcpy(s_rec.slot[slot].bitmap, bitmap, P25RLS_BITMAP_BYTES);\n"
         "    s_rec.valid_mask |= (uint8_t)(1U << slot);"),
        ("Application/Src/P25RLS/app_p25rls_pic.c",
         "W4  加载不校验长度（半截记录也收）",
         "    if (st != DEV_CFG_RECORD_STATE_OK || len != sizeof(s_rec)) {",
         "    if (st != DEV_CFG_RECORD_STATE_OK) {"),
        ("Application/Src/P25RLS/app_p25rls_pic.c",
         "W5  坏记录不清零（显示 Flash 垃圾）",
         "        memset(&s_rec, 0, sizeof(s_rec));",
         "        /* 变异：不清零 */"),
        ("Application/Src/P25RLS/app_p25rls_pic.c",
         "W6  重放不看有效位（把未写过的槽画成黑屏）",
         "    if (0U == (s_rec.valid_mask & (uint8_t)(1U << s_rec.last_shown))) return false;",
         "    if (false) return false;"),
        ("Application/Src/P25RLS/app_p25rls_pic.c",
         "W7  位序按 MSB 解（实测上位机是 LSB-first）",
         "            const uint8_t r = _p25rls_bit_reverse(red[i]);\n"
         "            const uint8_t g = _p25rls_bit_reverse(green[i]);",
         "            const uint8_t r = (red[i]);\n"
         "            const uint8_t g = (green[i]);"),
    ],
    # 协议探针（帧的**结构**判定）—— 断言见 test/dispatch/test_probes.c。
    # 这里只登记 GZZH 的：其余协议的探针变异体在各自命令层套件里没有落点。
    "test_probes": [
        ("Application/Src/GZZH/app_gzzh.c",
         "Q1  探针长度上限放宽 1 字节",
         "    if ((total < GZZH_FRAME_MIN_BYTES) || (total > GZZH_FRAME_MAX_BYTES))",
         "    if ((total < GZZH_FRAME_MIN_BYTES) || (total > GZZH_FRAME_MAX_BYTES + 1U))"),
        ("Application/Src/GZZH/app_gzzh.c",
         "Q2  结束符不校验",
         "    if (GZZH_TAIL_BYTE != tail) return APP_PCB_PROBE_STATE_FAKE;",
         "    if (false) return APP_PCB_PROBE_STATE_FAKE;"),
        ("Application/Src/GZZH/app_gzzh.c",
         "Q3  长度下界不判",
         "    if ((total < GZZH_FRAME_MIN_BYTES) || (total > GZZH_FRAME_MAX_BYTES))",
         "    if (total > GZZH_FRAME_MAX_BYTES)"),
    ],
    # 硬件 CRC 封装 —— 断言见 test/kernel/test_crc.c（链接生产 pl_crc.c，不是桩）。
    # 三条都针对"分块累加"这条路径：截断、末块不补零、空输入不复位，是历史上
    # 真实出现过的三类缺陷（前两类曾让 >256B 的非对齐输入静默少算）。
    "test_crc": [
        ("Platform/Src/pl_crc.c",
         "C1  非对齐只算首块（256B 截断回归）",
         "    while (len) {",
         "    while (len && !started) {"),
        ("Platform/Src/pl_crc.c",
         "C2  末块不补零（尾巴带垃圾）",
         "        memset(buf, 0, sizeof(buf)); /* 末块的尾巴靠这一步补零 */",
         "        /* 变异：不补零 */"),
        ("Platform/Src/pl_crc.c",
         "C3  空输入不复位到初值",
         "    if (!started) return HAL_CRC_Calculate(&hcrc, buf, 0);",
         "    if (!started) return hcrc.Instance->DR;"),
    ],
    # RLS 图片槽 —— 断言见 test/protocol/test_rls_pic.c（记录加载/落盘 + 显示门禁 +
    # 干接点映射）。槽布局是持久化契约，加载分支写错的表现是"上电花屏"。
    "test_rls_pic": [
        ("Application/Src/RLS/app_rls_pic.c",
         "P1  存图不置有效位（DS 显示不出来）",
         "s_rec.valid_mask |= (uint8_t)(1U << slot);",
         "s_rec.valid_mask &= (uint8_t)~(1U << slot);"),
        ("Application/Src/RLS/app_rls_pic.c",
         "P2  槽号边界放宽到 >（越界写）",
         "if (slot >= RLS_PIC_SLOT_COUNT || bitmap == nullptr) return false;",
         "if (slot > RLS_PIC_SLOT_COUNT || bitmap == nullptr) return false;"),
        ("Application/Src/RLS/app_rls_pic.c",
         "P3  加载不校验长度（半截记录也收）",
         "if (st != DEV_CFG_RECORD_STATE_OK || len != sizeof(s_rec)) {",
         "if (st != DEV_CFG_RECORD_STATE_OK) {"),
        ("Application/Src/RLS/app_rls_pic.c",
         "P4  坏记录不清零（显示 Flash 垃圾）",
         "        memset(&s_rec, 0, sizeof(s_rec));",
         "        /* 变异：不清零 */"),
        ("Application/Src/RLS/app_rls_pic.c",
         "P5  几何门禁恒真（按错误 stride 读 512B）",
         "const bool     geom_ok = (need == RLS_PIC_BITMAP_BYTES);",
         "const bool     geom_ok = true;"),
        ("Application/Src/RLS/app_rls_pic.c",
         "P6  不查有效位（未写槽也画）",
         "slot < RLS_PIC_SLOT_COUNT && (s_rec.valid_mask & (uint8_t)(1U << slot)) && geom_ok;",
         "slot < RLS_PIC_SLOT_COUNT && geom_ok;"),
        ("Application/Src/RLS/app_rls_pic.c",
         "P7  SV 显示不请求持久化",
         "            .persist = true,",
         "            .persist = false,"),
    ],
    # TCP 服务器通道 —— 断言见 test/channel/test_tcp_server.c。真 LwIP 头 + 脚本化
    # netconn；每条都对应一次现场故障（死等 sem / DOWN 还写 / 死连接不回收）。
    "test_tcp_server": [
        ("Application/Src/Channel/app_tcp_server.c",
         "T1  conn 早退不放信号量（监听口死掉）",
         "        if (srv != nullptr && srv->disconnect_sem != nullptr)\n            osSemaphoreRelease(srv->disconnect_sem);\n        osThreadExit();",
         "        if (false && srv != nullptr && srv->disconnect_sem != nullptr)\n            osSemaphoreRelease(srv->disconnect_sem);\n        osThreadExit();"),
        ("Application/Src/Channel/app_tcp_server.c",
         "T2  DOWN 状态仍然写 netconn",
         "    if (tcp->base.state != APP_CCB_STATE_UP || tcp->conn == nullptr)\n        return -1;",
         "    if (tcp->conn == nullptr)\n        return -1;"),
        ("Application/Src/Channel/app_tcp_server.c",
         "T3  accept 后不 delete 监听 conn（句柄泄漏）",
         "        err                     = netconn_accept(conn, &newconn);\n        netconn_delete(conn);",
         "        err                     = netconn_accept(conn, &newconn);"),
        ("Application/Src/Channel/app_tcp_server.c",
         "T4  断开后不置 DOWN（send 写已释放的 conn）",
         "    srv->ccb.base.state = APP_CCB_STATE_DOWN;\n    srv->ccb.conn       = nullptr;",
         "    srv->ccb.base.state = APP_CCB_STATE_UP;\n    srv->ccb.conn       = nullptr;"),
        ("Application/Src/Channel/app_tcp_server.c",
         "T5  不开 TCP keepalive（死连接永不回收）",
         "    ip_set_option(conn->pcb.tcp, SOF_KEEPALIVE);",
         "    /* 变异：不开 keepalive */"),
        ("Application/Src/Channel/app_tcp_server.c",
         "T6  一包多段只派发首段",
         "        } while (netbuf_next(buf) >= 0);",
         "        } while (false);"),
        ("Application/Src/Channel/app_tcp_server.c",
         "T7  长度门禁 1 字节段也派发",
         "            if (len > 1)",
         "            if (len > 0)"),
        ("Application/Src/Channel/app_tcp_server.c",
         "T8  重复 start 不再返回旧句柄（重复起任务）",
         "    if (srv->started)\n        return srv->task_handle;",
         "    if (false)\n        return srv->task_handle;"),
    ],
    # TCP 客户端通道 —— 断言见 test/channel/test_tcp_client.c。串口现场最常见的
    # 症状是"永远连不上/重连风暴"，对应非阻塞 connect、超时预算与断线信号量。
    "test_tcp_client": [
        ("Application/Src/Channel/app_tcp_client.c",
         "C1  connect 不再置非阻塞（无服务器时永久阻塞）",
         "        netconn_set_nonblocking(conn, 1);",
         "        netconn_set_nonblocking(conn, 0);"),
        ("Application/Src/Channel/app_tcp_client.c",
         "C2  建连后不恢复阻塞（recv 立刻失败）",
         "                netconn_set_nonblocking(conn, 0); /* 连接已建立，恢复阻塞模式供 recv 使用 */",
         "                netconn_set_nonblocking(conn, 1);"),
        ("Application/Src/Channel/app_tcp_client.c",
         "C3  连接超时预算 4s → 40s",
         "            uint32_t deadline = osKernelGetTickCount() + 4000;",
         "            uint32_t deadline = osKernelGetTickCount() + 40000;"),
        ("Application/Src/Channel/app_tcp_client.c",
         "C4  连接失败不 delete（netconn 泄漏）",
         "        /* 连接失败或超时：删除 netconn 后重试 */\n        netconn_delete(conn);",
         "        /* 变异：不 delete */"),
        ("Application/Src/Channel/app_tcp_client.c",
         "C5  conn 断开不放信号量（主任务不再重连）",
         "    tcp->conn       = nullptr;\n    osSemaphoreRelease(s_client_disconnect_sem);",
         "    tcp->conn       = nullptr;"),
        ("Application/Src/Channel/app_tcp_client.c",
         "C6  不开 keepalive（死连接不回收）",
         "    ip_set_option(conn->pcb.tcp, SOF_KEEPALIVE);",
         "    /* 变异：不开 keepalive */"),
        ("Application/Src/Channel/app_tcp_client.c",
         "C7  改远端地址不打断当前连接",
         "    if (s_client_disconnect_sem != nullptr)\n        osSemaphoreRelease(s_client_disconnect_sem);",
         "    if (false && s_client_disconnect_sem != nullptr)\n        osSemaphoreRelease(s_client_disconnect_sem);"),
    ],
    # UDP 通道 —— 断言见 test/channel/test_udp.c。广播标志/回包目标/来源记录
    # 任何一条错，现场都是"搜不到设备"或"应答发丢"。
    "test_udp": [
        ("Application/Src/Channel/app_udp.c",
         "U1  广播不置 SOF_BROADCAST",
         "    if (conn == NULL) return;\n\n    ip_set_option(conn->pcb.udp, SOF_BROADCAST);",
         "    if (conn == NULL) return;"),
        ("Application/Src/Channel/app_udp.c",
         "U2  广播目的地址改成 127.0.0.1",
         "    IP4_ADDR(&bc_addr, 255, 255, 255, 255);",
         "    IP4_ADDR(&bc_addr, 127, 0, 0, 1);"),
        ("Application/Src/Channel/app_udp.c",
         "U3  DOWN 状态仍然发送",
         "    if (udp->base.state != APP_CCB_STATE_UP || udp->conn == nullptr)\n        return -1;",
         "    if (udp->conn == nullptr)\n        return -1;"),
        ("Application/Src/Channel/app_udp.c",
         "U4  忽略 dst->broadcast（广播回包发到来源）",
         "    if (dst != nullptr && dst->broadcast)",
         "    if (false)"),
        ("Application/Src/Channel/app_udp.c",
         "U5  发送失败也累加 tx 计数",
         "    if (err == ERR_OK) s_tx_count++;",
         "    s_tx_count++;"),
        ("Application/Src/Channel/app_udp.c",
         "U6  收包不记来源端口",
         "                udp->src_port         = netbuf_fromport(buf);",
         "                /* 变异：不记来源端口 */"),
        ("Application/Src/Channel/app_udp.c",
         "U7  0 字节段也派发",
         "            if (len > 0) {",
         "            if (len >= 0) {"),
        ("Application/Src/Channel/app_udp.c",
         "U8  断开不放信号量",
         "    udp->conn       = nullptr;\n    osSemaphoreRelease(s_udp_disconnect_sem);",
         "    udp->conn       = nullptr;"),
        ("Application/Src/Channel/app_udp.c",
         "U9  bind 监听端口传 0",
         "        err_t err = netconn_bind(conn, IP_ADDR_ANY, s_udp_port);",
         "        err_t err = netconn_bind(conn, IP_ADDR_ANY, 0);"),
        ("Application/Src/Channel/app_udp.c",
         "U11 netconn 只建一次（delete 后跨轮复用 → UAF 回归）",
         "        struct netconn *conn = netconn_new(NETCONN_UDP);\n        if (conn == NULL) {",
         "        static struct netconn *conn;\n        static bool once;\n        if (!once) { conn = netconn_new(NETCONN_UDP); once = true; }\n        if (conn == NULL) {"),
        ("Application/Src/Channel/app_udp.c",
         "U12 new 失败直接退出任务（再没人重连）",
         "            /* 瞬时内存不足：退避后重试。**不能退出任务** —— 退出就再没人重连。 */\n            osDelay(2000);\n            continue;",
         "            osThreadExit();\n            return;"),
        ("Application/Src/Channel/app_udp.c",
         "U10 断开后不歇 2s 直接重试",
         "        netconn_delete(conn);\n        osDelay(2000);",
         "        netconn_delete(conn);\n        osDelay(0);"),
    ],
    # MQTT 通道 —— 断言见 test/channel/test_mqtt.c。每条对应一次现场故障：
    # 不重连 / 空密码 ERR_VAL / 分片截断 / 重连不重订。
    "test_mqtt": [
        ("Application/Src/Channel/app_mqtt.c",
         "M1  DOWN 状态仍然发送",
         "    if (mqtt->base.state != APP_CCB_STATE_UP) return -1;",
         "    if (false) return -1;"),
        ("Application/Src/Channel/app_mqtt.c",
         "M2  主题用 strcpy（broker 决定长度 → 溢出）",
         "    strncpy(g_mqtt_ccb.topic, topic, sizeof(g_mqtt_ccb.topic) - 1);",
         "    strcpy(g_mqtt_ccb.topic, topic);"),
        ("Application/Src/Channel/app_mqtt.c",
         "M3  分片长度按最后一片算（整条被截断）",
         "        uint16_t total = ctx->payload_offset;",
         "        uint16_t total = len;"),
        ("Application/Src/Channel/app_mqtt.c",
         "M4  新消息不复位 payload 偏移（两条消息粘连）",
         "    g_mqtt_ccb.ctx.payload_offset = 0;",
         "    /* 变异：不复位 */"),
        ("Application/Src/Channel/app_mqtt.c",
         "M5  同步 connect 失败不放信号量（永不重连）",
         "        g_mqtt_ccb.state = APP_MQTT_STATE_DISCONNECTED;\n        osSemaphoreRelease(ctx->connect_sem);",
         "        g_mqtt_ccb.state = APP_MQTT_STATE_DISCONNECTED;"),
        ("Application/Src/Channel/app_mqtt.c",
         "M6  空密码传空串（lwIP 返回 ERR_VAL）",
         "    mqtt_client_info.client_pass = ctx->client_pass[0] != '\\0' ? ctx->client_pass : nullptr;",
         "    mqtt_client_info.client_pass = ctx->client_pass;"),
        ("Application/Src/Channel/app_mqtt.c",
         "M7  CONNACK 状态映射对调",
         "    if (status == MQTT_CONNECT_ACCEPTED)\n        g_mqtt_ccb.state = APP_MQTT_STATE_CONNECTED;\n    else\n        g_mqtt_ccb.state = APP_MQTT_STATE_DISCONNECTED;",
         "    if (status == MQTT_CONNECT_ACCEPTED)\n        g_mqtt_ccb.state = APP_MQTT_STATE_DISCONNECTED;\n    else\n        g_mqtt_ccb.state = APP_MQTT_STATE_CONNECTED;"),
        ("Application/Src/Channel/app_mqtt.c",
         "M8  非 LAST 分片也派发（帧被切碎）",
         "    if (flags & MQTT_DATA_FLAG_LAST) {",
         "    if (true) {"),
        ("Application/Src/Channel/app_mqtt.c",
         "M9  连接建立后通道不置 UP（协议看不到可用）",
         "    g_mqtt_ccb.base.state = APP_CCB_STATE_UP;",
         "    g_mqtt_ccb.base.state = APP_CCB_STATE_DOWN;"),
        ("Application/Src/Channel/app_mqtt.c",
         "M10 订阅表满 16 时仍接受（越界写）",
         "    if (s_sub_cnt + count > MQTT_SUB_MAX) return -1;",
         "    if (s_sub_cnt + count >= MQTT_SUB_MAX) return -1;"),
    ],
    # 显示设备基类 —— 断言见 test/display/test_display_base.c。越过界写缓冲、
    # 行间 prepare（撕裂）、PWM 占空比错，都是"只有上机才看见"的缺陷。
    "test_display_base": [
        ("Device/Display/dev_display.c",
         "B2  位图不裁剪（越界写像素缓冲）",
         "    if ((uint32_t)x + w > dev->screen_rows) w = (uint16_t)(dev->screen_rows - x);\n    if ((uint32_t)y + h > dev->screen_cols) h = (uint16_t)(dev->screen_cols - y);\n    if (w == 0 || h == 0) return;\n\n    for (uint16_t row = 0; row < h; row++) {\n        for (uint16_t col = 0; col < w; col++) {",
         "    if (w == 0 || h == 0) return;\n\n    for (uint16_t row = 0; row < h; row++) {\n        for (uint16_t col = 0; col < w; col++) {"),
        ("Device/Display/dev_display.c",
         "B3  frame_end 无条件置脏（白跑 prepare）",
         "    if (dev->frame_touched) {",
         "    if (true) {"),
        ("Device/Display/dev_display.c",
         "B4  frame_begin 不压制脏标记",
         "    dev->dirty_hold    = true;",
         "    dev->dirty_hold    = false;"),
        ("Device/Display/dev_display.c",
         "B5  set_pixel 漏判 y 越界（越界写）",
         "    if (!dev || x >= dev->screen_rows || y >= dev->screen_cols) return;",
         "    if (!dev || x >= dev->screen_rows) return;"),
        ("Device/Display/dev_display.c",
         "B6  行间也 prepare（一帧撕裂）",
         "        if (dev->dirty && s_scan_line == 0) {",
         "        if (dev->dirty) {"),
        ("Device/Display/dev_display.c",
         "B7  prepare 后不清脏（每拍都重算）",
         "            dev->dirty = false;",
         "            /* 变异：不清脏 */"),
        ("Device/Display/dev_display.c",
         "B8  超期阈值 4ms 放宽到 40ms",
         "                if (gap > 4U) s_scan_overruns++;",
         "                if (gap > 40U) s_scan_overruns++;"),
        ("Device/Display/dev_display.c",
         "B9  PWM 占空比边界 >= 改 >",
         "    pl_hub75_oe_set(s_pwm_cnt >= dev->light_level);",
         "    pl_hub75_oe_set(s_pwm_cnt > dev->light_level);"),
        ("Device/Display/dev_display.c",
         "B10 颜色掩码 0 不再视为全彩",
         "    return (dev->supported_color_mask == 0U) ? DEV_DISPLAY_COLOR_ALL\n                                             : dev->supported_color_mask;",
         "    return dev->supported_color_mask;"),
    ],
    # P15 64×8 静态扫描映射 —— 断言见 test/display/test_p15_mapping.c。
    # 字节序/位序/通道表都是"屏上哪一位对应哪个像素"，写反了不上机看不出来；
    # 每条都拿老 lamp_scan 的参照位流（oracle）逐位对拍。
    "test_p15_mapping": [
        ("boards/5006048/Device/Src/dev_p15_64x8_1000001090.c",
         "P1  字节发送序 47→0 改回 0→47",
         "const uint8_t i = (uint8_t)((P15_BYTES_PER_CHANNEL - 1U) - step / 8U);",
         "const uint8_t i = (uint8_t)(step / 8U);"),
        ("boards/5006048/Device/Src/dev_p15_64x8_1000001090.c",
         "P2  行 1 的位序不再反序",
         "const uint8_t xb = (row == 0U) ? j : (uint8_t)(7U - j);",
         "const uint8_t xb = j;"),
        ("boards/5006048/Device/Src/dev_p15_64x8_1000001090.c",
         "P3  左半屏字节列改成正序",
         "const uint16_t xi_left  = (uint16_t)(((7U - grp) * 8U) + xb);",
         "const uint16_t xi_left  = (uint16_t)((grp * 8U) + xb);"),
        ("boards/5006048/Device/Src/dev_p15_64x8_1000001090.c",
         "P4  颜色位 R/G 互换",
         "const uint8_t cbit = (uint8_t)(sub >> 1U);",
         "const uint8_t cbit = (uint8_t)((sub >> 1U) ^ 1U);"),
        ("boards/5006048/Device/Src/dev_p15_64x8_1000001090.c",
         "P5  一帧少发一步（383 而非 384）",
         "for (uint16_t step = 0; step < P15_TIMING_STEPS; step++) {\n        for (uint8_t i = 0; i < P15_USED_PORT_COUNT; i++) {",
         "for (uint16_t step = 0; step < P15_TIMING_STEPS - 1U; step++) {\n        for (uint8_t i = 0; i < P15_USED_PORT_COUNT; i++) {"),
        ("boards/5006048/Device/Src/dev_p15_64x8_1000001090.c",
         "P6  通道表右半屏前两路对调",
         "    {PF_IDX, LED_CH9_Pin},\n    {PF_IDX, LED_CH8_Pin},",
         "    {PF_IDX, LED_CH8_Pin},\n    {PF_IDX, LED_CH9_Pin},"),
        ("boards/5006048/Device/Src/dev_p15_64x8_1000001090.c",
         "P7  右半屏误用左半屏的字节列方向",
         "e->half     = (ch >= P15_CHANNELS_PER_HALF) ? 1U : 0U;",
         "e->half     = 0U;"),
    ],
    "test_cdstd": [
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D1  字号表 0x31 档 24→32",
         "static const app_font_size_t s_size_map[] = {APP_FONT_SIZE_16, APP_FONT_SIZE_24, APP_FONT_SIZE_32, APP_FONT_SIZE_48};",
         "static const app_font_size_t s_size_map[] = {APP_FONT_SIZE_16, APP_FONT_SIZE_32, APP_FONT_SIZE_32, APP_FONT_SIZE_48};"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D2  字型表首项 黑体→宋体",
         "static const app_font_type_t s_type_map[] = {APP_FONT_TYPE_HT, APP_FONT_TYPE_FS, APP_FONT_TYPE_KT, APP_FONT_TYPE_ST};",
         "static const app_font_type_t s_type_map[] = {APP_FONT_TYPE_ST, APP_FONT_TYPE_FS, APP_FONT_TYPE_KT, APP_FONT_TYPE_ST};"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D3  颜色判未转换表达式（低位漏放行）",
         "        dev_display_color_t color = (dev_display_color_t)(ctx->color - 0x30);\n"
         "        if (color > DEV_DISPLAY_COLOR_WHITE) {",
         "        dev_display_color_t color = (dev_display_color_t)(ctx->color - 0x30);\n"
         "        if (ctx->color - 0x30 > DEV_DISPLAY_COLOR_WHITE) {"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D4  区域宽回满屏（w 不减 x）",
         "            .w     = (uint16_t)(w - x),", "            .w     = w,"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D5  A1 长度守卫去掉",
         "        if (data_len <= sizeof(app_cdstd_text_display_t)) { /* 文字数据至少 1 字节；清屏走 A3 */",
         "        if (0) { /* 文字数据至少 1 字节；清屏走 A3 */"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D6  A3 颜色直传协议原字节",
         "            .color = color,",
         "            .color = (dev_display_color_t)(*(uint8_t *)data),"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D7  A1 文字长度少算 1 字节",
         "            .len       = (uint16_t)(data_len - sizeof(app_cdstd_text_display_t)),",
         "            .len       = (uint16_t)(data_len - sizeof(app_cdstd_text_display_t) - 1),"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D8  A3 置 persist=true",
         "            .color = color,\n        });",
         "            .color = color,\n            .persist = true,\n        });"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D9  A1 长度守卫 <= 改 <（恰好头部漏过）",
         "        if (data_len <= sizeof(app_cdstd_text_display_t)) {",
         "        if (data_len < sizeof(app_cdstd_text_display_t)) {"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D10 A2 范围校验 || 改 &&（等于没校验）",
         "        if ((code < 0x30) || (code > 0x38)) {",
         "        if ((code < 0x30) && (code > 0x38)) {"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D11 A2 自动档判据 > 0x30 改 > 0（0x30 会去关屏）",
         "        if (code > 0x30)", "        if (code > 0)"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D12 A2 档位映射偏一档（-0x30 改 -0x31）",
         "app_light_sensor_set_fixed(code - 0x30);",
         "app_light_sensor_set_fixed(code - 0x31);"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D13 A0 关屏顺带冻结亮度（回到旧口径）",
         "        if ((app_screen_is_oe_enabled()) && (0x30 == code))\n            app_screen_oe_disable();",
         "        if ((app_screen_is_oe_enabled()) && (0x30 == code)) {\n"
         "            app_light_sensor_set_fixed(app_screen_get_brightness());\n"
         "            app_screen_oe_disable();\n        }"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D14 A4 固化漏 persist（重启即丢）",
         "            .persist   = true,", "            .persist   = false,"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D15 A7 上屏判据 1 改 0（上屏被当成全屏/被拒）",
         "        if (1 == ctx->pos) {", "        if (0 == ctx->pos) {"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D16 A7 位图长度守卫去掉（短帧会越界读）",
         "        if (have < need) {", "        if (0) {"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D17 A7 下屏起点不偏移（画到上屏去）",
         "            y = (uint16_t)(app_screen_cols() / 2U);", "            y = 0;"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D18 A7 位图指针偏 1 字节（数据错位）",
         "            .bitmap  = ctx->bitmap,", "            .bitmap  = ctx->bitmap + 1,"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D19 A8 包序号退回错值 0x31（一帧都进不来）",
         "        if (0x01 == ctx->seq) {", "        if (0x31 == ctx->seq) {"),
        ("Application/Src/CDSTD/app_cdstd_cmd.c",
         "D20 A8 长度守卫 <= 化（唯一合法长度被拒）",
         "        if (data_len != sizeof(app_cdstd_release_box_t))",
         "        if (data_len <= sizeof(app_cdstd_release_box_t))"),
    ],
}


def mutant_id(name: str) -> str:
    return name.split()[0]


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(
        prog="mutate.py",
        description="变异测试：往生产源码注入缺陷，看对应套件能否发现（结果仅供参考，存活需人工确认）。",
        epilog="退出码：0 跑完；1 预检失败或 --fail-on-alive 命中；2 用法/编译/基线错误；3 被信号打断。",
    )
    ap.add_argument("--suite", default=DEFAULT_SUITE,
                    help=f"套件名（Makefile 里的 build/<board>/test/<suite>）；已登记：{', '.join(SUITES)}；默认 {DEFAULT_SUITE}")
    ap.add_argument("--board", default=DEFAULT_BOARD,
                    help=f"板名（对应 build/<board>/test/ 与 make BOARD=<board>）；默认 {DEFAULT_BOARD}")
    ap.add_argument("--target", action="append", default=[], metavar="生产.c",
                    help="只跑这些目标文件上的变异体（相对仓库根的路径，可多次；与 --suite 的集合取交集）")
    ap.add_argument("--dry-run", action="store_true",
                    help="校验基线（编译并运行一次，必须绿）+ 检查每个变异体模式能否在当前源码匹配；不施加、不重编")
    ap.add_argument("--check-only", action="store_true",
                    help="只检查变异体模式与目标文件（不编译、不跑基线）；比 --dry-run 更轻，--dry-run 已包含它")
    ap.add_argument("--fail-on-alive", action="store_true",
                    help="有未登记的存活项时退出 1（配合 --allow-alive 可接 CI）")
    ap.add_argument("--allow-alive", default="", metavar="C1,C2",
                    help="登记为等价变异体的存活编号（按名字首 token 匹配），其存活不计入失败")
    return ap.parse_args(argv)


def _failure_line(stdout: str) -> str:
    """失败证据行：优先 `FAIL …`（早期变体），否则取带 ✘ 的那行（主流变体）；去掉 ANSI 颜色。"""
    ansi = re.compile(r"\x1b\[[0-9;]*m")
    lines = stdout.splitlines()
    for line in lines:
        if "FAIL " in line:
            return ansi.sub("", line).strip()
    for line in lines:
        if "✘" in line:
            return ansi.sub("", line).strip()
    return ""


def build_and_run(board: str, suite: str) -> tuple[int | None, str]:
    """重编并运行套件。返回 (退出码, 证据)；退出码 None 表示编译失败或文件缺失。"""
    binary = ROOT / "build" / board / "test" / suite
    build = subprocess.run(
        ["make", f"BOARD={board}", f"build/{board}/test/{suite}"],
        cwd=ROOT, capture_output=True, text=True,
    )
    if build.returncode != 0:
        tail = (build.stderr or build.stdout).strip().splitlines()[-1:] or [""]
        return None, f"编译失败（{tail[0][:40]}）"
    if not binary.is_file():
        return None, f"二进制不存在：{binary}"
    try:
        run = subprocess.run(
            [str(binary)], capture_output=True, text=True, timeout=RUN_TIMEOUT_S,
            env={**os.environ, "ASAN_OPTIONS": "detect_leaks=0"},
        )
    except subprocess.TimeoutExpired:
        return 124, f"运行超时（{RUN_TIMEOUT_S}s）"
    return run.returncode, _failure_line(run.stdout)


class Session:
    """一次运行的全部可变状态：目标文件集合、还原、打印。"""

    def __init__(self, board: str, suite: str, mutants: list[tuple[str, str, str, str]]) -> None:
        self.board = board
        self.suite = suite
        self.mutants = mutants
        self.targets = sorted({t for t, *_ in mutants})
        self._install_signal_handlers()

    # ---- 不变量 3/4：还原 + touch ----
    def restore(self) -> None:
        for target in self.targets:
            path = ROOT / target
            backup = Path(str(path) + ".mutbak")
            if not backup.exists():
                continue
            shutil.move(str(backup), str(path))
            # **必须 touch**：还原回来的 mtime 是"做备份那一刻"，早于用它编译出的
            # 那个二进制 —— make 会认为目标是最新的，不重编，于是后面所有运行
            # （包括 make test）跑的都是**变异后的二进制**。
            # 这个坑让本仓库的 test_flash_cfg 在"内容未变→不擦写"用例上无故变红，
            # 排查了一圈才发现是二进制陈旧，不是回归。
            os.utime(path, None)

    def _install_signal_handlers(self) -> None:
        def handler(*_a):
            self.restore()
            print("\n!! 收到信号，源码已还原，退出（3）", file=sys.stderr)
            sys.exit(3)

        signal.signal(signal.SIGTERM, handler)
        signal.signal(signal.SIGINT, handler)

    def recover_stale_backups(self) -> None:
        stale = [t for t in self.targets if Path(str(ROOT / t) + ".mutbak").exists()]
        if not stale:
            return
        print("!! 发现上次遗留的 .mutbak（脚本/编辑器崩溃过？），先还原再继续：")
        for t in stale:
            print(f"   {t}")
        self.restore()

    # ---- 打印 ----
    def table_header(self) -> None:
        width = max(26, *(len(m[1]) + 2 for m in self.mutants)) if self.mutants else 26
        self.width = width
        print(f"{'变异体':<{width}} {'结果':<10} 证据")
        print("-" * (width + 10 + 62))

    def row(self, name: str, status: str, evidence: str = "") -> None:
        print(f"{name:<{self.width}} {status:<10} {evidence[:58]}")


def select_mutants(all_mutants: list[tuple[str, str, str, str]], targets: list[str]) -> list[tuple[str, str, str, str]]:
    if not targets:
        return list(all_mutants)
    wanted = {os.path.normpath(t) for t in targets}
    return [m for m in all_mutants if os.path.normpath(m[0]) in wanted]


def check_patterns(session: Session, verbose: bool) -> tuple[int, int]:
    """校验每个变异体的模式能否在目标文件里唯一/至少匹配一次。返回 (可施加数, 问题数)。"""
    ok = 0
    bad = 0
    for target, name, old, new in session.mutants:
        path = ROOT / target
        if not path.is_file():
            session.row(name, "目标缺失", f"{target} 不存在")
            bad += 1
            continue
        src = path.read_text(encoding="utf-8")
        count = src.count(old)
        if old == "":
            session.row(name, "空模式", "old 为空（追加型），跳过匹配检查")
            ok += 1
        elif old == new:
            session.row(name, "无效变异体", "old 与 new 相同")
            bad += 1
        elif count == 0:
            session.row(name, "**模式未匹配**", f"在 {target} 里找不到 old 文本（变异集已过时？）")
            bad += 1
        else:
            note = f"{target}（{count} 处匹配，施加时只替换第 1 处）" if count > 1 else target
            session.row(name, "可施加" if verbose else "模式命中", note)
            ok += 1
    return ok, bad


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)

    if args.suite not in SUITES:
        print(f"未知套件 {args.suite}；已登记的变异集合：{', '.join(SUITES)}", file=sys.stderr)
        return 2
    if not (ROOT / "boards" / args.board).is_dir():
        print(f"板不存在：boards/{args.board}", file=sys.stderr)
        return 2

    mutants = select_mutants(SUITES[args.suite], args.target)
    if not mutants:
        print(f"--target 过滤后套件 {args.suite} 没有变异体可跑：{args.target}", file=sys.stderr)
        return 2

    allowed = {s.strip() for s in args.allow_alive.split(",") if s.strip()}
    known_ids = {mutant_id(m[1]) for m in mutants}
    unknown = sorted(allowed - known_ids)
    if unknown:
        print(f"注意：--allow-alive 里的编号不在本次变异集：{', '.join(unknown)}", file=sys.stderr)

    session = Session(args.board, args.suite, mutants)
    session.recover_stale_backups()

    print(f"套件 {args.suite}（board={args.board}）")
    print("用法：python3 test/mutate.py（结果仅供参考，存活项需人工确认是否等价变异体）")
    if args.check_only:
        print("模式：--check-only（只查模式匹配，不编译、不跑基线）\n")
        session.table_header()
        try:
            _ok, bad = check_patterns(session, verbose=False)
        finally:
            session.restore()
        print(f"\n预检：模式未匹配/无效 {bad} 个" + ("——先修变异集或源码" if bad else "——全部可施加"))
        return 1 if bad else 0

    # ---- 不变量 1：基线守卫 ----
    print()
    print("基线：编译并运行一次……")
    rc, detail = build_and_run(args.board, args.suite)
    if rc is None or rc != 0:
        print("!! 基线是红的，先修测试。变异结果全部无意义。")
        print(detail)
        return 2
    print("基线：绿\n")

    if args.dry_run:
        print("模式：--dry-run（校验基线 + 模式匹配，不施加、不重编）\n")
        session.table_header()
        try:
            _ok, bad = check_patterns(session, verbose=True)
        finally:
            session.restore()
        print(f"\n预检：模式未匹配/无效 {bad} 个" + ("——先修变异集或源码" if bad else "——全部可施加"))
        return 1 if bad else 0

    # ---- 正常循环：不变量 2：每个变异体都重编 ----
    session.table_header()
    alive: list[str] = []
    equivalent: list[str] = []
    unmatched: list[str] = []
    compile_failed: list[str] = []
    killed = 0
    try:
        for target, name, old, new in session.mutants:
            path = ROOT / target
            source = path.read_text(encoding="utf-8")
            if old == "":
                session.row(name, "空模式", "old 为空（追加型），跳过匹配检查")
                unmatched.append(name)
                continue
            if old not in source:
                session.row(name, "无法施加", "模式未匹配")
                unmatched.append(name)
                continue
            shutil.copy(str(path), str(path) + ".mutbak")
            path.write_text(source.replace(old, new, 1), encoding="utf-8")
            rc, detail = build_and_run(args.board, args.suite)
            session.restore()
            if rc is None:
                session.row(name, "编译失败", detail)
                compile_failed.append(name)
            elif rc != 0:
                session.row(name, "杀死", detail)
                killed += 1
            elif mutant_id(name) in allowed:
                session.row(name, "存活（已登记）", "等价变异体，见 --allow-alive")
                equivalent.append(name)
            else:
                session.row(name, "**存活**")
                alive.append(name)
    finally:
        session.restore()

    total = len(session.mutants)
    print(f"\n共 {total} 个变异体：杀死 {killed}，存活 {len(alive)}（未登记），"
          f"等价已登记 {len(equivalent)}，无法施加 {len(unmatched)}，编译失败 {len(compile_failed)}")
    if alive:
        print("存活（未登记）：" + "、".join(alive))
    if unmatched:
        print("无法施加（模式未匹配）：" + "、".join(unmatched))
    if compile_failed:
        print("编译失败（可能变异体本身语法不成立）：" + "、".join(compile_failed))

    failed = bool(alive) and args.fail_on_alive
    if args.fail_on_alive:
        print(f"--fail-on-alive=on：未登记存活 {len(alive)} 项 → 退出码 {1 if failed else 0}")
    else:
        print(f"--fail-on-alive=off：未登记存活 {len(alive)} 项不改变退出码（加 --fail-on-alive 时为 "
              f"{1 if alive else 0}）")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
