#!/usr/bin/env python3
#
# Build the SPND_DL. merged binary understood by the existing host tool.
#
# Layout (all multi-byte header fields are big endian):
#   0x0000  8B    magic "SPND_DL."
#   0x0008  ..    global header, bin_num at 0x0012
#   0x0020  32B   image header 0: all-app.bin  (on-chip NOR)
#   0x0040  32B   image header 1: fat.img     (board QSPI NAND via FTL)
#   0x0060  ..    image data, located by each image's image_offset
#
# The host's load_bl1_all_app_bin() pads each image to 0x100 with 0xFF in
# memory and computes crc32_ver2(); the file itself stores no padding between
# images. NandDownload treats the last image as the outer NAND image.

import argparse
import hashlib
import json
import os
import struct
import sys
from pathlib import Path

SPND_MAGIC = b"SPND_DL."
GLOBAL_HEADER = 0x20
IMAGE_HEADER = 0x20
BIN_NUM_OFFSET = 0x12
IMAGE_TABLE = GLOBAL_HEADER
DATA_OFFSET = GLOBAL_HEADER + 2 * IMAGE_HEADER  # 0x60
ALIGN = 0x1000

IMAGE_HDR = struct.Struct(">IIII I 8s H H")
# partition_start, partition_size, start_address, image_offset,
# file_length, reserved[8], port_type, reserved2


def die(msg, code=2):
    print("ERROR: " + msg, file=sys.stderr)
    sys.exit(code)


def align_up(value, align=ALIGN):
    return (value + align - 1) // align * align


# Dhara FTL geometry used by the factory image (ap/components/dhara): 128 KiB
# blocks, 2 KiB pages (64 pages per block), 132-byte metadata, gc_ratio 8 and
# DHARA_MAX_RETRIES=8 blocks of safety margin. Dhara puts one checkpoint page
# at the end of each checkpoint group, so only 60 of every 64 pages are usable
# data pages; the logical capacity is well below the raw NAND size. An image
# that only fits the raw device (or the 63-pages-per-block guess) passes
# packaging but fails on the last writes.
FTL_BLOCK_BYTES = 128 * 1024
FTL_PAGE_BYTES = 2 * 1024
FTL_PAGES_PER_BLOCK = FTL_BLOCK_BYTES // FTL_PAGE_BYTES
FTL_LOG2_PAGE_SIZE = 11                 # log2(FTL_PAGE_BYTES)
FTL_LOG2_PPB = 6                        # log2(FTL_PAGES_PER_BLOCK)
FTL_META_BYTES = 132                    # DHARA_META_SIZE
FTL_HEADER_BYTES = 16                   # DHARA_HEADER_SIZE
FTL_COOKIE_BYTES = 4                    # DHARA_COOKIE_SIZE
FTL_GC_RATIO = 8
FTL_SAFETY_BLOCKS = 8                   # DHARA_MAX_RETRIES

# Bad-block budget reserved by the capacity model below. The GD5F05M7 datasheet
# (DS-01394, parameter page bytes 103-104) specifies at most 10 factory bad
# blocks for the 512-block device, so reserve those plus an equal number for
# blocks the wipe or the first full-image write retires: a block that fails
# outside the factory marks is genuinely lost, and the device FTL derives its
# capacity from the bad+retired count it actually finds. Keeping the budget
# above the datasheet maximum is what keeps an in-spec part from ending up with
# less usable capacity than this model promises.
FTL_DATASHEET_MAX_BAD_BLOCKS = 10
FTL_RUNTIME_BAD_BLOCKS = 10
FTL_BAD_BLOCK_RESERVE = FTL_DATASHEET_MAX_BAD_BLOCKS + FTL_RUNTIME_BAD_BLOCKS


def ftl_log2_ppc():
    """Mirror dhara/journal.c choose_ppc(log2_page_size, log2_ppb)."""
    max_meta = (1 << FTL_LOG2_PAGE_SIZE) - FTL_HEADER_BYTES - FTL_COOKIE_BYTES
    total_meta = FTL_META_BYTES
    ppc = 1
    while ppc < FTL_LOG2_PPB:
        total_meta = (total_meta << 1) + FTL_META_BYTES
        if total_meta > max_meta:
            break
        ppc += 1
    return ppc


