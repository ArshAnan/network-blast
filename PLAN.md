# BLAST Project Plan

**CSc 412 — Arsh Anand & Kritan Baniya**

BLAST: a fast file-transfer protocol over UDP, written in C on Linux. We measure its throughput at different packet-loss rates.

## Who owns what

| Area | Owner |
|---|---|
| Sender (state machine, blasts, retransmission, async disk reader) | **Arsh** |
| Garbler (packet-loss injection) | **Arsh** |
| Receiver (bitmap, `REC_MISS`, teardown/linger, async writer) | **Kritan** |
| Measurement (stats CSV, experiment script, graph) | **Kritan** |
| Packet format, integration testing, report | **Both** |

## Schedule at a glance

> These dates assume we finish by **Sat Dec 6**. If the deadline is different, shift the dates here and commit the change.

| Dates | Phase | Arsh | Kritan | Milestone tag |
|---|---|---|---|---|
| Sun Nov 23 – Mon Nov 24 | 0. Foundation | 0.1, 0.2, 0.3a, 0.4 | 0.1, 0.2, 0.3b, 0.4 | `v0.0-foundation` |
| Tue Nov 25 | 1. Setup handshake | 1A | 1K | `v0.1-handshake` |
| Wed Nov 26 – Thu Nov 27 | 2. One blast, no loss | 2A | 2K | `v0.2-single-blast` |
| Fri Nov 28 – Sat Nov 29 | 3. Loss + retransmission | 3A-1, 3A-2 | 3K | `v0.3-retransmit` |
| Sun Nov 30 – Mon Dec 1 | 4. Full file + teardown | 4A | 4K | `v1.0-working` |
| Tue Dec 2 – Wed Dec 3 | 5. Async buffers | 5A | 5K | `v1.1-async` |
| Wed Dec 3 | 6. Statistics | 6A | 6K | `v1.2-stats` |
| Thu Dec 4 – Sat Dec 6 | 7. Experiments + report | 7.0–7.6 | 7.0–7.6 | `v2.0-final` |

At the end of each phase, meet and test the sender and receiver together. Tag the phase only when its "Done when" checks pass.

---

## Phase 0: Foundation (Sun Nov 23 – Mon Nov 24)

- [x] **0.1 (Both)**: Set up the repo with `common/`, `sender/`, `receiver/`, a `Makefile`, a README and `.gitignore`.
  *Done when:* `make` builds two empty programs, `sender` and `receiver`.
- [x] **0.2 (Both)**: Write `common/packet.h`: a 1-byte type enum (`FILE_HDR`, `FILE_HDR_ACK`, `DATA`, `IS_BLAST_OVER`, `REC_MISS`, `DISCONNECT`), a sequence field, constants (`MAX_RECS_PER_PKT = 16`, record sizes 256/512/1024, `M_MIN = 200`, `M_MAX = 10000`) and one struct per packet type. All multi-byte fields use network byte order.
  *Done when:* both of us have reviewed and agreed on the header.
- [x] **0.3a (Arsh)**: Write serialize/deserialize for `FILE_HDR`, `FILE_HDR_ACK` and `DATA` (segment list `{(st_rec, end_rec), …}` followed by up to 16 records).
  *Done when:* a test that packs and unpacks each type passes.
- [x] **0.3b (Kritan)**: Write serialize/deserialize for `IS_BLAST_OVER(M_st, M_fin)`, `REC_MISS` (list of ranges) and `DISCONNECT`.
  *Done when:* a test that packs and unpacks each type passes.
- [x] **0.4 (Both)**: "Hello" UDP test. The sender `sendto`s one packet, and the receiver `recvfrom`s it and prints the decoded fields.
  *Done when:* it works across two terminals.

## Phase 1: Setup handshake (Tue Nov 25)

- [x] **1A (Arsh)**: The sender sends `FILE_HDR` (file size, record size, destination filename, proposed M). It uses `select` with a timeout to retransmit until `FILE_HDR_ACK` arrives. Command-line args: file, host, port, record size, M.
  *Done when:* starting the receiver 5 s after the sender still works, because the sender retries until it connects.
- [x] **1K (Kritan)**: The receiver waits for `FILE_HDR`, creates the output file (`ftruncate` to the full size), agrees on `M = min(proposed, own capacity)` and replies `FILE_HDR_ACK`. It re-sends the ACK if a duplicate `FILE_HDR` arrives.
  *Done when:* both sides print the same agreed M.

## Phase 2: One blast, no loss (Wed Nov 26 – Thu Nov 27)

- [x] **2A (Arsh)**: The sender reads the file into records and packs up to 16 records into each `DATA` packet (one segment). It sends one blast of up to M records, then sends `IS_BLAST_OVER(M_st, M_fin)`.
  *Done when:* the receiver gets all the packets.
- [x] **2K (Kritan)**: The receiver parses `DATA`, `pwrite`s each record at `rec_no × rec_size` and sets that record's bit in the per-blast bitmap. For now, it answers `IS_BLAST_OVER` with an empty `REC_MISS`.
  *Done when:* for a file smaller than M records, `md5sum` of the input and output match.

