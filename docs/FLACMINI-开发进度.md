# flacmini 自研 FLAC 解码器 · 开发进度（截至 2026-11-30 深夜）

> 状态：**开发中，未完成**。当前树莓派/本地运行的仍是 good 版（libFLAC 路径），
> 音频一切正常。flacmini 是独立增强分支，不影响现有稳定版。
> 本文档供下次会话恢复上下文，按"当前卡点"继续即可。

## 最新进展（深夜更新）

1. **发现并修复三个关键 bug**：
   - init_file 的 f->fp 被壳对象 NULL 覆盖（memcpy 后误赋）→ fread(NULL) 全失败
   - 帧头 blocking strategy 位重复读取（第二字节 bit0 已含 blocking，又单独读一位
     导致位流错位 1 位）→ 已修（blocking = b1 & 1）
   - **LPC 子帧 order 计算错误**：type=0b100000-0b111110 表示 order 0-31，
     order = type - 32（此前误写 (type>>1)-32）→ 修复后解码从 0 帧推进到 **96 帧**
2. **新增帧头 CRC-8 校验 + 快照回退**（对抗数据流中的伪同步帧头）：
   帧头字节对齐（sync 2 字节 + 字段 2 字节 + uncommon 扩展 + UTF 编号 1-7 字节
   + CRC-8 1 字节），CRC 不符即回退继续扫描。
3. **Rice escape 分区实现**（4bit 模式 k=15 = 本分区样本 bps 位原样存储），
   该修复使解码从 10 帧推进到 96 帧。
4. **Python 独立真帧头扫描器**（sync + CRC-8 验证）已建成，产出文件的真帧头
   位置序列（8772、11199、14042、17133、21008、25912、31233...间隔 3-6KB），
   作为 C 解码器对齐的客观参照。
5. **RFC 9639 帧头表已核对修正**（Table 14 块大小：0b1000-1111 = 2^v；
   Table 15 采样率：0b1001 = 44.1kHz 等）——之前"保留值"困惑是因为
   FLAC 1.4 扩展表与旧 spec 不同，实测雨爱文件 bs_code=12 → 4096 块、
   sr_code=9 → 44.1kHz 与 STREAMINFO 完全一致。

## 深夜第二波进展（同日 23:xx 更新）

1. **对照权威实现修复四类子帧 bug**（拉取 libFLAC 官方 stream_decoder.c 逐行对照）：
   - **LPC order 映射**：0b100000-0b111111 = order 1-32（order = type - 31，
     此前误写 type - 32 与 (type>>1) - 32）——修复后解码推进 96 → 409 帧
   - **VERBATIM 类型值**：type = 1（非 2），且 VERBATIM 不允许 wasted 变体
   - **wasted bits**：unary 值 + 1（非 unary 值）；且 wasted 后子帧位深
     = bps - wasted（warmup/残差按减小后的位深读取——这是多处 -15 失败的根源）
   - **wasted ≥ 位深回退**；wasted 移位在最终样本恢复（libFLAC 同款）
2. **帧头字节化 + CRC-8 校验 + 快照回退**全部落地（对抗伪同步帧头），
   帧头字段/uncommon 扩展字节全部纳入 CRC 收集。
3. **Python 侧验证工具链完备**：独立位流解码器、真帧头扫描器（sync+CRC8），
   已产出前 4MB 全部真帧头序列（416 个）与全文件 2806 个。
4. **当前实测**：decoded 推进到 **1671168（409 帧）**，帧命中位置与
   Python CRC 真帧头序列部分吻合，但仍有伪帧混入（Rice/LPC 结构宽容使
   伪帧"解析成功"）与真帧失败（个别子帧参数组合仍错）并存。

## 深夜第三波进展（继续更新）

1. **LPC order 映射第二次修正**：RFC 9639 的 LPC order = type - 31
   （0b100000=order 1、0b111110=order 32；此前两次写错为 type-32 与
   (type>>1)-32）——修复后解码从 96 帧推进到 **409 帧 / 1671168 样本**
   （约 2MB 数据处，帧命中位置与 Python CRC 真帧头序列前段完全吻合）
2. **qshift 语义核对修正**：libFLAC read_raw_int32(5) 带符号读取、负值拒
   ——等价于无符号 ≥16 拒（已按此实现）
3. **新发现的关键线索（EOF 补零流伪帧）**：
   失败诊断打印出现 `warmup0=-32768`（16 位全零）的 LPC 子帧——这是
   位扫描越过文件末尾后，fm_byte 的 EOF 补零流里解析出的**伪子帧**。
   fm_frame 回退处 `f->eof` 标志在 fseek 回退时未清零的风险、以及
   扫描越过 EOF 后应在"补零超过 64KB"时主动终止，是下一条修复方向
