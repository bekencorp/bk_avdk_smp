# QSPI NAND 工厂烧录工程

* [English](./README.md)

## 工程概述

`qspi_nand_factory` 是 BK7259 的工厂专用工程，用于通过 UART 烧录外置 QSPI NAND
资源镜像。烧录代理与 FTL 运行在 CP，工厂固件不再提供 USB MSC 抽检。

- 烧录会话由 CP 直接占用 UART0，与上位机交互。
- CP 运行与主机工具协议兼容的 NAND agent，并通过编译 AP 侧源码直接驱动
  QSPI NAND 与 Dhara FTL（CP 侧不新增 FTL/QSPI 源文件目录）。
- 工厂 AP 镜像仅启动 AP 电源域（QSPI 控制器位于 AP 子系统），不再初始化
  QSPI、FTL 或 USB MSC。
- QSPI-0 上的设备侧 FatFS 关闭；只有 CP 的 agent 使用 FTL。
- 本固件不是出货镜像：烧录完成后必须再烧录量产固件（`projects/app`）。

完整打包与烧录流程见
`docs/bk7259/zh_CN/developer-guide/peripheral_resource/bk_qspi_nand_factory.rst`。

## 工程目录

- `ap/ap_main.c`：AP 入口（仅启动 AP 电源域）
- `cp/cp_main.c`：CP 入口、AP 启动与 FTL 初始化任务
- `ap/config/bk7259_ap/defconfig`：AP 精简配置（无 QSPI/FTL/USB MSC）
- `cp/config/bk7259/wipe.config`：wipe 镜像额外符号
- `cp/config/bk7259/defconfig`：CP 的 UART0 agent、QSPI NAND 与 FTL 配置
- `partitions/bk7259/auto_partitions.csv`：Flash 分区表

## 编译

在 SDK 根目录执行：

```text
./dbuild.sh make bk7259 PROJECT=qspi_nand_factory
```

`./tools/factory_image/make_factory_build.sh factory` 构建同一镜像，并额外执行
工厂符号检查（需先构建量产镜像）。

wipe 镜像（破坏性，仅作为擦除预处理）：

```text
./tools/factory_image/make_factory_build.sh factory_wipe
```

单独加 `BK_CONFIG_FILE=wipe` 只是给生成的 sdkconfig 改名，不会打开
`CONFIG_NAND_FACTORY_WIPE`；该符号由脚本写入，且脚本需要先构建量产镜像
（`./dbuild.sh make bk7259 PROJECT=app`）。

产物：

```text
build/bk7259/qspi_nand_factory/bk7259/app.bin        # CP
build/bk7259/qspi_nand_factory/bk7259_ap/app.bin     # AP
build/bk7259/qspi_nand_factory_wipe/bk7259/app.bin   # wipe CP
build/bk7259/qspi_nand_factory_wipe/bk7259_ap/app.bin
```

`tools/factory_image/` 下的打包脚本会构建这两个变体并生成 `SPND_DL.` 合并 bin。

## 运行

先烧录烧录专用合并 bin，再烧录量产固件。工厂固件只负责 UART 烧录；需要挂载
NAND 卷抽检时，请使用烧录了量产固件的设备或后续工序。
