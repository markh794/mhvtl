/*
 * Version 2 of tape format.
 *
 * Each media contains 3 files.
 *  - The .data file contains each block of data written to the media
 *  - The .indx file consists of an array of one raw_header structure per
 *    written tape block or filemark.
 *  - The .meta file consists of a MAM structure followed by a meta_header
 *    structure, followed by a variable-length array of filemark block numbers.
 *
 * Copyright (C) 2009 - 2010 Kevan Rehm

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

#define _FILE_OFFSET_BITS 64

#define __STDC_FORMAT_MACROS /* for PRId64 */

/* for unistd.h pread/pwrite and fcntl.h posix_fadvise */
#define _XOPEN_SOURCE 600

#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "logging.h"
#include "mhvtl_scsi.h"
#include "vtlcart.h"
#include "cart_backend.h"
#include "cart_backend_raw.h"
#include "vtllib.h"
#include "mhvtl_update.h"
#include "be_byteshift.h"

/* The .indx file consists of an array of one raw_header structure per
   written tape block or filemark.  There is no separate raw_header
   structure required for BOT or EOM.  The raw_header structure is padded
   out to 512 bytes to allow for the addition of fields in the future without
   breaking backwards compatibility with existing PCL indx files.
*/

struct raw_header {
	loff_t			  data_offset;
	struct blk_header hdr;
	char			  pad[512 - sizeof(loff_t) - sizeof(struct blk_header)];
};

/* The .meta file consists of a meta_header
   structure, followed by a variable-length array of filemark block numbers.
   Both the MAM and meta_header structures also contain padding to allow
   for future expansion with backwards compatibility.
*/

struct meta_header {
	uint32_t filemark_count;
	char	 pad[512 - sizeof(uint32_t)];
};

static char *currentPCL = NULL;

static int datafile[MAX_PARTITIONS] = {[0 ... MAX_PARTITIONS - 1] = -1};
static int indxfile[MAX_PARTITIONS] = {[0 ... MAX_PARTITIONS - 1] = -1};
static int metafile[MAX_PARTITIONS] = {[0 ... MAX_PARTITIONS - 1] = -1};
static int mamfile					= -1;
static int mhvtlfile				= -1;

/*
 * Phase 2 storage-backend seam: the file backend maps a (stream, partition)
 * to one of the fd arrays above and performs the identical syscall the code
 * used to call directly. Behaviour-preserving by construction.
 */
/* file-backend open/create/close helpers, defined later in this file */
static int open_partition(uint8_t partition_number);
static int create_partition(int partition_number);
static void close_partition(uint8_t partition_number);

/* file-backend cartridge-level ops (increment 4), defined later in this file */
static int file_be_open_cartridge(const char *pcl, int create);
static void file_be_close_cartridge(void);
static int file_be_load_mam(struct MAM *mamp, uint8_t *sam_stat);
static int file_be_save_mam(struct MAM *mamp);
static int file_be_num_partitions(void);
static off_t file_be_used_size(enum cart_stream s, int partition);
static int file_be_partition_loaded(int partition);

static int cart_stream_fd(enum cart_stream s, int partition)
{
	switch (s) {
	case CART_STREAM_DATA: return datafile[partition];
	case CART_STREAM_INDX: return indxfile[partition];
	case CART_STREAM_META: return metafile[partition];
	}
	return -1;
}

static ssize_t file_be_pread(enum cart_stream s, int partition,
			     void *buf, size_t len, off_t off)
{
	return pread(cart_stream_fd(s, partition), buf, len, off);
}

static ssize_t file_be_pwrite(enum cart_stream s, int partition,
			      const void *buf, size_t len, off_t off)
{
	return pwrite(cart_stream_fd(s, partition), buf, len, off);
}

static int file_be_truncate(enum cart_stream s, int partition, off_t len)
{
	return ftruncate(cart_stream_fd(s, partition), len);
}

static int file_be_sync(enum cart_stream s, int partition)
{
	return fsync(cart_stream_fd(s, partition));
}

static int file_be_writeback(enum cart_stream s, int partition, off_t end,
			     int wait)
{
	unsigned int flags = SYNC_FILE_RANGE_WRITE;

	/* sync_file_range() takes a length of 0 as "to the end" */
	if (!end)
		return 0;
	if (wait)
		flags |= SYNC_FILE_RANGE_WAIT_BEFORE |
			 SYNC_FILE_RANGE_WAIT_AFTER;
	/* Without the system call nothing is written out early */
	if (sync_file_range(cart_stream_fd(s, partition), 0, end, flags) &&
	    errno != ENOSYS)
		return -1;
	return 0;
}

static int file_be_fadvise_dontneed(enum cart_stream s, int partition)
{
	return posix_fadvise(cart_stream_fd(s, partition), 0, 0,
			     POSIX_FADV_DONTNEED);
}

static struct cart_backend cart_backend_file = {
	.name			= "file",
	.open_partition		= open_partition,
	.create_partition	= create_partition,
	.close_partition	= close_partition,
	.pread			= file_be_pread,
	.pwrite			= file_be_pwrite,
	.truncate		= file_be_truncate,
	.sync			= file_be_sync,
	.writeback		= file_be_writeback,
	.fadvise_dontneed	= file_be_fadvise_dontneed,
	.open_cartridge		= file_be_open_cartridge,
	.close_cartridge	= file_be_close_cartridge,
	.load_mam		= file_be_load_mam,
	.save_mam		= file_be_save_mam,
	.num_partitions		= file_be_num_partitions,
	.used_size		= file_be_used_size,
	.partition_loaded	= file_be_partition_loaded,
};

struct cart_backend *cart_be = &cart_backend_file;

/*
 * Choose the cartridge backend for the resolved cartridge path. A block device
 * is the future home of the raw adapter; until vtlcart_raw.c exists, every
 * cartridge (directory-based today) uses the file backend, so behaviour is
 * unchanged. The S_ISBLK branch is the reserved integration point.
 */
static void cart_select_backend(const char *pcl)
{
	struct stat st;

	if (pcl && stat(pcl, &st) == 0 && S_ISBLK(st.st_mode)) {
		/* stat() follows symlinks, so a home_directory/<barcode> symlink
		 * pointing at a block device resolves here (design §8). */
		MHVTL_DBG(1, "cartridge %s is a block device - using raw backend", pcl);
		cart_be = &cart_backend_raw;
		return;
	}
	cart_be = &cart_backend_file;
}

static struct raw_header  raw_pos;
static struct meta_header meta[MAX_PARTITIONS];
static uint64_t			  eod_data_offset[MAX_PARTITIONS];
static uint32_t			  eod_blk_number[MAX_PARTITIONS];

#define FM_DELTA 500
static int		 filemark_alloc[MAX_PARTITIONS] = {[0 ... MAX_PARTITIONS - 1] = 0};
static uint32_t *filemarks[MAX_PARTITIONS]		= {[0 ... MAX_PARTITIONS - 1] = NULL};

/* Initialisation of current position (global blk_header) */
struct blk_header *c_pos = &raw_pos.hdr;

#ifdef MHVTL_DEBUG
static char *mhvtl_block_type_desc(int blk_type) {
	unsigned int i;

	static const struct {
		int	  blk_type;
		char *desc;
	} block_type_desc[] = {
		{B_FILEMARK, "FILEMARK"},
		{B_EOD, "END OF DATA"},
		{B_NOOP, "NO OP"},
		{B_DATA, "DATA"},
	};
	for (i = 0; i < ARRAY_SIZE(block_type_desc); i++)
		if (block_type_desc[i].blk_type == blk_type)
			return block_type_desc[i].desc;
	return NULL;
}
#endif

/*
 * Returns:
 * == 0, success
 * != 0, failure
 */

static int mkEODHeader(uint32_t blk_number, uint64_t data_offset) {
	uint32_t partition_id = c_pos->partition_id;
	memset(&raw_pos, 0, sizeof(raw_pos));

	raw_pos.data_offset = data_offset;

	c_pos->blk_type		= B_EOD;
	c_pos->blk_number	= blk_number;
	c_pos->partition_id = partition_id;

	eod_blk_number[c_pos->partition_id]	 = blk_number;
	eod_data_offset[c_pos->partition_id] = data_offset;

	OK_to_write = 1;

	return 0;
}

/*
 * Returns:
 * == 0, success
 * != 0, failure
 */

static int read_header(uint32_t blk_number, uint8_t *sam_stat) {
	const struct encryption *e = &raw_pos.hdr.blk_encryption_info;
	uint32_t partition = c_pos->partition_id;
	loff_t nread;

	MHVTL_DBG(3, "Reading header partition/block %d/%d", c_pos->partition_id, blk_number);

	if (blk_number > eod_blk_number[c_pos->partition_id]) {
		MHVTL_ERR("Attempt to seek [%d] beyond EOD [%d]",
				  blk_number, eod_blk_number[c_pos->partition_id]);
	} else if (blk_number == eod_blk_number[c_pos->partition_id])
		mkEODHeader(eod_blk_number[c_pos->partition_id], eod_data_offset[c_pos->partition_id]);
	else {
		nread = cart_be->pread(CART_STREAM_INDX, c_pos->partition_id, &raw_pos, sizeof(raw_pos),
					  blk_number * sizeof(raw_pos));
		if (nread < 0) {
			MHVTL_ERR("Medium format corrupt");
			sam_medium_error(E_MEDIUM_FMT_CORRUPT, sam_stat);
			return -1;
		} else if (nread != sizeof(raw_pos)) {
			MHVTL_ERR("Failed to read next header");
			sam_medium_error(E_END_OF_DATA, sam_stat);
			return -1;
		}
		/* The KAD lengths size copies into fixed arrays */
		if (e->key_length > ENCR_KEY_MAX_LEN || e->ukad_length > ENCR_KEY_MAX_LEN ||
			e->akad_length > ENCR_KEY_MAX_LEN) {
			MHVTL_ERR("Medium format corrupt: header of block %u/%u", partition, blk_number);
			sam_medium_error(E_MEDIUM_FMT_CORRUPT, sam_stat);
			return -1;
		}
		/* An AES-GCM block is authenticated with the position it is read
		 * from, not the one its header names: one copied elsewhere fails */
		if (raw_pos.hdr.blk_flags & BLKHDR_FLG_GCM) {
			raw_pos.hdr.blk_number	 = blk_number;
			raw_pos.hdr.partition_id = partition;
		}
	}

	MHVTL_DBG(3, "Reading header partition/block %u/%u at disk offset %ld, type: %s, size: %d",
			  c_pos->partition_id,
			  raw_pos.hdr.blk_number,
			  (unsigned long)raw_pos.data_offset,
			  mhvtl_block_type_desc(raw_pos.hdr.blk_type),
			  raw_pos.hdr.blk_size);
	return 0;
}

static int tape_loaded(uint8_t *sam_stat) {
	if (cart_be->partition_loaded(c_pos->partition_id))
		return 1;

	sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
	return 0;
}

/* A flush failed: blocks reported as written may be lost. Set until unload. */
static int flush_failed;

static void flush_failure(const char *stream) {
	MHVTL_ERR("Error flushing the %s stream of partition %u: %s. "
			  "No more writes until the cartridge is unloaded",
			  stream, c_pos->partition_id, strerror(errno));
	flush_failed = 1;
}

