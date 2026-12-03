CC      ?= cc
CFLAGS  ?= -std=c11 -Wall -Wextra -O2 -g
CFLAGS  += -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -Icommon
LDFLAGS += -pthread

COMMON_SRC = common/packet.c common/pkt_setup_data.c common/pkt_control.c common/net.c
COMMON_OBJ = $(COMMON_SRC:.c=.o)
COMMON_HDR = common/packet.h common/net.h

.PHONY: all clean test

all: bin/sender bin/receiver

bin/sender: sender/sender.o $(COMMON_OBJ) | bin
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

bin/receiver: receiver/receiver.o $(COMMON_OBJ) | bin
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

bin/test_packet: tests/test_packet.o $(COMMON_OBJ) | bin
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

bin:
	mkdir -p bin

test: bin/test_packet
	./bin/test_packet

%.o: %.c $(COMMON_HDR)
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -rf bin */*.o
