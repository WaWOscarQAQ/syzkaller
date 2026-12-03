#!/usr/bin/env bash
# Copyright 2026 syzkaller project authors. All rights reserved.
# Use of this source code is governed by Apache 2 LICENSE that can be found in the LICENSE file.
#
# Build and run the Phase 3 ublk RAID5 precision fault-injection & live MD superblock
# metadata verification prototype inside a snapshot QEMU/KVM VM.

set -euo pipefail

repo=$(cd -- "$(dirname -- "$0")/../.." && pwd -P)
cd -- "$repo"

KERNEL=${KERNEL:-build/md-vm/linux-7.4-rc4/arch/x86/boot/bzImage}
IMAGE=${IMAGE:-build/md-vm/trixie/trixie.img}
KEY=${KEY:-build/md-vm/trixie/trixie.id_rsa}
OUT_DIR=build/md-fault-test
BIN="$OUT_DIR/phase3_ublk_raid5"
EXT4_IMG="$OUT_DIR/ext4_60m.img"
EXT4_GZ="$OUT_DIR/ext4_60m.img.gz"
PORT=${VM_PORT:-10025}
QEMU_LOG=$(mktemp /tmp/phase3-qemu.XXXXXX.log)

mkdir -p -- "$OUT_DIR"

echo "[host] Compiling $BIN (static, zero external libs)..."
gcc -O2 -Wall -Wextra -Werror -static -pthread \
    tools/md-fault-test/phase3_ublk_raid5.c -o "$BIN"

if [[ ! -s $EXT4_GZ ]]; then
    echo "[host] Generating 60 MiB ext4 filesystem template..."
    rm -f "$EXT4_IMG" "$EXT4_GZ"
    truncate -s 60M "$EXT4_IMG"
    /usr/sbin/mkfs.ext4 -F -q -b 4096 "$EXT4_IMG"
    gzip -f -k "$EXT4_IMG"
fi

ACCEL_ARGS=(-enable-kvm -cpu host)
if [[ ! -r /dev/kvm || ! -w /dev/kvm ]]; then
    ACCEL_ARGS=(-accel tcg -cpu max)
fi

echo "[host] Booting snapshot VM on port $PORT..."
qemu-system-x86_64 \
    "${ACCEL_ARGS[@]}" -smp 2 -m 2048 \
    -kernel "$KERNEL" \
    -append "console=ttyS0 root=/dev/sda rw ip=dhcp" \
    -hda "$IMAGE" -snapshot \
    -net nic,model=e1000 \
    -net user,host=10.0.2.10,hostfwd=tcp:127.0.0.1:"${PORT}"-:22 \
    -nographic -serial file:"$QEMU_LOG" -monitor none &
QEMU_PID=$!

cleanup() {
    kill "$QEMU_PID" 2>/dev/null || true
    wait "$QEMU_PID" 2>/dev/null || true
    rm -f "$QEMU_LOG"
}
trap cleanup EXIT

SSH_OPTS=(-i "$KEY" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=3 -o LogLevel=ERROR)

ready=0
for _ in $(seq 1 60); do
    if ssh "${SSH_OPTS[@]}" -p "$PORT" root@127.0.0.1 true 2>/dev/null; then
        ready=1
        break
    fi
    sleep 1
done
if (( ready == 0 )); then
    echo "[host] VM SSH timed out. Last 40 lines of QEMU serial log:" >&2
    tail -n 40 "$QEMU_LOG" >&2 || true
    exit 1
fi

scp -q "${SSH_OPTS[@]}" -P "$PORT" "$BIN" "$EXT4_GZ" root@127.0.0.1:/root/

ssh "${SSH_OPTS[@]}" -p "$PORT" root@127.0.0.1 'bash -s' <<'EOF'
set -euo pipefail
ls -l /dev/ublk-control
zcat /root/ext4_60m.img.gz > /tmp/ext4_60m.img
dmesg -C

/root/phase3_ublk_raid5 /tmp/ext4_60m.img

echo ""
echo "===== DMESG (md/raid5/ublk/read error/EXT4) ====="
dmesg | awk '/md\/raid|ublk|read error|I\/O error|EXT4-fs/ { print; if (++n >= 60) exit }'
EOF
