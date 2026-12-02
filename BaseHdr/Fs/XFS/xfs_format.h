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
 * xfs_format.h -- on-disk XFS v5 format used by the read-only driver.
 *
 * Every multi-byte metadata field is big-endian except the CRC fields,
 * which are little-endian.  Access fields through the xfs_be16/32/64 and
 * xfs_le32 helpers; the packed structs describe byte offsets, not values.
 */

#ifndef __XFS_FORMAT_H__
#define __XFS_FORMAT_H__

#include <stdint.h>
#include <stddef.h>

/* ------------------------------------------------------------------ */
/* constants                                                           */
/* ------------------------------------------------------------------ */

#define XFS_SB_MAGIC                0x58465342U  /* "XFSB" */
#define XFS_AGF_MAGIC               0x58414746U  /* "XAGF" */
#define XFS_AGI_MAGIC               0x58414749U  /* "XAGI" */
#define XFS_AGFL_MAGIC              0x5841464CU  /* "XAFL" */
#define XFS_DINODE_MAGIC            0x494EU
#define XFS_BMAP_CRC_MAGIC          0x424D4133U  /* "BMA3" */
#define XFS_IBT_CRC_MAGIC           0x49414233U  /* "IAB3" */

#define XFS_BLOCK_SIZE              4096U
#define XFS_SECTOR_SIZE             512U
#define XFS_INODE_SIZE              512U
#define XFS_INODES_PER_BLOCK        8U
#define XFS_INODE_CORE_SIZE         176U
#define XFS_WRITE_CHUNK             (1024U * 1024U)
#define XFS_READ_CHUNK              (1024U * 1024U)
#define XFS_LITINO                  336U
#define XFS_INODES_PER_CHUNK        64U

#define XFS_SB_VERSION_NUMBITS      0x000FU
#define XFS_SB_VERSION_5            5U
#define XFS_SB_VERSION_NLINKBIT     0x0020U
#define XFS_SB_VERSION_ALIGNBIT     0x0080U
#define XFS_SB_VERSION_SHAREDBIT    0x0200U
#define XFS_SB_VERSION_LOGV2BIT     0x0400U
#define XFS_SB_VERSION_EXTFLGBIT    0x1000U
#define XFS_SB_VERSION_DIRV2BIT     0x2000U
#define XFS_SB_VERSION_BORGBIT      0x4000U
#define XFS_SB_VERSION_MOREBITSBIT  0x8000U

#define XFS_SB_VERSION2_LAZYSBCOUNTBIT 0x00000002U
#define XFS_SB_VERSION2_ATTR2BIT       0x00000008U
#define XFS_SB_VERSION2_PROJID32BIT    0x00000080U
#define XFS_SB_VERSION2_CRCBIT         0x00000100U

#define XFS_SB_FEAT_RO_COMPAT_FINOBT   (1U << 0)
#define XFS_SB_FEAT_RO_COMPAT_RMAPBT   (1U << 1)
#define XFS_SB_FEAT_RO_COMPAT_REFLINK  (1U << 2)
#define XFS_SB_FEAT_RO_COMPAT_INOBTCNT (1U << 3)
#define XFS_SB_FEAT_RO_COMPAT_ALL \
	(XFS_SB_FEAT_RO_COMPAT_FINOBT | XFS_SB_FEAT_RO_COMPAT_RMAPBT | \
	 XFS_SB_FEAT_RO_COMPAT_REFLINK | XFS_SB_FEAT_RO_COMPAT_INOBTCNT)

