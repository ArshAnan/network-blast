#!/bin/sh
# e2e_loss.sh — Phase 3 end-to-end test (Steps 3A-1, 3K, 3A-2).
#
# For each case, starts a receiver and sends one file that fits in a single
# blast, with the garbler dropping packets on BOTH sides (DATA and
# IS_BLAST_OVER from the sender, FILE_HDR_ACK and REC_MISS from the
# receiver). Checks that the sender finishes (exit 0, blast complete), that
# the receiver exits 0 on its own (Step 4K), and that the output file is
# byte-for-byte equal to the input.
#
# Run with: make e2e   (or: sh tests/e2e_loss.sh)
set -u

SENDER=${SENDER:-./bin/sender}        # make tsan overrides these
RECEIVER=${RECEIVER:-./bin/receiver}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/blast-loss.XXXXXX")
PORT=$(( 40000 + ($$ + 7919) % 20000 ))
failures=0
RPID=

cleanup() {
    [ -n "$RPID" ] && kill "$RPID" 2>/dev/null
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

# checksum <file>: md5sum on Linux, md5 on macOS
checksum() {
    if command -v md5sum >/dev/null 2>&1; then md5sum < "$1" | cut -d' ' -f1
    else md5 -q "$1"; fi
}

# wait_receiver: wait up to RECV_WAIT_S for the receiver to exit by itself
# (Step 4K: it exits after DISCONNECT). Sets rrc to its exit status, or 124
# if it had to be killed.
RECV_WAIT_S=15     # longer than the receiver's 10 s idle timeout (net.h)
wait_receiver() {
    i=0
    while kill -0 "$RPID" 2>/dev/null && [ "$i" -lt $((RECV_WAIT_S * 10)) ]; do
        sleep 0.1
        i=$((i + 1))
    done
    if kill -0 "$RPID" 2>/dev/null; then
        kill "$RPID" 2>/dev/null; wait "$RPID" 2>/dev/null; rrc=124
    else
        wait "$RPID"; rrc=$?
    fi
    RPID=
}

# run_case <name> <file size in bytes> <rec_size> <M> <loss p> <seed>
run_case() {
    name=$1 size=$2 rec=$3 m=$4 p=$5 seed=$6
    PORT=$((PORT + 1))
    mkdir -p "$TMP/in" "$TMP/out"
    in="$TMP/in/$name.dat"
    out="$TMP/out/$name.dat"
    head -c "$size" /dev/urandom > "$in"

    "$RECEIVER" -d "$TMP/out" -p "$p" -s "$seed" "$PORT" > "$TMP/$name.recv.log" 2>&1 &
    RPID=$!
    "$SENDER" -p "$p" -s "$seed" "$in" 127.0.0.1 "$PORT" "$rec" "$m" > "$TMP/$name.send.log" 2>&1
    src=$?
    wait_receiver

    ok=1
    [ "$src" -eq 0 ] || ok=0
    [ "$rrc" -eq 0 ] || ok=0
    grep -q "complete after" "$TMP/$name.send.log" || ok=0
    [ -f "$out" ] && [ "$(checksum "$in")" = "$(checksum "$out")" ] || ok=0
    rounds=$(sed -n 's/.*complete after \([0-9]*\) retransmission.*/\1/p' "$TMP/$name.send.log")
    dropped=$(sed -n 's/.*garbler dropped \([0-9]* of [0-9]*\).*/\1/p' "$TMP/$name.send.log")

    if [ "$ok" -eq 1 ]; then
        echo "PASS  $name ($size bytes, rec $rec, M $m, p $p, seed $seed: sender dropped ${dropped:-?} packets, ${rounds:-?} round(s))"
    else
        echo "FAIL  $name ($size bytes, rec $rec, M $m, p $p, seed $seed; sender exit $src, receiver exit $rrc)"
        echo "----- sender log";   cat "$TMP/$name.send.log"
        echo "----- receiver log"; cat "$TMP/$name.recv.log"
        failures=$((failures + 1))
    fi
}

[ -x "$SENDER" ] && [ -x "$RECEIVER" ] || { echo "build first: make"; exit 1; }

# PLAN.md done-when: a small file sent at p = 5% has a matching md5.
run_case small_p5_s1     204800  1024  200    0.05  1
run_case small_p5_s2     204800  1024  200    0.05  2
run_case small_p5_s3     204800  1024  200    0.05  3
run_case partial_p10     123457  512   1000   0.10  10   # drops the partial last record (65 bytes)
run_case rec256_p20      2000000 256   10000  0.20  5    # 7813 records
run_case rec1024_p20     5000000 1024  5000   0.20  6    # 4883 records
run_case rec512_p50      1000000 512   2000   0.50  7    # half of everything lost, both ways

echo
echo "$failures failure(s)"
[ "$failures" -eq 0 ]