/* As tape_loaded(), and no flush has failed since the cartridge was loaded */
static int tape_takes_writes(uint8_t *sam_stat) {
	if (!tape_loaded(sam_stat))
		return 0;
	if (flush_failed) {
		sam_medium_error(E_WRITE_ERROR, sam_stat);
		return 0;
	}
	return 1;
}

/* Rewrite the meta_header structure and the filemark map. */
static int rewrite_meta_file(void) {
	ssize_t io_size, nwrite;
	size_t	io_offset;

	io_size = sizeof(struct meta_header);
	nwrite	= cart_be->pwrite(CART_STREAM_META, c_pos->partition_id, &meta[c_pos->partition_id], io_size, 0);
	if (nwrite < 0) {
		MHVTL_ERR("Error writing meta_header to metafile: %s",
				  strerror(errno));
		return -1;
	}
	if (nwrite != io_size) {
		MHVTL_ERR("Error writing meta_header map to metafile."
				  " Expected to write %d bytes",
				  (int)io_size);
		return -1;
	}

	io_size	  = meta[c_pos->partition_id].filemark_count * sizeof(*filemarks[c_pos->partition_id]);
	io_offset = sizeof(struct meta_header);

	if (io_size) {
		nwrite = cart_be->pwrite(CART_STREAM_META, c_pos->partition_id, filemarks[c_pos->partition_id], io_size, io_offset);
		if (nwrite < 0) {
			MHVTL_ERR("Error writing filemark map to metafile: %s",
					  strerror(errno));
			return -1;
		}
		if (nwrite != io_size) {
			MHVTL_ERR("Error writing filemark map to metafile."
					  " Expected to write %d bytes",
					  (int)io_size);
			return -1;
		}
	}

	/* If filemarks were overwritten, the meta file may need to be shorter
	   than before.
	*/

	if (cart_be->truncate(CART_STREAM_META, c_pos->partition_id, io_offset + io_size) < 0) {
		MHVTL_ERR("Error truncating metafile: %s", strerror(errno));
		return -1;
	}

	return 0;
}

static int check_for_overwrite(uint8_t *sam_stat) {
	uint32_t	 blk_number;
	uint64_t	 data_offset;
	unsigned int i;

	if (c_pos->blk_type == B_EOD)
		return 0;

	MHVTL_DBG(2, "At block %ld", (unsigned long)c_pos->blk_number);

	/* We aren't at EOD so we are performing a rewrite.  Truncate
	   the data and index files back to the current length.
	*/

	blk_number	= c_pos->blk_number;
	data_offset = raw_pos.data_offset;

	if (cart_be->truncate(CART_STREAM_INDX, c_pos->partition_id, blk_number * sizeof(raw_pos))) {
		sam_medium_error(E_WRITE_ERROR, sam_stat);
		MHVTL_ERR("Index file ftruncate failure, pos: "
				  "%" PRId64 ": %s",
				  (uint64_t)blk_number * sizeof(raw_pos),
				  strerror(errno));
		return -1;
	}
	if (cart_be->truncate(CART_STREAM_DATA, c_pos->partition_id, data_offset)) {
		sam_medium_error(E_WRITE_ERROR, sam_stat);
		MHVTL_ERR("Data file ftruncate failure, pos: "
				  "%" PRId64 ": %s",
				  data_offset,
				  strerror(errno));
		return -1;
	}

	/* Update the filemark map removing any filemarks which will be
	   overwritten.  Rewrite the filemark map so that the on-disk image
	   of the map is consistent with the new sizes of the other two files.
	*/

	for (i = 0; i < meta[c_pos->partition_id].filemark_count; i++) {
		MHVTL_DBG(2, "filemarks[c_pos->partition_id][%d] %d", i, filemarks[c_pos->partition_id][i]);
		if (filemarks[c_pos->partition_id][i] >= blk_number) {
			MHVTL_DBG(2, "Setting filemark_count from %d to %d",
					  meta[c_pos->partition_id].filemark_count, i);
			meta[c_pos->partition_id].filemark_count = i;
			if (rewrite_meta_file()) {
				sam_medium_error(E_WRITE_ERROR, sam_stat);
				return -1;
			}
			return 0;
		}
	}

	return 0;
}

static int check_filemarks_alloc(uint8_t partition, uint32_t count) {
	uint32_t  new_size;
	uint32_t *map;

	/* See if we have enough space allocated to hold 'count' filemarks.
	   If not, realloc now.
	*/

	if (count > (uint32_t)filemark_alloc[partition]) {
		new_size = ((count + FM_DELTA - 1) / FM_DELTA) * FM_DELTA;

		/* On failure the map keeps its filemarks */
		map = realloc(filemarks[partition], new_size * sizeof(*map));
		if (map == NULL) {
			MHVTL_ERR("filemark map realloc failed, %s",
					  strerror(errno));
			return -1;
		}
		filemarks[partition]	  = map;
		filemark_alloc[partition] = new_size;
	}
	return 0;
}

/* Record the filemark in the in-memory map only. The caller is responsible
 * for persisting it with rewrite_meta_file(), so that writing N filemarks
 * costs one meta file rewrite rather than N.
 */
static int add_filemark_locked(uint32_t blk_number) {
	/* See if we have enough space remaining to add the new filemark.  If
	   not, realloc now.
	*/

	if (check_filemarks_alloc(c_pos->partition_id, meta[c_pos->partition_id].filemark_count + 1))
		return -1;

	filemarks[c_pos->partition_id][meta[c_pos->partition_id].filemark_count++] = blk_number;

	return 0;
}

/*
 * Return 0 -> Not loaded.
 *        1 -> Load OK
 *        2 -> format corrupt.
 */

int rewind_tape(uint8_t *sam_stat) {
	if (!tape_loaded(sam_stat))
		return -1;

	if (read_header(0, sam_stat))
		return -1;

	switch (mam.MediumType) {
	case MEDIA_TYPE_CLEAN:
		OK_to_write = 0;
		break;
	case MEDIA_TYPE_WORM:
		/* Check if this header is a filemark and the next header
		 *  is End of Data. If it is, we are OK to write
		 */

		if (c_pos->blk_type == B_EOD ||
			(c_pos->blk_type == B_FILEMARK && eod_blk_number[c_pos->partition_id] == 1))
			OK_to_write = 1;
		else
			OK_to_write = 0;
		break;
	case MEDIA_TYPE_DATA:
		OK_to_write = 1; /* Reset flag to OK. */
		break;
	}

	MHVTL_DBG(1, "Media is%s writable", (OK_to_write) ? "" : " not");

	return 1;
}

/*
 * Returns:
 * == 0, success
 * != 0, failure
 */

int position_to_eod(uint8_t *sam_stat) {
	if (!tape_loaded(sam_stat))
		return -1;

	if (read_header(eod_blk_number[c_pos->partition_id], sam_stat))
		return -1;

	if (mam.MediumType == MEDIA_TYPE_WORM)
		OK_to_write = 1;

	return 0;
}

/*
 * Returns:
 * == 0, success
 * != 0, failure
 */

int position_to_block(uint32_t blk_number, uint8_t *sam_stat) {
	if (!tape_loaded(sam_stat))
		return -1;

	MHVTL_DBG(2, "Position to partition/block %u/%u", c_pos->partition_id, blk_number);

	if (mam.MediumType == MEDIA_TYPE_WORM)
		OK_to_write = 0;

	if (blk_number > eod_blk_number[c_pos->partition_id]) {
		sam_blank_check(E_END_OF_DATA, sam_stat);
		MHVTL_DBG(1, "End of data detected while positioning");
		return position_to_eod(sam_stat);
	}

	/* Treat a position to block zero specially, as it has different
	   semantics than other blocks when the tape is WORM.
	*/

	if (blk_number == 0)
		return rewind_tape(sam_stat);
	else
		return read_header(blk_number, sam_stat);
}

/*
 * Returns:
 * == 0, success
 * != 0, failure
 */

int position_blocks_forw(uint64_t count, uint8_t *sam_stat) {
	uint32_t	 residual;
	uint32_t	 blk_target;
	unsigned int i;

	if (!tape_loaded(sam_stat))
		return -1;

	MHVTL_DBG(3, "Moving %lu blocks forward from block %u/%u", count, c_pos->partition_id, c_pos->blk_number);

	if (mam.MediumType == MEDIA_TYPE_WORM)
		OK_to_write = 0;

	blk_target = c_pos->blk_number + count;

	/* Find the first filemark forward from our current position, if any. */

	for (i = 0; i < meta[c_pos->partition_id].filemark_count; i++) {
		MHVTL_DBG(3, "filemark at %ld", (unsigned long)filemarks[c_pos->partition_id][i]);
		if (filemarks[c_pos->partition_id][i] >= c_pos->blk_number)
			break;
	}

	/* If there is one, see if it is between our current position and our
	   desired destination.
	*/

	if (i < meta[c_pos->partition_id].filemark_count) {
		if (filemarks[c_pos->partition_id][i] >= blk_target)
			return position_to_block(blk_target, sam_stat);

		/* Count minus the blocks spaced over, not including the
		   filemark (GA32-0928-07 SPACE, p.172)
		*/
		residual = blk_target - filemarks[c_pos->partition_id][i];
		if (read_header(filemarks[c_pos->partition_id][i] + 1, sam_stat))
			return -1;

		MHVTL_DBG(1, "Filemark encountered: block %d", filemarks[c_pos->partition_id][i]);
		sam_no_sense(SD_FILEMARK, E_MARK, sam_stat);
		put_unaligned_be32(residual, &sense[3]);
		return -1;
	}

	if (blk_target > eod_blk_number[c_pos->partition_id]) {
		residual = blk_target - eod_blk_number[c_pos->partition_id];
		if (read_header(eod_blk_number[c_pos->partition_id], sam_stat))
			return -1;

		MHVTL_DBG(1, "Moving to EOD encountered at block %u", eod_blk_number[c_pos->partition_id]);
		sam_blank_check(E_END_OF_DATA, sam_stat);
		put_unaligned_be32(residual, &sense[3]);
		return -1;
	}

	return position_to_block(blk_target, sam_stat);
}

/*
 * Returns:
 * == 0, success
 * != 0, failure
 */

int position_blocks_back(uint64_t count, uint8_t *sam_stat) {
	uint32_t residual;
	uint32_t blk_target;
	int		 i;

	if (!tape_loaded(sam_stat))
		return -1;

	MHVTL_DBG(2, "Moving %lu blocks backward from block %u/%u", count, c_pos->partition_id, c_pos->blk_number);

	if (mam.MediumType == MEDIA_TYPE_WORM)
		OK_to_write = 0;

	/* Count may exceed the current block number: compare before
	   subtracting so the target cannot wrap past BOP.
	*/
	blk_target = (count < c_pos->blk_number) ? c_pos->blk_number - count : 0;

	/* Find the first filemark prior to our current position, if any. */

	for (i = meta[c_pos->partition_id].filemark_count - 1; i >= 0; i--) {
		if (filemarks[c_pos->partition_id][i] < c_pos->blk_number)
			break;
	}

	/* If there is one, see if it is between our current position and our
	   desired destination.
	*/
	if (i >= 0) {
		if (filemarks[c_pos->partition_id][i] < blk_target)
			return position_to_block(blk_target, sam_stat);

		/* INFORMATION = count minus blocks spaced over, not including
		   the filemark; stop on the BOP side of the filemark.
		   GA32-0928-07 SPACE CODE 0h, p.172-173
		*/
		residual = count - (c_pos->blk_number - filemarks[c_pos->partition_id][i] - 1);
		if (read_header(filemarks[c_pos->partition_id][i], sam_stat))
			return -1;

		MHVTL_DBG(2, "Filemark encountered: block %d", filemarks[c_pos->partition_id][i]);
		sam_no_sense(SD_FILEMARK, E_MARK, sam_stat);
		put_unaligned_be32(residual, &sense[3]);
		return -1;
	}

	/* GA32-0928-07 Table 17 (Space blocks, encountered BOP), p.51:
	   0/0004 with EOM set, INFORMATION = count - blocks traversed, at BOP
	*/
	if (count > c_pos->blk_number) {
		residual = count - c_pos->blk_number;
		if (read_header(0, sam_stat))
			return -1;

		MHVTL_DBG(1, "Moving to BOP encountered at block 0");
		sam_no_sense(SD_EOM, E_BOM, sam_stat);
		put_unaligned_be32(residual, &sense[3]);
		return -1;
	}

	return position_to_block(blk_target, sam_stat);
}

