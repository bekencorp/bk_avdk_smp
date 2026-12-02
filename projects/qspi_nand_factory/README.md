# QSPI NAND Factory Provisioning Project

* [中文](./README_CN.md)

## Overview

`qspi_nand_factory` is a factory-only BK7259 project that provisions an external
QSPI NAND resource image over UART. The provisioning agent and FTL run on the
CP; the factory firmware no longer exposes a USB MSC sampling LUN.

- The CP owns UART0 and talks to the host directly during a session.
- The CP runs the host-compatible NAND agent and drives QSPI NAND + the Dhara FTL
  by compiling the AP-side sources (no duplicated FTL/QSPI source tree under cp/).
- The factory AP image only boots the AP power domain (the QSPI controller lives
  there) and no longer initialises QSPI, the FTL or USB MSC.
- Device-side FatFS on QSPI-0 is disabled; only the CP agent uses the FTL.
- This firmware is not a shipping image: always flash the production firmware
  (`projects/app`) afterwards.

See `docs/bk7259/<lang>/developer-guide/peripheral_resource/bk_qspi_nand_factory.rst`
for the full packaging and flashing flow.

## Project layout

- `ap/ap_main.c`: AP entry (boots the AP power domain only)
- `cp/cp_main.c`: CP entry, AP startup and the FTL initialisation task
- `ap/config/bk7259_ap/defconfig`: slim AP configuration (no QSPI/FTL/USB MSC)
- `cp/config/bk7259/wipe.config`: extra symbol for the wipe image
- `cp/config/bk7259/defconfig`: CP UART0 agent, QSPI NAND and FTL configuration
- `partitions/bk7259/auto_partitions.csv`: flash partition layout

## Build

Run from the SDK root:

```text
./dbuild.sh make bk7259 PROJECT=qspi_nand_factory
```

`./tools/factory_image/make_factory_build.sh factory` builds the same image and
also runs the factory symbol guards (it needs the production image built
first).

Wipe image (destructive, erase pre-step only):

```text
./tools/factory_image/make_factory_build.sh factory_wipe
```

`BK_CONFIG_FILE=wipe` alone only renames the generated sdkconfig; the script
applies `CONFIG_NAND_FACTORY_WIPE` and needs the production image built first
(`./dbuild.sh make bk7259 PROJECT=app`).

Outputs:

```text
build/bk7259/qspi_nand_factory/bk7259/app.bin        # CP
build/bk7259/qspi_nand_factory/bk7259_ap/app.bin     # AP
build/bk7259/qspi_nand_factory_wipe/bk7259/app.bin   # wipe CP
build/bk7259/qspi_nand_factory_wipe/bk7259_ap/app.bin
```

The packaging scripts under `tools/factory_image/` build these two variants and
produce the merged `SPND_DL.` bin.

## Run

Flash the provisioning merged bin, then flash the production firmware. The
factory firmware only handles the UART provisioning; use a device running the
production firmware (or a later process step) for NAND sampling.
