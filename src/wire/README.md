# DVM 串口线协议

每帧是 `HDLC(正文 + FCS16 LE) + 7E`。正文和 FCS 内的 `7E`、`7D` 分别
转义为 `7D 5E`、`7D 5D`；空帧忽略。CRC-16/IBM-SDLC 覆盖整个正文，
初值 `ffff`，反射多项式 `8408`，最终异或 `ffff`。`123456789` 的 FCS 为 `906e`。

| 方向 | 正文 |
| --- | --- |
| 仪表到主机 DATA | `flags / 代次 u8 / 序号 u16 LE / 1 至 64 条逻辑来源记录` |
| 主机到仪表 COMMAND | `40\|op / 请求 ID u8 / 可选参数` |
| 仪表到主机 RESPONSE | `80\|status / 同一请求 ID / 可选快照或校准结果` |
| 仪表到主机 EVENT | `c1 / 14 B 快照`（STATE_CHANGED）、`c2 / 1..64 B 终端数据`（SHELL_DATA）、`c3`（SHELL_CLOSED） |

- DATA flags bit 0 为 VOLTAGE，bit 1 为 GAP，其他位为 0。GAP 表示采集不连续，
  丢点数可能未知，不另发错误包。每条记录是 `channel u8 / value 4 B LE`：
  VOLTAGE 为 1 时，value 是设备已换算的有符号 Q26 电压（`i32 / 2^26` V）；
  为 0 时，value 是零扩展的 24 位原始 ADC 码，不含状态字节，不做校准或 AZ 修正。
  channel 是逻辑来源：0/1 输入、2/3 AZ、4/5 预充电、6/7 参考源、8/9 DAC、10/11 参考地。
  保留 FIFO 顺序，不按通道重排。点数由 `(正文长度 - 4) / 5` 得出，不传时间戳，
  正文最大 324 B。
- `op`：GET=1、SET=2、START=3、STOP=4、CALIBRATE=5、GET_CALIBRATION=6。SET 由一个或多个
  `id / value` 依次拼接。参数 ID：通道掩码=1、转换率 mHz=2、CH0 档位=3、
  CH1 档位=4、CH0 自动档=5、CH1 自动档=6、自动零点=7、预充电=8、DAC=10、RAW=11（0/1）；
  旧输入模式 ID=9 已移除。通道选择为 12 位逻辑来源掩码，以 2 B LE 传输；
  转换率为 4 B LE，其余 1 B。COMMAND 正文最多 27 B，加 FCS 和末尾 `7E` 最长 59 B。
- START 恢复 DATA，STOP 停止采集并处理已排队的转换结果。PAUSE_DATA=13 只暂停 DATA 外发，
  不停止 ADC。三条命令都无参数。
- `status`：OK=0、INVALID=1、BUSY=2、FAILED=3。RESPONSE 固定 2 B 头，
  可附 14 B 快照或下文定义的校准字段。
  FCS 错误、转义错误、方向错误、超长及不够最小头长的帧直接丢弃，不回 ACK；
  合法帧的命令语义和 ACK 由 service 处理。

快照 14 B：`[0]` 代次；`[1]` flags，bit 0/1 表示使用物理路径，bit 2 至 7
依次 RUN、AGC0、AGC1、AZ、PC、RAW；`[2]` 低两位 CH0 实际档位，bit 3:2 CH1 档位；
`[3]` DAC；`[4:6]` 用户选择的逻辑来源 u16 LE；`[6:10]` 实际转换率 mHz LE；
`[10:14]` 完整扫描周期 ns LE。AZ/PC 为所选外部输入自动插入采样槽，不改变用户选择掩码。
仪表写命令用命令码和请求 ID 一起识别重传。最近完成的写命令若两者相同且参数一致，返回缓存的结果。参数不同则返回 INVALID。命令码不同的请求可复用同一 ID。查询不替换写命令缓存。

SET 从明确的默认配置开始，参数不继承上次状态；请求中重复参数仍拒绝。RAW 默认 0。
同物理路径多来源使用 1 ms MUX settling delay；硬件最多八槽（包含自动 AZ/PC）。
旧版 12 B 快照与单字节通道参数不兼容，固件和 SDK 必须配套。

## 外部直流校准

