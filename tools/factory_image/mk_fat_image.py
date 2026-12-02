#!/usr/bin/env python3
#
# Build the factory FAT image (SFD, no MBR) for the BK7259 QSPI NAND FTL.
#
# --fat auto (the default) picks the smallest FAT type that accepts the volume,
# so small images come out as FAT12/FAT16 and larger ones as FAT32. Force a
# type with --fat 12/16/32 only to override that choice. Geometry is frozen:
# 512-byte logical sectors, 4 KB clusters, label BKNAND. The image length must
# be exactly sector_count * 512 so the host can stream it to the device
# without any size negotiation.
#
# Requires dosfstools (mkfs.fat) and mtools (mmd/mcopy/mtype/mdir).
# See docs/bk7259/{en,zh_CN}/developer-guide/peripheral_resource/
# bk_qspi_nand_factory.rst.

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
from datetime import datetime, timezone
from pathlib import Path

TOOL_VERSION = "1.0.0"
SECTOR_SIZE = 512
DEFAULT_CLUSTER = 4096
DEFAULT_LABEL = "BKNAND"
FAT12_MAX_CLUSTERS = 4084
FAT16_MAX_CLUSTERS = 65524

FAT_BAD_CHARS = set('"*/:<>?\\|')


def fat_type_for_clusters(clusters):
    """Smallest FAT type whose cluster range holds this count."""
    if clusters <= FAT12_MAX_CLUSTERS:
        return 12
    if clusters <= FAT16_MAX_CLUSTERS:
        return 16
    return 32


def die(msg, code=2):
    print("ERROR: " + msg, file=sys.stderr)
    sys.exit(code)


def which(tool):
    path = shutil.which(tool)
    if not path:
        die("'%s' not found. Install dosfstools and mtools "
            "(apt-get install dosfstools mtools)." % tool)
    return path


def run(cmd, cwd=None, binary=False):
    env = os.environ.copy()
    env["MTOOLS_SKIP_CHECK"] = "1"
    try:
        return subprocess.run(cmd, cwd=cwd, env=env, check=True,
                              stdout=subprocess.PIPE if binary else None,
                              stderr=subprocess.PIPE)
    except subprocess.CalledProcessError as exc:
        detail = exc.stderr.decode("utf-8", "replace") if exc.stderr else ""
        die("command failed: %s\n%s" % (" ".join(str(c) for c in cmd), detail))


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def validate_name(rel):
    if not rel:
        die("empty file name")
    for part in rel.split("/"):
        if not part:
            die("empty path component in '%s'" % rel)
        try:
            part.encode("ascii")
        except UnicodeEncodeError:
            die("non-ASCII file name '%s' (FF_CODE_PAGE=437)" % rel)
        if any(ch in FAT_BAD_CHARS or ord(ch) < 0x20 for ch in part):
            die("illegal FAT character in '%s'" % rel)
        if part != part.strip() or part.endswith("."):
            die("leading/trailing space or trailing dot in '%s'" % rel)


def collect_tree(src):
    files = []
    dirs = []
    seen = {}

    for path in sorted(src.rglob("*")):
        rel = path.relative_to(src).as_posix()
        validate_name(rel)
        key = rel.lower()
        if key in seen:
            die("case-insensitive duplicate: '%s' and '%s'" % (seen[key], rel))
        seen[key] = rel
        if path.is_dir():
            dirs.append(rel)
        elif path.is_file():
            files.append((rel, path))
        else:
            die("unsupported file type: '%s'" % rel)
    return dirs, files


def parse_bpb(img, fat_type):
    with open(img, "rb") as f:
        bs = f.read(512)
    if len(bs) < 512 or bs[510:512] != b"\x55\xaa":
        die("mkfs.fat did not produce a valid boot sector")
    bytes_per_sector = struct.unpack_from("<H", bs, 11)[0]
    sectors_per_cluster = bs[13]
    reserved = struct.unpack_from("<H", bs, 14)[0]
    num_fats = bs[16]
    total_sectors = struct.unpack_from("<I", bs, 32)[0]
    if total_sectors == 0:
        # Small volumes keep the 16-bit count at offset 19.
        total_sectors = struct.unpack_from("<H", bs, 19)[0]
    if fat_type in (12, 16):
        fat_size = struct.unpack_from("<H", bs, 22)[0]
        label = bs[43:54].decode("ascii", "replace").rstrip()
        fs_type = bs[54:62].decode("ascii", "replace").rstrip("\x00 ")
    else:
        fat_size = struct.unpack_from("<I", bs, 36)[0]
        label = bs[71:82].decode("ascii", "replace").rstrip()
        fs_type = bs[82:90].decode("ascii", "replace").rstrip("\x00 ")

    data_sectors = total_sectors - reserved - num_fats * fat_size
    clusters = data_sectors // sectors_per_cluster if sectors_per_cluster else 0
    return {
        "bytes_per_sector": bytes_per_sector,
        "sectors_per_cluster": sectors_per_cluster,
        "cluster_bytes": bytes_per_sector * sectors_per_cluster,
        "total_sectors": total_sectors,
        "clusters": clusters,
        "label": label,
        "fs_type": fs_type,
    }


