# ProstaReader - build for QNX 8.0
# Usage (after `source ~/qnx800/qnxsdp-env.sh`):
#   make                 # x86_64 target (QEMU)
#   make ARCH=aarch64le  # Raspberry Pi / ARM QEMU
#   make test            # host unit test of triage rules (plain gcc)

ARCH   ?= x86_64
CC     := qcc -Vgcc_nto$(ARCH)
CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Iinclude
OUT    := build/$(ARCH)

all: $(OUT)/pstat $(OUT)/reader $(OUT)/guardian $(OUT)/cpuload

$(OUT):
	mkdir -p $@

$(OUT)/pstat: src/pstat.c include/pstat.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ src/pstat.c -lm

$(OUT)/reader: src/reader.c src/triage.c src/dashboard.h include/*.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ src/reader.c src/triage.c -lsocket -lm

$(OUT)/guardian: src/guardian.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ src/guardian.c

$(OUT)/cpuload: src/cpuload.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ src/cpuload.c

test:
	mkdir -p build/host
	gcc -std=gnu11 -Wall -Wextra -Iinclude -o build/host/test_triage tests/test_triage.c src/triage.c -lm
	./build/host/test_triage

clean:
	rm -rf build

.PHONY: all test clean
