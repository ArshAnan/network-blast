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
sender/sender.c     sender program   (Arsh)
receiver/receiver.c receiver program (Kritan)
tests/test_packet.c round-trip tests for every packet type
```

## Build and run

```bash
make            # builds bin/sender and bin/receiver
make test       # runs the packet round-trip tests
make clean
```

```bash
./bin/receiver <port>
./bin/sender <file> <host> <port> <rec_size> <M>
```

Both programs will later take `-p <loss prob>` and `-s <seed>` for the garbler (Step 3A-1).
