#!/bin/sh
# e2e_single_blast.sh — Phase 2 end-to-end test (Steps 2A + 2K).
#
# For each case, starts a receiver, sends one file that fits in a single
# blast (no loss), and checks that the output file is byte-for-byte equal
# to the input, that the receiver saw every record of the blast, and that
# both programs exit 0 on their own (Step 4K: the receiver exits after
# DISCONNECT instead of being killed).
#
# Run with: make e2e   (or: sh tests/e2e_single_blast.sh)
set -u

SENDER=${SENDER:-./bin/sender}        # make tsan overrides these
RECEIVER=${RECEIVER:-./bin/receiver}
TMP=$(mktemp -d "${TMPDIR:-/tmp}/blast-e2e.XXXXXX")
PORT=$(( 40000 + $$ % 20000 ))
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

# run_case <name> <file size in bytes> <rec_size> <M>
run_case() {
    name=$1 size=$2 rec=$3 m=$4
    PORT=$((PORT + 1))
    mkdir -p "$TMP/in" "$TMP/out"
    in="$TMP/in/$name.dat"
    out="$TMP/out/$name.dat"
    if [ "$size" -gt 0 ]; then head -c "$size" /dev/urandom > "$in"; else : > "$in"; fi

    "$RECEIVER" -d "$TMP/out" "$PORT" > "$TMP/$name.recv.log" 2>&1 &
    RPID=$!
    "$SENDER" "$in" 127.0.0.1 "$PORT" "$rec" "$m" > "$TMP/$name.send.log" 2>&1
    src=$?
    wait_receiver

    nrecs=$(( (size + rec - 1) / rec ))
    ok=1
    [ "$src" -eq 0 ] || ok=0
    [ "$rrc" -eq 0 ] || ok=0
    [ -f "$out" ] && [ "$(checksum "$in")" = "$(checksum "$out")" ] || ok=0
    if [ "$nrecs" -gt 0 ]; then
        grep -q "have $nrecs of $nrecs records" "$TMP/$name.recv.log" || ok=0
    fi

    if [ "$ok" -eq 1 ]; then
        echo "PASS  $name ($size bytes, rec $rec, M $m, $nrecs records)"
    else
        echo "FAIL  $name ($size bytes, rec $rec, M $m, $nrecs records; sender exit $src, receiver exit $rrc)"
        echo "----- sender log";   cat "$TMP/$name.send.log"
        echo "----- receiver log"; cat "$TMP/$name.recv.log"
        failures=$((failures + 1))
    fi
}

[ -x "$SENDER" ] && [ -x "$RECEIVER" ] || { echo "build first: make"; exit 1; }

run_case empty           0       512   200
run_case one_byte        1       256   200
run_case exact_one_rec   1024    1024  200
run_case partial_last    123457  512   1000   # 242 records, last has 65 bytes
run_case exactly_M       51200   256   200    # 200 records = one full blast
run_case rec256_big      2000000 256   10000  # 7813 records, ~490 packets
run_case rec1024_big     5000000 1024  5000   # 4883 records, ~306 packets

echo
echo "$failures failure(s)"
[ "$failures" -eq 0 ]