- CALIBRATE 参数为 `通道 u8（0/1）/ 标准源实际电压 u32 LE（微伏）/ 可选 gain u8`。
  值为 0 时校零；省略 gain 时把非零值匹配到 0.2 V（x10）、2 V（x1）或 10 V（x0.1）的标称点。
  选点区间是标称值正负 10%，且硬上限为 10 V，不是输入实测的容差。显式 gain 可用于指定档位并记录区间内点。
- 结果为 `原因 u8 / CH0 raw_code i32 LE / CH1 raw_code i32 LE / 上下文 u8`。
  `raw_code` 是原始粗测 ADC 码 `0x000000` 至 `0xffffff`，不是微伏；`-2147483648`
  表示无读数。原因：0 保存成功、1 参考值非法、2 未校零、3 ADC 数据或硬件错误、
  4 不稳定、5 输入偏差、6 存储失败、7 系数或复测不合格；8 保留为旧版缺少输入容差状态，新版固定容差不再返回。
  上下文低两位是首个错误原因涉及的通道掩码，位 2 至 3 是对应档位（0=x1、
  1=x0.1、2=x10）；无通道错误时上下文为 0。零点轮成功时返回最后检查的档位。
- 每条命令是独立的一轮。仪表停掉正常采集，先用默认 ADC 系数做输入检查，
  根据板级容差判断原始码是否落在预期区间，只校准所选通道并保存。所选通道必须先完成零点轮，零点轮一次扫完该通道三档；
  CH0 的零点不能授权 CH1 增益校准。未选通道的所有校准记录保持不变。成功回复代表
  该轮已持久化；正常采集保持停止。重发同一请求必须复用 ID；在服务缓存该请求期间，
  返回相同结果，不再次写入。校准表由设备用于非 RAW 的 DATA；SDK 不再换算或重复扣 AZ。

固定粗检范围：x1 满量程 2.1–2.6 V，x0.1 为 21–26 V，x10 为 0.21–0.26 V；
零点最大偏移 8388 ADC codes（单侧码域的 0.1%）。范围用于无校准 ADC 系数下
检查接线和输入是否合理，不是最终精度保证；实际输入硬上限仍为 10 V。
每个通道分别保存零点、三档配对校准和最多 8 个区间内点，并拥有独立的 A/B 文件。
旧共享表不读、不删；任一通道的表不可用时，另一通道仍可正常读写校准。

GET_CALIBRATION（opcode=6）：参数 `channel u8 / gain u8`，只读、不触发采样。
OK 回复 14 B：`flags u8 / zero_code u24 / reference_code u24 / reference_uv u32 / az_code u24`，
多字节均小端。flags bit0 为本通道已校零，bit1 为本档两点有效。仅零点有效时
zero_code 是最新 pending 零点，其余三个字段为零；两点有效时返回配对 active 零点、
标准电压码、实际微伏及 AZ 基线。存储不可用回复 FAILED，不伪装成无校准。

- GET_CAL_POINT=7：参数 `channel u8 / gain u8 / slot u8`（每通道独立 0 至 7，三档合计 8 个中间点）；回复 8 B：
  `code u24 / uv u32 / context u8`，`context = channel | (gain << 1)`，`uv=0` 表示无点。
- MANAGE_CAL=8：参数 `channel u8 / gain u8 / action u8 / value u8`。action 1 删除
  指定档位的 slot；action 2 清除，value 为 0 时清用户校准、为 1 时只清区间内点。
  清除可用 gain 255 选择该通道全部档位。

每阶段以 50 SPS 采集，丢弃前 16 点后平均 64 点。标准复测按候选两点换算要求 5 ppm 相对重复性加一个
ADC code 量化余量。这是校准重复性门限，不是全电压/全速率准确度保证。

## ADC 速率自校准

每个频点取 10 个 DAC 电平。每个电平先测 49.96 SPS 参考，再测目标速率，最后复测参考。
每阶段先丢弃 100 ms，再采集 200 ms。两段分别按设备实际转换率向上取整，
点数为 `ceil(actual_mhz × 时长毫秒 / 1000000)`。例如 49.96 SPS 的有效样本为 10 点，
59.92 SPS 为 12 点，12500 SPS 为 2500 点。前后参考合并后取均值，目标阶段独立取均值。

下表的长度均不含 2 B RESPONSE 头；多字节字段均为小端。

