# DSView CLI

`dsview-cli` 在保留 DSView GUI 的同时，提供类似 `serial-monitor` 的单命令操作：直接调用 `libsigrok4DSL`，不需要启动 GUI，也不需要启动其他后台服务。

## 构建

在仓库根目录执行：

```bash
cmake -S tools/dsview-cli -B build-cli
cmake --build build-cli --config Release --target dsview-cli
```

独立构建只依赖 GLib、libusb、zlib 和线程库，不要求 Qt、Python 或 FFTW。产物位于 `build.dir/dsview-cli.exe`。Windows 批处理入口为：

```bat
tools\dsview-cli\dsview-cli.cmd
```

入口会优先使用上述构建产物，并自动设置 `DSVIEW_RESOURCE_DIR` 为仓库内的 `DSView/res`。

## 枚举设备

```bat
tools\dsview-cli\dsview-cli.cmd list
```

仅查看内置 Demo Device：

```bat
tools\dsview-cli\dsview-cli.cmd list --demo
```

返回 JSON，包含设备名称、索引、handle 和是否为 Demo。

## 定时采集

```bat
tools\dsview-cli\dsview-cli.cmd capture --serial DSLogic --samplerate 100000000 --duration 10 --output captures\i2s.vcd --log-output captures\i2s.log
```

该命令会完成：

- 枚举并激活名称匹配的分析仪；`--serial` 是设备名称的不区分大小写子串，不是 USB 序列号。
- 启用指定通道；不传 `--channels` 时启用所有逻辑通道。
- 设置采样率与采样数量（采样率 × 时长）。
- 采集到指定时长后停止；按 Ctrl+C 可提前停止并保留已有数据。
- 导出 VCD、CSV 或 SRZIP，以及可选的逐包/原始 HEX 日志。
- 自动创建输出目录，最后输出设备、采样率、样本数、包数、输出路径和字节数的 JSON。

选项：

```text
--demo                  使用内置 Demo Device
--serial <text>         设备名称的不区分大小写子串
--samplerate <Hz>       采样率；真实设备默认 100 MHz，Demo 默认 1 MHz
--duration <seconds>    采集时长，默认 10 秒
--channels <list>       逻辑通道索引，逗号分隔；默认启用全部逻辑通道
--channel-names <list>  为已启用通道命名，逗号分隔；名字会写进 VCD/CSV 头
--threshold <volts>     输入阈值电压，默认使用设备默认值 1.0 V
--output <file>         .vcd、.csv 或 .srzip 输出，必选
--log-output <file>     可选逐包元数据与原始 HEX 日志（每个包最多 512 字节 HEX）
--raw-output <file>     可选原始采样流（未重排）
--resource-dir <dir>    覆盖固件资源目录
```

没有 `--serial` 且没有 `--demo` 时，仅在恰好一台非 Demo 设备时自动选择；多台设备必须指定名称。

## 真实设备采样格式

DSLogic 硬件把逻辑采样按“字节平面”送出：一串帧，每帧为每个已启用通道各占 8 字节，
每个 8 字节块是该通道连续 64 个样本（低位在前）。驱动把 `unitsize` 置 0 来标记这种布局，
CLI 在送给输出模块之前会把它重排成“每样本打包”布局（每个样本占 `ceil(通道数/8)` 字节，
通道 c 的位在第 `c/8` 字节的第 `c%8` 位），因此 VCD/CSV 的波形是正确的。

`--raw-output` 落盘的是**未重排**的原始流，分析脚本需要按上面的字节平面规则解交织。

## Windows 上的 libusb 轮询

Windows 版 libusb 不提供 poll 描述符，`libusb_get_pollfds()` 恒返回 NULL。
`dslogic.c` 会退回到 libsigrok 自带的“dummy source”机制：注册一个 `fd == -1` 的源，
`sr_session_run()` 进入 freewheel 循环，由 `receive_data()` 自己泵 libusb 事件。

## 无硬件 Demo

```bat
tools\dsview-cli\dsview-cli.cmd list --demo
tools\dsview-cli\dsview-cli.cmd capture --demo --duration 1 --output captures\demo.vcd --log-output captures\demo.log
```

Demo 使用 DSView 自带的 Demo Device，无需 USB 分析仪。VCD 可用 GTKWave 或其他 VCD 查看器打开；`.log` 包含每个数据包的类型、索引、单元大小、长度和原始 HEX 数据。

## 自动化验证

构建后运行 Demo 端到端测试：

```bash
python tools/dsview-cli/tests/test_cli_demo.py -v
```

测试覆盖：设备枚举 JSON、1 秒以内的定时采集、嵌套目录创建、VCD 头/波形、原始 HEX 日志，以及输出字节数一致性。

## 与 serial-monitor 的关系

- `serial-monitor` 读取固件 UART 日志；本工具读取分析仪引脚上的真实数字波形。
- VCD/CSV/SRZIP 是波形或采样数据格式，不是网络 PCAP。
- 对 FPGA SPI→I²S，后续可在此基础上增加 SPI mode-0、48-bit PCM 帧及 I²S 时隙校验。

## 验证边界

当前提供的是 CLI 构建与 Demo 验证路径，以及真实 DSLogic U2Pro16 的采集路径（Windows +
MSYS2 UCRT64 构建，实测 50 MS/s × 4 通道连续采集 1 秒无丢帧）。
真实波形的解读（SPI mode-0、48-bit PCM 帧、I²S 时隙）仍需结合目标硬件确认。
Demo 输出不能代替 FPGA SPI→I²S 或 SoC SPI + Smart I/O 的实机验收。