4. **诊断工具已就位**：fm_frame 成功/失败均打印帧头位置（hdr_start/
   consumed 口径），Python 扫描器全量 2806 帧位置序列已导出
   （AppData/Local/Temp/py_headers.txt），两边逐帧 diff 脚本就绪

## 深夜第四波进展（第二天凌晨）

1. **官方 flac 1.4.3 工具链建立**：下载 xiph 官方 flac.exe/metaflac.exe（含
   libFLAC.dll），`flac -d` 成功解码雨爱为 WAV（45.9MB）——文件合法性
   由独立实现确认 ✓
2. **--wav 对照模式加入 flacmini_test**：flacmini 解码样本与官方 WAV
   逐样本比对，输出首个差异样本位置与两侧值——精确 bug 定位工具
3. **补码转换 bug 修复（fm_sbits）**：`raw - (1<<(n-1))` 写反了
   （应为最高位 1 时 `raw - (1<<n)`）——此 bug 影响所有带符号样本
   （warmup/系数/escape），修复后 L 声道值开始正确（L=-1 ✓）
4. **声道分配码（decor）表修正**：0b1000=left/side、0b1001=right/side、
   0b1010=mid/side、0b1011=独立（此前全记反）——对照官方
   `flac -a` 分析模式确认雨爱第一帧 = MID_SIDE
5. **对照验证里程碑**：官方 analysis 显示雨爱前两帧 =
   帧0(MID_SIDE): subframe0=LPC order 1 prec=12 qshift=11 coef=1627
   warmup=0、subframe1=FIXED order 0；flacmini 解出的第一帧结构
   完全一致（LPC enter: order=1 warmup=0,0,0、prec=12 qshift=11 coef0=1627）
6. **帧号连续性校验（未完成，当前回退原因）**：加入 fixed 流帧号 =
   frames_decoded、variable 流样本号 = samples_decoded 的编号校验，
   加入后解码停在第 3 帧（只解出 3 帧）——fixed 块流的帧号语义
   与实现理解不符，**需对照 RFC 9639 9.1.5 与 libFLAC read_frame_header_
   的编码帧号语义重新实现**（libFLAC 用 read_utf64 和单独的
   frame_number/sample_number 累计逻辑，不是简单帧计数）

## 当前卡点（今天的任务）

**编号连续性校验的正确实现**。libFLAC read_frame_header_ 的做法：
- read_utf64 读出编码值
- fixed 块流：`decoder->private_->frame.header.framenumber = ...`（用
  frames_decoded 累计的"帧号"）
- variable 块流：样本号累计
- **libFLAC 并没有硬校验编号连续性并回退**——它信任 CRC-16 帧尾校验。
  建议：**移除编号校验，改用帧尾 CRC-16 校验作为唯一真帧判据**
  （已实现 CRC-16 边读边算累加器 g_c16 + 对照逻辑，但当前启用
  编号校验干扰了调试——先注释掉编号校验，单独验证 CRC-16 路径）

**具体步骤**：
1. 注释掉 fm_frame 里的编号校验段（`if (f->synced && num != want) bad = 1;`）
2. 确认 g_c16 累加器：帧头命中处清零（已做）、fm_byte 边读边算（已做）、
   帧尾对照（已做）
3. 重跑对拍：期望 decoded 推进 + 每帧 CRC-16 全通过
4. 若 CRC-16 对照仍失败 → 对照 libFLAC undo_channel_coding_ 的
   MID_SIDE 公式（已提取到 libflac_sd.c，与 flacmini 实现一致）
   和 read_subframe_lpc_ 的字段顺序（已核对一致）

## 深夜第三波进展（同日 23:xx 更新）

解码在 **96 帧 / 393216 样本（约 8.9 秒音频）** 处停止。第 97 帧起连续
`rc=-14`（LPC order=0 非法）与 `rc=-15`（LPC 残差分区校验失败）——
这是典型的**位消耗错位**：第 96 帧的位流消耗与编码器写入不一致，
导致第 97 帧头从错误位置开始（此时"字段"全是噪声）。

**排查线索**：
- 失败位置（consumed 计数，含 fm_byte 细粒度打印）已可用：
  `[fm] subframe rc=-14 ch=0 at byte 8775` 格式
- 对照工具：Python 真帧头扫描器（见上），可输出任意区间真帧头位置，
  与 C 的 fm_frame 命中位置逐帧对照，第一个分歧点即 bug 所在帧
