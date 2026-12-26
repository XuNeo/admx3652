# ADMX3652

[English](README.en.md) · **简体中文**

面向 [ADI ADMX3652](https://www.analog.com/en/products/admx3652.html) 双通道数字电压表的固件和上位机工具。设备运行 Apache NuttX，通过串口将测量数据传给电脑，在浏览器里就能同时观察两路电压。

用 `dvmctl` 可将采样数据保存为 CSV，用 Python SDK 可编写自动化测试，用 Web 工作台可对比实时波形、回放历史记录。固件支持自动和手动量程切换、自校准，以及使用外部标准源进行多点校准。

![CH0 测量直流标准源时的电压波动与区间统计](docs/images/dc-reference.png)

**直流标准源实测** · CH0 接入 0.123002 V 标准源，增益设为 x10。上图回放了连续 25 个采样点，首尾相隔 4.8 秒。样本标准差为 **0.113 微伏**，峰峰值为 **0.477 微伏**。这些波动包含标准源、接线和仪表的共同影响，不能单独用来评估仪表精度。

## 获取源码

```sh
git clone --recurse-submodules https://github.com/XuNeo/admx3652.git
cd admx3652
```

切换主仓版本后，在仓库根目录运行 `git submodule update --init --recursive`，即可恢复配套的依赖版本。

## 采集 CH0 两秒钟的电压

以下示例适用于已运行配套固件的设备。首次烧录请先阅读[烧录前须知](#烧录前须知)。在 Linux 上安装 Python 3.10 或更高版本和 [uv](https://docs.astral.sh/uv/)，将 `/dev/ttyUSB0` 换成电压表对应的串口。固件使用 USART1，串口参数为 921600 波特、8N1。

```sh
cd sdk
uv sync
PORT=/dev/ttyUSB0
uv run dvmctl --device "$PORT" get
uv run dvmctl --device "$PORT" capture --channels ch0 --rate 1000 \
  --ch0-gain x1 --seconds 2 --output samples.csv
uv run dvmctl --device "$PORT" stop
```

`get` 以 JSON 输出当前设备配置。打开新生成的 `samples.csv`，查看 `voltage_v` 列即可读到设备按当前校准配置换算的电压。需要查看校正前的 ADC 原始码时，在采集命令中加上 `--raw`。

`--rate` 指定请求的 ADC 采样率。实际接收速率和数据缺口可在采集结束后查看终端的统计输出。采集结束时设备只暂停发送数据，最后一条 `stop` 命令才会停止 ADC 转换。

### Python 接口与校准表

在 `sdk/` 下运行 `uv run python`，通过 SDK 读取同一份设备配置。

```python
from dvm_sdk import Session

with Session.open("/dev/ttyUSB0") as meter:
    print(meter.get_config())
```

下列命令只读取 CH0 已保存的自校准表和外部校准表，不会改写校准数据。

```sh
uv run dvmctl --device "$PORT" calibrate ch0 self list
uv run dvmctl --device "$PORT" calibrate ch0 ext list
```

### 实时波形与历史回放

同一串口一次只供一个客户端使用。安装 Node.js 和 npm 后，在同一终端的 `sdk/` 目录运行以下命令。

```sh
npm --prefix frontends ci
npm --prefix frontends run build
uv run --extra web dvmctl serve --device "$PORT" \
  --host 127.0.0.1 --port 8080 --data-dir "$HOME/dvm-recordings"
```

在本机浏览器打开 `http://127.0.0.1:8080`。去掉 `--device "$PORT"` 后，无需连接电压表也能查看已保存的记录。

## 构建固件

在 Linux 上安装 GNU Make、CMake、Ninja、Arm GNU Toolchain、ccache、Python 3.10 或更高版本、Kconfiglib 和 genromfs。运行主机测试还需要本机 C 编译器。顶层 Makefile 调用 CMake 和 Ninja。回到仓库根目录执行以下命令，构建过程不会烧录设备。

```sh
make
make CONFIG=dvm-nsh
make host
```

| 配置 | 启动方式 | 固件大小 | 程序区剩余 Flash | 静态 RAM |
| --- | --- | ---: | ---: | ---: |
| `dvm`（默认） | NuttX 直接启动测量服务 | 84,160 B | 30,528 B | 5,468 B |
| `dvm-nsh` | NSH 执行 `rcS`，在后台启动测量服务 | 113,060 B | 1,628 B | 5,808 B |

上表为使用 Arm GNU 13.3.1 构建的参考值，按 112 KiB 程序区计算余量。静态 RAM 未计入运行时增加的堆栈占用。两套配置都保留断言、RTT 日志和串口双向 DMA。

默认使用 `dvm`。需要在设备上调试时，选用 `dvm-nsh`。启动后串口仍使用 DVM 二进制协议。在 `sdk/` 目录运行以下命令进入 NSH。

```sh
uv run dvmctl --device "$PORT" shell
```

输入 `help` 查看命令，用 `ls /data` 查看校准文件，按 `Ctrl-]` 返回主机终端。该配置包含 `dvmcal`，未启用 ProcFS、`ps` 和 `free`。

在 `build/<配置名>/` 下可以找到烧录镜像 `nuttx.bin`、`nuttx.hex`，调试用的 ELF 文件 `nuttx`，以及链接映射文件 `nuttx.map`。主机测试在 `build/host/` 中运行。

```sh
make clean                     # 清理默认构建产物，保留配置
make clean CONFIG=dvm-nsh   # 仅清理 NSH 构建产物
make distclean                 # 删除两套固件构建目录和 build/host
```

执行 `distclean` 前请保存本地修改过的配置。普通 `clean` 可能保留旧的 map 或 manifest 文件。

## 烧录前须知

> **烧录或首次启动前，请备份整片 Flash 和校准数据。** 两套配置挂载 LittleFS 时均启用了 `autoformat`。即使烧录时保留了校准分区，启动时挂载失败仍可能导致该分区被格式化。

- 为提供 16 MHz ADC 时钟，板级配置将 STM32F103CB 超频至 **112 MHz**，超出芯片额定频率。请先核对实物板卡和时钟配置。
- 仅烧写从 `0x08000000` 开始的前 112 KiB。从 `0x0801C000` 开始的最后 16 KiB 留给 `/data`，请避免整片擦除。

更多细节见 [SDK 使用说明](sdk/README.md) 和 [串口协议](src/wire/README.md)。

## 目录结构

| 路径 | 内容 |
| --- | --- |
| `src/` | 测量服务、校准算法和二进制协议 |
| `boards/` | 板级初始化、时钟配置、链接脚本和 NuttX 配置 |
| `sdk/` | Python SDK、命令行工具、Web 服务、浏览器界面及配套测试 |
| `tools/` | 测试台自动化脚本，包括外部标准源校准 |
| `tests/` | 在主机上运行的固件和协议测试 |
| `kernel/nuttx/` | [XuNeo/incubator-nuttx](https://github.com/XuNeo/incubator-nuttx)，包含 AD7175 和 AD5121 驱动 |
| `kernel/apps/` | [XuNeo/incubator-nuttx-apps](https://github.com/XuNeo/incubator-nuttx-apps) |
| `docs/`、`licenses/` | 文档、许可证和版权声明 |

主仓按提交固定两个 fork 的版本。NuttX fork 通过嵌套子模块固定 [LittleFS](https://github.com/XuNeo/littlefs) 和 [SEGGER RTT](https://github.com/XuNeo/RTT)。装好工具链并递归检出源码后，两套固件均可离线构建。

## 许可

本项目由开发者独立维护。除另有声明外，项目原创代码、文档和配置采用 [MIT + NO CLAUDE 许可证（MITNC-1.0）](LICENSE)。这是一份源码可用许可证，Anthropic 等条款列明的排除方不获授权。再分发时须保留许可要求的声明及排除条款。

源自 NuttX 的文件保留原有许可和版权声明，详见 [Apache License 2.0](licenses/Apache-2.0.txt) 和 [NuttX NOTICE](licenses/NuttX-NOTICE.txt)。各子模块和第三方依赖沿用各自的许可证。
