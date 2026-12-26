# ADMX3652

**English** · [简体中文](README.md)

Firmware and host tools for the [Analog Devices ADMX3652](https://www.analog.com/en/products/admx3652.html) dual-channel digital voltmeter. Run Apache NuttX on the meter, record voltages over UART, and inspect both channels in a browser.

Use `dvmctl` to capture CSV files, the Python SDK to automate a test bench, or the web interface to compare live traces and replay recordings. The firmware supports automatic and manual ranging, self-calibration, and multipoint calibration with an external reference.

![CH0 voltage fluctuations and statistics during a DC reference measurement](docs/images/dc-reference.png)

**DC reference measurement** · CH0 measured a 0.123002 V reference at x10 gain. This replay shows 25 consecutive samples spanning 4.8 seconds. The sample standard deviation was **113 nV** and the peak-to-peak variation was **477 nV**. These figures include the source, wiring and meter. They describe this recording only.

## Get the source

```sh
git clone --recurse-submodules https://github.com/XuNeo/admx3652.git
cd admx3652
```

After switching revisions, run `git submodule update --init --recursive` from the repository root to restore the matching dependencies.

## Capture two seconds of CH0

Use a board running the matching firmware. For a new board, read [Before flashing](#before-flashing) first. On Linux, install Python 3.10 or later and [uv](https://docs.astral.sh/uv/). Replace `/dev/ttyUSB0` with the meter's serial port. The firmware uses USART1 at 921600 baud, 8N1.

```sh
cd sdk
uv sync
PORT=/dev/ttyUSB0
uv run dvmctl --device "$PORT" get
uv run dvmctl --device "$PORT" capture --channels ch0 --rate 1000 \
  --ch0-gain x1 --seconds 2 --output samples.csv
uv run dvmctl --device "$PORT" stop
```

`get` prints the device configuration as JSON. Open the new `samples.csv` and look for `voltage_v`. The firmware applies the active calibration. Add `--raw` to capture ADC codes before correction.

`--rate` sets the requested ADC rate. Check the final statistics on stderr for actual throughput and gaps. When capture ends, the device pauses transmission. The separate `stop` command stops conversion.

### Python and calibration

From `sdk/`, run `uv run python` and read the same configuration through the SDK.

```python
from dvm_sdk import Session

with Session.open("/dev/ttyUSB0") as meter:
    print(meter.get_config())
```

Inspect the stored calibration tables without changing them.

```sh
uv run dvmctl --device "$PORT" calibrate ch0 self list
uv run dvmctl --device "$PORT" calibrate ch0 ext list
```

### Live view and replay

Use one serial client at a time. With Node.js and npm installed, run these commands from `sdk/` in the same terminal.

```sh
npm --prefix frontends ci
npm --prefix frontends run build
uv run --extra web dvmctl serve --device "$PORT" \
  --host 127.0.0.1 --port 8080 --data-dir "$HOME/dvm-recordings"
```

Open `http://127.0.0.1:8080` in a browser on the same machine. Omit `--device "$PORT"` to browse saved recordings without a meter.

## Build the firmware

On Linux, install GNU Make, CMake, Ninja, Arm GNU Toolchain, ccache, Python 3.10+, Kconfiglib and genromfs. Host tests also need a native C compiler. The top-level Makefile invokes CMake and Ninja. Run each target from the repository root. Building leaves the board untouched.

```sh
make
make CONFIG=dvm-nsh
make host
```

| Configuration | Startup | Firmware | Free program Flash | Static RAM |
| --- | --- | ---: | ---: | ---: |
| `dvm` (default) | NuttX starts the measurement service directly | 84,160 B | 30,528 B | 5,468 B |
| `dvm-nsh` | NSH runs `rcS` and starts the service in the background | 113,060 B | 1,628 B | 5,808 B |

These reference builds used Arm GNU 13.3.1 and a 112 KiB program partition. Static RAM excludes runtime heap and stack growth. Both configurations retain assertions, RTT logging and bidirectional UART DMA.

Use `dvm` for normal operation. Choose `dvm-nsh` for on-device debugging. The UART starts in binary protocol mode in both builds. To open NSH on the debug build, run this command from `sdk/`.

```sh
uv run dvmctl --device "$PORT" shell
```

Type `help` to list commands, `ls /data` to inspect calibration files, and press `Ctrl-]` to return to the host. This build includes `dvmcal` and omits ProcFS, `ps` and `free`.

Find the images (`nuttx.bin`, `nuttx.hex`), ELF (`nuttx`) and link map (`nuttx.map`) in `build/<configuration>/`. Host tests run in `build/host/`.

```sh
make clean                     # Clean the default build and keep its configuration
make clean CONFIG=dvm-nsh   # Clean only the NSH build
make distclean                 # Remove both firmware build trees and build/host
```

Save any local configuration changes before `distclean`. A regular `clean` may leave an old map or manifest behind.

## Before flashing

> **Back up the full Flash contents and calibration data before programming or first boot.** Both configurations mount LittleFS with `autoformat`. A mount failure can erase the calibration partition even when programming preserved it.

- The STM32F103CB runs at **112 MHz**, above its rated frequency, to supply a 16 MHz ADC clock. Verify that the board and clock configuration match your hardware.
- Program only the first 112 KiB starting at `0x08000000`. Reserve the last 16 KiB starting at `0x0801C000` for `/data`. Avoid a full-chip erase.

See the [SDK guide](sdk/README.md) and [wire protocol](src/wire/README.md) for details (in Chinese).

## Source layout

| Path | Contents |
| --- | --- |
| `src/` | Measurement service, calibration and binary protocol |
| `boards/` | Board initialization, clock setup, linker script and NuttX configurations |
| `sdk/` | Python SDK, CLI, web server, browser UI and their tests |
| `tools/` | Bench automation, including external reference calibration |
| `tests/` | Host tests for the firmware and protocol |
| `kernel/nuttx/` | [XuNeo/incubator-nuttx](https://github.com/XuNeo/incubator-nuttx), including the AD7175 and AD5121 drivers |
| `kernel/apps/` | [XuNeo/incubator-nuttx-apps](https://github.com/XuNeo/incubator-nuttx-apps) |
| `docs/`, `licenses/` | Documentation, license texts and notices |

The top-level repository pins both forks by commit. The NuttX fork pins [LittleFS](https://github.com/XuNeo/littlefs) and [SEGGER RTT](https://github.com/XuNeo/RTT) as nested submodules. Once the toolchain and recursive checkout are in place, both firmware builds work offline.

## License

This is an independent project. Unless otherwise noted, original code, documentation and configuration files are available under the [MIT + NO CLAUDE License (MITNC-1.0)](LICENSE). This source-available license excludes Anthropic and other parties defined in the license. Redistributions must retain the required notices and exclusion terms.

Files derived from NuttX retain their original license and notices. See [Apache License 2.0](licenses/Apache-2.0.txt) and [NuttX NOTICE](licenses/NuttX-NOTICE.txt). Submodules and third-party dependencies retain their own licenses.