| 命令 | 参数 | 附加回复 |
| --- | --- | --- |
| SELF_CAL=9 | `channel u8 / request_mhz u32` | 6 B：`reason u8 / actual_mhz u32 / channel u8`；未成功时 `actual_mhz=0` |
| GET_SELF_CAL=10 | `channel u8 / slot u8 / 可选 actual_mhz u32` | slot 255：14 B 元数据；slot 0 至 9：`high_q u32 / low_q u32`（Q24.8） |
| CLEAR_SELF_CAL=11 | `channel u8 / 可选 actual_mhz u32` | 无 |
| GET_SELF_RATES=12 | `index u8` | 9 B：`count u8 / request_mhz u32 / actual_mhz u32`；index 从 0 开始 |

元数据为 `actual_mhz u32 / fingerprint u32 / valid u8 / count u8 / 保留 4 B`。
已存但失效的表返回 `valid=0, count=10`；无表返回全零。GET 省略速率或传 0 时查询当前速率；
CLEAR 省略速率或传 0 时清除该通道全部速率表，否则按实际速率精确匹配。

## UART Shell

| COMMAND | 参数 | 成功响应 |
| --- | --- | --- |
| `4e` SHELL_OPEN | 无 | `80 / ID` |
| `4f` SHELL_INPUT | 1 至 25 个原始字节 | 全量入队后 `80 / ID` |
| `50` SHELL_CLOSE | 无 | `80 / ID` |

- 单会话。已有会话时 OPEN 返回 BUSY。INPUT 队列空间不足时返回 BUSY、不写入任何字节；主机可用新 ID 重试。无会话时 INPUT 返回 FAILED。
- 主机逐条等待 Shell 命令响应。超时用同 ID、同正文重传；最近一条成功 Shell 请求不会因普通命令、校准状态变化或 NSH 自行退出而失去去重保护。
- `c2` 帧合并输出 stdout/stderr，无需 ACK。NSH 自行结束时，输出排空后发 `c3`；正文只有这一个类型字节，未转义正文加 FCS 恰为 3 B。主动 CLOSE 只回响应，不保证排空尚未发出的输出；已排入 UART 的帧保持原顺序。
- Shell 活跃时暂停 DATA 外发，不停止 ADC，也不改变之前的采集状态。结束后原本开启的数据流恢复，首个 DATA 标记 GAP。DVM 固件的 RTT 只输出日志，不启动交互 Shell。
- 固件接收端统一解帧、校验 FCS，再按帧类型和命令码分发。仪表操作进行中，新到的仪表请求返回 BUSY；同一在途请求的重传继续等原结果。Shell 的输入和关闭不占用仪表操作槽，校准中仍可交互。

## 验证向量

- GET，ID=`7e`：正文 `41 7e`，FCS `00 ca`，线上 `41 7d 5e 00 ca 7e`。
- CALIBRATE，ID=`7e`，CH0，0.199998 V：正文 `45 7e 00 3e 0d 03 00`，FCS `d1 70`，
  线上 `45 7d 5e 00 3e 0d 03 00 d1 70 7e`。
- DATA，GAP，代次=`2a`，序号=`fffe`，CH1=`ff7d7e`、CH0=`800001`：正文
  `02 2a fe ff 01 7e 7d ff 00 00 01 00 80 00`，FCS `12 e8`，线上
  `02 2a fe ff 01 7d 5e 7d 5d ff 00 00 01 00 80 00 12 e8 7e`。
- SHELL_CLOSED：正文 `c3`，FCS `ef 04`，线上 `c3 ef 04 7e`。

`dvm_wire` 只有常量、小端读写和可分段计算的 FCS，不实现 HDLC。固件的
`device/transport.c` 由同一个 service loop 独占，直接非阻塞读写 UART。
TX 借用 ADC 批次或 Shell 输出缓冲，每次最多编码 128 B 线上数据后批量写入，短写只重试未写部分；
尾 `7E` 入 UART 驱动后释放借用。RX 用 32 B 批读与 29 B 解码区（含 FCS），跨批读保留转义
状态，坏帧丢弃到下一个 `7E`。

在 `wire/` 中运行主机单测：

```sh
cmake -S . -B build -G Ninja
ninja -C build
ctest --test-dir build --output-on-failure
```
