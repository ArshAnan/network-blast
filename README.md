# BLAST over UDP

CSc 412 project by Arsh Anand and Kritan Baniya.

BLAST is a file-transfer protocol over UDP. Instead of acknowledging every packet, the receiver reports only the missing records at the end of each blast. See [PLAN.md](PLAN.md) for who is doing what and when.

## Layout

```
common/
  packet.h          packet types, constants, structs, (de)serialize API
  packet.c          byte-order helpers + common header + dispatch
  pkt_setup_data.c  FILE_HDR, FILE_HDR_ACK, DATA       (Step 0.3a, Arsh)
  pkt_control.c     IS_BLAST_OVER, REC_MISS, DISCONNECT (Step 0.3b, Kritan)
  net.h / net.c     UDP send/receive helpers, timeouts, socket buffers
  blast.h / blast.c record + blast arithmetic, per-blast bitmap (Phase 2)
  garbler.h / .c    packet-loss injection, seeded RNG (Step 3A-1)
  recbuf.h / .c     record buffer B' shared by two threads (Phase 5)
  stats.h / .c      CSV line per run (Phase 6)
sender/sender.c     sender program   (Arsh)
receiver/receiver.c receiver program (Kritan)
tests/test_packet.c round-trip tests for every packet type
tests/test_blast.c  unit tests for blast.c
tests/test_garbler.c unit tests for the garbler
tests/test_recbuf.c unit tests + a model of the receiver for the record buffer
tests/e2e_single_blast.sh  sender -> receiver over loopback, compares md5
tests/e2e_loss.sh   same, with the garbler dropping packets on both sides
tests/e2e_full.sh   whole multi-blast files (10-15 MB), DISCONNECT and its fallback
tests/e2e_async.sh  slow disk reader / writer (-D / -W) with loss: buffers B'
run_experiments.sh  Phase 7 sweep: throughput at each loss rate, md5 per run
plot_results.py     Phase 7 graphs and tables from the sweep's CSVs
results/            the sweep we report (CSVs, env.txt, PNGs, summary tables)
```

## Build and run

```bash
make            # builds bin/sender and bin/receiver
make test       # unit tests + end-to-end test
make unit       # unit tests only
make e2e        # end-to-end transfers over 127.0.0.1: single blast, loss, whole files, async
make tsan       # the same programs built with ThreadSanitizer, e2e tests run on them
make clean
```

```bash
./bin/receiver [-v] [-m max_M] [-d out_dir] [-t retry_ms] [-p loss] [-s seed] [-W write_us] [-c csv] <port>
./bin/sender [-g gap_us] [-D read_us] [-t retry_ms] [-p loss] [-s seed] [-c csv] <file> <host> <port> <rec_size> <M>
```

`-g` sets the gap between DATA packets in microseconds (default 50, `0` = no pacing).
Without pacing, a blast arrives faster than the receiver can drain its socket. Linux caps
the receive buffer at about 416 KB (`net.core.rmem_max`), so the kernel silently drops most
of a large blast even with no garbler loss. 50 us held up in testing with the CPU fully
loaded; lower values are faster but start dropping under load.

`-p` and `-s` drive the garbler (Step 3A-1): each program drops every outgoing packet
(data and control) with probability `p` (default 0), using its own seeded generator. The
same seed drops the same packets on any machine. Without `-s` the seed changes every run
and is printed at startup, so a run can be repeated. Both programs print how many packets
the garbler dropped when they exit.

The receiver prints each REC_MISS it sends: how many records of the blast it has and the
missing ranges (the first 10, or all of them with `-v`). The sender resends exactly those
records, packing short ranges together into DATA packets, and asks again until nothing
is missing (Step 3A-2). It prints each round and a summary when the blast is complete.

The sender sends the file blast after blast (records 0..M-1, M..2M-1, ...), each one
until its REC_MISS comes back empty, then prints a summary with the transfer time and
throughput (end of the handshake to the last empty REC_MISS) and sends `DISCONNECT`
(Step 4A). DISCONNECT has no ACK, so it goes out 5 times, 10 ms apart.

The receiver serves one transfer and then exits (Step 4K). After the first DISCONNECT
it lingers 1 s to answer any late `IS_BLAST_OVER`, then exits. If every DISCONNECT copy
is lost, it exits after 10 s of silence instead. Its exit status is 0 only if every
record of the file arrived; it prints `file complete` or `file INCOMPLETE` either way.
The timing constants are in `common/net.h`.

`-t` (Step 7.1) sets the IS_BLAST_OVER retry: the sender re-sends IS_BLAST_OVER after
that many ms without a REC_MISS (default 500, range 1-4000), and the receiver lingers
2 x `-t` after DISCONNECT. Give both programs the same value.

