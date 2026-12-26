# DVM Python SDK

在本目录运行 `uv sync`，UART 默认 921600 baud。

默认测量返回设备完成校准/AZ/外部曲线换算后的最终电压；`--raw` 显式选择真正的
校准/AZ 前 ADC 寄存器读码。SDK 不对任何测量记录追加外部、自校准或 AZ 修正。
下述新 DATA/RAW 契约已实现 SDK 解码与主机测试；设备端集成、板载验证由设备侧单独完成，
旧固件不支持 RAW 参数时不可混用。`--rate` 设置 ADC 速率，不保证串口实收吞吐；
高速采集请同时检查命令退出码和丢数统计。

```sh
PORT=/dev/ttyUSB0

# 实时逐条输出 CSV，收到批次立即输出，不限频、不丢弃中间记录
uv run dvmctl --device "$PORT" capture --channels ch0 --rate 1000 --ch0-gain x1

# 将 ADC 设到 12500 SPS，采集到文件；关闭 AZ 后无需预充电
uv run dvmctl --device "$PORT" capture --channels ch0 --rate 12500 \
  --ch0-gain x1 --no-auto-zero --seconds 10 --output samples.csv

# 显式输出原始寄存器 ADC 码；CSV voltage_v 留空
uv run dvmctl --device "$PORT" capture --raw --channels ch0 --seconds 1

# 外部输入、参考源、DAC 都是采集来源，不是校准模式
uv run dvmctl --device "$PORT" capture --channels ch0,ref0,dac0 \
  --ch0-gain x0.1 --rate 50 --no-auto-zero
```

CLI 使用 `--device` 指定串口设备，不再接受旧 `--port`；Python `Session.port` 属性不变。

命令为 `get/set/start/stop/capture/calibrate/shell`，没有 monitor 或显示间隔。
`get/set` 在 stdout 输出实际配置 JSON；`start/stop` 在 stderr 确认设备应答，单独
`start` 不保存采样。`capture` 的 CSV 不混入日志：stderr 报请求/实际速率、来源、输出
模式及目标，每 5 秒报告实收记录、吞吐和异常计数，结束时另发统计 JSON。

`capture` 开始前暂停 DATA 并应用请求配置，结束后只暂停 DATA，不把 ADC 置于待机。
重复采集相同的有效配置时，ADC 保持转换；自动档保留当前选中的物理档位。
恢复后的首条记录以 `gap_before=1` 标记会话边界，统计中的 `initial_pause_gap`
单列这一个预期断点；后续断点、坏帧仍按异常报告。真正停 ADC 用 `dvmctl stop`。
开发阶段请配套使用同一版本的固件和 SDK。

### UART Shell

仅 `dvm-nsh` 固件支持本节的 Shell 和下文的 `dvmcal` 命令。默认 `dvm` 固件使用 SDK 或命令行进行校准。

```sh
uv run dvmctl --device "$PORT" shell
```

需要 POSIX 终端输入。进入设备 NSH 后，用 `Ctrl-]` 退出并恢复本机终端。
DVM 固件只在 UART 请求时启动 NSH；RTT 保留系统日志，不接收 Shell 命令。
输入按原始字节发送，设备 Shell 输出独占 stdout；连接、退出提示和错误走 stderr。
`Ctrl-C` 在会话内是发送给设备的字节，不保证能中断远端命令。Shell 和采集复用同一
串口：DATA 由固件负责暂停和恢复，CLI 不另开串口，也不下发采集控制命令。
设备输入队列满时 CLI 只对明确返回的 BUSY 有限重试，仍不收则报错退出；超时表示
设备是否已接收未知，不用新请求 ID 重发。输出端过慢且本机队列装满时也会报错退出。

SDK 在同一个 `Session` 上使用 `open_shell()`、`send_shell_input(data)`（每次 1..25 B）
和 `close_shell()`。先设置 `on_shell_data(bytes)`、`on_shell_closed()` 回调，通过
`poll()` 收取事件；等待命令回复时也会派发回调。回调须尽快返回，不在回调里再发命令。
`on_shell_closed` 只通知设备自行关闭，显式关闭以响应为准。

校准统一采用 `calibrate CHAN ext|self ...`，通道在方法之前：

```text
dvmctl --device PORT calibrate CHAN ext VOLTS|list|clear|delete ID [--gain x1|x0.1|x10] [--inl-only]
dvmctl --device PORT calibrate CHAN self RATE|rates|--all-rates
dvmctl --device PORT calibrate CHAN self list|clear [ACTUAL_RATE]
```

