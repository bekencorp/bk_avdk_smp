#!/usr/bin/env sh
#
# Host-side unit test for ap/components/dhara/nand_host_proto.c.
# Needs only a native C compiler; no SDK headers, cross toolchain or board.
#
#   ap/components/dhara/test/run_host_test.sh
#
set -eu

here=$(cd "$(dirname "$0")" && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

CC=${CC:-cc}
"$CC" -std=c11 -Wall -Wextra -Werror \
	-I"$here/.." \
	"$here/nand_host_proto_test.c" \
	"$here/../nand_host_proto.c" \
	-o "$out/nand_host_proto_test"

"$out/nand_host_proto_test"