#define XFS_SB_FEAT_INCOMPAT_FTYPE       (1U << 0)
#define XFS_SB_FEAT_INCOMPAT_SPINODES    (1U << 1)
#define XFS_SB_FEAT_INCOMPAT_META_UUID   (1U << 2)
#define XFS_SB_FEAT_INCOMPAT_BIGTIME     (1U << 3)
#define XFS_SB_FEAT_INCOMPAT_NEEDSREPAIR (1U << 4)
#define XFS_SB_FEAT_INCOMPAT_NREXT64     (1U << 5)
#define XFS_SB_FEAT_INCOMPAT_EXCHRANGE   (1U << 6)
#define XFS_SB_FEAT_INCOMPAT_PARENT      (1U << 7)
#define XFS_SB_FEAT_INCOMPAT_METADIR     (1U << 8)
#define XFS_SB_FEAT_INCOMPAT_ZONED       (1U << 9)
#define XFS_SB_FEAT_INCOMPAT_ZONE_GAPS   (1U << 10)
#define XFS_SB_FEAT_INCOMPAT_ALL \
	(XFS_SB_FEAT_INCOMPAT_FTYPE | XFS_SB_FEAT_INCOMPAT_SPINODES | \
	 XFS_SB_FEAT_INCOMPAT_META_UUID | XFS_SB_FEAT_INCOMPAT_BIGTIME | \
	 XFS_SB_FEAT_INCOMPAT_NEEDSREPAIR | XFS_SB_FEAT_INCOMPAT_NREXT64 | \
	 XFS_SB_FEAT_INCOMPAT_EXCHRANGE | XFS_SB_FEAT_INCOMPAT_PARENT | \
	 XFS_SB_FEAT_INCOMPAT_METADIR | XFS_SB_FEAT_INCOMPAT_ZONED | \
	 XFS_SB_FEAT_INCOMPAT_ZONE_GAPS)

#define XFS_SB_FEAT_INCOMPAT_ACCEPTED \
	(XFS_SB_FEAT_INCOMPAT_FTYPE | XFS_SB_FEAT_INCOMPAT_SPINODES | \
	 XFS_SB_FEAT_INCOMPAT_META_UUID | XFS_SB_FEAT_INCOMPAT_BIGTIME | \
	 XFS_SB_FEAT_INCOMPAT_NREXT64)

#define XFS_SB_FEAT_RO_COMPAT_ACCEPTED XFS_SB_FEAT_RO_COMPAT_ALL

#define XFS_DIFLAG_REALTIME          (1U << 0)
#define XFS_DIFLAG2_REFLINK          (1ULL << 1)
#define XFS_DIFLAG2_BIGTIME         (1ULL << 3)
#define XFS_DIFLAG2_NREXT64         (1ULL << 4)
#define XFS_DIFLAG2_METADATA        (1ULL << 5)

#define XFS_DINODE_FMT_DEV          0
#define XFS_DINODE_FMT_LOCAL        1
#define XFS_DINODE_FMT_EXTENTS      2
#define XFS_DINODE_FMT_BTREE        3
#define XFS_DINODE_FMT_UUID         4
#define XFS_DINODE_FMT_META_BTREE   5

#define XFS_DIR2_DATA_FREE_TAG      0xFFFFU
#define XFS_DIR2_DATA_ALIGN         8U
#define XFS_DIR3_BLOCK_MAGIC        0x58444233U
#define XFS_DIR3_DATA_MAGIC         0x58444433U
#define XFS_DIR3_FREE_MAGIC         0x58444633U
#define XFS_DIR3_LEAF1_MAGIC        0x3DF1U
#define XFS_DIR3_LEAFN_MAGIC        0x3DFFU
#define XFS_DA3_NODE_MAGIC          0x3EBEU
#define XFS_SYMLINK_MAGIC           0x58534C4DU

#define XFS_DIR2_LEAF_OFFSET        (1ULL << 35)
#define XFS_DIR2_FREE_OFFSET        (2ULL << 35)
#define XFS_DIR2_LEAF_BLOCK         (1U << 23)

#define XFS_MAX_LOG_BLOCKS          (1024ULL * 1024ULL)
#define XFS_MAX_LOG_BYTES           ((2ULL * 1024ULL * 1024ULL * 1024ULL) - \
									 (10ULL * 1024ULL * 1024ULL))
#define XFS_MAX_FILEOFF             (((1ULL << 54) - 1) + 0x1FFFFFULL)
#define XFS_INO64_SIZE              8U
#define XFS_INO64_DIFF              4U
#define XFS_DIR2_MAX_SHORT_INUM     0xFFFFFFFFULL

#define XFS_BTREE_SBLOCK_CRC_LEN    56U
#define XFS_BTREE_LBLOCK_CRC_LEN    72U
#define XFS_DIR3_DATA_HDR_SIZE      64U
#define XFS_DIR3_LEAF_HDR_SIZE      64U
#define XFS_DA3_NODE_HDR_SIZE       64U
#define XFS_DIR3_FREE_HDR_SIZE      64U