不再接受省略 `ext` 的旧电压入口、顶层 `calibration` 或 `selfcal`，也没有 `self run`
和 `self --rate` 别名。参数错误在打开串口之前拒绝。

### 多点校准与管理

```sh
# 使用整数微伏精度的实际标准电压；--gain 省略时由设备自动选档；显式值只接受 x1/x0.1/x10
uv run dvmctl --device "$PORT" calibrate ch0 ext 0 --gain x1
uv run dvmctl --device "$PORT" calibrate ch0 ext 2.000012 --gain x1
uv run dvmctl --device "$PORT" calibrate ch0 ext 1.234567 --gain x1

# 列出基础零点/参考及按 ADC code 排序的中间点；slot 是该通道内的 ID（0..7）
uv run dvmctl --device "$PORT" calibrate ch0 ext list --gain x1
uv run dvmctl --device "$PORT" calibrate ch0 ext list
uv run dvmctl --device "$PORT" calibrate ch0 ext delete 3 --gain x1

# 清除选定 gain 的全部用户校准，或只清除中间点并保留基础两点
uv run dvmctl --device "$PORT" calibrate ch0 ext clear --gain x1
uv run dvmctl --device "$PORT" calibrate ch0 ext clear --gain x1 --inl-only
# 省略 gain 选择该通道全部三档；--inl-only 同样可用
uv run dvmctl --device "$PORT" calibrate ch0 ext clear
```

保留 0.2/2/10 V 的基础参考窗口；中间点须严格位于该档有效基础零点/参考之间，
先完成基础两点再增加中间点。电压必须能精确表示为整数微伏，更多非零小数位直接拒绝，
不默默舍入。每通道固定 8 个中间点槽，三档合计使用，不占用另一通道的容量。
零点和各档增益基准不占槽。列表中的 `slot` 才是该通道内的删除 ID。
`delete ID` 必须提供 `--gain`，避免删除其他档位的点；`list` 和 `clear` 省略 gain
表示全部三档。`--inl-only` 仅用于 `ext clear`，不能与电压、list、delete 或 self 混用。
成功校准或管理后停止采集并清除 SDK 曲线缓存；`start` 不再读取校准表。
诊断时显式调用 getter 读回；只清某档不影响其他档已有的有效基础校准。

SDK 使用 `Session.calibrate(channel, reference_uv, gain=255)`，其中 gain 为
`0=x1/1=x0.1/2=x10/255=auto`；`get_calibration(channel, gain)` 返回包含排序
`points` 的 `Calibration`。管理接口为 `delete_calibration_point(channel, gain, slot)`
及 `clear_calibration(channel, gain=255, inl_only=False)`。校准表读取用于诊断或旧数据
离线分析，不参与当前测量解码。显式查询遇到旧固件不支持 `GET_CAL_POINT` 时明确报能力
错误，不冒充空曲线；测量启动不依赖该查询，只要求新 DATA/RAW 协议。

`capture` 的 `--output` 省略时写 stdout；`--seconds` 省略时持续到 Ctrl-C。
每条有效收到的记录都输出，坏帧/采集丢样仍由统计和 GAP 标记报告。终端太慢会影响
接收速度，不会用“只显示最新值”掩盖问题。文件不覆盖，退出码 2 表示有 GAP/丢样/
坏帧、无样本或未达到显式指定的 `--min-sps`。

`set` 和 `capture` 都下发由参数及默认值决定的完整配置，不保留上一次设置：

- `--channels`：逗号分隔逻辑来源，默认 `ch0`。来源依次为 `ch0/ch1` 外部输入、
  `az0/az1` 零点、`pc0/pc1` 预充电、`ref0/ref1` 参考源、`dac0/dac1` DAC、
  `gnd0/gnd1` 参考地。尾号是物理模拟路径，不是独立同时采样的 ADC。
- `--rate`：默认 5 SPS；CLI 只校验数值编码，不把任意请求限制在预设档位中。SDK
  `SAMPLING_RATES` 提供 5–12500 SPS 的 15 个采样预设，通过 `GET /api/rates` 供 UI
  下拉选择；各项保留 `request_mhz` 与 `actual_mhz`，显示使用 SPS，提交必须用请求值
  （例如请求 50 SPS，实际 49.96 SPS，不能把实际值当作请求值）。设备决定是否接受及
  实际速率，配置回复/采集启动显示实际值。`per-source` 是完整扫描周期对应的速率。