## Phase 3: Loss + retransmission (Fri Nov 28 – Sat Nov 29)

> The garbler moved here from the proposal's later week, because we need real packet loss to test retransmission.

- [x] **3A-1 (Arsh)**: **Garbler.** `garbled_sendto()` wraps `sendto` and drops each packet with probability p. It takes `-p <prob>` and `-s <seed>` flags and uses a seeded RNG. It applies to both data and control packets, and both programs use it.
  *Done when:* about half the packets are dropped at p = 0.5, and the same seed drops the same packets.
- [x] **3K (Kritan)**: On `IS_BLAST_OVER`, the receiver scans the bitmap, compresses the gaps into ranges and sends `REC_MISS`. It re-answers duplicate `IS_BLAST_OVER`s.
  *Done when:* the printed missing ranges are correct when packets are dropped.
- [x] **3A-2 (Arsh)**: The sender handles `REC_MISS`. It builds multi-segment `DATA` packets for only the missing ranges, resends them, then sends `IS_BLAST_OVER` again. It retransmits `IS_BLAST_OVER` on timeout and loops until `REC_MISS` comes back empty.
  *Done when:* a small file sent at p = 5% has a matching md5.

## Phase 4: Full file + teardown (Sun Nov 30 – Mon Dec 1)

- [x] **4A (Arsh)**: The sender loops blast after blast until the whole file is sent. Then it sends `DISCONNECT`, a few copies in case one is dropped.
  *Done when:* the sender exits cleanly.
- [x] **4K (Kritan)**: The receiver handles multiple blasts, resetting the bitmap for each blast (keyed on `M_st`). On `DISCONNECT`, it lingers for about 2× the timeout, re-answering any `IS_BLAST_OVER`, then exits. It also exits on an idle timeout if `DISCONNECT` never arrives.
  *Done when:* a 10–15 MB file has a matching md5 at p = 0%, 5% and 20%.

🏁 **Tag `v1.0-working`: the protocol works end to end.**

## Phase 5: Async buffers B′ (Tue Dec 2 – Wed Dec 3)

- [x] **5A (Arsh)**: The sender gets a circular buffer of M slots. A disk-reader pthread fills it, and the network thread packs however many records are ready (1–16). Use a mutex plus condition variables. ⚠️ Don't free a slot until its blast gets an empty `REC_MISS`, because a retransmission may still need that record.
  *Done when:* md5 still matches at 20% loss.
- [x] **5K (Kritan)**: The receiver gets a circular buffer. The network thread places records by number, and a writer thread flushes contiguous records to disk with `pwrite`.
  *Done when:* md5 still matches at 20% loss.

## Phase 6: Statistics (Wed Dec 3)

- [x] **6A (Arsh)**: Sender counters for packets sent, packets dropped by the garbler, records retransmitted and elapsed time.
  *Done when:* the counters print when the sender exits.
- [x] **6K (Kritan)**: Receiver counters, plus one CSV line per run with file size, record size, M, p, the counters, elapsed time and throughput (`file bytes / transfer time`).
  *Done when:* `results.csv` gains one line per run.

## Phase 7: Experiments + report (Thu Dec 4 – Sat Dec 6)

What the project PDF still needs from us: (1) throughput measured at various packet-loss rates, (2) per-run statistics on packets lost and throughput, (3) a graph of throughput vs. loss rate, (4) a report that (5) includes the source and (6) states each student's distinct role.

Pilot (Linux, loopback, 12 MB, rec 1024, M 5000, 500 ms timeout, garbler on both sides): p = 1–10% → 287–320 MB/s with 0 IS_BLAST_OVER timeouts; p = 20% → 2.6 MB/s (9 timeouts); 30% → 1.6 MB/s; 50% → 0.19 MB/s (126 timeouts, 64 s). The whole transfer takes ~40 ms, so a single 500 ms timeout costs 12× the transfer itself. Near the cliff a run either has no timeouts or several, so we need more runs there and should plot medians with min–max, not a mean of 3.

- [x] **7.0 Fix the experiment setup** and write it in the report.
  - Run on **Linux** (the PDF requires it; macOS socket buffers behave differently). Record CPU, kernel, `net.core.rmem_max`, and that it is loopback (127.0.0.1), not two machines.
  - Garbler on **both** sides with the same p and different seeds (the network can drop any packet, data or control).
  - Main curve: one 12 MB random file (PDF: 10–15 MB), rec size 1024, M 5000, `-g 50`.
  *Done when:* these are written at the top of `run_experiments.sh`.
- [x] **7.1 (recommended) Make the IS_BLAST_OVER timeout a flag.** Add `-t <ms>` to the sender (default `BLAST_OVER_RETRY_MS` = 500) and to the receiver (linger = 2 × t). This lets us run a second series with a short timeout (e.g. 50 ms) to show the cliff is the timeout, not the protocol.
  *Done when:* `make test` passes and a 12 MB run at p = 20% with `-t 50` has a matching md5.