#define XFS_DIR3_FT_UNKNOWN         0
#define XFS_DIR3_FT_REG_FILE        1
#define XFS_DIR3_FT_DIR             2
#define XFS_DIR3_FT_CHRDEV          3
#define XFS_DIR3_FT_BLKDEV          4
#define XFS_DIR3_FT_FIFO            5
#define XFS_DIR3_FT_SOCK            6
#define XFS_DIR3_FT_SYMLINK         7
#define XFS_DIR3_FT_WHT             8
#define XFS_DIR3_FT_MAX             9

#define XFS_S_IFMT                  0170000
#define XFS_S_IFDIR                 0040000
#define XFS_S_IFREG                 0100000
#define XFS_S_IFLNK                 0120000

#define XFS_LOG_HEADER_MAGIC        0xFEEDBABEU
#define XFS_LOG_UNMOUNT_TYPE        0x556EU
#define XFS_LOG_UNMOUNT_TRANS       0x20U

/* ------------------------------------------------------------------ */
/* accessors                                                           */
/* ------------------------------------------------------------------ */

static inline uint16_t xfs_be16(const void* p) {
	uint16_t v;
	__builtin_memcpy(&v, p, 2);
	return __builtin_bswap16(v);
}

static inline uint32_t xfs_be32(const void* p) {
	uint32_t v;
	__builtin_memcpy(&v, p, 4);
	return __builtin_bswap32(v);
}

static inline uint64_t xfs_be64(const void* p) {
	uint64_t v;
	__builtin_memcpy(&v, p, 8);
	return __builtin_bswap64(v);
}

static inline uint16_t xfs_le16(const void* p) {
	uint16_t v;
	__builtin_memcpy(&v, p, 2);
	return v;
}

static inline uint32_t xfs_le32(const void* p) {
	uint32_t v;
	__builtin_memcpy(&v, p, 4);
	return v;
}

static inline void xfs_put_be16(void* p, uint16_t v) {
	v = __builtin_bswap16(v);
	__builtin_memcpy(p, &v, 2);
}

static inline void xfs_put_be32(void* p, uint32_t v) {
	v = __builtin_bswap32(v);
	__builtin_memcpy(p, &v, 4);
}

static inline void xfs_put_be64(void* p, uint64_t v) {
	v = __builtin_bswap64(v);
	__builtin_memcpy(p, &v, 8);
}

static inline void xfs_put_le32(void* p, uint32_t v) {
	__builtin_memcpy(p, &v, 4);
}

#define XFS_BE16(p) xfs_be16((p))
#define XFS_BE32(p) xfs_be32((p))
#define XFS_BE64(p) xfs_be64((p))
#define XFS_LE32(p) xfs_le32((p))

/* ------------------------------------------------------------------ */
/* packed on-disk structures                                           */
/* ------------------------------------------------------------------ */

#pragma pack(push, 1)

struct xfs_timestamp {
	uint32_t t_sec;
	uint32_t t_nsec;
};