- `--ch0-gain / --ch1-gain`：`auto/x1/x0.1/x10`，默认 auto，固定值同时关闭对应自动档。
  同一路的外部输入、参考源及 DAC 共享硬件档位。自动档仅由外部输入驱动。
- AZ 和预充电默认开启，只有 `--no-auto-zero / --no-pre-charge` 关闭；关闭 AZ 同时
  关闭自动预充电。AZ/预充电只为已选外部输入自动增加采样槽。
- `--dac-code`：默认 140，0 到 255；不依赖上次 DAC 设置。
- `--raw`：默认关闭，输出最终电压；开启时输出校准/AZ 前的原始 ADC 寄存器读码。
  `set` 和 `capture` 每次显式下发 RAW=0/1，默认不会继承上次 raw 模式。

硬件最多八个扫描槽，包含自动插入的 AZ/预充电，超出则由设备拒绝。相同路径多个
来源由 DRDY 后切 MUX，使用 ADC 的 1 ms settling delay，不能声称这些来源仍合计
12.5 kSPS。单来源且关闭 AZ/预充电不增加该延时。测量参考源/DAC不会启动校准或写 Flash。

CSV 字段：

- `segment,time_ns`：连续段和段内相对采样时间（纳秒）。由设备实际扫描周期推算，
  首个观察到的样本为零；GAP、序号不连续或配置变化另起一段，不是硬件时间戳。
- `host_received_ns`：PC 解码时 Unix 时间，不是 ADC 采样时刻。
- `channel`：实际逻辑来源名称，保留设备扫描顺序。
- `adc_code`：仅 RAW 模式有值，为无符号 24 位寄存器码（0 到 0xffffff）；电压模式留空。
- `voltage_v`：默认电压模式为设备提供的有符号整数除以 `2**26`，单位 V；范围
  `[-32, 32)`，分辨率约 14.9 nV。RAW 模式留空是显式模式选择，不是未校准或解码失败。
- `gain,auto_zero,gap_before`：记录当时的实际档位、AZ 标志及前方有不连续。

其他程序直接 `pandas.read_csv('samples.csv')`，不需要理解 HDLC。
SDK 使用 `Session.on_measurements` 接收上述记录。外部校准及其列表、删除、清除统一
通过 `calibrate CHAN ext ...`；RAW 是 `set/capture --raw` 选项，不是顶层命令。
CSV 列名不变，两种模式分别将不适用的 `adc_code` 或 `voltage_v` 留空。SDK 对应字段为
`None`。`Session.on_data` 的 `DataFrame.voltage` 表示记录整数是 Q26 电压还是 RAW 码。
已知同一 generation 的配置与 DATA 模式不一致时拒绝该帧，不向回调发布，不计入有效样本；
未知 generation 仍按 DATA 标志解码值，但时间、gain、AZ 元数据为空，并增加未知配置计数。
回调由 `poll()` 同步调用，等待命令响应时也会触发；回调异常向调用方传播，不计为坏包。

外部校准每次只校准一个物理输入：`dvmctl calibrate CHAN ext ACTUAL_VOLTS`，
`CHAN` 必填，只接受 `0/1` 或 `ch0/ch1`，没有默认通道或双通道模式。
整表接线、外校、自校和重启验收步骤见 [DAQ1000 校准和验收](../docs/external-calibration.md)。
`ACTUAL_VOLTS` 是实际标准电压（V），范围 0 到 10，必须可精确表示为整数微伏。
先将所选通道短接并传入 0 完成零点校准，再给同一通道施加标准电压进行非零点校准：

```sh
uv run dvmctl --device "$PORT" calibrate ch0 ext 0
uv run dvmctl --device "$PORT" calibrate 0 ext 0.199998
# CH1 必须独立完成自己的零点校准；CH0 的零点不能替代它
uv run dvmctl --device "$PORT" calibrate ch1 ext 0
uv run dvmctl --device "$PORT" calibrate 1 ext 2.000012
```