- [x] **7.2 `run_experiments.sh`.**
  - Build, create the test file once, save its md5.
  - p = 0, 1, 2, 5, 10, 15, 20, 25, 30, 40, 50%. 5 runs per p; 10 runs at 15–30% (where results are bimodal).
  - Each run: a fresh output dir and port; start the receiver (`-p`, `-s`, `-c results/receiver.csv`), wait 0.2 s, run the sender (`-p`, `-s`, `-c results/sender.csv`), wait for the receiver.
  - Deterministic seeds (e.g. sender seed = 1000 × run + p index, receiver seed = sender seed + 500) so any run can be repeated.
  - After every run check both exit codes and the md5; log `p, run, seeds, md5_ok, exit codes` to `results/runs.log`. Kill a stray receiver if the sender fails.
  - If 7.1 is done, run the same sweep again with `-t 50` (add a `timeout_ms` column or separate CSVs).
  - Expect ~10–15 min per 500 ms series (each 50% run takes ~65 s).
  - `APPEND=1` with `RUN_FROM`/`RUN_TO` splits a sweep into pieces or resumes one (seeds depend only on p and the run number).
  *Done when:* every planned run is logged, every md5 matches, and the CSVs have one row per run.
- [x] **7.3 `plot_results.py`** (Python + matplotlib, reads only the CSVs).
  - **Fig. 1 (required): throughput vs. loss rate.** Median per p with min–max bars, each run as a faint dot, **log y-axis** (values span 0.2–320 MB/s), one line per timeout series.
  - Fig. 2: IS_BLAST_OVER timeouts and records retransmitted vs. p (explains the cliff).
  - `results/summary.csv` + a markdown table, per p: runs, median/mean/min/max throughput, packets sent, packets lost (sender + receiver garbler drops), records resent, timeouts.
  *Done when:* the PNGs and the summary table are produced from a clean run of the script.
- [x] **7.4 Sanity-check the numbers** before writing them up.
  - p = 0 should sit near the pacing ceiling: 16 KB per 50 µs ≈ 327 MB/s. Say in the report that this, not the network, limits the flat part of the curve.
  - Measured drop rate (`pkts_dropped / pkts_sent`) ≈ p on each side.
  - `ok = 1` and `complete = 1` in every row.
  - Optional: kernel drops = sender DATA sent − garbler drops vs. receiver DATA received.
  *Done when:* any surprise is explained or fixed and re-run.
  *Result:* 150/150 runs complete with matching md5, 0 bad records; p = 0 at 322–325 MB/s (98–99% of the 328 MB/s pacing limit) with 0 retransmissions; measured loss within ±0.6 points of p.
- [ ] **7.5 Write the report** (final PDF). Sections mapped to the PDF:
  1. Overview: BLAST, its 3 phases, why UDP instead of TCP.
  2. Packet formats: one table per type (fields, sizes, network byte order, segment list, REC_MISS ranges).
  3. State machines: sender and receiver diagrams with every timeout (FILE_HDR retry 500 ms / give-up 60 s, IS_BLAST_OVER retry, linger 1 s, idle 10 s) and how they map to UNIX calls (`socket`, `sendto`/`recvfrom`, `select` timeouts in place of `alarm`, with the reason, `pwrite`, pthreads).
  4. Buffers B′: reader/writer threads (PDF Fig. 1), why packets carry 1–16 records, the `-D`/`-W` tests.
  5. Garbler: seeded RNG, applies to data and control packets on both sides.
  6. Testing: unit, end-to-end and ThreadSanitizer tests; md5 at every loss rate.
  7. Experiment setup (from 7.0).
  8. Results: Fig. 1, Fig. 2, the summary table; full per-run table (packets lost, throughput) in an appendix.
  9. Discussion: pacing-limited flat region, timeout-driven cliff, what the short-timeout series shows, limitations (loopback, independent random loss, fixed timeout).
  10. **Team roles (required):** each student's distinct role, checked against the git history.
  11. **Appendix: source** (listing or attached zip, as the PDF asks).
  *Done when:* both of us have reviewed the final PDF.
  *Status:* draft written; PDF in `report/` (also a live doc that exports to PDF). Waiting for both reviews before ticking.
- [ ] **7.6 Wrap up the repo.**
  - Commit `run_experiments.sh`, `plot_results.py`, `results/` CSVs, log and PNGs (change the `.gitignore` line `results/*.csv` so the data is kept).
  - README: how to run the experiments and the plot, and the headline result.
  - From a clean clone on Linux: `make test` and `make tsan` pass.
  - Tick this file, tag `v2.0-final`, and make the source zip with `git archive --format=zip -o blast-src.zip v2.0-final`.
  *Done when:* the PDF and the source zip are submitted.

🏁 **Tag `v2.0-final`.**

---

## How we work in git

1. **One step = one branch = one pull request** (or at least one commit). Name branches like `step-3K-rec-miss`.
2. **Put the step number in the commit message**, e.g. `Step 3K: receiver computes REC_MISS ranges`.
3. **Commit under your own name.** Each person commits their own steps.
4. **The other person reviews** before merging to `main`.
5. **Tick the checkbox** in this file when a step is merged.
6. **Tag each milestone** after the joint test passes: `git tag v0.1-handshake && git push --tags`.
7. **Commit as we go**, so the history shows the real order and dates of the work.