struct xfs_dsb {
	uint32_t sb_magicnum;               /*   0 */
	uint32_t sb_blocksize;              /*   4 */
	uint64_t sb_dblocks;                /*   8 */
	uint64_t sb_rblocks;                /*  16 */
	uint64_t sb_rextents;               /*  24 */
	uint8_t  sb_uuid[16];               /*  32 */
	uint64_t sb_logstart;               /*  48 */
	uint64_t sb_rootino;                /*  56 */
	uint64_t sb_rbmino;                 /*  64 */
	uint64_t sb_rsumino;                /*  72 */
	uint32_t sb_rextsize;               /*  80 */
	uint32_t sb_agblocks;               /*  84 */
	uint32_t sb_agcount;                /*  88 */
	uint32_t sb_rbmblocks;              /*  92 */
	uint32_t sb_logblocks;              /*  96 */
	uint16_t sb_versionnum;             /* 100 */
	uint16_t sb_sectsize;               /* 102 */
	uint16_t sb_inodesize;              /* 104 */
	uint16_t sb_inopblock;              /* 106 */
	uint8_t  sb_fname[12];              /* 108 */
	uint8_t  sb_blocklog;               /* 120 */
	uint8_t  sb_sectlog;                /* 121 */
	uint8_t  sb_inodelog;               /* 122 */
	uint8_t  sb_inopblog;               /* 123 */
	uint8_t  sb_agblklog;               /* 124 */
	uint8_t  sb_rextslog;               /* 125 */
	uint8_t  sb_inprogress;             /* 126 */
	uint8_t  sb_imax_pct;               /* 127 */
	uint64_t sb_icount;                 /* 128 */
	uint64_t sb_ifree;                  /* 136 */
	uint64_t sb_fdblocks;               /* 144 */
	uint64_t sb_frextents;              /* 152 */
	uint64_t sb_uquotino;               /* 160 */
	uint64_t sb_gquotino;               /* 168 */
	uint16_t sb_qflags;                 /* 176 */
	uint8_t  sb_flags;                  /* 178 */
	uint8_t  sb_shared_vn;              /* 179 */
	uint32_t sb_inoalignmt;             /* 180 */
	uint32_t sb_unit;                   /* 184 */
	uint32_t sb_width;                  /* 188 */
	uint8_t  sb_dirblklog;              /* 192 */
	uint8_t  sb_logsectlog;             /* 193 */
	uint16_t sb_logsectsize;            /* 194 */
	uint32_t sb_logsunit;               /* 196 */
	uint32_t sb_features2;              /* 200 */
	uint32_t sb_bad_features2;          /* 204 */
	uint32_t sb_features_compat;        /* 208 */
	uint32_t sb_features_ro_compat;     /* 212 */
	uint32_t sb_features_incompat;      /* 216 */
	uint32_t sb_features_log_incompat;  /* 220 */
	uint32_t sb_crc;                    /* 224 */
	uint32_t sb_spino_align;            /* 228 */
	uint64_t sb_pquotino;               /* 232 */
	uint64_t sb_lsn;                    /* 240 */
	uint8_t  sb_meta_uuid[16];          /* 248 */
	uint64_t sb_metadirino;             /* 264 */
	uint32_t sb_rgcount;                /* 272 */
	uint32_t sb_rgextents;              /* 276 */
	uint8_t  sb_rgblklog;               /* 280 */
	uint8_t  sb_pad[7];                 /* 281 */
	uint64_t sb_rtstart;                /* 288 */
	uint64_t sb_rtreserved;             /* 296 */
};                                      /* 304 */

struct xfs_agf {
	uint32_t agf_magicnum;              /*   0 */
	uint32_t agf_versionnum;            /*   4 */
	uint32_t agf_seqno;                 /*   8 */
	uint32_t agf_length;                /*  12 */
	uint32_t agf_bno_root;              /*  16 */
	uint32_t agf_cnt_root;              /*  20 */
	uint32_t agf_rmap_root;             /*  24 */
	uint32_t agf_bno_level;             /*  28 */
	uint32_t agf_cnt_level;             /*  32 */
	uint32_t agf_rmap_level;            /*  36 */
	uint32_t agf_flfirst;               /*  40 */
	uint32_t agf_fllast;                /*  44 */
	uint32_t agf_flcount;               /*  48 */
	uint32_t agf_freeblks;              /*  52 */
	uint32_t agf_longest;               /*  56 */
	uint32_t agf_btreeblks;             /*  60 */
	uint8_t  agf_uuid[16];              /*  64 */
	uint32_t agf_rmap_blocks;           /*  80 */
	uint32_t agf_refcount_blocks;       /*  84 */
	uint32_t agf_refcount_root;         /*  88 */
	uint32_t agf_refcount_level;        /*  92 */
	uint64_t agf_spare64[14];           /*  96 */
	uint64_t agf_lsn;                   /* 208 */
	uint32_t agf_crc;                   /* 216 */
	uint32_t agf_spare2;                /* 220 */
};                                      /* 224 */

