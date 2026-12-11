# UniXNU-dagu

English follows the Chinese section.

这是小米平板 5 Pro 12.4（代号 **dagu**，中国区 Wi-Fi 机型 **22081281AC**）的 UniXNU **源码 / 移植骨架**，不是一份已经能启动或刷写的镜像。

**当前状态：骨架 / 已收集公开输入 / 尚未启动。** 在 bootloader 解锁之前，本仓库不能用于刷写。官方绑定解锁目前关闭。本仓库不提供非官方解锁或刷写步骤。

This is a UniXNU **source / porting skeleton** for the Xiaomi Pad 5 Pro 12.4 (codename **dagu**, China-region Wi-Fi model **22081281AC**). It is not a bootable or flashable image.

**Status: skeleton / public inputs collected / not booted.** This repository cannot be flashed until the bootloader is unlocked. Official bind/unlock is currently closed. This repository does not provide unofficial unlock or flashing instructions.

## Board

| | |
| --- | --- |
| Device | Xiaomi Pad 5 Pro 12.4 / 小米平板 5 Pro 12.4 |
| Codename | `dagu` |
| Model | 22081281AC (China-region Wi-Fi) |
| SoC | Qualcomm SM8250-AC (Snapdragon 870), Adreno 650, octa-core Kryo 585 |
| Display | IPS, 1600×2560, 120 Hz, dual DSI L81A (`dsi-panel-l81a-42-04-0a`), HDR in the panel DTS; ~8-bit DSC pipeline |
| RAM | 6 GB / 8 GB / 12 GB SKUs — **do not pin a single `dram_size`** |
| Battery | ~10000 mAh, non-removable (public device documentation) |
| USB | SuperSpeed + DisplayPort PHY enabled in the stock dagu DTS (USB 3 / video out) |
| Wireless | QCA6390 Wi-Fi / Bluetooth (`qcom,cnss-qca6390` / `qca,qca6390`). Cellular is not applicable |
| Target OS | **iPadOS 17.7.11** (`ipados-17.7.11-21H461`), **arm64**. iPadOS 27 and macOS 27 / arm64e are not selected |

Format 2 layout, created from the official `UniXNU/examples/device` template, then retargeted to SM8250-AC and the same iPadOS 17 / arm64 profile used by the elish and enuma community ports.

## Clone

The published default branch and revision will be recorded after the initial push. Until then, from a sibling checkout of UniXNU:

```sh
git clone https://github.com/UniXNU/UniXNU.git
git clone https://github.com/wayyoungboy/UniXNU-dagu.git
cd UniXNU
./unixnu defconfig dagu_defconfig -D ../UniXNU-dagu
./unixnu fetch -D ../UniXNU-dagu
./unixnu status --json -D ../UniXNU-dagu
python3 scripts/porting-record.py check --device ../UniXNU-dagu
```

On the Linux build box that produced this skeleton, `./unixnu defconfig dagu_defconfig`, `./unixnu fetch` and `python3 scripts/porting-record.py check` succeeded, and `unixnu.lock` is committed. Host steps that need Xcode, the `iphoneos` SDK, `hdiutil` or `--skip-setup` must be run on macOS (or the official UniXNU macOS GitHub runner). This work was not done on a local Mac.

See [Requirements](https://unixnu.com/guide/requirements) and [Building](https://unixnu.com/building).

## Official guides

- [Port a device](https://unixnu.com/porting/steps)
- [Device repository](https://unixnu.com/porting/device-repository)
- [Porting records](https://unixnu.com/porting/records)
- [Requirements](https://unixnu.com/guide/requirements)
- [Building](https://unixnu.com/building)
- Closest community ports: [elish](https://unixnu.com/devices/elish) ([hpadmx/UniXNU-elish](https://github.com/hpadmx/UniXNU-elish)), [enuma](https://unixnu.com/devices/models/enuma)

`porting.toml` is the maintainer and agent record. The central catalog workflow discovers public repositories with the `unixnu` topic.

## What is filled, and what is still TODO

Filled from sources that were actually opened:

- Board identity, SoC, iPadOS 17 / arm64 profile, format 2 file layout
- SoC feed URL and commit `166235ec2480ff0992627b7aafa15c65ce6b4efa` (`FFT-infra/UniXNU-sm8250-common`)
- CPU map, PSCI, GICv3 and UFS / A650 register windows from that SoC include
- `qcom,board-id = <51 0>` from the stock dagu overlay
- Panel, touch, backlight, USB/DP, WLAN regulator overrides and battery/Kconfig inventory from the stock dagu DTS

Explicit TODOs (not guessed):

- DRAM size / `payload.dram_size` for the target SKU (6 / 8 / 12 GB)
- Userdata GPT `first_lba` / `last_lba` / `lba_bytes` (do not copy elish or enuma)
- Reserved-memory / splash nodes, UniXNU boot-image header parameters
- Firmware member names and SHA-256 values; a `uefi-dagu` package
- Whether an NT36523 touch SKU exists (Kconfig is on, no node in the opened dtsi)
- Live `qcom,msm-id` revision on the target unit

## Sources

Credit and citations (paths and commits are also in `dts/dagu.dts` and `porting.toml`):

- Official template: [UniXNU/UniXNU `examples/device`](https://github.com/UniXNU/UniXNU)
- SoC feed: [FFT-infra/UniXNU-sm8250-common](https://github.com/FFT-infra/UniXNU-sm8250-common) `@166235ec`
- [LineageOS/android_kernel_xiaomi_sm8250](https://github.com/LineageOS/android_kernel_xiaomi_sm8250) `@6b34d24765327d746074c8e53b5ad0d24a51acc7` — `dagu-sm8250-overlay.dts`, `dagu-sm8250.dtsi`, `dsi-panel-l81a-42-04-0a-video.dtsi`, `xiaomi-sm8250-common.dtsi`, `dagu.config`
- [MiCode/kernel_devicetree](https://github.com/MiCode/kernel_devicetree) branch `dagu-s-oss` `@67080b597df1100b7813bcfc9cf80aa9bc05766d`
- [Rinko-Studio/android_device_xiaomi_dagu](https://github.com/Rinko-Studio/android_device_xiaomi_dagu) `@66695faea165da63e7a8eac781ea2241df06a6dd` — SKU, battery and display specifications
- Structural references only: [hpadmx/UniXNU-elish](https://github.com/hpadmx/UniXNU-elish), [wh1stl3/UniXNU-enuma](https://github.com/wh1stl3/UniXNU-enuma), [Tlrenhb/UniXNU-enuma](https://github.com/Tlrenhb/UniXNU-enuma). Unique board wiring and measured results were not copied.

## License

Board files in this repository follow the official UniXNU device-template terms (BSD-2-Clause-Patent on the DTS header). Upstream Linux / Xiaomi device-tree material remains under its original licenses and is only cited, not vendored.