SDK 对应接口为 `Session.calibrate(channel: int, reference_uv: int)`，电压单位是微伏，
例如 `session.calibrate(0, 199_998)`。非法通道或电压在发送请求前拒绝；CLI 参数
错误在打开串口前拒绝。固件决定校准点窗口，并检查**本通道**是否已完成零点校准；
未完成时 SDK 抛出 `DeviceError`，其 `calibration.reason` 为 `ZERO_REQUIRED`。
CLI 成功向 stdout 输出 JSON，失败向 stderr 输出并返回 1；失败不声称已保存，
超时的保存状态仍为未知。

设备 NSH 对应 `dvmcal 0 ext 0`、`dvmcal 0 ext 2.000`，也接受 `ch0/ch1`；零点一次完成
指定通道三档，其他通道的参数保持不变。校准成功保存，正常采集保持停止。

CALIBRATE 请求参数为 `uint8 channel (0/1)` + 小端 `uint32 actual microvolts`；
自动选档时为 5 B，显式档位时追加 1 B `gain`（0=x1、1=x0.1、2=x10）。
校准报告仍为 10 B：`<BiiB`（reason、CH0/CH1 粗 ADC 码、context），保留现有
失败通道和档位解码；无读数的码值 `INT32_MIN` 仍解码为 `None`。旧的 4 B
无通道校准请求不兼容，必须配套使用单通道校准固件。

### 外部参考源自动 10 点校准

先将参考源接到指定物理通道，并释放两个串口（例如停止占用 DVM 串口的 Web 服务）。
在 SDK 目录单独运行，不需要启动 `dvmctl` 或 Web 服务：

```sh
uv run ../tools/calibrate_external.py ch0 /dev/ttyUSB2 /dev/ttyUSB3
```

两个串口依次为 DVM（921600 baud）和参考源（115200 baud，使用 `setvolt` 命令）。
每次只校准所选通道：三档先做零点和各自的增益基准，再给 10 V 档增加 1 至 8 V 的
八个中间点（该档合计 10 点，另两档保留两点校准）。脚本使用参考源回报的实际电压，
不使用指令设定值代替实际值。
参考源的回报值不是独立的精度证明。

重新校零会替换该通道的多点校准；原有高速自校表可能因低速基础变化而失效。脚本不读写
另一通道的校准。新版分别使用 `/data/dvm-ext0.*` 和 `/data/dvm-ext1.*` 保存两路外校数据；
旧共享表不读也不删，首次升级后两路分别从空表开始。
校准逐点保存，失败不回滚。全部读回核对成功后，参考源回到 0 V，DVM 保持停止；某点
保存状态不明时脚本停止，不改变参考源输出，待人工确认仪表状态后再归零。

已有该通道有效的低速 x1 外校准后，可用同一个脚本逐档运行设备自校准，不需要连接参考源：

```sh
uv run ../tools/calibrate_external.py ch1 self /dev/ttyUSB2
```

脚本从固件获取自校频点，逐档显示进度、保存并读回；失败即停止，已保存的频点不回滚。

### 校准读回与测量协议

`Session.get_calibration(channel, gain)` 每次向设备查询，返回不可变 `Calibration`
dataclass，并写入 `session.calibrations[(channel, gain)]`。`channel` 为 0/1，
`gain` 为 0=x1、1=x0.1、2=x10。dataclass 包含 `channel,gain,flags,zero_code,
reference_code,reference_uv,az_code,points`，另有布尔属性 `zero_ready` 和 `valid`。
每次查询只读取指定通道的 8 个槽，忽略空点及其他档位的点，`points` 按 ADC code 排序。

每次 `Session.start()` 先 `GET_CONFIG` 取得最新 generation/RAW 模式，再发送 `START`。
不发送 SET，不改变测量配置，不查询校准数据。`GET_SELF_RATES` 只用于枚举自校采样率。
`get_config()` 和 `start()` 不隐式刷新或清空诊断校准缓存。
SDK 用 `Session.pause_data()` 暂停上报（opcode 13，无参数）；`Session.start()` 恢复。
`Config.running` 表示 ADC 正在转换，暂停 DATA 时仍为真。显式 `Session.stop()` 才停 ADC。
成功 `calibrate()` 清空校准缓存；其响应不含配置快照，下一次 start 获取新 generation。
带校准报告的拒绝仍保持既有停止采集行为；显式查询错误不返回部分表。
写入类校准命令若因超时、通信故障或中断未收到有效回执，SDK 会清空本地校准缓存；
设备端是否已保存需回读确认。

GET_CALIBRATION opcode 为 6，请求参数 2 B：`u8 channel`、`u8 gain`。
OK 响应为 2 B response header 加以下 14 B payload，所有多字节字段小端：

