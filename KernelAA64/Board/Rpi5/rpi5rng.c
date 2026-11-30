/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are met:
*
* 1. Redistributions of source code must retain the above copyright notice, this
*    list of conditions and the following disclaimer.
*
* 2. Redistributions in binary form must reproduce the above copyright notice,
*    this list of conditions and the following disclaimer in the documentation
*    and/or other materials provided with the distribution.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
* AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
* IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
* DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
* SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
* CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
**/

/*
 * rpi5rng.c -- the BCM2712 hardware RNG ("brcm,bcm2711-rng200" at
 * 0x107d208000, bcm2712-ds.dtsi) as the DCL hwrng that /dev/random and
 * /dev/urandom read (DCL/linux_mm_shim.c). Without it the Pi 5 has no
 * entropy source and TLS (mbedtls in NetSurf) cannot seed its DRBG.
 *
 * Port of bcm2711_rng200_init / bcm2711_rng200_read from Linux
 * drivers/char/hw_random/iproc-rng200.c, with bounded waits.
 *
 * Only the hwrng header and macro-only headers here: <linux/...> and
 * Xeneva's own headers do not mix in one translation unit.
 */

#include <stdint.h>
#include <linux/hw_random.h>
#include <Board/Rpi5/bcm2712.h>
#include <bordoisila_io.h>

#ifdef __TARGET_BUILD_RPI5__

extern void* AuMapMMIO(uint64_t phys_addr, size_t page_count);
extern int hwrng_register(struct hwrng* rng);
extern void UARTDebugOut(const char* format, ...);

#define BCM2712_RNG_BASE	0x107D208000ULL

#define RNG_CTRL_OFFSET						0x00
#define RNG_CTRL_RNG_RBGEN_MASK				0x00001FFF
#define RNG_CTRL_RNG_DIV_CTRL_SHIFT			13
#define RNG_TOTAL_BIT_COUNT_OFFSET			0x0C
#define RNG_TOTAL_BIT_COUNT_THRESHOLD_OFFSET 0x10
#define RNG_FIFO_DATA_OFFSET				0x20
#define RNG_FIFO_COUNT_OFFSET				0x24
#define RNG_FIFO_COUNT_RNG_FIFO_COUNT_MASK	0x000000FF
#define RNG_FIFO_COUNT_RNG_FIFO_THRESHOLD_SHIFT 8

/* how long a read may wait for the warm up or an empty FIFO */
#define RNG_WAIT_MS 200

static volatile uint8_t* rng_base;
static struct hwrng rng200;

static inline uint32_t rd(uint32_t off) {
	return bordoisila_rd32(rng_base, off);
}

static inline void wr(uint32_t off, uint32_t v) {
	bordoisila_wr32_sync(rng_base, off, v);
}

static inline uint64_t ticks(void) {
	uint64_t t;
	__asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(t));
	return t;
}

static inline uint64_t ticks_per_ms(void) {
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return f / 1000;
}

/* bcm2711_rng200_init: discard the first 0x40000 bits, enable at 1 MHz */
static int rng200_init(struct hwrng* rng) {
	(void)rng;
	if (rd(RNG_CTRL_OFFSET) & RNG_CTRL_RNG_RBGEN_MASK)
		return 0; /* the firmware already runs it */
	wr(RNG_TOTAL_BIT_COUNT_THRESHOLD_OFFSET, 0x40000);
	wr(RNG_FIFO_COUNT_OFFSET, 2u << RNG_FIFO_COUNT_RNG_FIFO_THRESHOLD_SHIFT);
	wr(RNG_CTRL_OFFSET, (0x3u << RNG_CTRL_RNG_DIV_CTRL_SHIFT) | RNG_CTRL_RNG_RBGEN_MASK);
	return 0;
}

/* bcm2711_rng200_read: whole FIFO words; a tail shorter than a word takes
 * the low bytes of one more. Returns the bytes written */
static int rng200_read(struct hwrng* rng, void* data, size_t max, bool wait) {
	(void)rng;
	uint8_t* out = (uint8_t*)data;
	size_t got = 0;
	uint64_t end = ticks() + ticks_per_ms() * RNG_WAIT_MS;
	/* warm up: enough bits generated */
	while (rd(RNG_TOTAL_BIT_COUNT_OFFSET) <= 16) {
		if (!wait || ticks() > end)
			return 0;
	}
	while (got < max) {
		uint32_t words = rd(RNG_FIFO_COUNT_OFFSET) & RNG_FIFO_COUNT_RNG_FIFO_COUNT_MASK;
		if (!words) {
			if (got || !wait || ticks() > end)
				break;
			continue;
		}
		while (words-- && got < max) {
			uint32_t v = rd(RNG_FIFO_DATA_OFFSET);
			size_t n = max - got < 4 ? max - got : 4;
			for (size_t i = 0; i < n; i++)
				out[got + i] = (uint8_t)(v >> (8 * i));
			got += n;
		}
	}
	return (int)got;
}

/**
 * @brief AuRPI5RngInitialize -- register the SoC RNG as the hwrng behind
 * /dev/random and /dev/urandom
 */
void AuRPI5RngInitialize() {
	rng_base = (volatile uint8_t*)AuMapMMIO(BCM2712_RNG_BASE, 1);
	if (!rng_base) {
		UARTDebugOut("[rpi5-rng]: cannot map the RNG \r\n");
		return;
	}
	rng200.name = "bcm2712-rng200";
	rng200.init = rng200_init;
	rng200.read = rng200_read;
	rng200.quality = 1000;
	rng200_init(&rng200);
	if (hwrng_register(&rng200) == 0)
		UARTDebugOut("[rpi5-rng]: hardware RNG registered for /dev/urandom \r\n");
	else
		UARTDebugOut("[rpi5-rng]: hwrng table full \r\n");
}

#endif