/*
 * Returns:
 * == 0, success
 * != 0, failure
 */

int position_filemarks_forw(uint64_t count, uint8_t *sam_stat) {
	uint32_t	 residual;
	unsigned int i;

	if (!tape_loaded(sam_stat))
		return -1;

	if (mam.MediumType == MEDIA_TYPE_WORM)
		OK_to_write = 0;

	/* Find the block number of the first filemark greater than our
	   current position.
	*/

	for (i = 0; i < meta[c_pos->partition_id].filemark_count; i++)
		if (filemarks[c_pos->partition_id][i] >= c_pos->blk_number)
			break;

	if (i + count - 1 < meta[c_pos->partition_id].filemark_count)
		return position_to_block(filemarks[c_pos->partition_id][i + count - 1] + 1, sam_stat);
	else {
		residual = i + count - meta[c_pos->partition_id].filemark_count;
		if (read_header(eod_blk_number[c_pos->partition_id], sam_stat))
			return -1;

		sam_blank_check(E_END_OF_DATA, sam_stat);
		put_unaligned_be32(residual, &sense[3]);
		return -1;
	}
}

/*
 * Returns:
 * == 0, success
 * != 0, failure
 */

int position_filemarks_back(uint64_t count, uint8_t *sam_stat) {
	uint32_t residual;
	int		 i;

	if (!tape_loaded(sam_stat))
		return -1;

	if (mam.MediumType == MEDIA_TYPE_WORM)
		OK_to_write = 0;

	/* Find the block number of the first filemark less than our
	   current position.
	*/

	for (i = meta[c_pos->partition_id].filemark_count - 1; i >= 0; i--)
		if (filemarks[c_pos->partition_id][i] < c_pos->blk_number)
			break;

	if (i + 1 >= count)
		return position_to_block(filemarks[c_pos->partition_id][i - count + 1], sam_stat);
	else {
		residual = count - i - 1;
		if (read_header(0, sam_stat))
			return -1;

		sam_no_sense(SD_EOM, E_BOM, sam_stat);
		put_unaligned_be32(residual, &sense[3]);
		return -1;
	}
}

/*
 * Reads data in mam file to the given mam pointer
 * if a fd is closed, the file is not read and no error is raised
 * Returns 0 if successful or -1 on error
 */
int read_mam(int mam_fd, int mhvtl_fd, struct MAM *mamp) {

	if (mam_fd >= 0) {
		struct MAM_attr attr;

		if (lseek(mam_fd, 0, SEEK_SET) != 0) {
			perror("fseek");
			return -1;
		}

		/* versions */
		if (read(mam_fd, &mamp->tape_fmt_version, sizeof(mamp->tape_fmt_version)) != sizeof(mamp->tape_fmt_version))
			return -1;

		if (read(mam_fd, &mamp->mam_fmt_version, sizeof(mamp->mam_fmt_version)) != sizeof(mamp->tape_fmt_version))
			return -1;

		/* mam attributes */
		while (read(mam_fd, &attr.attribute_id, sizeof(uint16_t)) == sizeof(uint16_t)) {
			int idx = -1;

			if (read(mam_fd, &attr.length, sizeof(uint16_t)) != sizeof(uint16_t)) {
				MHVTL_ERR("Error reading attribute %04x length : %s",
						  attr.attribute_id, strerror(errno));
				return -1;
			}

			for (int i = 0; i <= MAM_ATTRIBUTE_END; i++) {
				if (mamp->attributes[i].attribute_id == attr.attribute_id) {
					idx = i;
					break;
				}
			}

			/* Not in the static table. A host vendor specific attribute is
			 * carried as a format byte followed by the value; anything else
			 * is from a build that knows attributes this one does not.
			 */
			if (idx < 0) {
				if (mam_vendor_attr_range(attr.attribute_id) && attr.length) {
					uint8_t format;
					uint8_t value[MAM_VENDOR_ATTR_VALUE_LEN];
					uint16_t len = attr.length - 1;

					if (len > MAM_VENDOR_ATTR_VALUE_LEN)
						len = MAM_VENDOR_ATTR_VALUE_LEN;

					if (read(mam_fd, &format, sizeof(format)) != sizeof(format))
						return -1;
					if (read(mam_fd, value, len) != len)
						return -1;
					if (attr.length - 1 > len)
						lseek(mam_fd, attr.length - 1 - len, SEEK_CUR);

					mam_vendor_attr_set(mamp, attr.attribute_id, format, value, len);
					continue;
				}
				if (attr.length) lseek(mam_fd, attr.length, SEEK_CUR);
				continue;
			}

			/* The length stored on the medium need not match the length
			 * this build expects - an attribute may have grown or shrunk
			 * between mhvtl versions. Take only what fits the field and
			 * step over whatever is left of the stored value.
			 */
			uint16_t len = attr.length;
			if (len > mamp->attributes[idx].length)
				len = mamp->attributes[idx].length;

			if (read(mam_fd, mamp->attributes[idx].value, len) != len) {
				MHVTL_ERR("Error reading mam attribute %04x value : %s",
						  attr.attribute_id, strerror(errno));
				return -1;
			}

			if (attr.length > len)
				lseek(mam_fd, attr.length - len, SEEK_CUR);
		}
	}

	/* mhvtl attributes */
	if (mhvtl_fd >= 0) {
		struct MHVTL_attr attr;

		if (lseek(mhvtl_fd, 0, SEEK_SET) != 0) {
			perror("fseek");
			return -1;
		}

		while (read(mhvtl_fd, &attr.attribute_id, sizeof(uint16_t)) == sizeof(uint16_t)) {
			int idx = -1;

			if (read(mhvtl_fd, &attr.length, sizeof(uint16_t)) != sizeof(uint16_t)) {
				MHVTL_ERR("Error reading mhvtl attribute %04x length : %s",
						  attr.attribute_id, strerror(errno));
				return -1;
			}

			for (int i = 0; i <= MAM_MHVTL_ATTRIBUTE_END; i++) {
				if (mamp->mhvtl_attr[i].attribute_id == attr.attribute_id) {
					idx = i;
					break;
				}
			}

			/* attribute not known: skip value */
			if (idx < 0) {
				if (attr.length) lseek(mhvtl_fd, attr.length, SEEK_CUR);
				continue;
			}

			uint16_t len = attr.length;
			if (len > mamp->mhvtl_attr[idx].length)
				len = mamp->mhvtl_attr[idx].length;

			if (read(mhvtl_fd, mamp->mhvtl_attr[idx].value, len) != len) {
				MHVTL_ERR("Error reading mhvtl attribute %04x value : %s",
						  attr.attribute_id, strerror(errno));
				return -1;
			}

			if (attr.length > len)
				lseek(mhvtl_fd, attr.length - len, SEEK_CUR);
		}
	}

	return 0;
}

/*
 * Writes data in global struct MAM in mam/mhvtl_data files
 * Using a Type-Length-Value format to keep mam auto-descriptive
 * Returns 0 if nothing written or -1 on error
 */
static int truncate_at_offset(int fd) {
	off_t end = lseek(fd, 0, SEEK_CUR);

	if (end < 0)
		return -1;
	return ftruncate(fd, end);
}

int write_mam(int mam_fd, int mhvtl_fd) {

	if ((lseek(mam_fd, 0, SEEK_SET) != 0) || (lseek(mhvtl_fd, 0, SEEK_SET) != 0)) {
		perror("fseek");
		return -1;
	}

	/* versions */
	if (write(mam_fd, &mam.tape_fmt_version, sizeof(mam.tape_fmt_version)) != sizeof(mam.tape_fmt_version))
		return -1;

	if (write(mam_fd, &mam.mam_fmt_version, sizeof(mam.mam_fmt_version)) != sizeof(mam.tape_fmt_version))
		return -1;

	/* mam attributes */
	for (int i = 0; i < MAM_ATTRIBUTE_END; i++) {
		const struct MAM_attr *attr = &mam.attributes[i];

		if (write(mam_fd, &attr->attribute_id, sizeof(uint16_t)) != sizeof(uint16_t))
			return -1;

		if (write(mam_fd, &attr->length, sizeof(uint16_t)) != sizeof(uint16_t))
			return -1;

		if (write(mam_fd, attr->value, attr->length) != attr->length)
			return -1;
	}

	/* Host vendor specific attributes. The record carries the attribute format
	 * ahead of the value, because unlike the static attributes there is no
	 * table to recover it from when the medium is read back.
	 */
	for (int i = 0; i < mam.vendor_attr_count; i++) {
		const struct MAM_vendor_attr *attr = &mam.vendor_attr[i];
		const uint16_t				  len  = attr->length + 1;

		if (write(mam_fd, &attr->attribute_id, sizeof(uint16_t)) != sizeof(uint16_t))
			return -1;

		if (write(mam_fd, &len, sizeof(uint16_t)) != sizeof(uint16_t))
			return -1;

		if (write(mam_fd, &attr->format, sizeof(uint8_t)) != sizeof(uint8_t))
			return -1;

		if (write(mam_fd, attr->value, attr->length) != attr->length)
			return -1;
	}

	/* mhvtl attributes */
	for (int i = 0; i < MAM_MHVTL_ATTRIBUTE_END; i++) {
		const struct MHVTL_attr *attr = &mam.mhvtl_attr[i];

		if (write(mhvtl_fd, &attr->attribute_id, sizeof(uint16_t)) != sizeof(uint16_t))
			return -1;

		if (write(mhvtl_fd, &attr->length, sizeof(uint16_t)) != sizeof(uint16_t))
			return -1;

		if (attr->length == 0)
			continue;

		if (write(mhvtl_fd, attr->value, attr->length) != attr->length)
			return -1;
	}

	/* The vendor attribute section is variable length, so this rewrite may be
	 * shorter than what the files already hold. Cut any stale tail: the loader
	 * parses records up to end of file.
	 */
	if (truncate_at_offset(mam_fd) || truncate_at_offset(mhvtl_fd))
		return -1;

	return 0;
}

/*
 * Writes data in struct MAM in mam and mhvtl_data files if tape is loaded
 * Returns 0 if nothing written or -1 on error
 */
