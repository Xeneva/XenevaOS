# Host tools for the LLM weight store (BaseHdr/Mm/weight_store_fmt.h).
#
#   make            build mkwstore, ggufq and lz4check
#   make test       LZ4 cross-check against the system lz4 tool, then a
#                   fake-model store built and verified end to end
#
# The kernel's own LZ4 decompressor (KernelAA64/Mm/lz4.c) is compiled in, so
# every chunk mkwstore writes is checked with the code the kernel will run.
# BaseHdr goes in with -idirafter: its headers are found for <Mm/...> while
# the host's libc headers keep priority over BaseHdr's freestanding ones.

CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -Wall -Wextra -std=gnu11 -idirafter ../../BaseHdr
OUT     ?= .

KERNEL_LZ4 = ../../KernelAA64/Mm/lz4.c
COMMON     = lz4c.c $(KERNEL_LZ4)
HEADERS    = lz4c.h ../../BaseHdr/Mm/lz4.h ../../BaseHdr/Mm/weight_store_fmt.h

.PHONY: all clean test

all: $(OUT)/mkwstore $(OUT)/ggufq $(OUT)/lz4check

$(OUT)/mkwstore: mkwstore.c $(COMMON) $(HEADERS)
	$(CC) $(CFLAGS) mkwstore.c $(COMMON) -o $@

$(OUT)/ggufq: ggufq.c
	$(CC) $(CFLAGS) ggufq.c -lm -o $@

$(OUT)/lz4check: lz4check.c $(COMMON) $(HEADERS)
	$(CC) $(CFLAGS) lz4check.c $(COMMON) -o $@

TMP ?= $(OUT)/test-tmp
test: all
	@mkdir -p $(TMP)
	@# mixed-entropy sample: text, zeros and random bytes
	@{ cat Makefile mkwstore.c lz4c.c $(KERNEL_LZ4); head -c 300000 /dev/zero; head -c 200000 /dev/urandom; cat mkwstore.c; } > $(TMP)/sample.bin
	lz4 -q -f -BI -B5 $(TMP)/sample.bin $(TMP)/ref.lz4
	$(OUT)/lz4check decode $(TMP)/ref.lz4 $(TMP)/sample.bin
	$(OUT)/lz4check encode $(TMP)/sample.bin $(TMP)/ours.lz4
	lz4 -q -d -f $(TMP)/ours.lz4 $(TMP)/ours.out
	cmp $(TMP)/sample.bin $(TMP)/ours.out && echo "lz4 -d decoded our blocks: match"
	$(OUT)/mkwstore -o $(TMP)/fake.img --fake 16 --seed 7
	$(OUT)/mkwstore --verify $(TMP)/fake.img
	$(OUT)/mkwstore -o $(TMP)/file.img -i $(TMP)/sample.bin -c 64
	$(OUT)/mkwstore --verify $(TMP)/file.img
	@rm -rf $(TMP)

clean:
	rm -f $(OUT)/mkwstore $(OUT)/ggufq $(OUT)/lz4check
	rm -rf $(TMP)