struct xfs_agi {
	uint32_t agi_magicnum;              /*   0 */
	uint32_t agi_versionnum;            /*   4 */
	uint32_t agi_seqno;                 /*   8 */
	uint32_t agi_length;                /*  12 */
	uint32_t agi_count;                 /*  16 */
	uint32_t agi_root;                  /*  20 */
	uint32_t agi_level;                 /*  24 */
	uint32_t agi_freecount;             /*  28 */
	uint32_t agi_newino;                /*  32 */
	uint32_t agi_dirino;                /*  36 */
	uint32_t agi_unlinked[64];          /*  40 */
	uint8_t  agi_uuid[16];              /* 296 */
	uint32_t agi_crc;                   /* 312 */
	uint32_t agi_pad32;                 /* 316 */
	uint64_t agi_lsn;                   /* 320 */
	uint32_t agi_free_root;             /* 328 */
	uint32_t agi_free_level;            /* 332 */
	uint32_t agi_iblocks;               /* 336 */
	uint32_t agi_fblocks;               /* 340 */
};                                      /* 344 */

struct xfs_agfl {
	uint32_t agfl_magicnum;             /*   0 */
	uint32_t agfl_seqno;                /*   4 */
	uint8_t  agfl_uuid[16];             /*   8 */
	uint64_t agfl_lsn;                  /*  24 */
	uint32_t agfl_crc;                  /*  32 */
	uint32_t agfl_bno[];                /*  36 */
};                                      /*  36 */

struct xfs_dinode {
	uint16_t di_magic;                  /*   0 */
	uint16_t di_mode;                   /*   2 */
	uint8_t  di_version;                /*   4 */
	uint8_t  di_format;                 /*   5 */
	uint16_t di_metatype;               /*   6 */
	uint32_t di_uid;                    /*   8 */
	uint32_t di_gid;                    /*  12 */
	uint32_t di_nlink;                  /*  16 */
	uint16_t di_projid_lo;              /*  20 */
	uint16_t di_projid_hi;              /*  22 */
	uint64_t di_big_nextents;           /*  24 */
	struct xfs_timestamp di_atime;      /*  32 */
	struct xfs_timestamp di_mtime;      /*  40 */
	struct xfs_timestamp di_ctime;      /*  48 */
	uint64_t di_size;                   /*  56 */
	uint64_t di_nblocks;                /*  64 */
	uint32_t di_extsize;                /*  72 */
	uint32_t di_nextents;               /*  76 */
	uint16_t di_anextents;              /*  80 */
	uint8_t  di_forkoff;                /*  82 */
	uint8_t  di_aformat;                /*  83 */
	uint32_t di_dmevmask;               /*  84 */
	uint16_t di_dmstate;                /*  88 */
	uint16_t di_flags;                  /*  90 */
	uint32_t di_gen;                    /*  92 */
	uint32_t di_next_unlinked;          /*  96 */
	uint32_t di_crc;                    /* 100 */
	uint64_t di_changecount;            /* 104 */
	uint64_t di_lsn;                    /* 112 */
	uint64_t di_flags2;                 /* 120 */
	uint32_t di_cowextsize;             /* 128 */
	uint8_t  di_pad2[12];               /* 132 */
	struct xfs_timestamp di_crtime;     /* 144 */
	uint64_t di_ino;                    /* 152 */
	uint8_t  di_uuid[16];               /* 160 */
};                                      /* 176 */

struct xfs_btree_block_shdr {
	uint32_t bb_leftsib;                /*   0 */
	uint32_t bb_rightsib;               /*   4 */
	uint64_t bb_blkno;                  /*   8 */
	uint64_t bb_lsn;                    /*  16 */
	uint8_t  bb_uuid[16];               /*  24 */
	uint32_t bb_owner;                  /*  40 */
	uint32_t bb_crc;                    /*  44 */
};                                      /*  48 */

struct xfs_btree_block_lhdr {
	uint64_t bb_leftsib;                /*   0 */
	uint64_t bb_rightsib;               /*   8 */
	uint64_t bb_blkno;                  /*  16 */
	uint64_t bb_lsn;                    /*  24 */
	uint8_t  bb_uuid[16];               /*  32 */
	uint64_t bb_owner;                  /*  48 */
	uint32_t bb_crc;                    /*  56 */
	uint32_t bb_pad;                    /*  60 */
};                                      /*  64 */

struct xfs_bmbt_rec {
	uint64_t l0;
	uint64_t l1;
};                                      /*  16 */

struct xfs_bmbt_key {
	uint64_t br_startoff;
};                                      /*   8 */

struct xfs_bmbt_root {
	uint16_t bb_level;
	uint16_t bb_numrecs;
};                                      /*   4 */

struct xfs_inobt_key {
	uint32_t ir_startino;
};                                      /*   4 */