Both programs use two threads around a record buffer B' that holds two blasts (Phase 5,
`common/recbuf.h`). In the sender, a disk-reader thread reads the file into B' and the
main thread sends whatever records are ready, 1 to 16 per DATA packet; a record stays in
B' until its blast's REC_MISS comes back empty, in case it has to be resent. In the
receiver, the main thread puts each new record into B' and a writer thread writes runs of
consecutive records to disk; the receiver reports `file complete` only once every record
is on disk. Only the main threads send or receive packets.

`-D` (sender) slows the disk reader by that many microseconds per record, so packets carry
fewer than 16 records; the sender prints how many records its first-send packets carried.
`-W` (receiver) slows the writer by that many microseconds per write, so the buffer fills
and the main thread has to wait for free slots; the receiver prints how often it waited.
Both default to 0 and exist for testing and for the report.

## Statistics (Phase 6)

Both programs print two `stats:` lines when they exit. With `-c <file>`, each also appends
one CSV line for the run to that file, writing a header line first if the file is new or
empty. The two programs write different columns, so give them different files:

```bash
./bin/receiver -p 0.05 -c results.csv 9000
./bin/sender -p 0.05 -c sender_results.csv big.bin 127.0.0.1 9000 1024 5000
```

Sender (`sender_results.csv`): packets sent and dropped by the garbler, DATA packets,
IS_BLAST_OVER sent and how many were re-sent after a timeout, REC_MISS received,
DISCONNECT copies, records retransmitted, retransmission rounds, handshake tries and time,
transfer time, throughput, and `ok` (1 if every blast was confirmed).

Receiver (`results.csv`): DATA packets received, new / duplicate / bad records,
IS_BLAST_OVER received, REC_MISS sent (and how many were empty), duplicate FILE_HDRs,
DISCONNECT copies, packets sent and dropped by its garbler, how often it waited for a free
slot, transfer time, throughput, and `complete` (the exit status as 1/0). Its `p` is its
own garbler's; the receiver cannot see the sender's.

Throughput is file bytes / transfer time, in MB/s (10^6 bytes per second). The two
programs time the transfer slightly differently:

- **Sender:** from the end of the handshake to the last empty REC_MISS. This is the
  end-to-end time and the one to plot.
- **Receiver:** from the first packet after the handshake to the moment the last missing
  record arrives. It does not include the final IS_BLAST_OVER / REC_MISS exchange, so if
  that empty REC_MISS is dropped, the sender waits for the 500 ms retry and the receiver's
  time stays short.

Neither includes the handshake, so a lost FILE_HDR or FILE_HDR_ACK does not change the
throughput (the sender records it separately as `handshake_ms`).

## Experiments (Phase 7)

`run_experiments.sh` sends a 12 MB random file at p = 0, 1, 2, 5, 10, 15, 20, 25, 30, 40
and 50% (garbler on both sides), 5 runs per p and 10 at 15-30%, once with the default
500 ms IS_BLAST_OVER timeout and once with `-t 50`. Every run starts a fresh receiver and
checks both exit codes and the md5. Seeds depend only on p and the run number, so any
run can be repeated, and both timeouts see exactly the same packet losses.

```bash
make
sh run_experiments.sh                 # ~13 min on Linux; writes results/
python3 plot_results.py               # results/*.png, summary.md, per_run.md
```

A sweep can be split up or resumed into the same directory, e.g.
`APPEND=1 TIMEOUTS=500 LOSS=0.5 RUN_FROM=3 RUN_TO=5 sh run_experiments.sh`.
`LOSS`, `RUNS`, `RUNS_CLIFF`, `CLIFF`, `TIMEOUTS`, `SIZE`, `REC`, `M` and `GAP` can be
overridden the same way. `results/env.txt` records the machine and every piece run.

Results in `results/` (Ubuntu 22.04 VM, loopback, rec 1024, M 5000; 150 runs, all md5 ok):

![Throughput vs. loss](results/throughput_vs_loss.png)

- Up to 2% loss, median throughput stays at 314-324 MB/s, 96-99% of the sender's pacing limit
  (16 x 1024 bytes every 50 us = 328 MB/s). Losses there are repaired in one
  retransmission round and never trigger an IS_BLAST_OVER timeout.
- Once an IS_BLAST_OVER or its REC_MISS is lost, the sender waits a full timeout. A
  clean transfer takes ~40 ms, so one 500 ms timeout costs 12 times the transfer. From
  10% loss on, 95-99% of the transfer time is spent waiting out timeouts
  (`results/timeouts_retransmits.png`), and the median drops to 11 MB/s at 10% and
  0.26 MB/s at 50%.
- With `-t 50` the same losses cost a tenth of the wait: 79 MB/s at 10%, 2.3 MB/s at 50%,
  roughly 7-9x the 500 ms series. Near 5-15% a run either has no timeouts or several,
  which is why single runs spread so widely there.

Full numbers: `results/summary.md` (per loss rate) and `results/per_run.md` (every run).

