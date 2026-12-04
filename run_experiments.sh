#!/bin/sh
# run_experiments.sh — Step 7.2: measure BLAST throughput vs. packet-loss rate.
#
# For every IS_BLAST_OVER timeout in TIMEOUTS, loss rate p in LOSS and run
# number, starts a receiver, sends the same test file, waits for the
# receiver to exit on its own, and checks both exit codes and the md5.
# Both programs garble their own packets with the same p (different seeds),
# because the network can drop any packet, data or control.
#
# Run on Linux (the project PDF requires it), from the repo root:
#   make && sh run_experiments.sh            # writes results/
#   sh run_experiments.sh results_try2       # another output directory
#   LOSS="0 0.1" RUNS=2 TIMEOUTS=500 sh run_experiments.sh /tmp/quick
#
# To split a sweep into pieces (or resume one), add to the same directory:
#   APPEND=1 TIMEOUTS=500 LOSS=0.5 RUN_FROM=3 RUN_TO=5 sh run_experiments.sh
# Seeds depend only on p and the run number, so pieces equal one full sweep.
#
# Output, in the results directory:
#   sender_t<ms>.csv / receiver_t<ms>.csv  one line per run (Phase 6 columns)
#   runs.csv   timeout_ms,p,run,seed_s,seed_r,sender_exit,receiver_exit,md5_ok,throughput_MBps
#   env.txt    machine, kernel, socket-buffer limit, git commit, parameters
#   logs/      sender/receiver output of any run that failed
# Then: python3 plot_results.py [results_dir]
set -u

OUT=${1:-results}
SENDER=${SENDER:-./bin/sender}
RECEIVER=${RECEIVER:-./bin/receiver}

# Step 7.0: the fixed setup for the main curve.
SIZE=${SIZE:-12000000}    # bytes (PDF: 10-15 MB)
REC=${REC:-1024}          # record size
M=${M:-5000}              # proposed M (the receiver accepts up to M_MAX)
GAP=${GAP:-50}            # -g: us between DATA packets (README: pacing)
LOSS=${LOSS:-"0 0.01 0.02 0.05 0.10 0.15 0.20 0.25 0.30 0.40 0.50"}
CLIFF=${CLIFF:-"0.15 0.20 0.25 0.30"}   # loss rates where runs vary most
RUNS=${RUNS:-5}                         # runs per p ...
RUNS_CLIFF=${RUNS_CLIFF:-10}            # ... and per p in CLIFF
TIMEOUTS=${TIMEOUTS:-"500 50"}          # -t values (ms); 500 is the default
RUN_FROM=${RUN_FROM:-1}                 # only runs RUN_FROM..RUN_TO
RUN_TO=${RUN_TO:-}                      # (default: all of them)
APPEND=${APPEND:-0}                     # 1 = add to existing results
RECV_WAIT_S=20            # receiver exits within 2 x -t, or 10 s idle

[ -x "$SENDER" ] && [ -x "$RECEIVER" ] || { echo "build first: make"; exit 1; }
mkdir -p "$OUT/logs"
if [ "$APPEND" != 1 ] && ls "$OUT"/*.csv >/dev/null 2>&1; then
    echo "$OUT already has CSV files; move them away, pick another directory, or set APPEND=1"
    exit 1
fi

TMP=$(mktemp -d "${TMPDIR:-/tmp}/blast-exp.XXXXXX")
PORT=$(( 30000 + $$ % 20000 ))
RPID=
cleanup() {
    [ -n "$RPID" ] && kill "$RPID" 2>/dev/null
    rm -rf "$TMP"
}
trap cleanup EXIT INT TERM

checksum() {   # md5sum on Linux, md5 on macOS
    if command -v md5sum >/dev/null 2>&1; then md5sum < "$1" | cut -d' ' -f1
    else md5 -q "$1"; fi
}

# wait_receiver: let the receiver exit by itself; rrc = its status (124 = killed)
wait_receiver() {
    i=0
    while kill -0 "$RPID" 2>/dev/null && [ "$i" -lt $((RECV_WAIT_S * 10)) ]; do
        sleep 0.1; i=$((i + 1))
    done
    if kill -0 "$RPID" 2>/dev/null; then
        kill "$RPID" 2>/dev/null; wait "$RPID" 2>/dev/null; rrc=124
    else
        wait "$RPID"; rrc=$?
    fi
    RPID=
}

in="$TMP/blast_test.bin"
head -c "$SIZE" /dev/urandom > "$in"
want=$(checksum "$in")

# env.txt: the machine and fixed parameters once, then one line per invocation
# (so a sweep run in pieces records every piece).
if [ ! -f "$OUT/env.txt" ]; then
    {
        echo "host:      $(uname -srm)"
        [ -r /etc/os-release ] && echo "os:        $(. /etc/os-release; echo "$PRETTY_NAME")"
        if command -v lscpu >/dev/null 2>&1; then
            echo "cpu:       $(lscpu | sed -n 's/^Model name: *//p; s/^Vendor ID: *//p' | head -n 1), $(lscpu | sed -n 's/^CPU(s): *//p') CPUs"
        else
            echo "cpu:       $(sysctl -n machdep.cpu.brand_string 2>/dev/null)"
        fi
        [ -r /proc/sys/net/core/rmem_max ] && echo "rmem_max:  $(cat /proc/sys/net/core/rmem_max)"
        if git rev-parse --git-dir >/dev/null 2>&1; then
            echo "commit:    $(git rev-parse --short HEAD)$(git diff --quiet HEAD -- . 2>/dev/null || echo ' + uncommitted changes')"
        else
            echo "commit:    (not a git checkout)"
        fi
        echo "network:   loopback, 127.0.0.1; garbler on both sender and receiver"
        echo "file:      $SIZE random bytes, new content for each invocation"
        echo "params:    rec_size $REC, M $M, -g $GAP us"
        echo "runs:      $RUNS per p, $RUNS_CLIFF for p in $CLIFF"
    } > "$OUT/env.txt"
