/**
* BSD 2-Clause License
*
* Copyright (c) 2022 - 2026, Manas Kamal Choudhury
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
 * Host-side checks for the XFS on-disk contract.  No kernel headers: this
 * links xfs_crc32c.c unchanged so the same code that verifies metadata on
 * the guest is tested before QEMU starts.
 */

#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <stddef.h>
#include <string.h>
#include <Fs/XFS/xfs_format.h>

static int failures;

#define CHECK(expr) do { \
	if (!(expr)) { \
		printf("xfs_format: FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
		failures++; \
	} \
} while (0)

static uint32_t independent_hash(const char* s, int len) {
	uint32_t h = 0;
	for (int i = 0; i < len; i++) {
		h = (h << 7) | (h >> 25);
		h ^= (uint8_t)s[i];
	}
	return h;
}

int main(void) {
	/* on-disk sizes */
	CHECK(sizeof(struct xfs_dsb) == 304);
	CHECK(offsetof(struct xfs_dsb, sb_crc) == 224);
	CHECK(offsetof(struct xfs_dsb, sb_features_incompat) == 216);
	CHECK(sizeof(struct xfs_agf) == 224);
	CHECK(offsetof(struct xfs_agf, agf_crc) == 216);
	CHECK(sizeof(struct xfs_agi) == 344);
	CHECK(offsetof(struct xfs_agi, agi_crc) == 312);
	CHECK(sizeof(struct xfs_agfl) == 36);
	CHECK(offsetof(struct xfs_agfl, agfl_crc) == 32);
	CHECK(sizeof(struct xfs_dinode) == 176);
	CHECK(offsetof(struct xfs_dinode, di_crc) == 100);
	CHECK(offsetof(struct xfs_dinode, di_big_nextents) == 24);
	CHECK(offsetof(struct xfs_dinode, di_nextents) == 76);
	CHECK(offsetof(struct xfs_dinode, di_forkoff) == 82);
	CHECK(sizeof(struct xfs_btree_block_shdr) == 48);
	CHECK(sizeof(struct xfs_btree_block_lhdr) == 64);
	CHECK(8 + offsetof(struct xfs_btree_block_shdr, bb_crc) == 52);
	CHECK(8 + offsetof(struct xfs_btree_block_lhdr, bb_crc) == 64);
	CHECK(sizeof(struct xfs_dir3_blk_hdr) == 48);
	CHECK(sizeof(struct xfs_dir3_data_hdr) == 64);
	CHECK(sizeof(struct xfs_dir3_leaf_hdr) == 64);
	CHECK(sizeof(struct xfs_da3_node_hdr) == 64);
	CHECK(sizeof(struct xfs_dir3_free_hdr) == 64);
	CHECK(sizeof(struct xfs_dir2_block_tail) == 8);
	CHECK(sizeof(struct xfs_dsymlink_hdr) == 56);
	CHECK(sizeof(struct xlog_rec_header) == 512);
	CHECK(offsetof(struct xlog_rec_header, h_num_logops) == 40);
	CHECK(offsetof(struct xlog_rec_header, h_size) == 320);
	CHECK(sizeof(struct xlog_op_header) == 12);

	/* CRC32C check value */
	{
		const char* v = "123456789";
		uint32_t c = XfsCrc32cFinal(XfsCrc32c(XfsCrc32cSeed(), v, 9));
		CHECK(c == 0xE3069283U);
		CHECK(XfsCrc32cSelfTest() == 1);
	}

	/* verify helper with a CRC field at offset 4 */
	{
		uint8_t b[12] = { 1, 2, 3, 4, 0, 0, 0, 0, 9, 8, 7, 6 };
		uint32_t crc = XfsCrc32cSeed();
		crc = XfsCrc32c(crc, b, 4);
		uint8_t z[4] = { 0, 0, 0, 0 };
		crc = XfsCrc32c(crc, z, 4);
		crc = XfsCrc32c(crc, b + 8, 4);
		uint32_t final = XfsCrc32cFinal(crc);
		xfs_put_le32(b + 4, final);
		CHECK(XfsCrc32cVerify(b, sizeof(b), 4, final) == 1);
		b[0] ^= 1;
		CHECK(XfsCrc32cVerify(b, sizeof(b), 4, final) == 0);
	}

	/* bmbt bit packing */
	{
		struct xfs_bmbt_rec r;
		XfsExtent e;
		uint64_t l0, l1;
		uint64_t startoff = 0x12345ULL, startblock = 0x6789AULL;
		uint32_t blockcount = 0x7FFU;
		l0 = (1ULL << 63) | (startoff << 9) | ((startblock >> 43) & 0x1FFULL);
		l1 = ((startblock & 0x7FFFFFFFFFFULL) << 21) | blockcount;
		xfs_put_be64(&r.l0, l0);
		xfs_put_be64(&r.l1, l1);
		xfs_bmbt_decode(&r, &e);
		CHECK(e.startoff == startoff);
		CHECK(e.startblock == startblock);
		CHECK(e.blockcount == blockcount);
		CHECK(e.unwritten == 1);
	}

	/* directory hash vectors */
	CHECK(xfs_dir_hash(".", 1) == independent_hash(".", 1));
	CHECK(xfs_dir_hash("..", 2) == independent_hash("..", 2));
	CHECK(xfs_dir_hash("hello.txt", 9) == independent_hash("hello.txt", 9));
	CHECK(xfs_dir_hash(".", 1) == 0x2EU);
	CHECK(xfs_dir_hash("..", 2) == 0x172EU);
	CHECK(xfs_dir_hash("hello.txt", 9) == 0x9D168F12U);

	/* delayed-allocation mask */
	CHECK(xfs_isnullstartblock(0) == 0);
	CHECK(xfs_isnullstartblock((((uint64_t)1 << 35) - 1) << 17) == 1);

	if (failures) {
		printf("xfs_format: %d check(s) failed\n", failures);
		return 1;
	}
	printf("xfs_format: all checks passed\n");
	return 0;
}