struct xfs_inobt_rec {
	uint32_t ir_startino;               /*   0 */
	uint32_t ir_u;                      /*   4: freecount or holemask+count+freecount */
	uint64_t ir_free;                   /*   8 */
};                                      /*  16 */

struct xfs_dir2_sf_hdr {
	uint8_t count;
	uint8_t i8count;
	uint8_t parent[8];
};                                      /*  10, but 6 when i8count == 0 */

struct xfs_dir2_sf_entry {
	uint8_t namelen;
	uint8_t offset[2];
	uint8_t name[];
};                                      /*   3 */

struct xfs_dir3_blk_hdr {
	uint32_t magic;                     /*   0 */
	uint32_t crc;                       /*   4 */
	uint64_t blkno;                     /*   8 */
	uint64_t lsn;                       /*  16 */
	uint8_t  uuid[16];                  /*  24 */
	uint64_t owner;                     /*  40 */
};                                      /*  48 */

struct xfs_dir3_data_hdr {
	struct xfs_dir3_blk_hdr hdr;        /*   0 */
	uint16_t best_free[3][2];           /*  48: offset/length pairs */
	uint32_t pad;                       /*  60 */
};                                      /*  64 */

struct xfs_dir2_data_entry {
	uint64_t inumber;
	uint8_t  namelen;
	uint8_t  name[];
};                                      /*   9 */

struct xfs_dir2_data_unused {
	uint16_t freetag;
	uint16_t length;
	uint16_t tag;
};                                      /*   6 */

struct xfs_dir2_block_tail {
	uint32_t count;
	uint32_t stale;
};                                      /*   8 */

struct xfs_dir3_leaf_hdr {
	uint32_t forw;                      /*   0 */
	uint32_t back;                      /*   4 */
	uint16_t magic;                     /*   8 */
	uint16_t pad;                       /*  10 */
	uint32_t crc;                       /*  12 */
	uint64_t blkno;                     /*  16 */
	uint64_t lsn;                       /*  24 */
	uint8_t  uuid[16];                  /*  32 */
	uint64_t owner;                     /*  48 */
	uint16_t count;                     /*  56 */
	uint16_t stale;                     /*  58 */
	uint32_t pad32;                     /*  60 */
};                                      /*  64 */

struct xfs_dir2_leaf_entry {
	uint32_t hashval;
	uint32_t address;
};                                      /*   8 */

struct xfs_dir2_leaf_tail {
	uint32_t bestcount;
};                                      /*   4 */

struct xfs_da3_node_hdr {
	uint32_t forw;                      /*   0 */
	uint32_t back;                      /*   4 */
	uint16_t magic;                     /*   8 */
	uint16_t pad;                       /*  10 */
	uint32_t crc;                       /*  12 */
	uint64_t blkno;                     /*  16 */
	uint64_t lsn;                       /*  24 */
	uint8_t  uuid[16];                  /*  32 */
	uint64_t owner;                     /*  48 */
	uint16_t count;                     /*  56 */
	uint16_t level;                     /*  58 */
	uint32_t pad32;                     /*  60 */
};                                      /*  64 */

struct xfs_da_node_entry {
	uint32_t hashval;
	uint32_t before;
};                                      /*   8 */

struct xfs_dir3_free_hdr {
	struct xfs_dir3_blk_hdr hdr;        /*   0 */
	uint32_t firstdb;                   /*  48 */
	uint32_t nvalid;                    /*  52 */
	uint32_t nused;                     /*  56 */
	uint32_t pad;                       /*  60 */
};                                      /*  64 */

struct xfs_dsymlink_hdr {
	uint32_t sl_magic;                  /*   0 */
	uint32_t sl_offset;                 /*   4 */
	uint32_t sl_bytes;                  /*   8 */
	uint32_t sl_crc;                    /*  12 */
	uint8_t  sl_uuid[16];               /*  16 */
	uint64_t sl_owner;                  /*  32 */
	uint64_t sl_blkno;                  /*  40 */
	uint64_t sl_lsn;                    /*  48 */
};                                      /*  56 */

struct xlog_op_header {
	uint32_t oh_tid;
	uint32_t oh_len;
	uint8_t  oh_clientid;
	uint8_t  oh_flags;
	uint16_t oh_res2;
};                                      /*  12 */

