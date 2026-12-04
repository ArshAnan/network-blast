#!/bin/sh
# e2e_async.sh — Phase 5 end-to-end test (Steps 5A + 5K, buffers B').
#
# Whole-file transfers with the sender's disk reader slowed down (-D), the
# receiver's disk writer slowed down (-W), or both, with packet loss. A
# slow reader makes DATA packets carry fewer than 16 records (the PDF's
# Figure 2); a slow writer fills the receiver's buffer, so its network
# thread has to wait for free slots. Checks that both programs exit 0 on
# their own, that the receiver reports the file complete (every record
# received AND on disk), and that the output equals the input. For the
# slow-reader cases, also checks that some first-send packets carried
# fewer than 16 records.
#
# Run with: make e2e   (or: sh tests/e2e_async.sh; make tsan runs it under ThreadSanitizer)
set -u

SENDER=${SENDER:-./bin/sender}        # make tsan overrides these
RECEIVER=${RECEIVER:-./bin/receiver}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/blast-async.XXXXXX")
PORT=$(( 40000 + ($$ + 4099) % 20000 ))
RECV_WAIT_S=30     # a slow writer may still be draining after the sender exits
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

# wait_receiver: wait up to RECV_WAIT_S for the receiver to exit by itself.
# Sets rrc to its exit status, or 124 if it had to be killed.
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

# run_case <name> <size> <rec_size> <M> <p> <seed> <read_us> <write_us>
run_case() {
    name=$1 size=$2 rec=$3 m=$4 p=$5 seed=$6 dus=$7 wus=$8
    PORT=$((PORT + 1))
    mkdir -p "$TMP/in" "$TMP/out"
    in="$TMP/in/$name.dat"
    out="$TMP/out/$name.dat"
    head -c "$size" /dev/urandom > "$in"

    "$RECEIVER" -d "$TMP/out" -p "$p" -s "$seed" -W "$wus" "$PORT" > "$TMP/$name.recv.log" 2>&1 &
    RPID=$!
    "$SENDER" -D "$dus" -p "$p" -s "$seed" "$in" 127.0.0.1 "$PORT" "$rec" "$m" > "$TMP/$name.send.log" 2>&1
    src=$?
    wait_receiver

    ok=1
    [ "$src" -eq 0 ] || ok=0
    [ "$rrc" -eq 0 ] || ok=0
    grep -q "file complete" "$TMP/$name.recv.log" || ok=0
    [ -f "$out" ] && [ "$(checksum "$in")" = "$(checksum "$out")" ] || ok=0
    # "first sends: N DATA packets carrying MIN-MAX records (avg A)"
    minrec=$(sed -n 's/.*carrying \([0-9]*\)-[0-9]* records.*/\1/p' "$TMP/$name.send.log")
    maxrec=$(sed -n 's/.*carrying [0-9]*-\([0-9]*\) records.*/\1/p' "$TMP/$name.send.log")
    avg=$(sed -n 's/.*(avg \([0-9.]*\)).*/\1/p' "$TMP/$name.send.log")
    if [ "$dus" -gt 0 ] && [ "${minrec:-16}" -ge 16 ]; then ok=0; fi
    waits=$(sed -n 's/.*waited for a free slot \([0-9]*\) time.*/\1/p' "$TMP/$name.recv.log")

    desc="$size bytes, rec $rec, M $m, p $p, -D $dus, -W $wus"
    if [ "$ok" -eq 1 ]; then
        echo "PASS  $name ($desc: packets carried ${minrec:-?}-${maxrec:-?} records, avg ${avg:-?}; receiver waited for slots ${waits:-?}x)"
    else
        echo "FAIL  $name ($desc; sender exit $src, receiver exit $rrc, min records/packet ${minrec:-?})"
        echo "----- sender log";   tail -n 30 "$TMP/$name.send.log"
        echo "----- receiver log"; tail -n 30 "$TMP/$name.recv.log"
        failures=$((failures + 1))
    fi
}

[ -x "$SENDER" ] && [ -x "$RECEIVER" ] || { echo "build first: make"; exit 1; }

# Slow disk reader: packets carry 1-16 records.
run_case slow_reader_p0    1000000  512   200    0     1  20  0
run_case slow_reader_p20   1000000  512   1000   0.20  2  10  0      # PLAN.md: md5 at 20% loss
# Slow disk writer: the receiver's buffer fills, its network thread waits.
run_case slow_writer_p0    1000000  256   200    0     3  0   2000
run_case slow_writer_p20   1000000  256   200    0.20  4  0   3000   # PLAN.md: md5 at 20% loss
# Both slow, many blasts.
run_case both_slow_p20     1000000  512   300    0.20  5  10  2000
# Partial last record written by the writer thread.
run_case partial_slow      51300    256   200    0.10  6  5   500
# Default speed, big file (PLAN.md done-when: md5 at 20% loss).
run_case big_p20           12000000 1024  5000   0.20  7  0   0

echo
echo "$failures failure(s)"
[ "$failures" -eq 0 ]