def ftl_usable_bytes(raw_nand_bytes, max_bad_blocks):
    """Logical capacity dhara_map_capacity() will report for this geometry."""
    blocks = raw_nand_bytes // FTL_BLOCK_BYTES
    # dhara_map_capacity() uses max(bb_last, bb_current); a freshly reset or
    # wiped journal starts at num_blocks >> 6, so never assume fewer bad blocks
    # than that. Reserving more is safe (it only shrinks the usable size).
    max_bad = max(max_bad_blocks, blocks >> FTL_LOG2_PPB)
    if blocks <= max_bad + 1:
        return 0
    # dhara_journal_capacity(): one checkpoint page per checkpoint group, so a
    # block holds groups * ((1 << ppc) - 1) data pages, i.e. 60 for the 2 KiB
    # page / 132-byte metadata geometry (4 groups of 16 pages, 15 data pages).
    ppc = ftl_log2_ppc()
    groups = FTL_PAGES_PER_BLOCK >> ppc
    data_pages_per_block = groups * ((1 << ppc) - 1)
    journal_pages = (blocks - max_bad - 1) * data_pages_per_block
    reserve = journal_pages // (FTL_GC_RATIO + 1)
    safety = FTL_SAFETY_BLOCKS * FTL_PAGES_PER_BLOCK
    if reserve + safety >= journal_pages:
        return 0
    return (journal_pages - reserve - safety) * FTL_PAGE_BYTES


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def build_header(bin_num, image0, image1):
    hdr = bytearray(GLOBAL_HEADER)
    hdr[0:8] = SPND_MAGIC
    struct.pack_into(">H", hdr, BIN_NUM_OFFSET, bin_num)
    hdr += image0 + image1
    return bytes(hdr)


def image_entry(partition_start, partition_size, start_address,
                image_offset, file_length, port_type=0):
    return IMAGE_HDR.pack(partition_start, partition_size, start_address,
                          image_offset, file_length, b"\x00" * 8,
                          port_type, 0)


def verify_output(path, app, image):
    blob = Path(path).read_bytes()

    if len(blob) < DATA_OFFSET:
        die("output is shorter than 0x60")
    if blob[0:8] != SPND_MAGIC:
        die("bad magic in output")
    if struct.unpack_from(">H", blob, BIN_NUM_OFFSET)[0] != 2:
        die("bin_num is not 2 in output")

    for idx, source in enumerate((app, image)):
        pos = IMAGE_TABLE + idx * IMAGE_HEADER
        (pstart, psize, saddr, offset, length,
         _reserved, port_type, _reserved2) = IMAGE_HDR.unpack_from(blob, pos)
        if offset + length > len(blob):
            die("image %d out of bounds" % idx)
        if offset < DATA_OFFSET:
            die("image %d offset overlaps the header table" % idx)
        if length != source.stat().st_size:
            die("image %d length mismatch" % idx)
        if blob[offset:offset + length] != source.read_bytes():
            die("image %d payload mismatch" % idx)
        if port_type != 0:
            die("image %d port_type is not 0" % idx)
        del pstart, psize, saddr