int rewriteMAM(uint8_t *sam_stat) {
	if (!tape_takes_writes(sam_stat))
		return -1;

	/* Rewrite MAM data */
	if (cart_be->save_mam(&mam) < 0) {
		sam_medium_error(E_WRITE_ERROR, sam_stat);
		return -1;
	};

	return 0;
}

static void unlink_partition(int partition_number) {
	char path[1024];

	if (datafile >= 0) {
		snprintf(path, sizeof(path), "%s/data.%d", currentPCL, partition_number);
		unlink(path);
	}
	if (indxfile >= 0) {
		snprintf(path, sizeof(path), "%s/indx.%d", currentPCL, partition_number);
		unlink(path);
	}
	if (metafile >= 0) {
		snprintf(path, sizeof(path), "%s/meta.%d", currentPCL, partition_number);
		unlink(path);
	}
}

static int open_partition(uint8_t partition_number) {
	int			 rc = 0;
	char		 pcl_data[1024], pcl_indx[1024], pcl_meta[1024];
	const char	*pcl_files[3] = {pcl_data, pcl_indx, pcl_meta};
	struct stat	 data_stat, indx_stat, meta_stat;
	struct stat *stats[3] = {&data_stat, &indx_stat, &meta_stat};
	int			*fd_open[3];

	if (partition_number >= MAX_PARTITIONS) {
		MHVTL_ERR("Partition %d out of range", partition_number);
		return 3;
	}

	fd_open[0] = &datafile[partition_number];
	fd_open[1] = &indxfile[partition_number];
	fd_open[2] = &metafile[partition_number];

	snprintf(pcl_data, ARRAY_SIZE(pcl_data), "%s/data.%d", currentPCL, partition_number);
	snprintf(pcl_indx, ARRAY_SIZE(pcl_indx), "%s/indx.%d", currentPCL, partition_number);
	snprintf(pcl_meta, ARRAY_SIZE(pcl_meta), "%s/meta.%d", currentPCL, partition_number);

	for (int i = 0; i < 3; i++) {
		*fd_open[i] = open(pcl_files[i], O_RDWR | O_LARGEFILE);
		if (*fd_open[i] == -1) {
			MHVTL_ERR("open of file %s failed: %s", pcl_files[i], strerror(errno));
			rc = 3;
		}
		if (fstat(*fd_open[i], stats[i]) < 0) {
			MHVTL_ERR("stat of pcl %s file %s failed: %s", currentPCL, pcl_files[i], strerror(errno));
			rc = 3;
		}
	}

	return rc;
}

static void close_partition(uint8_t partition_number) {
	int *fd_close[3];

	if (partition_number >= MAX_PARTITIONS)
		return;

	fd_close[0] = &datafile[partition_number];
	fd_close[1] = &indxfile[partition_number];
	fd_close[2] = &metafile[partition_number];
	for (int i = 0; i < 3; i++) {
		if (*fd_close[i] >= 0) {
			close(*fd_close[i]);
			*fd_close[i] = -1;
		}
	}
}

int change_partition(uint8_t partition_number) {
	/* Somewhere for read_header() to report a failure. This used to be a
	 * pointer initialised to SAM_STAT_GOOD, which is zero - so the moment
	 * read_header() failed, on a medium whose header could not be read, it
	 * wrote through a null pointer.
	 */
	uint8_t sam_stat = SAM_STAT_GOOD;
	uint8_t current	 = c_pos->partition_id;
	int		rc		 = 0;

	if (partition_number >= MAX_PARTITIONS) {
		MHVTL_ERR("Partition %d out of range", partition_number);
		return 1;
	}

	/* Open the requested partition before closing the current one, so a
	 * failure to open (missing or unreadable files) leaves the drive on the
	 * partition it was already on instead of half-open on a partition whose
	 * files never opened (#331). Closing the target first keeps the reopen
	 * idempotent for a refresh of the current partition and cannot leak a
	 * descriptor.
	 */
	cart_be->close_partition(partition_number);
	rc = cart_be->open_partition(partition_number);
	if (rc) {
		MHVTL_ERR("Could not open partition %d", partition_number);
		cart_be->close_partition(partition_number);
		return rc;
	}
	if (partition_number != current)
		cart_be->close_partition(current);
	c_pos->partition_id = partition_number;
	if (read_header(0, &sam_stat))
		MHVTL_ERR("Could not read the first header of partition %d",
				  partition_number);
	return rc;
}

static void erase_partition(uint8_t *sam_stat) {

	/* Erasing all data instead of (ideally) putting Data Set Separator (DSS) from EOD */
	c_pos->blk_number	= 0;
	raw_pos.data_offset = 0;
	format_partition(sam_stat);
	cart_be->close_partition(c_pos->partition_id);
	unlink_partition(c_pos->partition_id);
}

/*
 * Returns:
 * == 0, the new partition was successfully created.
 * == 2, could not create some file(s)
 * == 1, an error occurred.
 */