struct xlog_rec_header {
	uint32_t h_magicno;                 /*   0 */
	uint32_t h_cycle;                   /*   4 */
	uint32_t h_version;                 /*   8 */
	uint32_t h_len;                     /*  12 */
	uint64_t h_lsn;                     /*  16 */
	uint64_t h_tail_lsn;                /*  24 */
	uint32_t h_crc;                     /*  32 */
	uint32_t h_prev_block;              /*  36 */
	uint32_t h_num_logops;              /*  40 */
	uint32_t h_cycle_data[64];          /*  44 */
	uint32_t h_fmt;                     /* 300 */
	uint8_t  h_fs_uuid[16];             /* 304 */
	uint32_t h_size;                    /* 320 */
	uint32_t h_pad0;                    /* 324 */
	uint8_t  h_reserved[184];           /* 328 */
};                                      /* 512 */

struct xfs_unmount_log_format {
	uint16_t magic;
	uint16_t pad1;
	uint32_t pad2;
};                                      /*   8 */

#pragma pack(pop)

/* ------------------------------------------------------------------ */
/* compile-time layout checks                                          */
/* ------------------------------------------------------------------ */

#define XFS_OFF(t, f) __builtin_offsetof(t, f)
#define XFS_SIZE(t)   ((unsigned)sizeof(t))

_Static_assert(XFS_SIZE(struct xfs_dsb) == 304, "xfs_dsb size");
_Static_assert(XFS_OFF(struct xfs_dsb, sb_crc) == 224, "sb_crc offset");
_Static_assert(XFS_OFF(struct xfs_dsb, sb_features_incompat) == 216, "sb_features_incompat offset");
_Static_assert(XFS_OFF(struct xfs_dsb, sb_meta_uuid) == 248, "sb_meta_uuid offset");

_Static_assert(XFS_SIZE(struct xfs_agf) == 224, "xfs_agf size");
_Static_assert(XFS_OFF(struct xfs_agf, agf_crc) == 216, "agf_crc offset");
_Static_assert(XFS_SIZE(struct xfs_agi) == 344, "xfs_agi size");
_Static_assert(XFS_OFF(struct xfs_agi, agi_crc) == 312, "agi_crc offset");
_Static_assert(XFS_SIZE(struct xfs_agfl) == 36, "xfs_agfl size");
_Static_assert(XFS_OFF(struct xfs_agfl, agfl_crc) == 32, "agfl_crc offset");

_Static_assert(XFS_SIZE(struct xfs_dinode) == 176, "xfs_dinode size");
_Static_assert(XFS_OFF(struct xfs_dinode, di_big_nextents) == 24, "di_big_nextents offset");
_Static_assert(XFS_OFF(struct xfs_dinode, di_crc) == 100, "di_crc offset");
_Static_assert(XFS_OFF(struct xfs_dinode, di_nextents) == 76, "di_nextents offset");
_Static_assert(XFS_OFF(struct xfs_dinode, di_forkoff) == 82, "di_forkoff offset");
_Static_assert(XFS_OFF(struct xfs_dinode, di_flags2) == 120, "di_flags2 offset");

_Static_assert(XFS_SIZE(struct xfs_btree_block_shdr) == 48, "short btree header");
_Static_assert(XFS_SIZE(struct xfs_btree_block_lhdr) == 64, "long btree header");
_Static_assert(8 + XFS_SIZE(struct xfs_btree_block_shdr) == XFS_BTREE_SBLOCK_CRC_LEN,
			   "short btree header length");
_Static_assert(8 + XFS_SIZE(struct xfs_btree_block_lhdr) == XFS_BTREE_LBLOCK_CRC_LEN,
			   "long btree header length");
_Static_assert(8 + XFS_OFF(struct xfs_btree_block_shdr, bb_crc) == 52, "short btree crc");
_Static_assert(8 + XFS_OFF(struct xfs_btree_block_lhdr, bb_crc) == 64, "long btree crc");

_Static_assert(XFS_SIZE(struct xfs_bmbt_rec) == 16, "bmbt rec");
_Static_assert(XFS_SIZE(struct xfs_bmbt_key) == 8, "bmbt key");
_Static_assert(XFS_SIZE(struct xfs_bmbt_root) == 4, "bmbt root");
_Static_assert(XFS_SIZE(struct xfs_inobt_key) == 4, "inobt key");
_Static_assert(XFS_SIZE(struct xfs_inobt_rec) == 16, "inobt rec");

