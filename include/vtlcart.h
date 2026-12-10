/*
 * Describes the header layout of each tape 'block'
 *
 * $Id: vtlcart.h,v 1.1.2.1 2006-08-06 07:58:44 markh Exp $
 *
 * Copyright (C) 2005 - 2025 Mark Harvey markh794 at gmail dot com
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

#ifndef _VTLCART_H_
#define _VTLCART_H_

#include <stdint.h>

struct MAM;

/* Block type definitions */
#define B_DATA	   11
#define B_FILEMARK 3
#define B_EOD	   5 /* End of data */
#define B_NOOP	   8 /* No Operation - fake it */

#define BLKHDR_FLG_ZLIB_COMPRESSED 0x01
#define BLKHDR_FLG_ENCRYPTED	   0x02
#define BLKHDR_FLG_LZO_COMPRESSED  0x04
#define BLKHDR_FLG_CRC			   0x08
#define BLKHDR_FLG_LZ4_COMPRESSED  0x10
#define BLKHDR_FLG_ZSTD_COMPRESSED 0x20
/* With BLKHDR_FLG_ENCRYPTED: AES-256-GCM, the key field holds
 * nonce || tag || key check value instead of the key (mhvtl_crypto.h) */
#define BLKHDR_FLG_GCM			   0x40

/* Format 7 is format 6 that may hold GCM blocks. Only cartridges with GCM
 * data are raised to it, so older releases keep reading the rest. They
 * can't read GCM blocks and may still load a format 7 cartridge: see
 * device.conf(5). */
#define TAPE_FMT_VERSION	 6
#define TAPE_FMT_VERSION_GCM 7

#define ENCR_KEY_MAX_LEN 32
struct encryption {
	uint32_t key_length;
	uint32_t ukad_length;
	uint32_t akad_length;
	uint32_t pad;
	uint8_t	 key[ENCR_KEY_MAX_LEN];
	uint8_t	 ukad[ENCR_KEY_MAX_LEN];
	uint8_t	 akad[ENCR_KEY_MAX_LEN];
};

/*
 * Header before each block of data in 'file'
 *
 *	block_type	-> See above 'Block type definitions'
 *	blk_size	-> Uncompressed size of data block
 *		   (Specifies capacity of tape (used in BOT header) in Mbytes.
 *	disk_blk_size	-> Amount of space block takes up in 'file'
 *	uncomp_crc	-> CRC of the uncompressed data
 * encryption.key_length   -> what length was the key used to 'encrypt' this block
 * encryption.ukad_length  -> what length was the ukad used to 'encrypt' this block
 * encryption.akad_length  -> what length was the akad used to 'encrypt' this block
 * encryption.key  -> what key was used to 'encrypt' this block
 * encryption.ukad -> what ukad was used to 'encrypt' this block
 * encryption.kkad -> what akad was used to 'encrypt' this block
 */

struct blk_header {
	uint32_t		  blk_type;
	uint32_t		  blk_flags;
	uint32_t		  blk_number;
	uint32_t		  blk_size;
	uint32_t		  disk_blk_size;
	uint32_t		  uncomp_crc;
	struct encryption blk_encryption_info;

	uint32_t partition_id;
	uint32_t reserved; // for 64 bit alignment

	/*
	 * Add other things right here...
	 * Be careful to keep data 64bit aligned
	 */
};

/* Default tape size specified in Mbytes */
#define DEFAULT_TAPE_SZ 8000

/*
 * Medium Density Code
 *
 * This value is returned in the first byte [0] of the Mode Sense 'Block Descriptor'
 */

/* A good list can be found her:
https://github.com/iustin/mt-st/blob/fbfd923faad0d6f613415f4de747833fb6b4a465/mt.c#L136
*/
#define medium_density_code_unknown 0x20

#define medium_density_code_lto1	0x40
#define medium_density_code_lto2	0x42
#define medium_density_code_lto3	0x44
#define medium_density_code_lto4	0x46
#define medium_density_code_lto5	0x58
#define medium_density_code_lto6	0x5a
#define medium_density_code_lto7	0x5c
#define medium_density_code_lto8_m8 0x5d
#define medium_density_code_lto8	0x5e
#define medium_density_code_lto9	0x60
#define medium_density_code_lto10	0x62
#define medium_density_code_lto10p	0x63

#define medium_density_code_j1a		 0x51
#define medium_density_code_e05		 0x52
#define medium_density_code_e06		 0x53
#define medium_density_code_e07		 0x54
#define medium_density_code_j1a_ENCR 0x71
#define medium_density_code_e05_ENCR 0x72
#define medium_density_code_e06_ENCR 0x73
#define medium_density_code_e07_ENCR 0x74

#define medium_density_code_ait1 0x30
#define medium_density_code_ait2 0x31
#define medium_density_code_ait3 0x32
#define medium_density_code_ait4 0x33

#define medium_density_code_10kA 0x4a
#define medium_density_code_10kB 0x4b
#define medium_density_code_10kC 0x4c

#define medium_density_code_9840A 0x42
#define medium_density_code_9840B 0x42
#define medium_density_code_9840C 0x45
#define medium_density_code_9840D 0x46

#define medium_density_code_9940A 0x43
#define medium_density_code_9940B 0x44

#define medium_density_code_dlt2	 0x16 /* X3.193-1990 */
#define medium_density_code_dlt3_2G	 0x17 /* 2.6G */
#define medium_density_code_dlt3_6G	 0x18 /* 6G */
#define medium_density_code_dlt3_10G 0x19 /* 10G */
#define medium_density_code_dlt3	 0x19 /* default to 10G density */
#define medium_density_code_dlt4_20G 0x1a
#define medium_density_code_dlt4_35G 0x1b
#define medium_density_code_dlt4	 0x1b /* Default to 35G density */

