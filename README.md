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
sender/sender.c     sender program   (Arsh)
receiver/receiver.c receiver program (Kritan)
tests/test_packet.c round-trip tests for every packet type
tests/test_blast.c  unit tests for blast.c
tests/e2e_single_blast.sh  sender -> receiver over loopback, compares md5
```

## Build and run

```bash
make            # builds bin/sender and bin/receiver
make test       # unit tests + end-to-end test
make unit       # unit tests only
make e2e        # end-to-end transfers over 127.0.0.1 only
make clean
```

```bash
./bin/receiver [-m max_M] [-d out_dir] <port>
./bin/sender [-g gap_us] <file> <host> <port> <rec_size> <M>
```

`-g` sets the gap between DATA packets in microseconds (default 50, `0` = no pacing).
Without pacing, a blast arrives faster than the receiver can drain its socket. Linux caps
the receive buffer at about 416 KB (`net.core.rmem_max`), so the kernel silently drops most
of a large blast even with no garbler loss. 50 us held up in testing with the CPU fully
loaded; lower values are faster but start dropping under load.

Both programs will later take `-p <loss prob>` and `-s <seed>` for the garbler (Step 3A-1).
