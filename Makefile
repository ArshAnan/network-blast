CC      ?= cc
CFLAGS  ?= -std=c11 -Wall -Wextra -O2 -g
CFLAGS  += -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -Icommon
LDFLAGS += -pthread

COMMON_SRC = common/packet.c common/pkt_setup_data.c common/pkt_control.c common/net.c common/blast.c common/garbler.c common/recbuf.c common/stats.c
COMMON_OBJ = $(COMMON_SRC:.c=.o)
COMMON_HDR = common/packet.h common/net.h common/blast.h common/garbler.h common/recbuf.h common/stats.h

.PHONY: all clean test unit e2e tsan

all: bin/sender bin/receiver

bin/sender: sender/sender.o $(COMMON_OBJ) | bin
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

bin/receiver: receiver/receiver.o $(COMMON_OBJ) | bin
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

bin/test_packet: tests/test_packet.o $(COMMON_OBJ) | bin
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

bin/test_blast: tests/test_blast.o $(COMMON_OBJ) | bin
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

bin/test_garbler: tests/test_garbler.o $(COMMON_OBJ) | bin
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

bin/test_recbuf: tests/test_recbuf.o $(COMMON_OBJ) | bin
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

bin:
	mkdir -p bin

test: unit e2e

unit: bin/test_packet bin/test_blast bin/test_garbler bin/test_recbuf
	./bin/test_packet
	./bin/test_blast
	./bin/test_garbler
	./bin/test_recbuf

e2e: bin/sender bin/receiver
	sh tests/e2e_single_blast.sh
	sh tests/e2e_loss.sh
	sh tests/e2e_full.sh
	sh tests/e2e_async.sh

# Phase 5: the same programs built with ThreadSanitizer (in bin/tsan/, so
# they never mix with the normal objects), then the end-to-end tests run
# on them. Any data race makes the program exit 66 and the test fail.
TSAN_CFLAGS = -std=c11 -Wall -Wextra -O1 -g -fsanitize=thread \
              -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -Icommon

bin/tsan/sender: sender/sender.c $(COMMON_SRC) $(COMMON_HDR)
	mkdir -p bin/tsan
	$(CC) $(TSAN_CFLAGS) -o $@ sender/sender.c $(COMMON_SRC) -pthread

bin/tsan/receiver: receiver/receiver.c $(COMMON_SRC) $(COMMON_HDR)
	mkdir -p bin/tsan
	$(CC) $(TSAN_CFLAGS) -o $@ receiver/receiver.c $(COMMON_SRC) -pthread

tsan: bin/tsan/sender bin/tsan/receiver
	SENDER=./bin/tsan/sender RECEIVER=./bin/tsan/receiver \
	TSAN_OPTIONS="halt_on_error=1 exitcode=66" sh tests/e2e_async.sh
	SENDER=./bin/tsan/sender RECEIVER=./bin/tsan/receiver \
	TSAN_OPTIONS="halt_on_error=1 exitcode=66" sh tests/e2e_loss.sh

%.o: %.c $(COMMON_HDR)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf bin */*.o
