#!/usr/bin/env bash
set -euo pipefail

TOOL="$1"
WORK="$2"
mkdir -p "$WORK"

IMG="$WORK/cli512.img"
"$TOOL" create "$IMG" 64MiB --sector 512 --guid 11111111-2222-3333-4444-555555555555 >/dev/null
"$TOOL" add "$IMG" --name smoke --size 1MiB --type linux >/dev/null
"$TOOL" info "$IMG" | grep -q "Partitions: 1"
"$TOOL" info "$IMG" | grep -q "Disk GUID: 11111111-2222-3333-4444-555555555555"

printf '\x01' | dd of="$IMG" bs=1 seek=532 conv=notrunc status=none
"$TOOL" info "$IMG" | grep -q "Primary  header CRC=BAD"
"$TOOL" info "$IMG" | grep -q "Healed: no"
"$TOOL" info "$IMG" | grep -q "Partitions: 1"

IMG4="$WORK/cli4k.img"
"$TOOL" create "$IMG4" 64MiB --sector 4096 >/dev/null
"$TOOL" add "$IMG4" --name k4 --size 1MiB --sector 4096 >/dev/null
"$TOOL" info "$IMG4" --sector 4096 | grep -q "Sector size: 4096 bytes"
"$TOOL" info "$IMG4" --sector 4096 | grep -q "LBA 256..511"

echo "cli_smoke: OK"