- `flags u8`：bit0 本通道 `zero_ready`，bit1 本通道本档位两点有效，其余位为 0。
- `zero_code u24`：flags=0 时为 0；flags=1 时为 pending 零点；flags=3 时为
  与该档 reference 配对的 active 零点，不被后续仅零点校准替换。
- `reference_code u24`、`reference_uv u32`、`az_code u24`：无有效档位时全部为 0。
  有效档位要求 zero flag，所有有效 ADC 码为 `1..0xfffffe`，且 reference_code 大于 zero_code。
  reference_uv 必须在本档标称点的正负 10% 窗口：x1 为 1.8..2.2 V、
  x0.1 为 9..10 V、x10 为 0.18..0.22 V，并且不超过 10 V。

`code_to_voltage(code, channel, config, calibrations)` 保留为旧数据的离线工具；它不用于
当前 voltage 或 RAW DATA。`MeasurementDecoder()` 不接收校准表，也不二次应用 ADC
自校准、外部曲线、前端系数或 AZ。旧数据离线工具的系数不能套用到当前 RAW 码上。

DATA 保持 4 B 头 `<BBH`（flags、generation、first_sequence）及每点 5 B：
- flags bit0 为 VOLTAGE，bit1 为 GAP；其余位必须为零。
- VOLTAGE=1：`channel:u8 + signed int32 little-endian`，单位 `2**-26 V`。
- VOLTAGE=0：`channel:u8 + uint32 little-endian`，值必须在 `0..0xffffff`，是真正 RAW。
- 逻辑 channel 范围 0..11；每帧 1..64 点，非法长度、标志、通道或 RAW 溢出拒绝。

配置快照仍为 14 B，flags bit7 是 RAW，其他位不移位。新增 `Parameter.RAW=11`，
参数值为单字节 0/1；`Config.raw` 为默认 False 的尾字段，兼容原有 positional 构造。
直接使用 `Session.set_config(values)` 时应提供完整期望配置，其中 `Parameter.RAW`
设置 1 为 RAW、0 为电压；每个 SET 从默认值重建，不是对当前配置的 partial update。
CLI 已构造完整配置，SDK 还核对 RAW 读回值，发现不一致立即报错。
旧固件不支持参数 11、新旧 SDK DATA 语义不兼容，不默默回退；FCS/HDLC 不变。

验证：在本目录运行 `.venv/bin/python -m unittest discover -s tests -v`。

### 中间校准点的合并

同通道、同档位内按标称跨度的 1% 合并：x0.1 / 10 V 为 0.1 V，
x1 / 2 V 为 0.02 V，x10 / 0.2 V 为 0.002 V。差值恰好等于阈值也合并，
选择电压距离最近的旧点，等距保留最低 slot；超过阈值新增点。
保存用户提供的准确参考电压，不取整，不按 ADC 噪声或原始码距离判断点身份。
零点和基础增益点不参与中间点合并。校准质量检查仍独立拒绝不稳定输入。

### 固定 x1 的一键自校准

运行前必须已有**本通道有效的低速 x1 外部基础表**。设备用内部 DAC 取 10 点，
不会修改外部校准。校准完成后采集保持停止。

```sh
uv run dvmctl --device "$PORT" calibrate ch0 self rates
uv run dvmctl --device "$PORT" calibrate ch0 self 12500
uv run dvmctl --device "$PORT" calibrate ch0 self list
uv run dvmctl --device "$PORT" calibrate ch0 self list 12500
uv run dvmctl --device "$PORT" calibrate ch0 self clear 12500
uv run dvmctl --device "$PORT" calibrate ch0 self --all-rates
```

