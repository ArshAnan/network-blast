#!/bin/sh
# e2e_full.sh — Phase 4 end-to-end test (Steps 4A + 4K).
#
# For each case, starts a receiver and sends a whole file, usually many
# blasts long, with the garbler dropping packets. Checks that:
#   - the sender exits 0,
#   - the receiver exits ON ITS OWN (it is never killed) with status 0 and
#     reports the file complete,
#   - the receiver ended the way the case expects: after a DISCONNECT
#     ("disc") or, when every DISCONNECT copy was dropped, on its idle
#     timeout ("idle"),
#   - the output file is byte-for-byte equal to the input.
#
# Run with: make e2e   (or: sh tests/e2e_full.sh)
set -u

SENDER=${SENDER:-./bin/sender}        # make tsan overrides these
RECEIVER=${RECEIVER:-./bin/receiver}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/blast-full.XXXXXX")
PORT=$(( 40000 + ($$ + 15013) % 20000 ))
RECV_WAIT_S=15     # longer than the receiver's 10 s idle timeout (net.h)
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

# run_case <name> <size> <rec_size> <M> <sender p> <receiver p> <seed> <disc|idle> [retry_ms]
# retry_ms (Step 7.1) is passed to both programs as -t; without it they use
# the default IS_BLAST_OVER retry from net.h.
run_case() {
    name=$1 size=$2 rec=$3 m=$4 ps=$5 pr=$6 seed=$7 how=$8 t=${9:-}
    topt=
    [ -n "$t" ] && topt="-t $t"
    PORT=$((PORT + 1))
    mkdir -p "$TMP/in" "$TMP/out"
    in="$TMP/in/$name.dat"
    out="$TMP/out/$name.dat"
    if [ "$size" -gt 0 ]; then head -c "$size" /dev/urandom > "$in"; else : > "$in"; fi

    "$RECEIVER" $topt -d "$TMP/out" -p "$pr" -s "$seed" "$PORT" > "$TMP/$name.recv.log" 2>&1 &
    RPID=$!
    t0=$(date +%s)
    "$SENDER" $topt -p "$ps" -s "$seed" "$in" 127.0.0.1 "$PORT" "$rec" "$m" > "$TMP/$name.send.log" 2>&1
    src=$?
    wait_receiver
    secs=$(( $(date +%s) - t0 ))

    ok=1
    [ "$src" -eq 0 ] || ok=0
    [ "$rrc" -eq 0 ] || ok=0
    grep -q "file complete" "$TMP/$name.recv.log" || ok=0
    case $how in
        disc) grep -q "DISCONNECT: all" "$TMP/$name.recv.log" || ok=0 ;;
        idle) grep -q "no DISCONNECT arrived" "$TMP/$name.recv.log" || ok=0 ;;
    esac
    [ -f "$out" ] && [ "$(checksum "$in")" = "$(checksum "$out")" ] || ok=0
    blasts=$(sed -n 's/.* in \([0-9]*\) blast(s).*/\1/p' "$TMP/$name.send.log")
    rounds=$(sed -n 's/.*resent in \([0-9]*\) round(s).*/\1/p' "$TMP/$name.send.log")

    desc="$size bytes, rec $rec, M $m, p $ps/$pr, seed $seed${t:+, -t $t}"
    if [ "$ok" -eq 1 ]; then
        echo "PASS  $name ($desc: ${blasts:-?} blast(s), ${rounds:-?} round(s), ended by $how, ${secs} s)"
    else
        echo "FAIL  $name ($desc; sender exit $src, receiver exit $rrc, expected $how)"
        echo "----- sender log";   tail -n 30 "$TMP/$name.send.log"
        echo "----- receiver log"; tail -n 30 "$TMP/$name.recv.log"
        failures=$((failures + 1))
    fi
}

[ -x "$SENDER" ] && [ -x "$RECEIVER" ] || { echo "build first: make"; exit 1; }

# PLAN.md done-when: a 10-15 MB file matches at p = 0%, 5% and 20%.
run_case big_p0        12000000 1024  1000   0     0     1  disc   # 11719 records, 12 blasts, short last blast
run_case big_p5        12000000 512   2000   0.05  0.05  2  disc   # 23438 records, 12 blasts
run_case big_p20       12000000 1024  5000   0.20  0.20  3  disc   # 11719 records, 3 blasts
run_case big_p20_r256  12000000 256   10000  0.20  0.20  4  disc   # 46875 records, 5 blasts

# Many small blasts.
run_case many_p5       2000000  256   200    0.05  0.05  5  disc   # 7813 records, 40 blasts
run_case many_p20      1000000  512   200    0.20  0.20  6  disc   # 1954 records, 10 blasts

# Blast boundaries.
run_case exact_multiple 512000  512   200    0     0     7  disc   # 1000 records = exactly 5 blasts
run_case last_one_rec   51456   256   200    0.10  0.10  8  disc   # 201 records: last blast has 1
run_case last_partial   51300   256   200    0.10  0.10  9  disc   # 201 records, last one 100 bytes
run_case empty          0       512   200    0     0     10 disc   # no blasts, just DISCONNECT

# Every DISCONNECT copy dropped (this seed drops all 5 at sender p = 0.5):
# the receiver must still exit 0 on its idle timeout, file complete.
run_case disconnect_lost 4096   256   200    0.50  0     25 idle

# Step 7.1: a shorter IS_BLAST_OVER retry (-t) on both sides; the receiver
# lingers 2 x -t. Very short retries mean many duplicate IS_BLAST_OVERs and
# late REC_MISS replies, which the sender must ignore.
run_case big_p20_t50   12000000 1024  5000   0.20  0.20  3  disc 50
run_case many_p20_t5   1000000  512   200    0.20  0.20  6  disc 5
run_case small_p10_t2000 51300  256   200    0.10  0.10  8  disc 2000

echo
echo "$failures failure(s)"
[ "$failures" -eq 0 ]
