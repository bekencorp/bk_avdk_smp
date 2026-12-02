#!/usr/bin/env bash
#
# Build the factory provisioning firmware, fat.img and the files the line
# needs:
#
#   BK7259_app_factory_nand.bin  provisioning merged bin (SPND_DL.). Stage 1
#                                writes the temporary provisioning firmware;
#                                Stage 2 writes fat.img into the QSPI NAND.
#   BK7259_app_nand_wipe.bin     plain wipe firmware. Erases the whole NAND
#                                FTL partition at boot; optional pre-step.
#   BK7259_app_production.bin    production all-app.bin. Flash it LAST: it
#                                replaces the provisioning firmware and keeps
#                                the NAND image.
#
# Flash order:
#   [BK7259_app_nand_wipe.bin -> wait for the "factory wipe" log ->]
#   BK7259_app_factory_nand.bin -> BK7259_app_production.bin
#
#   ./tools/factory_image/ci_provision.sh <resource_dir> <sector_count> [out_dir] [fat_type]
#
# sector_count is the FTL logical sector count (512B units) and must be a
# multiple of 8 (4KB). fat_type is auto (default), 12, 16 or 32; auto picks
# the type that accepts the size: 40960 sectors = 20 MiB -> FAT16,
# 10240 sectors = 5 MiB -> FAT12.

set -euo pipefail

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SOC=bk7259

if [ $# -lt 2 ]; then
	echo "usage: $0 <resource_dir> <sector_count> [out_dir] [fat_type]" >&2
	exit 2
fi

RES_DIR=$(cd "$1" && pwd)
SECTORS=$2
OUT_DIR=${3:-"$ROOT/release"}
OUT_DIR=$(mkdir -p "$OUT_DIR" && cd "$OUT_DIR" && pwd)
FAT_TYPE=${4:-auto}

# Same "<hash>  <name>" format the Python tools write next to their outputs.
write_sha256() {
	( cd "$(dirname "$1")" && sha256sum "$(basename "$1")" > "$(basename "$1").sha256" )
}

case "$FAT_TYPE" in
	auto|12|16|32) ;;
	*)
		echo "fat_type must be auto, 12, 16 or 32" >&2
		exit 2
		;;
esac

case "$SECTORS" in
	''|*[!0-9]*)
		echo "sector_count must be a positive integer" >&2
		exit 2
		;;
esac
if [ $((SECTORS % 8)) -ne 0 ]; then
	echo "sector_count must be a multiple of 8 (4KB cluster)" >&2
	exit 2
fi

# Build the production image first: make_factory_build.sh uses its .nm files to
# prove the factory agent never leaks into the shipping firmware, and the
# package must never pair a fresh factory bin with a stale production image.
echo "==> 1/7 build production firmware"
(cd "$ROOT" && ./dbuild.sh make "$SOC" PROJECT=app)

echo "==> 2/7 build factory firmware"
"$ROOT/tools/factory_image/make_factory_build.sh" factory

echo "==> 3/7 build fat.img ($SECTORS sectors, fat_type=$FAT_TYPE)"
python3 "$ROOT/tools/factory_image/mk_fat_image.py" \
	--src "$RES_DIR" \
	--out "$OUT_DIR/fat.img" \
	--sectors "$SECTORS" \
	--fat "$FAT_TYPE" \
	--label BKNAND \
	--cluster 4096 \
	--manifest "$OUT_DIR/fat_manifest.json" \
	--chip "$SOC" \
	--project app \
	--force

echo "==> 4/7 build SPND_DL. merged bin"
python3 "$ROOT/tools/factory_image/mk_spnd_merged_bin.py" \
	--app "$ROOT/build/$SOC/qspi_nand_factory/package/all-app.bin" \
	--image "$OUT_DIR/fat.img" \
	--manifest "$OUT_DIR/fat_manifest.json" \
	--inner-size 0x800000 \
	--nand-size 0x4000000 \
	--nand-start 0 \
	--out "$OUT_DIR/BK7259_app_factory_nand.bin" \
	--chip "$SOC" \
	--project app \
	--force

echo "==> 5/7 build factory wipe firmware"
"$ROOT/tools/factory_image/make_factory_build.sh" factory_wipe

# The wipe image is a plain firmware, not a NAND merged bin: it only erases the
# partition at boot and carries no resource image. The provisioning bin and the
# production firmware always follow it, so no provisioned image is ever written
# while this firmware is installed.
echo "==> 6/7 collect the wipe firmware"
WIPE_APP="$ROOT/build/$SOC/qspi_nand_factory_wipe/package/all-app.bin"
[ -s "$WIPE_APP" ] || {
	echo "missing wipe firmware: $WIPE_APP" >&2
	exit 7
}
cp "$WIPE_APP" "$OUT_DIR/BK7259_app_nand_wipe.bin"
write_sha256 "$OUT_DIR/BK7259_app_nand_wipe.bin"

echo "==> 7/7 collect the production firmware to flash after provisioning"
PROD_APP="$ROOT/build/$SOC/app/package/all-app.bin"
[ -s "$PROD_APP" ] || {
	echo "missing production firmware: $PROD_APP" >&2
	exit 8
}
cp "$PROD_APP" "$OUT_DIR/BK7259_app_production.bin"
write_sha256 "$OUT_DIR/BK7259_app_production.bin"

echo "factory provisioning files ready:"
echo "  $OUT_DIR/BK7259_app_factory_nand.bin  provisioning (on-chip firmware + NAND image)"
echo "  $OUT_DIR/BK7259_app_nand_wipe.bin     erase only; optional pre-step"
echo "  $OUT_DIR/BK7259_app_production.bin    flash LAST; keeps the NAND image"
echo
echo "flash order: [wipe -> wait for the 'factory wipe' log ->] provisioning bin -> production firmware"