运行的 `RATE` 是请求 SPS；`list [RATE]` 和 `clear [RATE]` 的可选值是**实际 SPS**，
精确匹配，不量化。省略时分别列本通道的全部频点（含未校准项）或清本通道全部自校准表。
`rates` 只读，返回设备发现的自校准请求值和实际值（整数 mHz）。SDK 的采样预设只供
采样配置 UI 选择，不替代自校准发现；自校准频点及 `--all-rates` 始终以设备返回为准。
`--all-rates` 依次保存并读回，每项输出一行 JSON；第一项失败就停止，已保存的项不回滚。
stderr 在发现速率后立即显示 `[当前档/总档数]`，每 15 秒报告已等待时长；同一请求重试、
设备确认保存、读回验证、停止或全部完成分别有提示。单档也报告等待和读回；这些是主机
观察到的状态，不代表设备已完成多少 DAC 点。Ctrl-C 不会取消已发给设备的校准；尚未
收到响应时保存状态未知，等仪表空闲后用 `self list` 核对。 stdout 仍只有结果 JSONL，
例如 `... self --all-rates >calibration.jsonl` 不会隐藏终端进度。stderr 有进度文本，
不能再把整个 stderr 当作一份 JSON；已有的失败报告与采集统计仍各占一行 JSON。
旧固件不支持多速率时，SDK 在执行校准前拒绝，不降级为单表覆盖。

```python
result = session.selfcal(channel=0, rate_mhz=12_500_000)  # SelfCalibrationResult
curve = session.get_self_calibration(0, result.rate_mhz) # 显式查询实际频点
active = session.get_self_calibration(0)                 # 当前生效速率的表
all_curves = session.list_self_calibrations(0)           # (actual_mhz, curve) 项
session.clear_self_calibration(0, 12_500_000)             # 省略速率则清本通道全部
```

每通道按实际 ADC 速率分别持久化。切速率精确选表；缺表或低速外校指纹不匹配时不做高速
修正，不借邻表、不做频率插值。缺表 `rate_mhz=fp=0`、`valid=False`、`points` 为空。
失效但仍在磁盘的表保留其速率、旧指纹和 10 个 `(highQ, lowQ)` Q24.8 点供诊断。
同一速率的 ADC 曲线可用于默认 ADC 系数域的其他档位，再应用各档外部校准。默认 DATA
是设备处理后的最终电压；`--raw` 绕过软件校准和 AZ，返回原始 ADC 读码。

- SELF_CAL (9)：请求 `<BI>` 为通道、请求 mHz；报告 6 B `<BIB>` 为原因、实际 mHz、
  通道。外校报告不变。SDK 重试沿用原请求 ID，超时表示保存状态未知。
- GET_SELF_CAL (10)：`channel, slot`，可追加 LE32 实际 mHz；缺省或零读取当前表。
  slot 255 返回 14 B `<IIBB4s>` 元数据，0..9 返回 8 B `<II>` 的 Q 点。
- CLEAR_SELF_CAL (11)：`channel`，可追加 LE32 实际 mHz；缺省或零清本通道全部。
- GET_SELF_RATES (12)：请求 `index:u8`，响应 `<BII>` 为总数、请求 mHz、实际 mHz。

NSH 同样使用 `dvmcal ch0 self 12500`、`dvmcal ch0 self rates`、
`dvmcal ch0 self list [RATE]`、`dvmcal ch0 self clear [RATE]`。`dvmcal --help` 按外校和
自校列出用法，既有参数不变。NSH 会在 RTT 上报告实际校准阶段：自校每个 DAC 点的
低速前测、高速测量、低速后测；外校的零点、参考、复测和内部零基线阶段。只在阶段切换
与保存/失败时打印，不逐样本打印。步骤开始行不代表该步成功，以后续阶段或最终结果为准。
RTT 是非阻塞输出，主机读取不及时可能截断行；最终校准结果和持久化读取语义不变。
100 ms 丢弃期不是 DAC 稳定保证；实测长轨迹仍有慢漂移，速率校准不能代替绝对精度验收。
DAC 覆盖范围之外使用端点外推，不等于该范围已做 INL 标定。单档约 32 秒是板上
10 kSPS 和 12.5 kSPS 的实测值，不适用于低速档；CH0 跑完十档实测约 18 分钟。

## 浏览器仪表（Web）

源目录现分为 `sdk/dvm_sdk`、`web/dvm_web`、`frontends`、`tests`。
Python 导入仍是 `from dvm_sdk import Session`。原命令的串口选项统一为
`--device`，不兼容旧 `--port`。Web 功能不会在普通命令路径加载。

```sh
# 本目录安装 Python 可选依赖；前端只在开发/打包时需要 Node
uv sync --extra web --extra test
npm --prefix frontends ci
npm --prefix frontends run build

# --data-dir 缺省即启动命令时的当前目录（不是源码目录）
uv run --extra web dvmctl serve --device /dev/ttyUSB2 \
  --host 0.0.0.0 --port 8080 --data-dir /data/dvm-recordings

# 单人可信局域网使用：显式关闭访问 key 登录
uv run --extra web dvmctl serve --device /dev/ttyUSB2 \
  --host 0.0.0.0 --port 8080 --no-auth

# 不连接设备，只看历史记录
uv run --extra web dvmctl serve --port 8080 --data-dir /data/dvm-recordings
```