fi
echo "invoked:   $(date -u '+%Y-%m-%d %H:%M UTC') timeouts=[$TIMEOUTS] loss=[$LOSS] runs=$RUN_FROM..${RUN_TO:-all}" >> "$OUT/env.txt"
cat "$OUT/env.txt"
[ -f "$OUT/runs.csv" ] ||
    echo "timeout_ms,p,run,seed_s,seed_r,sender_exit,receiver_exit,md5_ok,throughput_MBps" > "$OUT/runs.csv"

fails=0
total=0
t_start=$(date +%s)
for t in $TIMEOUTS; do
    for p in $LOSS; do
        pct=$(awk "BEGIN { printf \"%d\", $p * 100 + 0.5 }")
        n=$RUNS
        for c in $CLIFF; do [ "$c" = "$p" ] && n=$RUNS_CLIFF; done
        [ -n "$RUN_TO" ] && [ "$RUN_TO" -lt "$n" ] && n=$RUN_TO
        r=$RUN_FROM
        while [ "$r" -le "$n" ]; do
            # Fixed seeds from p and the run number: any run can be repeated
            # exactly (the same seeds are used for every -t).
            ss=$((1000 * r + pct))
            sr=$((ss + 500))
            PORT=$((PORT + 1))
            tag="t${t}_p${p}_r${r}"
            mkdir -p "$TMP/out"
            "$RECEIVER" -t "$t" -p "$p" -s "$sr" -d "$TMP/out" -c "$OUT/receiver_t$t.csv" \
                "$PORT" > "$TMP/recv.log" 2>&1 &
            RPID=$!
            sleep 0.2
            "$SENDER" -t "$t" -g "$GAP" -p "$p" -s "$ss" -c "$OUT/sender_t$t.csv" \
                "$in" 127.0.0.1 "$PORT" "$REC" "$M" > "$TMP/send.log" 2>&1
            src=$?
            wait_receiver

            ok=0
            [ -f "$TMP/out/blast_test.bin" ] && [ "$(checksum "$TMP/out/blast_test.bin")" = "$want" ] && ok=1
            tput=$(tail -n 1 "$OUT/sender_t$t.csv" | awk -F, '{print $(NF-1)}')
            echo "$t,$p,$r,$ss,$sr,$src,$rrc,$ok,$tput" >> "$OUT/runs.csv"
            total=$((total + 1))
            if [ "$src" -eq 0 ] && [ "$rrc" -eq 0 ] && [ "$ok" -eq 1 ]; then
                printf 'ok    %-22s %10s MB/s\n' "$tag" "$tput"
            else
                printf 'FAIL  %-22s sender %s, receiver %s, md5 %s\n' "$tag" "$src" "$rrc" "$ok"
                cp "$TMP/send.log" "$OUT/logs/$tag.send.log"
                cp "$TMP/recv.log" "$OUT/logs/$tag.recv.log"
                fails=$((fails + 1))
            fi
            rm -rf "$TMP/out"
            r=$((r + 1))
        done
    done
done

echo
echo "$total runs, $fails failed, $(( $(date +%s) - t_start )) s"
[ "$fails" -eq 0 ]
