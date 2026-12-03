#!/usr/bin/env bash
# Copyright 2026 syzkaller project authors. All rights reserved.
# Use of this source code is governed by Apache 2 LICENSE that can be found in the LICENSE file.
#
# Build and run the 4-group dm-flakey + RAID5 + ext4 cross-stripe experiment inside a
# snapshot QEMU/KVM VM, capturing ftrace block_bio_queue/block_bio_complete statistics
# and kernel dmesg logs.

set -euo pipefail

repo=$(cd -- "$(dirname -- "$0")/../.." && pwd -P)
cd -- "$repo"

KERNEL=${KERNEL:-build/md-vm/linux-7.4-rc4/arch/x86/boot/bzImage}
IMAGE=${IMAGE:-build/md-vm/trixie/trixie.img}
KEY=${KEY:-build/md-vm/trixie/trixie.id_rsa}
OUT_DIR=build/md-fault-test
BIN="$OUT_DIR/phase2_dm_flakey_raid5"
EXT4_IMG="$OUT_DIR/ext4_60m.img"
EXT4_GZ="$OUT_DIR/ext4_60m.img.gz"
PORT=${VM_PORT:-10024}
QEMU_LOG=$(mktemp /tmp/phase2-qemu.XXXXXX.log)

mkdir -p -- "$OUT_DIR"

echo "[host] Compiling $BIN (static)..."
gcc -O2 -Wall -Wextra -Werror -static \
    tools/md-fault-test/phase2_dm_flakey_raid5.c -o "$BIN"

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
echo "[vm] /dev/ram0 size: $(( $(blockdev --getsz /dev/ram0) / 2 )) KiB"
zcat /root/ext4_60m.img.gz > /tmp/ext4_60m.img

TDIR=/sys/kernel/tracing
if [[ ! -d $TDIR/events ]]; then
    mount -t tracefs nodev "$TDIR" 2>/dev/null || TDIR=/sys/kernel/debug/tracing
fi
echo 0 > "$TDIR/tracing_on"
echo 32768 > "$TDIR/buffer_size_kb"
echo > "$TDIR/trace"
echo 1 > "$TDIR/events/block/block_bio_queue/enable"
echo 1 > "$TDIR/events/block/block_bio_complete/enable"
dmesg -C
echo 1 > "$TDIR/tracing_on"

/root/phase2_dm_flakey_raid5 /tmp/ext4_60m.img

echo 0 > "$TDIR/tracing_on"
echo 0 > "$TDIR/events/block/block_bio_queue/enable"
echo 0 > "$TDIR/events/block/block_bio_complete/enable"

echo ""
echo "===== FTRACE BIO SUMMARY PER TARGET PHASE ====="
awk '
/tracing_mark_write: CASE_.*_TARGET_.*_START/ {
    phase = $NF
    sub(/_START$/, "", phase)
    in_phase = 1
    phases[++nphase] = phase
    next
}
/tracing_mark_write: CASE_.*_TARGET_.*_END/ {
    in_phase = 0
    next
}
in_phase && /block_bio_(queue|complete):/ {
    ev = ($0 ~ /block_bio_queue:/) ? "Q" : "C"
    # Find field index of block_bio_queue: or block_bio_complete:
    idx = 0
    for (i = 1; i <= NF; i++) {
        if ($i == "block_bio_queue:" || $i == "block_bio_complete:") {
            idx = i
            break
        }
    }
    if (idx == 0) next
    dev = $(idx + 1)
    if (dev !~ /^(9,0|25[0-9],|1,[012]$)/) next
    rwbs = $(idx + 2)
    dir = (substr(rwbs, 1, 1) == "W") ? "W" : "R"
    err = "ok"
    if (ev == "C") {
        last = $NF
        gsub(/^\[|\]$/, "", last)
        if (last != "0") err = "ERR(" last ")"
    }
    key = phase "|" dev "|" ev "|" dir "|" err
    cnt[key]++
}
END {
    for (i = 1; i <= nphase; i++) {
        p = phases[i]
        print "--- " p " ---"
        n = 0
        for (k in cnt) {
            split(k, a, "|")
            if (a[1] == p) {
                lines[++n] = sprintf("  dev=%-6s %-1s dir=%s %-10s count=%d", a[2], a[3], a[4], a[5], cnt[k])
            }
        }
        for (x = 1; x <= n; x++)
            for (y = x + 1; y <= n; y++)
                if (lines[x] > lines[y]) { t = lines[x]; lines[x] = lines[y]; lines[y] = t }
        for (x = 1; x <= n; x++) print lines[x]
    }
}
' "$TDIR/trace"

echo ""
echo "===== SAMPLE FTRACE LINES (G3A_SINGLE_ERROR_READS first 18 events) ====="
awk '
/CASE_G3A_SINGLE_ERROR_READS_TARGET_READ_START/ { p=1; next }
/CASE_G3A_SINGLE_ERROR_READS_TARGET_READ_END/   { p=0; exit }
p && / (9,0|25[0-9],[0-9]+|1,[012]) / {
    print
    if (++shown >= 18) exit
}
' "$TDIR/trace"

echo ""
echo "===== DMESG (md/raid5/flakey/EXT4/I/O error) ====="
dmesg | awk '/md\/raid|flakey|EXT4-fs|I\/O error|read error/ { print; if (++n >= 60) exit }'
EOF