浏览器访问运行服务器的主机和 HTTP 端口。对外监听会在启动终端打印一次访问令牌，
在登录页面输入；令牌不进入 URL。普通 HTTP 不加密，仅在可信网络使用，远程访问应
加 TLS 反向代理。不得把设备控制接口直接暴露到公网。首版存储目录锁使用 Linux
`flock`，当前验证平台是 Linux；不宣称 Windows 已通过。

`--no-auth` 仅跳过访问 key 登录，不自动取得控制权，也不取消校准与测量互斥或
浏览器同源限制。启用后，能连接此端口的任何人都可读取记录、申请控制权及操作仪表，
只在可信网络使用。不加此参数时行为不变：回环地址无需登录，对外监听需访问 key。

### 录制与数据语义

- 启动 server 不自动采集。一个浏览器取得控制权，其他页面可只读查看；接管需要确认。
- 测量页用同一个按钮开始、暂停和恢复。首次开始创建独立 SQLite 文件；暂停会停止采样、
  排完 DATA 尾段并提交；暂停后再点「开始采集」使用同一记录、新 epoch。点「结束记录」
  后下次开始才创建新文件。历史删除禁止操作正在录制的文件。
- 绘图区或刻度区内，滚轮缩放 X 时间轴，Shift + 滚轮缩放 Y 轴。跟随状态下缩放 X
  只改变时间窗口，仍保持跟随；平移或拖选区间会冻结视图，恢复跟随保留缩放后的窗口。
  实时波形查询保持最多 30 次/秒、单请求在途；时间窗按浏览器刷新节奏平滑移动，
  不重复整理同一版本的波形。移动只到最新已知时间，不外推样本、不改采集或存储。
  平滑过渡最多 250 ms；顶部读数立即显示最新收到的已存样本，冻结保留当时可见视窗。
  这些操作都不停止后端采集。
- 桌面显示为左侧波形、右侧“测量分析”，CH0/CH1 指标逐行显示；RAW 和电压统计分表，
  不混合单位。可收起分析面板让波形占满宽度，选区、缩放与统计查询状态保留。
  窄屏上下排列、保留绘图高度；统计仍是选区或冻结视窗，不新增滚动统计或采集行为。
- 后端单一 SDK owner 与数据库写入、查询分离；完整样本进 SQLite WAL/FULL，同事务
  发布数据块与索引。界面分别显示已接收、已提交和数据质量，未提交数据不承诺断电安全。
- SQLite 数据位于 `--data-dir`，配套 WAL 文件可能存在。备份/下载必须用 UI 的数据库快照，
  不直接复制活动主文件。CSV 导出的是完整样本，不是屏幕包络。
- 重启自动标记未结束的本工具记录为 interrupted，不自动恢复采集。文件名是 UUID，
  人类名称保存在数据库；完整备份可放回数据目录后重新打开。不会自动删除旧记录。
- 展示横轴是每段接收锚点加 SDK 的段内推算时间，不是硬件绝对时间。跨段精确时长未知，
  缺口不连线；未知时间或乱序记录保留在存储/CSV，不用作有效统计。
- 波形只加载视窗数据，分层摘要保留极值和实际时间。ROI 统计用原始边界与稳定摘要，
  不用画面降采样值。RAW 是 code，不能通过电流插件伪装为物理电压。

### 配置和校准

配置完整提交，设备实际值与用户请求分别显示。正在测量时先暂停才能改配置。
执行校准会暂停测量并保存尾段；结束后保持暂停，不自动恢复接着标准源的输入。
仅进入校准页不改变设备；设备表回读在主动刷新或校准操作后进行，不阻塞开始或继续采集。

校准总览分通道/档位/频点，绘制标定映射和相对基础直线的修正曲线。
修正曲线不是独立实测 INL 或精度证明。任务显示真实阶段、频点、主机等待时间，
不伪造设备逐点百分比；停止后续频点不取消当前设备校准。
保存结果区分已保存、明确失败、结果未知。浏览器网络错误不得用新操作 ID 重做校准；
通过原操作 ID 查询或重试。服务器重启后未完成操作标记未知，不自动重复执行。

