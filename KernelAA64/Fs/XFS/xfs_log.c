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

/**
 * xfs_log.c -- read-only clean-log test.
 *
 * The driver never replays the log.  It accepts a volume only when the newest
 * complete record in the internal log is an unmount record.  The selected
 * record's UUID and, when present, its CRC are validated before the unmount
 * payload is accepted.  mkfs writes its initial clean record with h_crc == 0.
 */

#include <Fs/XFS/xfs.h>
#include <Mm/pmmngr.h>
#include <string.h>
#include <Drivers/uart.h>

typedef struct {
	XfsMount* mp;
	uint64_t rec_off;
	uint64_t log_linear;
	uint64_t log_bytes;
	uint32_t rec_len;
	uint8_t* page;
	uint64_t page_chunk;
	uint8_t loaded;
	int error;
} XfsLogReader;

static int xfs_log_reader_get(XfsLogReader* r, uint32_t off, void* dst, uint32_t n) {
	uint8_t* out = (uint8_t*)dst;
	while (n) {
		if (off >= r->rec_len || !r->log_bytes)
			return XFS_EIO;
		uint64_t abs = (r->rec_off + off) % r->log_bytes;
		uint64_t chunk = abs / XFS_BLOCK_SIZE;
		uint32_t in = (uint32_t)(abs % XFS_BLOCK_SIZE);
		uint32_t take = XFS_BLOCK_SIZE - in;
		if (take > n)
			take = n;
		if (take > r->rec_len - off)
			take = r->rec_len - off;
		if (!r->loaded || r->page_chunk != chunk) {
			if (XfsReadSectors(r->mp, (r->log_linear + chunk) * 8ULL, 8,
							   r->page) != XFS_OK) {
				r->error = XFS_EIO;
				return XFS_EIO;
			}
			r->page_chunk = chunk;
			r->loaded = 1;
		}
		memcpy(out, r->page + in, take);
		out += take;
		off += take;
		n -= take;
	}
	return XFS_OK;
}

static uint32_t xfs_log_header_blocks(uint32_t version, uint32_t hsize) {
	if (version == 2 && hsize > 32768U)
		return (hsize + 32767U) / 32768U;
	return 1;
}

/* xlog_cksum(): first 328 header bytes (h_crc zero), then 260 bytes of
 * each extended cycle header, then the packed body. */
static int xfs_log_record_crc_ok(XfsLogReader* r, uint32_t body_len,
								 uint32_t hblks, uint32_t version) {
	uint8_t sector[XFS_SECTOR_SIZE];
	if (xfs_log_reader_get(r, 0, sector, sizeof(sector)) != XFS_OK)
		return 0;
	uint32_t stored = xfs_le32(sector + 32);
	if (!stored) {
		/* mkfs emits one unchecked bootstrap record. Never allow an
		 * unchecked record later in a live log to authorize mounting. */
		return r->rec_off == 0 && xfs_be32(sector + 4) == 1 &&
			xfs_be64(sector + 16) == (1ULL << 32) &&
			xfs_be64(sector + 24) == (1ULL << 32) &&
			xfs_be32(sector + 36) == UINT32_MAX;
	}
	memset(sector + 32, 0, 4);
	uint32_t crc = XfsCrc32cUpdate(XfsCrc32cSeed(), sector, 328);
	uint32_t xheads = version == 2 ? (body_len - 1) / 32768U : 0;
	if (xheads >= hblks)
		return 0;
	for (uint32_t i = 1; i <= xheads; i++) {
		if (xfs_log_reader_get(r, i * XFS_SECTOR_SIZE, sector, 260) != XFS_OK)
			return 0;
		crc = XfsCrc32cUpdate(crc, sector, 260);
	}
	uint32_t off = hblks * XFS_SECTOR_SIZE;
	while (body_len) {
		uint32_t n = body_len < sizeof(sector) ? body_len : sizeof(sector);
		if (xfs_log_reader_get(r, off, sector, n) != XFS_OK)
			return 0;
		crc = XfsCrc32cUpdate(crc, sector, n);
		off += n;
		body_len -= n;
	}
	return XfsCrc32cFinal(crc) == stored;
}

static int xfs_log_record_is_unmount(XfsMount* mp, uint64_t rec_off,
									 uint32_t rec_len, uint32_t numops,
									 uint32_t header_blocks, uint32_t cycle,
									 uint8_t* page, uint64_t log_linear,
									 uint64_t log_bytes) {
	if (numops != 1 || rec_len < header_blocks * 512U)
		return 0;

	XfsLogReader r;
	memset(&r, 0, sizeof(r));
	r.mp = mp;
	r.rec_off = rec_off;
	r.rec_len = rec_len;
	r.log_linear = log_linear;
	r.log_bytes = log_bytes;
	r.page = page;

	uint32_t off = header_blocks * 512U;
	if (off > rec_len || rec_len - off < sizeof(struct xlog_op_header))
		return 0;
	struct xlog_op_header oh;
	if (xfs_log_reader_get(&r, off, &oh, sizeof(oh)) != XFS_OK)
		return 0;
	uint32_t len = xfs_be32(&oh.oh_len);
	if (!(oh.oh_flags & XFS_LOG_UNMOUNT_TRANS) ||
		len < sizeof(struct xfs_unmount_log_format) ||
		len > rec_len - off - sizeof(struct xlog_op_header))
		return 0;
	uint32_t step = sizeof(oh) + ((len + 3U) & ~3U);
	if (step > rec_len - off)
		return 0;
	/* Every packed body sector, including the op sector, has a cycle
	 * stamp. The bytes after the unmount item need not be zero. */
	for (uint32_t at = off; at < rec_len; at += XFS_SECTOR_SIZE) {
		uint8_t stamp[4];
		if (xfs_log_reader_get(&r, at, stamp, sizeof(stamp)) != XFS_OK)
			return 0;
		uint32_t expected = cycle + (rec_off + at >= log_bytes);
		if (expected == XFS_LOG_HEADER_MAGIC)
			expected++;
		if (xfs_be32(stamp) != expected)
			return 0;
	}

	struct xfs_unmount_log_format unmount;
	if (xfs_log_reader_get(&r, off + sizeof(oh), &unmount,
						   sizeof(unmount)) != XFS_OK)
		return 0;
	return xfs_le16(&unmount.magic) == XFS_LOG_UNMOUNT_TYPE;
}