#define medium_density_code_sdlt 0x90

#define medium_density_code_220 0x48
#define medium_density_code_320 0x49
#define medium_density_code_600 0x4a
#define medium_density_code_s4	0x4b

#define medium_density_code_QIC 0x11

#define medium_density_code_DDS1 0x13
#define medium_density_code_DDS2 0x24
#define medium_density_code_DDS3 0x25
#define medium_density_code_DDS4 0x26
#define medium_density_code_DDS5 0x47

/* Used by MODE SENSE 'media type' in Mode Parameter Header */
#define media_type_unknown	   0x00
#define media_type_dlt_clean   0x81
#define media_type_dlt1		   0x82
#define media_type_dlt3		   0x83
#define media_type_dlt3xt	   0x84
#define media_type_dlt4		   0x85
#define media_type_lto1_data   0x18
#define media_type_lto2_data   0x28
#define media_type_lto3_data   0x38
#define media_type_lto3_worm   0x3C
#define media_type_lto4_data   0x48
#define media_type_lto4_worm   0x4C
#define media_type_lto5_data   0x58
#define media_type_lto5_worm   0x5c
#define media_type_lto6_data   0x68
#define media_type_lto6_worm   0x6c
#define media_type_lto7_data   0x78
#define media_type_lto7_worm   0x7c
#define media_type_lto8_data   0x88
#define media_type_lto8_worm   0x8c
#define media_type_lto9_data   0x98
#define media_type_lto9_worm   0x9c
#define media_type_lto10_data  0xa8
#define media_type_lto10p_data 0xa9
#define media_type_lto10_worm  0xac
#define media_type_hp_lto_data 0x00
#define media_type_hp_lto_worm 0x01
#define media_type_hp_lto_cd   0x80

#define LZO	 1 /* Using lzo compression libraries */
#define ZLIB 2 /* Using zlib compression libraries */
#define LZ4	 3 /* Using lz4 compression libraries */
#define ZSTD 4 /* Using zstandard compression libraries */

/* Data Compression mode page (0x0F) "Compression Algorithm" identifiers.
 * 0x10 is the legacy default historically reported for LZO/ZLIB; distinct
 * codes identify LZ4/ZSTD so MODE SENSE reports the active codec back and
 * MODE SELECT can pick it at runtime. These are the on-the-wire values of the
 * 32-bit (de)compression algorithm fields, not the comp_type values above.
 */
#define MHVTL_COMP_ALGO_NONE	0x00 /* no compression selected */
#define MHVTL_COMP_ALGO_DEFAULT 0x10 /* legacy LZO/ZLIB default */
#define MHVTL_COMP_ALGO_LZ4		0x14 /* LZ4 */
#define MHVTL_COMP_ALGO_ZSTD	0x15 /* Zstandard */

/* The remainder of this file defines the interface between the tape drive
   software and the implementation of a tape cartridge as one or more disk
   files.
*/

int	 create_tape(const char *pcl, uint8_t *sam_stat);
int	 load_partition(const char *pcl, uint8_t *sam_stat, uint8_t error_check, uint8_t partition_number);
int	 load_tape(const char *pcl, uint8_t *sam_stat);
void unload_tape(uint8_t *sam_stat);

int rewind_tape(uint8_t *sam_stat);
int position_to_eod(uint8_t *sam_stat);
int position_to_block(uint32_t blk_no, uint8_t *sam_stat);
int position_blocks_forw(uint64_t count, uint8_t *sam_stat);
int position_blocks_back(uint64_t count, uint8_t *sam_stat);
int position_filemarks_forw(uint64_t count, uint8_t *sam_stat);
int position_filemarks_back(uint64_t count, uint8_t *sam_stat);
int change_partition(uint8_t partition_number);

uint32_t read_tape_block(uint8_t *buf, uint32_t size, uint8_t *sam_stat);

/*
 * AES-256-GCM, set by vtltape for drives that really encrypt, so that
 * libvtlscsi needs no libcrypto.
 * gcm_seal_hook: write_tape_block() calls it for an encrypted block once the
 * header is filled in. Returns the sealed data to write (disk_blk_size
 * bytes), or NULL with sense set.
 * gcm_open_hook: read_tape_block() calls it for a GCM block, before moving
 * to the next block. Decrypts in place; -1 if the block is not authentic.
 */
extern const uint8_t *(*gcm_seal_hook)(const struct encryption *key,
									   struct blk_header *h,
									   const uint8_t *data, uint8_t *sam_stat);
extern int (*gcm_open_hook)(const struct blk_header *h, uint8_t *data,
							uint8_t *sam_stat);

int write_filemarks(uint32_t count, uint8_t *sam_stat);
int write_tape_block(const uint8_t *buf, uint32_t uncomp_size,
					 uint32_t comp_size, const struct encryption *cp,
					 uint8_t comp_type, uint8_t null_type, uint32_t crc, uint8_t *sam_stat);
int format_partition(uint8_t *sam_stat);
int format_tape(uint8_t partitions, uint8_t *sam_stat);

int		 write_mam(int mam_fd, int mhvtl_fd);
int		 read_mam(int mam_fd, int mhvtl_fd, struct MAM *mamp);
int		 rewriteMAM(uint8_t *sam_stat);
uint64_t current_tape_offset(void);
uint64_t partition_data_offset(int partition);
uint64_t current_tape_block(void);
uint64_t last_block(uint8_t partition_number);
uint64_t block_from_filemark(uint8_t partition_number, uint64_t filemark);
uint64_t count_filemarks(int64_t count);

void print_raw_header(void);
void print_filemark_count(void);
void print_metadata(void);
void cart_deinit(void);

#endif /* _VTLCART_H_ */