def main():
    ap = argparse.ArgumentParser(description="Build a SPND_DL. merged NAND bin")
    ap.add_argument("--app", required=True, help="all-app.bin (on-chip NOR)")
    ap.add_argument("--image", required=True, help="fat.img (board QSPI NAND)")
    ap.add_argument("--manifest", required=True, help="fat_manifest.json")
    ap.add_argument("--out", required=True, help="output merged .bin")
    ap.add_argument("--inner-size", default="0x800000",
                    help="on-chip NOR partition size (default 8MB)")
    ap.add_argument("--nand-size", default="0x4000000",
                    help="raw NAND size (default 64MB); the FTL usable size is derived")
    ap.add_argument("--max-bad-blocks", default=FTL_BAD_BLOCK_RESERVE, type=int,
                    help="bad blocks reserved in the FTL capacity (default %d: "
                         "10 datasheet maximum + 10 runtime retirements)"
                         % FTL_BAD_BLOCK_RESERVE)
    ap.add_argument("--nand-start", default="0",
                    help="NAND start address; must be 0 in this design")
    ap.add_argument("--chip", default="bk7259")
    ap.add_argument("--project", default="app")
    ap.add_argument("--force", action="store_true", help="overwrite output")
    args = ap.parse_args()

    app = Path(args.app).resolve()
    image = Path(args.image).resolve()
    manifest_path = Path(args.manifest).resolve()
    out = Path(args.out).resolve()

    inner_size = int(args.inner_size, 0)
    nand_size = int(args.nand_size, 0)
    nand_start = int(args.nand_start, 0)

    for label, path in (("--app", app), ("--image", image)):
        if not path.is_file():
            die("%s is not a file: %s" % (label, path))
        if path.stat().st_size == 0:
            die("%s is empty: %s" % (label, path))

    if nand_start != 0:
        die("--nand-start must be 0: the device maps host addr/512 to FTL LBA")
    if inner_size <= 0 or inner_size % ALIGN:
        die("--inner-size must be a positive 4KB multiple")
    if nand_size <= 0 or nand_size % ALIGN:
        die("--nand-size must be a positive 4KB multiple")
    if args.max_bad_blocks < 0:
        die("--max-bad-blocks must be >= 0")

    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        die("cannot read manifest: %s" % exc)

    if args.chip and manifest.get("chip") != args.chip:
        die("manifest chip '%s' != '%s'" % (manifest.get("chip"), args.chip))
    if args.project and manifest.get("project") != args.project:
        die("manifest project '%s' != '%s'"
            % (manifest.get("project"), args.project))

    image_size = image.stat().st_size
    sector_size = manifest.get("sector_size")
    sector_count = manifest.get("sector_count")
    if sector_size != 512:
        die("manifest sector_size is not 512")
    if not isinstance(sector_count, int) or sector_count <= 0:
        die("manifest sector_count is invalid")
    if sector_count % 8:
        die("manifest sector_count is not a multiple of 8 (4KB)")
    if manifest.get("image_bytes") != image_size:
        die("manifest image_bytes %s != fat.img size %d"
            % (manifest.get("image_bytes"), image_size))
    if sector_count * sector_size != image_size:
        die("fat.img size %d != sector_count %d * 512"
            % (image_size, sector_count))
    if manifest.get("sha256") != sha256_file(image):
        die("manifest sha256 does not match fat.img")
    if manifest.get("volume_label") != "BKNAND":
        die("manifest volume_label is not BKNAND")
    if manifest.get("cluster_bytes") != 4096 or manifest.get("sfd") is not True:
        die("manifest geometry is not SFD with 4KB clusters")
    if image_size > nand_size:
        die("fat.img %d exceeds --nand-size %d" % (image_size, nand_size))
    usable = ftl_usable_bytes(nand_size, args.max_bad_blocks)
    if usable <= 0:
        die("--nand-size %d leaves no FTL capacity" % nand_size)
    if image_size > usable:
        die("fat.img %d exceeds the FTL usable size %d "
            "(%d raw bytes, %d bad blocks reserved)"
            % (image_size, usable, nand_size, args.max_bad_blocks))
    if app.stat().st_size > inner_size:
        die("all-app.bin %d exceeds --inner-size %d"
            % (app.stat().st_size, inner_size))

    app_size = app.stat().st_size
    off0 = DATA_OFFSET
    off1 = align_up(off0 + app_size)
    total_size = off1 + image_size

    image0 = image_entry(0, inner_size, 0, off0, app_size)
    image1 = image_entry(0, nand_size, 0, off1, image_size)
    header = build_header(2, image0, image1)

    if len(header) != DATA_OFFSET:
        die("internal header size mismatch")

    if out.exists() and not args.force:
        die("%s exists; pass --force to overwrite" % out)

    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_name(out.name + ".tmp")
    try:
        with open(tmp, "wb") as dst:
            dst.write(header)
            dst.write(app.read_bytes())
            dst.write(b"\x00" * (off1 - dst.tell()))
            dst.write(image.read_bytes())
            dst.truncate(total_size)

        verify_output(tmp, app, image)
        os.replace(tmp, out)
    except BaseException:
        if tmp.exists():
            tmp.unlink()
        raise

    digest = sha256_file(out)
    sha_path = out.with_name(out.name + ".sha256")
    with open(sha_path, "w", encoding="utf-8") as f:
        f.write("%s  %s\n" % (digest, out.name))

    print("wrote %s (%d bytes, sha256 %s)" % (out, total_size, digest))
    print("  image 0: all-app.bin  offset=0x%08x length=%d" % (off0, app_size))
    print("  image 1: fat.img      offset=0x%08x length=%d" % (off1, image_size))
    print("  FTL capacity: %d bytes usable of %d raw bytes "
          "(%d bad blocks reserved); the device FTL must report at least "
          "%d sectors for this image to fit"
          % (usable, nand_size, args.max_bad_blocks, image_size // sector_size))
    print("wrote %s" % sha_path)


if __name__ == "__main__":
    main()