### 电流及本地计算扩展

`dvm_sdk.transforms` 是独立的批量后处理 API，默认是电压；内置电流 `I=V/R`。
`resistance_ohm` 必须有限正数；`output_scale=1000, unit='mA'` 可显示 mA。
`unit` 自定义只改变标签，不隐含数值倍率。计算结果不覆盖原始电压或设备校准。

可信本地 Python 包可注册 `dvm.transforms` entry point，导出字典：
`id/version/name/unit/parameters/apply`。`apply(volts, parameters)` 接收一维数组，返回同长
实数数组；必须无状态、逐点、保持顺序，不能依赖本次分块大小。插件不从浏览器上传，
也不提供 Python eval。具体字段与验证见 `sdk/dvm_sdk/transforms.py`。

线性变换能复用统计摘要；非线性变换逐点计算后再聚合。单次任意非线性查询有扫描上限，
过宽时明确要求缩小范围，不静默抽样。插件异常只影响派生查询，不影响原始录制。

### 开发与验收

```sh
uv run --locked --extra web --extra test python -W error -m unittest discover -s tests -q
npm --prefix frontends run build
npm --prefix frontends test
npm --prefix frontends run test:browser
# wheel 打包前必须先完成前端 build；运行时不需要 Node 或 CDN
uv build --wheel
```

单元测试中的数据为合成/模拟数据，不代表硬件无损。12.5kSPS 是当前总转换率，
不是两通道各 12.5k；2M/3Mbaud 尚未通过可靠性验收。浏览器端到端帧率、长时采集、
磁盘故障与真实仪表流程的验证结果应单独报告，不能用存储微基准代替。

当前实现边界：服务端波形取已提交数据，通常最多约250ms录制延迟，不把未落盘尾段伪装为已保存。
新记录的元数据和配置段附带最近一次校准回读及其时间（`source: cached`），未取得回读时
标记为 `source: not_read`。回读不是采集开始时核验的校准表，也不参与电压换算。
任意非线性扩展单次扫描最多262144点，
过宽查询应缩小范围；不是静默降采样。数据查询有合作式时限，可信插件自身不可被强行中止。
操作日志最多4096个任务，不淘汰旧ID后重新执行；到限明确拒绝新任务，可停止服务并归档数据目录。
日志损坏时禁用控制但保留历史查看，不自动清空日志继续操作。
最新值由查询返回视窗内最后一个真实已提交样本，与用于绘图的min/max包络分开；
不能把包络末尾的极值称为最后一次测量值。

### 稳定性分析

顶部「分析」进入独立的只读工作区，默认打开当前采集记录，也可在页内选历史记录。
直接在原始波形上拖选，不需要在测量页预先圈选。只有一个连续段时自动计算，跨段时在
图上点击编号选取子段。不跨配置、档位、暂停或缺样合并，
不用显示包络计算。分析页不实时跟随；「取最新」才更新采集中记录的快照，不改变选区，
也不影响仪表采集。原始波形、趋势、平均稳定性和频谱共用同一图位。图内滚轮缩放时间或
频率，Shift + 滚轮缩放 Y 轴，图外滚轮正常滚动页面。点击「固定为 A」后，在同一波形或
另一条记录圈选 B，对照结果在所选图中叠加。
报告采样率来自保存的每源采样周期，而不是串口到达时间；RAW 保持 code。

- 趋势：相对区间均值、1/10/60 s 分块均值、首尾等长窗口差、峰峰值和线性斜率。
- 平均稳定性：未去趋势的重叠 Allan 偏差。长时间端要求至少十个不重叠平均窗口，
  图中每点的重叠比较数不等同于独立样本数。
- 频谱：Hann 窗、50% 重叠、每窗去均值的单侧 Welch 谱，支持积分频带。
  0.1–10 Hz 的峰峰值用零相位数字带限后完整的 10 s 窗口，去掉两端各 10 s，
  报告窗口数、中位和最大值；不等同于指定模拟滤波器条件下的数据表规格。
  奈奎斯特带宽或频率分辨率不足时不报该频带的数值。

每组最多 1,048,576 个原始样本，请求时间上限 4 s（分块检查），同一服务最多一个
稳定性分析占用读线程，另外一个读线程仍供波形和历史请求使用。分析不自动调速，
不改变原始数据，也不从频谱峰或短接对照直接判定噪声来源。