- **候选嫌疑**（按可能性排序）：
  1. Rice escape 分区的位消耗仍有细节偏差（escape 分区 continue 后，
     后续分区正常 Rice——检查 escape 后 idx 累计与最终校验）
  2. wasted bits 的移位域（LPC 预测应在移位前域，检查残差解码与
     预测、移位的先后顺序）
  3. 某个未实现的子帧变体在第 96 帧首次出现（CONSTANT/VERBATIM 已支持）
- **快速实验建议**：打印第 96 帧的完整帧头字段+子帧类型序列
  （type/order/wasted/escape 分区数/各分区 k 值），与 RFC 9639 逐项核对；
  或打印第 96 帧结束与第 97 帧头开始的字节位置差，与 python 扫描器
  的帧头间隔（约 3-6KB）对比

## 项目目标（背景）

在 good 版基础上自研 FLAC 解码器（flacmini）替代 libFLAC 动态库：
- 教学价值：无损压缩/Rice 熵编码/位流解析/定点运算，技术报告"自研组件"亮点
- 验证方法：FLAC 的 STREAMINFO 元数据内嵌全流解码后 PCM 的 MD5——自研解码器
  输出与该 MD5 **逐字节对拍**即证明解码正确（不需要耳朵判断）
- 切换策略：libFLAC 兼容 API 层（flacmini.h 提供同名接口），main_epiano.cpp
  音乐段只换 include，宏切换保留 libFLAC 回退

## 已完成

1. **基线备份**：`backups/base_libflac_20261130/`（libFLAC 路径的最后状态）；
   good 版备份 `backups/good_20261130/` 完好。
2. **flacmini.h**：原生 API + libFLAC 兼容接口（同名类型/常量/函数原型，
   含 FLAC__Frame/FLAC__StreamMetadata 视图结构、回调签名）。
3. **flacmini.c**（约 560 行，深夜重构版）：
   - 位读取器 + consumed 字节计数诊断
   - 元数据解析（STREAMINFO/SEEKTABLE 27 点/VORBIS_COMMENT/PADDING 跳过）
     ——音频区起点 8772 与 python 独立解析一致
   - 字节化帧头（sync 0xFFF8/0xFFF9 判据、字段拆位、uncommon 扩展字节
     纳入 CRC 收集）、CRC-8 校验、失败回退重扫
   - 子帧：CONSTANT/VERBATIM/FIXED(0-4)/LPC(1-32)+wasted、分区 Rice
     （含 escape 分区）、qshift 无符号（RFC 9639 9.2.6）
   - 立体声去相关：left/side、right/side、mid/side
   - libFLAC 兼容函数全套
4. **flacmini_test.c**：MD5（RFC 1321）+ 对拍主流程（--seek 回归未跑通，在
   pass 分支内）
5. **Python 独立真帧头扫描器**（sync + CRC-8），已产出前 4MB 真帧头序列
6. **已修复 bug 清单**（见上文"最新进展"第 1 条 + 深夜修正的 RFC 表）

## 明天的任务清单

1. **定位 96/97 帧边界的位消耗错位**（按"当前卡点"线索）
2. 全流对拍 PASS（MD5 目标 `23348cc9d1185b35578bb63b52b95b4e`，
   总样本 11487178）
3. main_epiano.cpp 加 `USE_FLACMINI` 宏分支（音乐段 include 换 flacmini.h，
   其余零改动）；Makefile `make rpi` 去 `-lFLAC` 加 `-DUSE_FLACMINI`+
   `flacmini.c`；保留 libFLAC 路径作回退
4. 清理诊断打印（subframe rc / LPC fail / frame ok——保留或降级）
5. 树莓派部署 + 用户试听 FLAC/示范曲 + good 备份更新（追加 flacmini 说明）

## 已知风险/边界

- 仅支持 16bit、单/立体声（遇到 24bit/多声道报错退出——STREAMINFO 检查在）
- 帧头 CRC16 未校验（帧头 CRC-8 已校验 + MD5 对拍兜底）
- minimp3（MP3 支持）是另一独立任务，未开始

## 文件位置（本地 实物制作/epiano/）

- flacmini.h / flacmini.c / flacmini_test.c（对拍工具）
- 测试音频：`C:/Users/李志东/Desktop/音乐/杨丞琳 - 雨爱_EG.flac`
- 编译命令：`gcc -O2 -I. -o flacmini_test.exe flacmini_test.c flacmini.c`
- 树莓派侧尚未接触 flacmini（当前跑 good 版，已关机）
- 注意：Git Bash heredoc 会吃 `\n` 转义——**C 字符串修改一律用 Edit 工具**，
  不用 python heredoc 补丁