static int create_partition(int partition_number) {
	char		path[1024];
	int		   *fd[3]		= {&datafile[partition_number],
							   &indxfile[partition_number],
							   &metafile[partition_number]};
	const char *file_name[] = {"data", "indx", "meta"};

	for (int k = 0; k < 3; k++) {
		snprintf(path, ARRAY_SIZE(path), "%s/%s.%d", currentPCL, file_name[k], partition_number);
		if (verbose)
			printf("Creating new media %s file: %s\n", file_name[k], path);
		*fd[k] = open(path, O_CREAT | O_TRUNC | O_WRONLY,
					  S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
		if (*fd[k] == -1) {
			MHVTL_ERR("Failed to create file %s: %s", path, strerror(errno));
			close_partition(partition_number);
			unlink_partition(partition_number);
			return 2;
		}
	}

	MHVTL_LOG("%s files created", currentPCL);

	/* Write the meta file consisting of the meta_header
	   structure with the filemark count initialized to zero.
	*/
	memset(&meta[partition_number], 0, sizeof(struct meta_header));
	meta[partition_number].filemark_count = 0;
	if (write(metafile[partition_number], &meta[partition_number],
			  sizeof(struct meta_header)) != sizeof(struct meta_header)) {
		snprintf(path, ARRAY_SIZE(path), "%s/meta.%d", currentPCL, partition_number);
		MHVTL_ERR("Failed to initialize file %s: %s", path,
				  strerror(errno));
		close_partition(partition_number);
		unlink_partition(partition_number);
		return 1;
	}

	close_partition(partition_number);

	return 0;
}

/* ------------------------------------------------------------------------
 * File backend — cartridge-level ops (increment 4)
 *
 * These extract the cartridge-container lifecycle (directory + mam +
 * mhvtl_data), MAM load/save, and partition counting that create_tape() and
 * load_tape() used to do inline. The statements are preserved verbatim so the
 * file backend stays byte-identical; the raw backend (usr/vtlcart_raw.c)
 * provides its own implementations of the same seam ops.
 * ------------------------------------------------------------------------ */

/*
 * Open (create==0) or create (create!=0) the cartridge container under the
 * resolved currentPCL. On create, an already-present cartridge returns
 * CART_OPEN_EXISTS (nothing opened); otherwise mam + mhvtl_data are created and
 * left open for save_mam(). On load, mam is opened (with a legacy mam-extract
 * fallback) along with mhvtl_data, both left open for load_mam()/save_mam().
 */
static int file_be_open_cartridge(const char *pcl, int create)
{
	char path[1024];
	char mhvtl_data_path[1024];
	struct stat data_stat;

	(void)pcl;	/* currentPCL already holds the resolved cartridge dir */

	if (create) {
		/* Check if data file already exists, nothing to create */
		snprintf(path, ARRAY_SIZE(path), "%s/data.0", currentPCL);
		if (stat(path, &data_stat) != -1) {
			if (verbose)
				printf("error: Data file already exists for new media\n");
			return CART_OPEN_EXISTS;
		}

		if (verbose) printf("Creating new media directory: %s\n", currentPCL);

		if (mkdir(currentPCL, S_IRUSR | S_IWUSR | S_IXUSR | S_IRGRP | S_IWGRP | S_IXGRP | S_ISGID)) {
			/* No need to fail just because the parent dir exists */
			if (errno != EEXIST) {
				MHVTL_ERR("Failed to create directory %s: %s",
						  currentPCL, strerror(errno));
				return 2;
			}
		}

		/* create mam/mhvtl_data files (filled by save_mam) */
		snprintf(path, ARRAY_SIZE(path), "%s/mam", currentPCL);
		snprintf(mhvtl_data_path, ARRAY_SIZE(mhvtl_data_path), "%s/mhvtl_data", currentPCL);
		if (verbose) printf("Creating new media mam files: %s and %s\n", path, mhvtl_data_path);
		mamfile = open(path, O_CREAT | O_TRUNC | O_WRONLY,
					   S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
		if (mamfile == -1) {
			MHVTL_ERR("Failed to create file %s: %s", path, strerror(errno));
			return 2;
		}
		mhvtlfile = open(mhvtl_data_path, O_CREAT | O_TRUNC | O_WRONLY,
						 S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP);
		if (mhvtlfile == -1) {
			MHVTL_ERR("Failed to create file %s: %s", mhvtl_data_path, strerror(errno));
			return 2;
		}
		return 0;
	}

	/* load: open mam (with legacy extract fallback), then mhvtl_data */
	snprintf(path, ARRAY_SIZE(path), "%s/mam", currentPCL);
	printf("mam from %s\n", path);
	mamfile = open(path, O_RDWR | O_LARGEFILE);
	if (mamfile == -1) { /* Check for MAM location update */
		MHVTL_ERR("open of file %s failed: %s", path, strerror(errno));
		MHVTL_LOG("Trying to find mam in the meta file and update tape format...");

		if (try_extract_mam(currentPCL)) {
			MHVTL_ERR("Could not find or extract mam file : medium corrupted");
			return 3;
		};
		mamfile = open(path, O_RDWR | O_LARGEFILE);
	}

	snprintf(path, ARRAY_SIZE(path), "%s/mhvtl_data", currentPCL);
	mhvtlfile = open(path, O_RDWR | O_LARGEFILE);
	return 0;
}

static void file_be_close_cartridge(void)
{
	if (mamfile >= 0) {
		close(mamfile);
		mamfile = -1;
	}
	if (mhvtlfile >= 0) {
		close(mhvtlfile);
		mhvtlfile = -1;
	}
}

/*
 * Open the cartridge's mam and mhvtl_data files again, after a migration has
 * replaced them on disk, so that reads and writes reach the new files. The
 * migration created both files, so either open failing is fatal: both fds
 * are left closed and 3 is returned.
 */
static int file_be_reopen_mam_files(void)
{
	char path[1024];

	file_be_close_cartridge();

	snprintf(path, ARRAY_SIZE(path), "%s/mam", currentPCL);
	mamfile = open(path, O_RDWR | O_LARGEFILE);
	if (mamfile == -1) {
		MHVTL_ERR("open of file %s failed: %s", path, strerror(errno));
		return 3;
	}

	snprintf(path, ARRAY_SIZE(path), "%s/mhvtl_data", currentPCL);
	mhvtlfile = open(path, O_RDWR | O_LARGEFILE);
	if (mhvtlfile == -1) {
		MHVTL_ERR("open of file %s failed: %s", path, strerror(errno));
		file_be_close_cartridge();
		return 3;
	}
	return 0;
}

/*
 * Read the tape/MAM format versions and the MAM attributes into *mamp,
 * applying the legacy mam/tape-format migrations. mamp is the global mam.
 */
static int file_be_load_mam(struct MAM *mamp, uint8_t *sam_stat)
{
	char	touch_file[128];
	struct stat st;
	uint8_t	error_check;
	loff_t	nread;

	snprintf(touch_file, 127, "%s/bypass_error_check", MHVTL_HOME_PATH);
	error_check = (stat(touch_file, &st) == -1) ? FALSE : TRUE;

	/* Reading tape/mam versions by reading tape_fmt_version and mam_fmt_version  */
	nread = read(mamfile, &mamp->tape_fmt_version, sizeof(uint32_t));
	if (nread < 0) {
		MHVTL_ERR("Error reading Tape Format Version from mam file: %s",
				  strerror(errno));
		if (error_check) return 2;
	}
	nread = read(mamfile, &mamp->mam_fmt_version, sizeof(uint32_t));
	if (nread < 0) {
		MHVTL_ERR("Error reading MAM Format Version from mam file: %s",
				  strerror(errno));
		if (error_check) return 2;
	}

	if (mamp->mam_fmt_version != MAM_VERSION) { /* Check for MAM Format Update */
		MHVTL_ERR("MAM contains incorrect media format");
		MHVTL_LOG("Trying to update mam format...");
		if (try_update_mam(currentPCL)) {
			MHVTL_ERR("Error : MAM update failed");
			sam_medium_error(E_MEDIUM_FMT_CORRUPT, sam_stat);
			if (error_check) return 2;
		} else if (file_be_reopen_mam_files()) {
			/* The old files are gone and the new ones would not
			 * open: nothing is left to read from, whatever
			 * bypass_error_check says */
			sam_medium_error(E_MEDIUM_FMT_CORRUPT, sam_stat);
			return 3;
		}
	}

	read_mam(mamfile, mhvtlfile, mamp);

	/* A newer format may hold blocks this release would get wrong, such as
	 * key-in-header ones next to AES-GCM data */
	if (mamp->tape_fmt_version > TAPE_FMT_VERSION_GCM) {
		MHVTL_ERR("Tape format %u is newer than this release reads",
				  mamp->tape_fmt_version);
		sam_medium_error(E_MEDIUM_FMT_CORRUPT, sam_stat);
		return 2;
	}
	if (mamp->tape_fmt_version != TAPE_FMT_VERSION &&
		mamp->tape_fmt_version != TAPE_FMT_VERSION_GCM) { /* Check for Tape Format Update */
		MHVTL_ERR("contains incorrect media format");
		MHVTL_LOG("Trying to update tape format...");
		if (try_update_tape(currentPCL)) {
			MHVTL_ERR("Error : Tape update failed");
			sam_medium_error(E_MEDIUM_FMT_CORRUPT, sam_stat);
			if (error_check) return 2;
		}
	}

	return 0;
}

static int file_be_save_mam(struct MAM *mamp)
{
	(void)mamp;	/* write_mam serializes the global mam */
	if (write_mam(mamfile, mhvtlfile))
		return -1;
	/* Durable, like the raw backend's: the AES-GCM nonce reservation
	 * relies on it */
	if (fsync(mamfile) || fsync(mhvtlfile))
		return -1;
	return 0;
}

static int file_be_num_partitions(void)
{
	char path[1024];
	int	 n = 0;

	for (;;) {
		snprintf(path, ARRAY_SIZE(path), "%s/data.%d", currentPCL, n);
		if (access(path, F_OK) != 0)
			break;
		if (n >= MAX_PARTITIONS) {
			MHVTL_ERR("pcl %s has more than %d partitions - ignoring the rest",
					  currentPCL, MAX_PARTITIONS);
			break;
		}
		n++;
	}
	return n;
}

static off_t file_be_used_size(enum cart_stream s, int partition)
{
	struct stat st;

	if (fstat(cart_stream_fd(s, partition), &st) < 0)
		return -1;
	return st.st_size;
}

static int file_be_partition_loaded(int partition)
{
	if (partition < 0 || partition >= MAX_PARTITIONS)
		return 0;
	return datafile[partition] != -1;
}

/*
 * Returns:
 * == 0, the new PCL was successfully created.
 * == 2, could not create the directory or some file(s)
 * == 1, an error occurred.
 */
int create_tape(const char *pcl, uint8_t *sam_stat) {
	int rc;

	(void)sam_stat;

	/* Attempt to create the new PCL.  This will fail if the PCL's directory
	   or any of the PCL's three files already exist, leaving any existing
	   files as they were.
	*/

	if (asprintf(&currentPCL, "%s/%s", home_directory, pcl) < 0) {
		perror("Could not allocate memory");
		exit(1);
	}

	cart_select_backend(currentPCL);

	rc = cart_be->open_cartridge(currentPCL, 1);
	if (rc == CART_OPEN_EXISTS) {
		rc = 0;
		goto out;
	}
	if (rc)
		goto out;

	if (cart_be->save_mam(&mam) < 0) {
		MHVTL_ERR("Failed to initialize mam/mhvtl_data files");
	};

	cart_be->close_cartridge();

	rc = cart_be->create_partition(0);
out:
	/* Nothing is loaded, so no unload_tape() frees the path */
	free(currentPCL);
	currentPCL = NULL;
	return rc;
}

/* The filemark map is rewritten in place: after a crash or a failed flush it
   can disagree with the index. Rebuild it from the index then. */
static int rebuild_filemark_map(const char *pcl, uint8_t partition_number) {
	struct raw_header hdr[128];
	uint32_t		  eod	= eod_blk_number[partition_number];
	uint32_t		  count = 0;

	for (uint32_t blk = 0; blk < eod;) {
		uint32_t n	   = eod - blk < ARRAY_SIZE(hdr) ? eod - blk : ARRAY_SIZE(hdr);
		ssize_t	 nread = cart_be->pread(CART_STREAM_INDX, partition_number, hdr,
										n * sizeof(*hdr), (off_t)blk * sizeof(*hdr));

		if (nread != (ssize_t)(n * sizeof(*hdr))) {
			MHVTL_ERR("pcl %s: cannot read the index of partition %u to rebuild its filemark map",
					  pcl, partition_number);
			return -1;
		}
		for (uint32_t i = 0; i < n; i++, blk++) {
			if (hdr[i].hdr.blk_type != B_FILEMARK)
				continue;
			if (check_filemarks_alloc(partition_number, count + 1))
				return -1;
			filemarks[partition_number][count++] = blk;
		}
	}
	meta[partition_number].filemark_count = count;
	MHVTL_LOG("pcl %s: filemark map of partition %u rebuilt from the index, %u filemarks",
			  pcl, partition_number, count);
	return 0;
}

int load_partition(const char *pcl, uint8_t *sam_stat, uint8_t error_check, uint8_t partition_number) {
	int			 rc = 0;
	char		 pcl_data[1024];
	struct stat	 data_stat;
	off_t		 data_size, indx_size, meta_size;
	int			 rebuild_map = 0;

	uint64_t exp_size;
	size_t	 io_size;
	loff_t	 nread;

	/*
	 * Resolve the cartridge location. For the file backend a cartridge is a
	 * directory of stream files, with a legacy fallback to MHVTL_HOME_PATH
	 * when home_directory/<pcl> has none. For the raw backend currentPCL is
	 * the already-opened block device, so this path probing does not apply.
	 */
	if (cart_be == &cart_backend_file) {
		snprintf(pcl_data, ARRAY_SIZE(pcl_data), "%s/data.%d", currentPCL, partition_number);
		if (stat(pcl_data, &data_stat) == -1) {
			MHVTL_DBG(2, "Couldn't find %s, trying previous default: %s/%s",
					  pcl_data, MHVTL_HOME_PATH, pcl);
			free(currentPCL);
			if (asprintf(&currentPCL, "%s/%s", MHVTL_HOME_PATH, pcl) < 0) {
				perror("Could not allocate memory");
				exit(1);
			}
		}
	}

	/* Open the partition's streams and obtain their logical lengths. */

	if (cart_be->open_partition(partition_number) == 3) {
		rc = 3;
		goto cleanup;
	}
	data_size = cart_be->used_size(CART_STREAM_DATA, partition_number);
	indx_size = cart_be->used_size(CART_STREAM_INDX, partition_number);
	meta_size = cart_be->used_size(CART_STREAM_META, partition_number);
	if (data_size < 0 || indx_size < 0 || meta_size < 0) {
		MHVTL_ERR("pcl %s: could not determine stream sizes for partition %u",
				  pcl, partition_number);
		rc = 2;
		goto cleanup;
	}

	/* Verify that the metafile size is at least reasonable. */
	exp_size = sizeof(struct meta_header);
	if ((uint32_t)meta_size < exp_size) {
		MHVTL_ERR("sizeof(struct meta_header) - "
				  "pcl %s meta stream is not the correct length, "
				  "expected at least %" PRId64 ", actual %" PRId64,
				  pcl, exp_size, (int64_t)meta_size);
		if (error_check) {
			rc = 2;
			goto cleanup;
		}
	}

	/* Read in the meta_header structure and sanity-check it. */
	nread = cart_be->pread(CART_STREAM_META, partition_number,
			       &meta[partition_number], sizeof(struct meta_header), 0);
	if (nread < 0) {
		MHVTL_ERR("Error reading pcl %s meta_header from "
				  "meta stream: %s",
				  pcl, strerror(errno));
		rc = 2;
		goto cleanup;
	} else if (nread != sizeof(struct meta_header)) {
		MHVTL_ERR("Error reading pcl %s meta header from "
				  "meta stream: unexpected read length",
				  pcl);
		rc = 2;
		goto cleanup;
	}

	/* Now recompute the correct size of the meta file. */
	exp_size += meta[partition_number].filemark_count * sizeof(*filemarks[partition_number]);
	if ((uint32_t)meta_size != exp_size) {
		MHVTL_ERR("sizeof(struct MAM) + sizeof(struct_meta_header) + sizeof(*filemarks[c_pos->partition_id]) - "
				  "pcl %s meta stream is not the correct length, "
				  "expected %" PRId64 ", actual %" PRId64,
				  pcl, exp_size, (int64_t)meta_size);
		/* Rebuilt from the index below, once its length is known */
		rebuild_map							  = 1;
		meta[partition_number].filemark_count = 0;
	}

	/* See if we have allocated enough space for the actual number of
	   filemarks on the tape.  If not, realloc now.
	*/
	if (check_filemarks_alloc(partition_number, meta[partition_number].filemark_count)) {
		if (error_check) {
			rc = 3;
			goto cleanup;
		}
	}

	/* Now read in the filemark map (immediately after the meta_header). */
	io_size = meta[partition_number].filemark_count * sizeof(*filemarks[partition_number]);
	if (io_size) {
		nread = cart_be->pread(CART_STREAM_META, partition_number,
				       filemarks[partition_number], io_size,
				       sizeof(struct meta_header));
		if (nread < 0) {
			MHVTL_ERR("Error reading pcl %s filemark map from "
					  "metafile: %s",
					  pcl, strerror(errno));
			rc = 2;
			goto cleanup;
		} else if ((size_t)nread != io_size) {
			MHVTL_ERR("Error reading pcl %s filemark map from "
					  "metafile: unexpected read length",
					  pcl);
			if (error_check) {
				rc = 2;
				goto cleanup;
			}
		}
	}

	/* Use the size of the indx file to work out where the virtual
	   B_EOD block resides.
	*/

	if ((indx_size % sizeof(struct raw_header)) != 0) {
		MHVTL_ERR("pcl %s indx stream has improper length, indicating "
				  "possible corruption",
				  pcl);
		rc = 2;
		goto cleanup;
	}
	eod_blk_number[partition_number] = indx_size / sizeof(struct raw_header);

	/* Make sure that the filemark map is consistent with the size of the
	   indx file.
	*/
	if (meta[partition_number].filemark_count &&
		filemarks[partition_number][meta[partition_number].filemark_count - 1] >= eod_blk_number[partition_number]) {
		MHVTL_ERR("pcl %s indx file has improper length as compared "
				  "to the meta file, indicating possible file corruption",
				  pcl);
		MHVTL_ERR("Filemark count: %u eod_blk_number: %u",
				  meta[partition_number].filemark_count, eod_blk_number[partition_number]);
		rebuild_map = 1;
	}

	/* Read in the last raw_header struct from the indx file and use that
	   to validate the correct size of the data file.
	*/

	if (eod_blk_number[partition_number] == 0)
		eod_data_offset[partition_number] = 0;
	else {
		MHVTL_DBG(3, "Media format sanity check - Reading block before EOD: %u",
				  eod_blk_number[partition_number] - 1);
		if (read_header(eod_blk_number[partition_number] - 1, sam_stat)) {
			rc = 3;
			goto cleanup;
		}
		eod_data_offset[partition_number] = raw_pos.data_offset +
											raw_pos.hdr.disk_blk_size;
	}

	/* The index gets the filemarks before the map does: after a crash it can
	   end in filemarks that the map does not list */
	if (eod_blk_number[partition_number] && raw_pos.hdr.blk_type == B_FILEMARK &&
		(!meta[partition_number].filemark_count ||
		 filemarks[partition_number][meta[partition_number].filemark_count - 1] !=
			 eod_blk_number[partition_number] - 1))
		rebuild_map = 1;
	if (rebuild_map && rebuild_filemark_map(pcl, partition_number)) {
		rc = 2;
		goto cleanup;
	}

	if (mam.MediumType == MEDIA_TYPE_NULL) {
		MHVTL_LOG("Loaded NULL media type"); /* Skip check */
	} else if ((uint64_t)data_size != eod_data_offset[partition_number]) {
		MHVTL_ERR("used size != eod_data_offset - "
				  "pcl %s data stream is not the correct length, "
				  "expected %" PRId64 ", actual %" PRId64,
				  pcl,
				  eod_data_offset[partition_number], (int64_t)data_size);
		if (error_check) {
			rc = 2;
			goto cleanup;
		}
	}

	/* Give a hint to the kernel that data, once written, tends not to be
	   accessed again immediately.
	*/

	cart_be->fadvise_dontneed(CART_STREAM_INDX, partition_number);
	cart_be->fadvise_dontneed(CART_STREAM_DATA, partition_number);

cleanup:
	cart_be->close_partition(partition_number);
	return rc;
}

/* Forget the filemark maps and the end of data of every partition */
static void forget_partitions(void) {
	for (int j = 0; j < MAX_PARTITIONS; ++j) {
		free(filemarks[j]);
		filemarks[j] = NULL;
	}
	memset(filemark_alloc, 0, sizeof(filemark_alloc));
	memset(eod_blk_number, 0, sizeof(eod_blk_number));
	memset(eod_data_offset, 0, sizeof(eod_data_offset));
}

/* Release the filemark maps and the cartridge path of a load that failed, which no unload follows */
static int load_tape_failed(int rc) {
	forget_partitions();
	free(currentPCL);
	currentPCL = NULL;
	return rc;
}

/*
 * Attempt to load PCL - i.e. Open datafile and read in BOT header & MAM
 *
 * Returns:
 * == 0 -> Load OK
 * == 1 -> Another tape already loaded.
 * == 2 -> format corrupt.
 * == 3 -> cartridge does not exist or cannot be opened.
 */

int load_tape(const char *pcl, uint8_t *sam_stat) {
	char		touch_file[128];
	uint8_t		error_check;
	struct stat data_stat;
	int			rc;

	snprintf(touch_file, 127, "%s/bypass_error_check", MHVTL_HOME_PATH);
	error_check = (stat(touch_file, &data_stat) == -1) ? FALSE : TRUE;

	if (error_check) {
		MHVTL_LOG("WARNING - touch file %s found - bypassing sanity checks on open", touch_file);
	}

	/* KFRDEBUG - sam_stat needs updates in lots of places here. */

	/* If some other PCL is already open, return. */
	if (cart_be->partition_loaded(c_pos->partition_id)) {
		MHVTL_DBG(1, "Drive already full, cannot open %s", pcl);
		return 1;
	}

	MHVTL_DBG(1, "Opening media: %s", pcl);

	/* Determining pcl filepaths */
	if (!((strlen(home_directory) && asprintf(&currentPCL, "%s/%s", home_directory, pcl) >= 0) || asprintf(&currentPCL, "%s/%s", MHVTL_HOME_PATH, pcl) >= 0)) {
		perror("Could not allocate memory");
		exit(1);
	}

	cart_select_backend(currentPCL);

	/* initialize global mam */
	init_mam(&mam);

	/* Open the cartridge container and load + sanity-check its MAM. */
	rc = cart_be->open_cartridge(currentPCL, 0);
	if (rc == 3)
		return load_tape_failed(3);

	/* A format newer than this release is refused whatever error_check
	 * says: its blocks may mean something else here */
	rc = cart_be->load_mam(&mam, sam_stat);
	if (rc == 2 && (error_check || mam.tape_fmt_version > TAPE_FMT_VERSION_GCM)) {
		cart_be->close_cartridge();
		return load_tape_failed(2);
	}
	if (rc != 0 && rc != 2) {
		/* Backing store unusable (MAM files gone or unreadable):
		 * bypass_error_check cannot make the load serviceable */
		cart_be->close_cartridge();
		return load_tape_failed(3);
	}

	/* Load all partitions. The per-partition state is MAX_PARTITIONS deep,
	 * so stop there however many partitions the cartridge holds.
	 */
	mam.num_partitions = cart_be->num_partitions();
	if (mam.num_partitions == 0) {
		MHVTL_ERR("pcl %s has no partitions", pcl);
		cart_be->close_cartridge();
		return load_tape_failed(2);
	}
	for (int p = 0; p < mam.num_partitions; p++) {
		c_pos->partition_id = p;
		rc = load_partition(pcl, sam_stat, error_check, p);
		if (rc) {
			cart_be->close_cartridge();
			return load_tape_failed(rc);
		}
	}

	if (change_partition(0)) {
		cart_be->close_cartridge();
		return load_tape_failed(3);
	}

	/* Initialise SAM STATUS */
	*sam_stat = SAM_STAT_GOOD;

	/* Now initialize raw_pos by reading in the first header, if any. */
	if (read_header(0, sam_stat)) {
		cart_be->close_partition(c_pos->partition_id);
		cart_be->close_cartridge();
		return load_tape_failed(3);
	}

	return 0;
}

void zero_filemark_count(void) {
	free(filemarks[c_pos->partition_id]);
	filemark_alloc[c_pos->partition_id] = 0;
	filemarks[c_pos->partition_id]		= NULL;

	meta[c_pos->partition_id].filemark_count = 0;
	rewrite_meta_file();
}

int format_partition(uint8_t *sam_stat) {
	if (!tape_takes_writes(sam_stat))
		return -1;

	if (check_for_overwrite(sam_stat))
		return -1;

	/* Away from BOP the filemarks before the current position survive;
	 * check_for_overwrite() has already dropped the rest.
	 */
	if (c_pos->blk_number == 0)
		zero_filemark_count();

	return mkEODHeader(c_pos->blk_number, raw_pos.data_offset);
}

int format_tape(uint8_t partitions, uint8_t *sam_stat) {
	int n = cart_be->num_partitions();

	if (!tape_takes_writes(sam_stat))
		return -1;
	mam.num_partitions = partitions;

	/* Erase all existing partitions */
	for (int partition_number = 0; partition_number < n; partition_number++) {
		MHVTL_DBG(1, "Erasing partition %d", partition_number);
		change_partition(partition_number);
		erase_partition(sam_stat);
	}

	/* Create <mam.num_partitions> partitions */
	if (mam.num_partitions > MAX_PARTITIONS) {
		MHVTL_ERR("num_partitions %d exceeds %d - clamping",
				  mam.num_partitions, MAX_PARTITIONS);
		mam.num_partitions = MAX_PARTITIONS;
	}
	for (int j = 0; j < mam.num_partitions; ++j) {
		cart_be->create_partition(j);
	}

	change_partition(0);

	return 0;
}

/*
 * Undo a partly written write_filemarks(): back to the index, the filemark
 * map and EOD as they were before the call, and report MEDIUM ERROR.  Best
 * effort: a failure here is logged and the caller still returns -1.  The
 * meta file is rewritten first so that a crash before the index truncate
 * leaves meta pointing only at blocks that exist.
 */
static void rollback_filemarks(uint32_t blk_number, uint32_t filemark_count,
							   uint64_t data_offset, uint8_t *sam_stat) {
	sam_medium_error(E_WRITE_ERROR, sam_stat);

	meta[c_pos->partition_id].filemark_count = filemark_count;
	if (rewrite_meta_file())
		MHVTL_ERR("Error rewriting meta file during filemark rollback");

	if (cart_be->truncate(CART_STREAM_INDX, c_pos->partition_id, (off_t)blk_number * sizeof(raw_pos)) < 0)
		MHVTL_ERR("Error truncating indx: %s", strerror(errno));

	mkEODHeader(blk_number, data_offset);
}

/* Flush all streams of the current partition. A failure stops writes. */
static int sync_current_partition(void) {
	static const char *const name[] = {
		[CART_STREAM_DATA] = "data",
		[CART_STREAM_INDX] = "index",
		[CART_STREAM_META] = "meta",
	};

	for (unsigned int s = 0; s < ARRAY_SIZE(name); s++) {
		if (cart_be->sync(s, c_pos->partition_id)) {
			flush_failure(name[s]);
			return -1;
		}
	}
	return 0;
}

/*
 * Returns:
 * == 0, success
 * != 0, failure
 */

int write_filemarks(uint32_t count, uint8_t *sam_stat) {
	uint32_t blk_number, start_blk, start_fm_count;
	uint32_t partition_id;
	uint64_t data_offset;
	ssize_t	 nwrite;

	if (!tape_takes_writes(sam_stat))
		return -1;

	/* Applications assume that writing a filemark (even writing zero
	   filemarks) will force-flush any data buffered in the drive to media
	   so that after the write-filemarks call returns there is no
	   possibility that any data previously written could be lost due
	   to a power hit.  Provide a similar guarantee here.
	*/

	if (count == 0) {
		MHVTL_DBG(2, "Flushing data - 0 filemarks written");
		if (sync_current_partition()) {
			sam_medium_error(E_WRITE_ERROR, sam_stat);
			return -1;
		}

		return 0;
	}

	if (check_for_overwrite(sam_stat))
		return -1;

	/* Preserve existing raw_pos data we need, then clear raw_pos and
	   fill it in with new data.
	*/

	blk_number	 = c_pos->blk_number;
	partition_id = c_pos->partition_id;
	data_offset	 = raw_pos.data_offset;
	start_blk	 = blk_number;
	start_fm_count = meta[partition_id].filemark_count;

	memset(&raw_pos, 0, sizeof(raw_pos));

	raw_pos.data_offset = data_offset;

	c_pos->blk_type		 = B_FILEMARK; /* Header type */
	c_pos->blk_flags	 = 0;
	c_pos->blk_number	 = blk_number;
	c_pos->blk_size		 = 0;
	c_pos->disk_blk_size = 0;
	c_pos->partition_id	 = partition_id;

	/* Now write out one header per filemark. */

	for (; count > 0; count--, blk_number++) {
		c_pos->blk_number = blk_number;

		MHVTL_DBG(3, "Writing filemark: partition/block %u/%u", partition_id, blk_number);

		nwrite = cart_be->pwrite(CART_STREAM_INDX, c_pos->partition_id, &raw_pos, sizeof(raw_pos),
						blk_number * sizeof(raw_pos));
		if (nwrite != sizeof(raw_pos)) {
			MHVTL_ERR("Index file write failure,"
					  " pos: %" PRId64 ": %s",
					  (uint64_t)blk_number * sizeof(raw_pos),
					  strerror(errno));
			rollback_filemarks(start_blk, start_fm_count, data_offset, sam_stat);
			return -1;
		}
		if (add_filemark_locked(blk_number)) {
			rollback_filemarks(start_blk, start_fm_count, data_offset, sam_stat);
			return -1;
		}
	}

	/* One rewrite of the meta file covers every filemark just added. */
	if (rewrite_meta_file()) {
		rollback_filemarks(start_blk, start_fm_count, data_offset, sam_stat);
		return -1;
	}

	/* Provide the force-flush guarantee. */

	if (sync_current_partition()) {
		rollback_filemarks(start_blk, start_fm_count, data_offset, sam_stat);
		return -1;
	}

	return mkEODHeader(blk_number, data_offset);
}

/*
 * Could the cartridge hold key-in-header blocks that survive this write?
 * Raising it to format 7 would make them unreadable, so the first AES-GCM
 * block needs a cartridge with none: blocks before blk_number in this
 * partition are scanned once; other partitions holding data count as yes.
 */
static int keeps_key_in_header_blocks(uint32_t blk_number) {
	struct raw_header rec[128];

	for (uint32_t p = 0; p < mam.num_partitions && p < MAX_PARTITIONS; p++)
		if (p != c_pos->partition_id && eod_blk_number[p]) {
			MHVTL_ERR("Partition %u holds data written without AES-GCM", p);
			return 1;
		}

	for (uint64_t n = 0; n < blk_number; n += ARRAY_SIZE(rec)) {
		uint32_t count = min(blk_number - n, (uint64_t)ARRAY_SIZE(rec));
		ssize_t	 len   = (ssize_t)count * sizeof(rec[0]);

		if (cart_be->pread(CART_STREAM_INDX, c_pos->partition_id, rec, len,
						   (off_t)n * sizeof(rec[0])) != len)
			return 1;
		for (uint32_t i = 0; i < count; i++)
			if ((rec[i].hdr.blk_flags & BLKHDR_FLG_ENCRYPTED) &&
				!(rec[i].hdr.blk_flags & BLKHDR_FLG_GCM)) {
				MHVTL_ERR("Block %" PRIu64 " holds its key in the header", n + i);
				return 1;
			}
	}
	return 0;
}

/*
 * Keep the flush of a filemark short: when a block completes a window,
 * start writing out the data before the block and wait for the data before
 * the window. About two windows stay unwritten at most.
 */
#define WRITEBACK_WINDOW (8 * 1024 * 1024)

static int pace_writeback(uint64_t off, uint32_t len) {
	uint64_t window = off / WRITEBACK_WINDOW;

	if (!cart_be->writeback || (off + len) / WRITEBACK_WINDOW == window)
		return 0;
	if (cart_be->writeback(CART_STREAM_DATA, c_pos->partition_id, off, 0) ||
		cart_be->writeback(CART_STREAM_DATA, c_pos->partition_id,
						   window * WRITEBACK_WINDOW, 1)) {
		flush_failure("data");
		return -1;
	}
	return 0;
}

const uint8_t *(*gcm_seal_hook)(const struct encryption *key,
								struct blk_header *h,
								const uint8_t *data, uint8_t *sam_stat);
int (*gcm_open_hook)(const struct blk_header *h, uint8_t *data,
					 uint8_t *sam_stat);

int write_tape_block(const uint8_t *buffer, uint32_t blk_size,
					 uint32_t comp_size, const struct encryption *encryptp,
					 uint8_t comp_type, uint8_t null_media_type, uint32_t crc, uint8_t *sam_stat) {
	uint32_t blk_number, disk_blk_size, partition_id;
	uint32_t max_blk_number;
	uint64_t data_offset;
	ssize_t	 nwrite;

	/* Medium format limits to unsigned 32bit blks */
	max_blk_number = 0xfffffff0;

	if (!tape_takes_writes(sam_stat))
		return -1;

	if (check_for_overwrite(sam_stat))
		return -1;

	/* Preserve existing raw_pos data we need, then clear out raw_pos and
	   fill it in with new data.
	*/

	blk_number	 = c_pos->blk_number;
	partition_id = c_pos->partition_id;
	data_offset	 = raw_pos.data_offset;

	if (blk_number > max_blk_number) {
		MHVTL_ERR("Too many tape blocks - 32bit overflow");
		return -1;
	}

	memset(&raw_pos, 0, sizeof(raw_pos));

	raw_pos.data_offset = data_offset;

	c_pos->blk_type		= B_DATA; /* Header type */
	c_pos->blk_flags	= 0;
	c_pos->blk_number	= blk_number;
	c_pos->partition_id = partition_id;
	c_pos->blk_size		= blk_size; /* Size of uncompressed data */

	c_pos->uncomp_crc = crc;
	c_pos->blk_flags |= BLKHDR_FLG_CRC; /* Logical Block Protection */

	if (!encryptp)	/* nor in the log: it identifies the plain text */
		MHVTL_DBG(2, "CRC is 0x%08x", crc);

	if (comp_size) {
		if (comp_type == LZO)
			c_pos->blk_flags |= BLKHDR_FLG_LZO_COMPRESSED;
		else if (comp_type == LZ4)
			c_pos->blk_flags |= BLKHDR_FLG_LZ4_COMPRESSED;
		else if (comp_type == ZSTD)
			c_pos->blk_flags |= BLKHDR_FLG_ZSTD_COMPRESSED;
		else
			c_pos->blk_flags |= BLKHDR_FLG_ZLIB_COMPRESSED;
		c_pos->disk_blk_size = disk_blk_size = comp_size;
	} else
		c_pos->disk_blk_size = disk_blk_size = blk_size;

	if (!null_media_type && pace_writeback(data_offset, disk_blk_size)) {
		sam_medium_error(E_WRITE_ERROR, sam_stat);
		mkEODHeader(blk_number, data_offset);
		return -1;
	}

	if (encryptp != NULL && gcm_seal_hook) {
		if (mam.tape_fmt_version < TAPE_FMT_VERSION_GCM &&
			keeps_key_in_header_blocks(blk_number)) {
			MHVTL_ERR("AES-GCM refused: the cartridge holds simulated-encryption "
					  "blocks. Rewrite it from the beginning, or use a drive "
					  "with 'Encryption: simulated'");
			sam_data_protect(E_WRITE_PROTECT, sam_stat);
			mkEODHeader(blk_number, data_offset);
			return -1;
		}

		/* A CRC of the plain text would tell which blocks are equal and
		 * confirm a guessed block; the tag covers the data instead, and
		 * the read path recomputes the LBP CRC after decryption */
		c_pos->blk_flags &= ~BLKHDR_FLG_CRC;
		c_pos->uncomp_crc = 0;
		c_pos->blk_flags |= BLKHDR_FLG_ENCRYPTED | BLKHDR_FLG_GCM;
		c_pos->blk_encryption_info.ukad_length = encryptp->ukad_length;
		memcpy(c_pos->blk_encryption_info.ukad, encryptp->ukad, encryptp->ukad_length);
		c_pos->blk_encryption_info.akad_length = encryptp->akad_length;
		memcpy(c_pos->blk_encryption_info.akad, encryptp->akad, encryptp->akad_length);
		c_pos->blk_encryption_info.key_length = encryptp->key_length;

		/* Fills in the key field */
		buffer = gcm_seal_hook(encryptp, c_pos, buffer, sam_stat);
		if (!buffer) {
			mkEODHeader(blk_number, data_offset);
			return -1;
		}
	} else if (encryptp != NULL) {
		unsigned int i;

		/* Key-in-header blocks next to GCM ones would let whoever reads
		 * the key here decrypt the rest */
		if (mam.tape_fmt_version >= TAPE_FMT_VERSION_GCM) {
			MHVTL_ERR("Simulated encryption refused on a cartridge holding AES-GCM data");
			sam_data_protect(E_WRITE_PROTECT, sam_stat);
			mkEODHeader(blk_number, data_offset);
			return -1;
		}

		c_pos->blk_flags |= BLKHDR_FLG_ENCRYPTED;
		c_pos->blk_encryption_info.ukad_length = encryptp->ukad_length;
		for (i = 0; i < encryptp->ukad_length; ++i)
			c_pos->blk_encryption_info.ukad[i] = encryptp->ukad[i];

		c_pos->blk_encryption_info.akad_length = encryptp->akad_length;
		for (i = 0; i < encryptp->akad_length; ++i)
			c_pos->blk_encryption_info.akad[i] = encryptp->akad[i];

		c_pos->blk_encryption_info.key_length = encryptp->key_length;
		for (i = 0; i < encryptp->key_length; ++i)
			c_pos->blk_encryption_info.key[i] = encryptp->key[i];
	}

	/* Now write out both the data and the header. */
	if (null_media_type) {
		nwrite = disk_blk_size;
	} else
		nwrite = cart_be->pwrite(CART_STREAM_DATA, c_pos->partition_id, buffer, disk_blk_size, data_offset);
	if (nwrite != disk_blk_size) {
		sam_medium_error(E_WRITE_ERROR, sam_stat);

		MHVTL_ERR("Data file write failure, pos: %" PRId64 ": %s",
				  data_offset, strerror(errno));

		/* Truncate last partital write */
		MHVTL_DBG(1, "Truncating data file size: %" PRId64, data_offset);
		if (cart_be->truncate(CART_STREAM_DATA, c_pos->partition_id, data_offset) < 0) {
			MHVTL_ERR("Error truncating data: %s", strerror(errno));
		}

		mkEODHeader(blk_number, data_offset);
		return -1;
	}

	MHVTL_DBG(3, "writing partition/header %d/%u at offset %lu, type: %s, size: %u",
			  c_pos->partition_id,
			  c_pos->blk_number,
			  (unsigned long)raw_pos.data_offset,
			  mhvtl_block_type_desc(c_pos->blk_type),
			  c_pos->blk_size);

	nwrite = cart_be->pwrite(CART_STREAM_INDX, c_pos->partition_id, &raw_pos, sizeof(raw_pos),
					blk_number * sizeof(raw_pos));
	if (nwrite != sizeof(raw_pos)) {
		/* Back to the index as it was before this write. */
		off_t indxsz = (off_t)blk_number * sizeof(raw_pos);

		sam_medium_error(E_WRITE_ERROR, sam_stat);

		MHVTL_ERR("Index file write failure, pos: %" PRId64 ": %s",
				  (uint64_t)blk_number * sizeof(raw_pos),
				  strerror(errno));

		MHVTL_DBG(1, "Truncating index file size to: %" PRId64, (int64_t)indxsz);
		if (cart_be->truncate(CART_STREAM_INDX, c_pos->partition_id, indxsz) < 0) {
			MHVTL_ERR("Error truncating indx: %s", strerror(errno));
		}

		if (!null_media_type) {
			MHVTL_DBG(1, "Truncating data file size: %" PRId64,
					  data_offset);
			if (cart_be->truncate(CART_STREAM_DATA, c_pos->partition_id, data_offset) < 0) {
				MHVTL_ERR("Error truncating data: %s",
						  strerror(errno));
			}
		}

		mkEODHeader(blk_number, data_offset);
		return -1;
	}

	MHVTL_DBG(3, "Successfully wrote block: %u", blk_number);

	return mkEODHeader(blk_number + 1, data_offset + disk_blk_size);
}

void unload_tape(uint8_t *sam_stat) {
	for (int j = 0; j < mam.num_partitions; ++j) {
		MHVTL_DBG(3, "Unloading tape : partition %d", j);
		change_partition(j);
		/* After a failed flush nothing more is written */
		if (!flush_failed)
			rewrite_meta_file();
		cart_be->close_partition(j);
	}
	forget_partitions();

	cart_be->close_cartridge();
	flush_failed = 0;

	free(currentPCL);
	currentPCL = NULL;
}

uint32_t read_tape_block(uint8_t *buf, uint32_t buf_size, uint8_t *sam_stat) {
	loff_t	 nread;
	uint32_t iosize;

	if (!tape_loaded(sam_stat))
		return -1;

	MHVTL_DBG(3, "Reading data partition/block %u/%u, size: %d",
			  c_pos->partition_id, c_pos->blk_number, buf_size);

	/* The caller should have already verified that this is a
	   B_DATA block before issuing this read, so we shouldn't have to
	   worry about B_EOD or B_FILEMARK here.
	*/

	if (c_pos->blk_type == B_EOD) {
		sam_blank_check(E_END_OF_DATA, sam_stat);
		MHVTL_ERR("End of data detected while reading");
		return -1;
	}

	iosize = c_pos->disk_blk_size;
	if (iosize > buf_size)
		iosize = buf_size;

	/* Only a whole block can be authenticated; one flagged AES-GCM but not
	 * encrypted got past the key checks and is decrypted all the same */
	if (c_pos->blk_flags & BLKHDR_FLG_GCM) {
		if (!(c_pos->blk_flags & BLKHDR_FLG_ENCRYPTED) ||
			iosize != c_pos->disk_blk_size || !gcm_open_hook) {
			MHVTL_ERR("Can't decrypt AES-GCM block %u", c_pos->blk_number);
			return -1;
		}
	} else if ((c_pos->blk_flags & BLKHDR_FLG_ENCRYPTED) &&
			   mam.tape_fmt_version >= TAPE_FMT_VERSION_GCM) {
		MHVTL_ERR("Key-in-header block %u on a cartridge holding AES-GCM data",
				  c_pos->blk_number);
		return -1;
	}

	nread = cart_be->pread(CART_STREAM_DATA, c_pos->partition_id, buf, iosize, raw_pos.data_offset);
	if (nread != iosize) {
		MHVTL_ERR("Failed to read %d bytes", iosize);
		return -1;
	}

	if ((c_pos->blk_flags & BLKHDR_FLG_GCM) && gcm_open_hook(c_pos, buf, sam_stat)) {
		MHVTL_ERR("AES-GCM block %u failed authentication", c_pos->blk_number);
		return -1;
	}

	/* Now position to the following block. */
	MHVTL_DBG(3, "Reading data succeeded, now positioning to next header");
	if (read_header(c_pos->blk_number + 1, sam_stat)) {
		MHVTL_ERR("Failed to read next partition/block header %u/%u",
				  c_pos->partition_id, c_pos->blk_number + 1);
		return -1;
	}

	return nread;
}

uint64_t current_tape_offset(void) {
	if (cart_be->partition_loaded(c_pos->partition_id))
		return raw_pos.data_offset;

	return 0;
}

/*
 * Bytes written in 'partition' - the data offset of its end of data.
 *
 * Unlike current_tape_offset() this works for any partition, not just the one
 * the drive is positioned in, so capacity reporting can describe the whole
 * medium.
 */
uint64_t partition_data_offset(int partition) {
	if ((partition < 0) || (partition >= MAX_PARTITIONS))
		return 0;

	return eod_data_offset[partition];
}

uint64_t current_tape_block(void) {
	if (cart_be->partition_loaded(c_pos->partition_id))
		return (uint64_t)c_pos->blk_number;
	return 0;
}

uint64_t last_block(uint8_t partition_number) {
	return eod_blk_number[partition_number];
}

/*
 * Resolve a LOCATE logical file identifier to a block number. SSC counts the
 * identifier as the number of filemarks before the target position: file 0 is
 * BOP (block 0), file n (1..filemark_count) is the block right after the
 * (n-1)th filemark, and anything larger is past the last file. For a target
 * past the end we return a block past EOD so position_to_block() raises
 * BLANK CHECK / END-OF-DATA, the same as a logical object id past EOD. The
 * caller validates partition_number before we index the per-partition tables.
 */
uint64_t block_from_filemark(uint8_t partition_number, uint64_t filemark) {
	if (filemark == 0)
		return 0;
	if (filemarks[partition_number] == NULL ||
		filemark > meta[partition_number].filemark_count)
		return (uint64_t)eod_blk_number[partition_number] + 1;
	return (uint64_t)filemarks[partition_number][filemark - 1] + 1;
}

/* Return number of filemarks up to 'block' : -1 for all */
uint64_t count_filemarks(int64_t block) {
	uint64_t count;

	MHVTL_DBG(3, "counting filemarks till partition/block %d/%ld (total = %d)",
			  c_pos->partition_id, (unsigned long)block, meta[c_pos->partition_id].filemark_count);

	if (block == -1)
		return (uint64_t)meta[c_pos->partition_id].filemark_count;

	for (count = 0; count < meta[c_pos->partition_id].filemark_count; count++) {
		if (filemarks[c_pos->partition_id][count] >= block)
			return count;
	}
	return (uint64_t)meta[c_pos->partition_id].filemark_count;
}

static void enc_key_to_string(char *dst, size_t dst_size, const uint8_t *key, size_t len) {
	size_t i;

	if (!dst_size)
		return;
	if (len > ENCR_KEY_MAX_LEN) /* length comes from disk, may be corrupt */
		len = ENCR_KEY_MAX_LEN;

	dst[0] = '\0';
	for (i = 0; i < len && i < (dst_size - 1) / 2; i++)
		snprintf(&dst[i * 2], dst_size - (i * 2), "%02x", key[i]);
}

void print_raw_header(void) {
	char  enc[ENCR_KEY_MAX_LEN * 2 + 1];
	char *f = NULL;

	f = malloc(256);
	if (!f) {
		printf("Unable to malloc 256 bytes of memory to produce dump_tape report");
		MHVTL_ERR("Unable to malloc 256 bytes of memory to produce dump_tape report");
		return;
	}

	sprintf(f, "%s", "Hdr:");

	switch (c_pos->blk_type) {
	case B_DATA:
		if (c_pos->blk_flags & BLKHDR_FLG_GCM) {
			strncat(f, "AES-GCM/", 9);
		} else if (c_pos->blk_flags & BLKHDR_FLG_ENCRYPTED) {
			strncat(f, "Encrypt/", 9);
		}
		if (c_pos->blk_flags & BLKHDR_FLG_ZLIB_COMPRESSED) {
			strncat(f, "zlibCompressed", 15);
		} else if (c_pos->blk_flags & BLKHDR_FLG_LZO_COMPRESSED) {
			strncat(f, "lzoCompressed", 14);
		} else if (c_pos->blk_flags & BLKHDR_FLG_LZ4_COMPRESSED) {
			strncat(f, "lz4Compressed", 14);
		} else if (c_pos->blk_flags & BLKHDR_FLG_ZSTD_COMPRESSED) {
			strncat(f, "zstdCompressed", 15);
		} else {
			strncat(f, "non-compressed", 15);
		}

		if (c_pos->blk_flags & BLKHDR_FLG_CRC) {
			strncat(f, " with crc", 10);
		} else {
			strncat(f, " no crc", 10);
		}
		break;
	case B_FILEMARK:
		strncat(f, "Filemark", 9);
		break;
	case B_EOD:
		strncat(f, "End of Data", 12);
		break;
	case B_NOOP:
		strncat(f, "No Operation", 13);
		break;
	default:
		strncat(f, "Unknown type", 13);
		break;
	}
	printf("%-35s (0x%02x/0x%02x), sz: %6d/%-6d, Blk No.: %7u, data_offset: %10" PRId64 ", CRC: %08x\n",
		   f,
		   c_pos->blk_type,
		   c_pos->blk_flags,
		   c_pos->disk_blk_size,
		   c_pos->blk_size,
		   c_pos->blk_number,
		   raw_pos.data_offset,
		   c_pos->uncomp_crc);
	if ((c_pos->blk_type == B_DATA) && (c_pos->blk_flags & BLKHDR_FLG_ENCRYPTED)) {

		printf("   => Encr key length %d, ukad length %d, "
			   "akad length %d\n",
			   c_pos->blk_encryption_info.key_length,
			   c_pos->blk_encryption_info.ukad_length,
			   c_pos->blk_encryption_info.akad_length);

		/* Never print the key: anyone with dump_tape output could read the data */
		if (c_pos->blk_flags & BLKHDR_FLG_GCM)
			printf("%12s : %s\n", "Key", "not stored (nonce, tag and key check value)");
		else if (c_pos->blk_encryption_info.key_length > 0)
			printf("%12s : %s\n", "Key", "(not shown)");
		if (c_pos->blk_encryption_info.ukad_length > 0) {
			enc_key_to_string(enc, sizeof(enc), c_pos->blk_encryption_info.ukad,
							  c_pos->blk_encryption_info.ukad_length);
			printf("%12s : %32s\n", "Ukad", enc);
		}
		if (c_pos->blk_encryption_info.akad_length > 0) {
			enc_key_to_string(enc, sizeof(enc), c_pos->blk_encryption_info.akad,
							  c_pos->blk_encryption_info.akad_length);
			printf("%12s : %32s\n", "Akad", enc);
		}
	}

	free(f);
}

void print_filemark_count(void) {
	printf("Total num of filemarks: %d\n", meta[c_pos->partition_id].filemark_count);
}

void print_metadata(void) {
	unsigned int a;

	for (a = 0; a < meta[c_pos->partition_id].filemark_count; a++)
		printf("Filemark: %d\n", filemarks[c_pos->partition_id][a]);
}

/*
 * Cleanup entry point
 */
void cart_deinit(void) {
	for (int j = 0; j < mam.num_partitions; j++) {
		free(filemarks[j]);
		filemarks[j] = NULL;
	}
}
