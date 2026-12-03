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
| Thu Dec 4 – Sat Dec 6 | 7. Experiments + report | 7A | 7K-1, 7K-2 | `v2.0-final` |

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

- [ ] **2A (Arsh)**: The sender reads the file into records and packs up to 16 records into each `DATA` packet (one segment). It sends one blast of up to M records, then sends `IS_BLAST_OVER(M_st, M_fin)`.
  *Done when:* the receiver gets all the packets.
- [ ] **2K (Kritan)**: The receiver parses `DATA`, `pwrite`s each record at `rec_no × rec_size` and sets that record's bit in the per-blast bitmap. For now, it answers `IS_BLAST_OVER` with an empty `REC_MISS`.
  *Done when:* for a file smaller than M records, `md5sum` of the input and output match.

## Phase 3: Loss + retransmission (Fri Nov 28 – Sat Nov 29)

> The garbler moved here from the proposal's later week, because we need real packet loss to test retransmission.

- [ ] **3A-1 (Arsh)**: **Garbler.** `garbled_sendto()` wraps `sendto` and drops each packet with probability p. It takes `-p <prob>` and `-s <seed>` flags and uses a seeded RNG. It applies to both data and control packets, and both programs use it.
  *Done when:* about half the packets are dropped at p = 0.5, and the same seed drops the same packets.
- [ ] **3K (Kritan)**: On `IS_BLAST_OVER`, the receiver scans the bitmap, compresses the gaps into ranges and sends `REC_MISS`. It re-answers duplicate `IS_BLAST_OVER`s.
  *Done when:* the printed missing ranges are correct when packets are dropped.
- [ ] **3A-2 (Arsh)**: The sender handles `REC_MISS`. It builds multi-segment `DATA` packets for only the missing ranges, resends them, then sends `IS_BLAST_OVER` again. It retransmits `IS_BLAST_OVER` on timeout and loops until `REC_MISS` comes back empty.
  *Done when:* a small file sent at p = 5% has a matching md5.

## Phase 4: Full file + teardown (Sun Nov 30 – Mon Dec 1)

- [ ] **4A (Arsh)**: The sender loops blast after blast until the whole file is sent. Then it sends `DISCONNECT`, a few copies in case one is dropped.
  *Done when:* the sender exits cleanly.
- [ ] **4K (Kritan)**: The receiver handles multiple blasts, resetting the bitmap for each blast (keyed on `M_st`). On `DISCONNECT`, it lingers for about 2× the timeout, re-answering any `IS_BLAST_OVER`, then exits. It also exits on an idle timeout if `DISCONNECT` never arrives.
  *Done when:* a 10–15 MB file has a matching md5 at p = 0%, 5% and 20%.

🏁 **Tag `v1.0-working`: the protocol works end to end.**

## Phase 5: Async buffers B′ (Tue Dec 2 – Wed Dec 3)

- [ ] **5A (Arsh)**: The sender gets a circular buffer of M slots. A disk-reader pthread fills it, and the network thread packs however many records are ready (1–16). Use a mutex plus condition variables. ⚠️ Don't free a slot until its blast gets an empty `REC_MISS`, because a retransmission may still need that record.
  *Done when:* md5 still matches at 20% loss.
- [ ] **5K (Kritan)**: The receiver gets a circular buffer. The network thread places records by number, and a writer thread flushes contiguous records to disk with `pwrite`.
  *Done when:* md5 still matches at 20% loss.

## Phase 6: Statistics (Wed Dec 3)

- [ ] **6A (Arsh)**: Sender counters for packets sent, packets dropped by the garbler, records retransmitted and elapsed time.
  *Done when:* the counters print when the sender exits.
- [ ] **6K (Kritan)**: Receiver counters, plus one CSV line per run with file size, record size, M, p, the counters, elapsed time and throughput (`file bytes / transfer time`).
  *Done when:* `results.csv` gains one line per run.

## Phase 7: Experiments + report (Thu Dec 4 – Sat Dec 6)

- [ ] **7K-1 (Kritan)**: `run_experiments.sh` runs p = 0, 1, 2, 5, 10, 15 and 20%, 3 runs each, with an `md5sum` check after every run.
  *Done when:* all 21 runs are logged and verified.
- [ ] **7K-2 (Kritan)**: A plot script (Python + matplotlib) that averages the 3 runs per p and draws average throughput vs. loss rate.
  *Done when:* the graph PNG is produced.
- [ ] **7A (Arsh)**: Write the report: overview, packet formats, state-machine diagrams, buffers, garbler, results and discussion. Kritan writes the results section from 7K.
  *Done when:* the final PDF is done and both of us have reviewed it.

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