def main():
    ap = argparse.ArgumentParser(description="Build a factory FAT image (auto FAT type by default)")
    ap.add_argument("--src", required=True, help="resource root directory")
    ap.add_argument("--out", required=True, help="output fat.img path")
    ap.add_argument("--sectors", required=True, type=int,
                    help="logical sector count N from the device dump")
    ap.add_argument("--fat", choices=("auto", "12", "16", "32"), default="auto",
                    help="FAT type; auto (default) picks one that accepts the geometry")
    ap.add_argument("--label", default=DEFAULT_LABEL, help="volume label (default BKNAND)")
    ap.add_argument("--cluster", default=DEFAULT_CLUSTER, type=int,
                    help="cluster size in bytes (frozen at 4096)")
    ap.add_argument("--manifest", help="manifest.json output path")
    ap.add_argument("--max-file-mb", default=16, type=int,
                    help="per-file size limit in MiB (default 16)")
    ap.add_argument("--version", default="1.0.0", help="manifest version string")
    ap.add_argument("--chip", default="bk7259")
    ap.add_argument("--project", default="app")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--force", action="store_true", help="overwrite existing output")
    args = ap.parse_args()

    src = Path(args.src).resolve()
    out = Path(args.out).resolve()
    manifest_path = Path(args.manifest).resolve() if args.manifest else None

    if not src.is_dir():
        die("--src is not a directory: %s" % src)
    if args.sectors <= 0:
        die("--sectors must be > 0")
    if args.sectors % 8:
        die("--sectors must be a multiple of 8 (4KB cluster) for the frozen geometry")
    if args.cluster <= 0 or args.cluster % SECTOR_SIZE:
        die("--cluster must be a positive multiple of %d" % SECTOR_SIZE)
    if args.cluster != DEFAULT_CLUSTER:
        die("--cluster is frozen at %d; refusing %d" % (DEFAULT_CLUSTER, args.cluster))
    if not re.fullmatch(r"[A-Z0-9_]{1,11}", args.label):
        die("--label must be 1..11 uppercase ASCII letters/digits/underscore")

    image_bytes = args.sectors * SECTOR_SIZE
    if image_bytes % args.cluster:
        die("image length %d is not a multiple of cluster size %d"
            % (image_bytes, args.cluster))
    if image_bytes % 2048:
        die("image length %d is not a multiple of 2048 (NAND page)" % image_bytes)

    dirs, files = collect_tree(src)
    if not files:
        die("--src contains no files: %s" % src)

    total = 0
    for rel, path in files:
        size = path.stat().st_size
        if size > args.max_file_mb * 1024 * 1024:
            die("file '%s' is %d bytes, over --max-file-mb %d"
                % (rel, size, args.max_file_mb))
        total += size
    if total >= image_bytes:
        die("resource bytes %d do not fit in image %d" % (total, image_bytes))

    print("geometry: %d sectors x %d = %d bytes, cluster %d, label %s"
          % (args.sectors, SECTOR_SIZE, image_bytes, args.cluster, args.label))
    print("content : %d files, %d dirs, %d bytes" % (len(files), len(dirs), total))

    if args.dry_run:
        print("dry-run: mkfs.fat -F %s -S %d -s %d -n %s %s"
              % (args.fat, SECTOR_SIZE, args.cluster // SECTOR_SIZE, args.label, out))
        for rel in dirs:
            print("  mmd ::/%s" % rel)
        for rel, _ in files:
            print("  mcopy ::/%s" % rel)
        return

    which("mkfs.fat")
    which("mmd")
    which("mcopy")
    which("mtype")
    which("mdir")

    if out.exists() and not args.force:
        die("%s exists; pass --force to overwrite" % out)
    if out.suffix != ".img":
        print("WARNING: output name does not end in .img: %s" % out.name)

    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_name(out.name + ".tmp")
    if tmp.exists():
        tmp.unlink()

    try:
        # Auto tries the types in ascending order and keeps the first whose
        # cluster count is inside the FAT range. mkfs.fat accepts some
        # out-of-range geometries with a warning, so the parsed cluster count
        # (not the mkfs exit status) decides.
        candidates = (12, 16, 32) if args.fat == "auto" else (int(args.fat),)
        fat_type = None
        bpb = None
        for fat in candidates:
            with open(tmp, "wb") as f:
                f.truncate(image_bytes)

            res = subprocess.run(
                ["mkfs.fat", "-F", str(fat), "-S", str(SECTOR_SIZE),
                 "-s", str(args.cluster // SECTOR_SIZE), "-n", args.label, str(tmp)],
                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            if res.returncode != 0:
                if args.fat != "auto":
                    die("mkfs.fat -F %d failed:\n%s"
                        % (fat, res.stderr.decode("utf-8", "replace")))
                continue
            cand = parse_bpb(tmp, fat)
            if args.fat == "auto" and fat_type_for_clusters(cand["clusters"]) != fat:
                continue
            fat_type, bpb = fat, cand
            break

        if fat_type is None:
            die("cannot pick a FAT type for %d sectors (%.2f MiB): the cluster "
                "count falls between the FAT12/FAT16 or FAT16/FAT32 limits; "
                "adjust --sectors or pass --fat 32 explicitly"
                % (args.sectors, image_bytes / (1024.0 * 1024.0)))

        if bpb["bytes_per_sector"] != SECTOR_SIZE:
            die("mkfs produced %d-byte sectors" % bpb["bytes_per_sector"])
        if bpb["cluster_bytes"] != args.cluster:
            die("mkfs produced %d-byte clusters" % bpb["cluster_bytes"])
        if bpb["total_sectors"] != args.sectors:
            die("mkfs produced %d sectors, expected %d"
                % (bpb["total_sectors"], args.sectors))
        if bpb["label"] != args.label:
            die("mkfs label '%s' != '%s'" % (bpb["label"], args.label))
        expected_fs = "FAT%d" % fat_type
        if bpb["fs_type"].strip() != expected_fs:
            die("mkfs did not produce %s (BPB says '%s')"
                % (expected_fs, bpb["fs_type"]))
        if fat_type_for_clusters(bpb["clusters"]) != fat_type:
            print("WARNING: %d clusters is outside the FAT%d range; "
                  "FatFs may accept it but other hosts may not"
                  % (bpb["clusters"], fat_type))
        print("filesystem: FAT%d, %d clusters" % (fat_type, bpb["clusters"]))

        for rel in sorted(dirs, key=lambda r: (r.count("/"), r)):
            run(["mmd", "-i", str(tmp), "::/" + rel])

        for rel, path in files:
            run(["mcopy", "-i", str(tmp), "-m", "-o", "-Q",
                 str(path), "::/" + rel])

        # Read back every file through mtools and compare content hashes.
        for rel, path in files:
            src_hash = sha256_file(path)
            got = run(["mtype", "-i", str(tmp), "::/" + rel], binary=True)
            if sha256_bytes(got.stdout) != src_hash:
                die("readback mismatch for '%s'" % rel)
        run(["mdir", "-i", str(tmp), "-/", "::/"])

        img_hash = sha256_file(tmp)
        os.replace(tmp, out)
    except BaseException:
        if tmp.exists():
            tmp.unlink()
        raise

    manifest = {
        "version": args.version,
        "chip": args.chip,
        "project": args.project,
        "sector_size": SECTOR_SIZE,
        "sector_count": args.sectors,
        "image_bytes": image_bytes,
        "sha256": img_hash,
        "volume_label": args.label,
        "fat_type": fat_type,
        "cluster_bytes": args.cluster,
        "sfd": True,
        "created_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "git_commit": os.environ.get("GIT_COMMIT", ""),
        "tool_version": TOOL_VERSION,
        "files": [
            {"path": rel, "size": path.stat().st_size, "sha256": sha256_file(path)}
            for rel, path in sorted(files)
        ],
    }

    if manifest_path:
        manifest_path.parent.mkdir(parents=True, exist_ok=True)
        mtmp = manifest_path.with_name(manifest_path.name + ".tmp")
        with open(mtmp, "w", encoding="utf-8") as f:
            json.dump(manifest, f, indent=2, sort_keys=True)
            f.write("\n")
        os.replace(mtmp, manifest_path)

    sha_path = out.with_name(out.name + ".sha256")
    with open(sha_path, "w", encoding="utf-8") as f:
        f.write("%s  %s\n" % (img_hash, out.name))

    print("wrote %s (%d bytes, sha256 %s)" % (out, image_bytes, img_hash))
    if manifest_path:
        print("wrote %s" % manifest_path)
    print("wrote %s" % sha_path)


if __name__ == "__main__":
    main()