int XfsLogIsClean(XfsMount* mp, uint8_t* clean) {
	if (!mp || !clean || !mp->logstart || !mp->logblocks)
		return XFS_EINVAL;
	*clean = 0;

	uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS)
		return XFS_ENOMEM;
	uint8_t* page = (uint8_t*)P2V(phys);

	uint64_t best_off = 0;
	uint32_t best_len = 0;
	uint32_t best_cycle = 0;
	uint64_t best_lsn = 0;
	uint32_t best_numops = 0;
	uint32_t best_hblks = 1;
	uint32_t best_body = 0;
	uint32_t best_version = 0, stamp_cycle = 0;
	uint64_t stamp_off = 0;
	uint8_t have = 0;
	uint64_t log_linear = xfs_fsb_to_block(mp, mp->logstart);
	uint64_t log_bytes = (uint64_t)mp->logblocks * XFS_BLOCK_SIZE;

	for (uint32_t i = 0; i < mp->logblocks; i++) {
		if (XfsReadSectors(mp, (log_linear + i) * 8ULL, 8, page) != XFS_OK) {
			AuPmmngrReleasePage(phys);
			return XFS_EIO;
		}
		for (uint32_t off = 0; off < XFS_BLOCK_SIZE; off += 512) {
			struct xlog_rec_header* h = (struct xlog_rec_header*)(page + off);
			uint64_t rec_off = (uint64_t)i * XFS_BLOCK_SIZE + off;
			uint32_t first = xfs_be32(&h->h_magicno);
			if (first != XFS_LOG_HEADER_MAGIC) {
				if (first && first >= stamp_cycle) {
					stamp_cycle = first;
					stamp_off = rec_off;
				}
				continue;
			}
			uint32_t version = xfs_be32(&h->h_version);
			uint32_t body_len = xfs_be32(&h->h_len);
			uint32_t numops = xfs_be32(&h->h_num_logops);
			uint32_t hsize = xfs_be32(&h->h_size);
			uint32_t cycle = xfs_be32(&h->h_cycle);
			uint64_t lsn = xfs_be64(&h->h_lsn);
			if (version != 1 && version != 2)
				continue;
			if (memcmp(h->h_fs_uuid, mp->uuid, 16) != 0)
				continue;
			uint64_t tail_lsn = xfs_be64(&h->h_tail_lsn);
			uint32_t tail_cycle = (uint32_t)(tail_lsn >> 32);
			if (!cycle || (lsn >> 32) != cycle ||
				(uint32_t)lsn != rec_off / XFS_SECTOR_SIZE ||
				!tail_cycle || tail_cycle > cycle || cycle - tail_cycle > 1 ||
				tail_lsn > lsn || (uint32_t)tail_lsn >= log_bytes / XFS_SECTOR_SIZE) {
				/* Don't fall back to an older unmount on malformed log
				 * metadata belonging to this filesystem. */
				AuPmmngrReleasePage(phys);
				return XFS_OK;
			}
			/* h_len is the body length after the 512-byte header. */
			if (body_len < 8U || body_len > (256U << 10) || (body_len & 7U))
				continue;
			if (hsize < (16U << 10) || hsize > (256U << 10))
				continue;
			if (!numops)
				continue;
			uint32_t hblks = xfs_log_header_blocks(version, hsize);
			uint64_t header_bytes = (uint64_t)hblks * XFS_SECTOR_SIZE;
			uint64_t total = header_bytes + body_len;
			if (rec_off >= log_bytes || total > log_bytes)
				continue;
			if (!have || cycle > best_cycle ||
				(cycle == best_cycle && lsn > best_lsn)) {
				have = 1;
				best_off = rec_off;
				best_len = (uint32_t)total;
				best_cycle = cycle;
				best_lsn = lsn;
				best_numops = numops;
				best_hblks = hblks;
				best_body = body_len;
				best_version = version;
			}
		}
	}

	/* No sector may claim a position later than the end of the selected
	 * record. In a wrapped record the prefix uses the next cycle. */
	uint64_t end = best_off + best_len;
	uint32_t end_cycle = best_cycle;
	if (end >= log_bytes) {
		end -= log_bytes;
		end_cycle++;
		if (end_cycle == XFS_LOG_HEADER_MAGIC)
			end_cycle++;
	}
	if (have && (stamp_cycle < end_cycle ||
				 (stamp_cycle == end_cycle && stamp_off < end))) {
		XfsLogReader r;
		memset(&r, 0, sizeof(r));
		r.mp = mp;
		r.rec_off = best_off;
		r.rec_len = best_len;
		r.log_linear = log_linear;
		r.log_bytes = log_bytes;
		r.page = page;
		if (xfs_log_record_crc_ok(&r, best_body, best_hblks, best_version) &&
			xfs_log_record_is_unmount(mp, best_off, best_len, best_numops,
									  best_hblks, best_cycle, page,
									  log_linear, log_bytes))
			*clean = 1;
	}

	AuPmmngrReleasePage(phys);
	return XFS_OK;
}
