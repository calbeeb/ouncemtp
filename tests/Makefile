# Host-side protocol tests (Linux/macOS, no Switch needed):
#   make -C tests
# Builds the portable MTP responder against an emulated USB bulk pipe with
# ASan/UBSan, runs the receive-parser unit tests (rx_test.c), then runs the
# Python MTP initiator at USB 2 and USB 3 packet sizes, with the default
# 1 MiB transfer buffers and with the console's 4 MiB ones.
CC      ?= cc
CFLAGS  := -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -fsanitize=address,undefined -I../source
SRCS    := ../source/mtp.c ../source/objdb.c ../source/dataset.c ../source/status.c host_transport.c host_main.c

all: test

build/host_mtp: $(SRCS) $(wildcard ../source/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ $(SRCS) -lpthread

build/rx_test: rx_test.c ../source/mtp.c ../source/objdb.c ../source/dataset.c ../source/status.c $(wildcard ../source/*.h)
	@mkdir -p build
	$(CC) $(CFLAGS) -o $@ rx_test.c ../source/objdb.c ../source/dataset.c ../source/status.c -lpthread

test: build/host_mtp build/rx_test
	./build/rx_test
	python3 mtp_test.py build/host_mtp 512
	python3 mtp_test.py build/host_mtp 1024
	MTP_BUF=4194304 python3 mtp_test.py build/host_mtp 512
	MTP_BUF=4194304 python3 mtp_test.py build/host_mtp 1024

clean:
	rm -rf build

.PHONY: all test clean