_Static_assert(XFS_SIZE(struct xfs_dir2_sf_hdr) == 10, "sf hdr");
_Static_assert(XFS_SIZE(struct xfs_dir2_sf_entry) == 3, "sf entry");
_Static_assert(XFS_SIZE(struct xfs_dir3_blk_hdr) == 48, "dir blk hdr");
_Static_assert(XFS_SIZE(struct xfs_dir3_data_hdr) == 64, "dir data hdr");
_Static_assert(XFS_SIZE(struct xfs_dir2_data_entry) == 9, "dir data entry");
_Static_assert(XFS_SIZE(struct xfs_dir2_data_unused) == 6, "dir unused");
_Static_assert(XFS_SIZE(struct xfs_dir2_block_tail) == 8, "dir block tail");
_Static_assert(XFS_SIZE(struct xfs_dir3_leaf_hdr) == 64, "dir leaf hdr");
_Static_assert(XFS_SIZE(struct xfs_dir2_leaf_entry) == 8, "dir leaf entry");
_Static_assert(XFS_SIZE(struct xfs_da3_node_hdr) == 64, "da node hdr");
_Static_assert(XFS_SIZE(struct xfs_da_node_entry) == 8, "da node entry");
_Static_assert(XFS_SIZE(struct xfs_dir3_free_hdr) == 64, "dir free hdr");
_Static_assert(XFS_SIZE(struct xfs_dsymlink_hdr) == 56, "symlink hdr");

_Static_assert(XFS_SIZE(struct xlog_rec_header) == 512, "log rec header");
_Static_assert(XFS_OFF(struct xlog_rec_header, h_num_logops) == 40, "log op count offset");
_Static_assert(XFS_OFF(struct xlog_rec_header, h_size) == 320, "log size offset");
_Static_assert(XFS_SIZE(struct xlog_op_header) == 12, "log op header");
_Static_assert(XFS_SIZE(struct xfs_unmount_log_format) == 8, "unmount log format");

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
	uint64_t startoff;
	uint64_t startblock;
	uint32_t blockcount;
	uint8_t  unwritten;
} XfsExtent;

#define XFS_BMBT_STARTBLOCK_MASK ((((uint64_t)1 << 35) - 1) << 17)

static inline int xfs_isnullstartblock(uint64_t b) {
	return (b & XFS_BMBT_STARTBLOCK_MASK) == XFS_BMBT_STARTBLOCK_MASK;
}

static inline void xfs_bmbt_decode(const struct xfs_bmbt_rec* r, XfsExtent* e) {
	uint64_t l0 = xfs_be64(&r->l0);
	uint64_t l1 = xfs_be64(&r->l1);

	e->unwritten = (uint8_t)((l0 >> 63) & 1);
	e->startoff = (l0 & 0x7FFFFFFFFFFFFFFFULL) >> 9;
	e->startblock = ((l0 & 0x1FFULL) << 43) | ((l1 >> 21) & 0x7FFFFFFFFFFULL);
	e->blockcount = (uint32_t)(l1 & 0x1FFFFFULL);
}

static inline uint32_t xfs_rol32(uint32_t v, int n) {
	return (v << n) | (v >> (32 - n));
}

static inline uint32_t xfs_dir_hash(const char* name, int len) {
	uint32_t h = 0;
	for (int i = 0; i < len; i++)
		h = xfs_rol32(h, 7) ^ (uint32_t)(uint8_t)name[i];
	return h;
}

static inline uint32_t xfs_round_up8(uint32_t v) {
	return (v + 7U) & ~7U;
}

/* xfs_crc32c.c */
uint32_t XfsCrc32cSeed(void);
uint32_t XfsCrc32c(uint32_t crc, const void* data, size_t len);
uint32_t XfsCrc32cUpdate(uint32_t crc, const void* data, size_t len);
uint32_t XfsCrc32cFinal(uint32_t crc);
int XfsCrc32cVerify(const void* data, size_t len, size_t crc_off, uint32_t stored_le);
int XfsCrc32cSelfTest(void);

#endif
