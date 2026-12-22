/*
 * mhvtl_io.c
 *
 * deduplicate code - Move Read/Write routines
 *
 * dump_tape / vtltape both use same functions
 * which are currently duplicated
 */
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/types.h>
#include <string.h>
#include <inttypes.h>
#include "be_byteshift.h"
#include "vtl_common.h"
#include "mhvtl_scsi.h"
#include "logging.h"
#include "vtllib.h"
#include "vtlcart.h"
#include "ssc.h"
#include "mhvtl_log.h"
#include "ccan/crc32c/crc32c.h"
#include <zlib.h>
#include "minilzo.h"
#include <lz4.h>
#include <zstd.h>
#include "mhvtl_compress.h"
#include "mhvtl_crypto.h"

uint32_t GenerateRSCRC(uint32_t crc, uint32_t size, const void *buf);
uint32_t BlockVerifyRSCRC(const uint8_t *blkbuf, uint32_t blklen, int32_t bigendian);
uint32_t BlockProtectRSCRC(uint8_t *blkbuf, uint32_t blklen, int32_t bigendian);

static void
mk_sense_short_block(uint32_t requested, uint32_t processed, uint8_t *sense_valid) {
	int difference = (int)requested - (int)processed;

	/* No sense, ILI bit set */
	sam_no_sense(SD_ILI, NO_ADDITIONAL_SENSE, sense_valid);

	MHVTL_DBG(2, "Short block read: Requested: %d, Read: %d,"
				 " short by %d bytes",
			  requested, processed, difference);

	/* Now fill in the datablock with number of bytes not read/written */
	put_unaligned_be32(difference, &sense[3]);
}

static int uncompress_lzo_block(uint8_t *buf, uint32_t tgtsize, uint8_t *sam_stat) {
	uint8_t *cbuf, *c2buf;
	uint32_t disk_blk_size, blk_size;
	int		 rc, z;
	loff_t	 nread = 0;
	lzo_uint uncompress_sz;

	/* The tape block is compressed.
	   Save field values we will need after the read which
	   causes the tape block to advance.
	*/
	blk_size	  = c_pos->blk_size;
	disk_blk_size = c_pos->disk_blk_size;

	/* Malloc a buffer to hold the compressed data, and read the
	   data into it.
	*/
	cbuf = (uint8_t *)malloc(disk_blk_size);
	if (!cbuf) {
		MHVTL_ERR("Out of memory: %d", __LINE__);
		sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
		return 0;
	}

	/* Can't reference c_pos after this point
	 * read_tape_block increments c_pos to next block header
	 */
	nread = read_tape_block(cbuf, disk_blk_size, sam_stat);
	if (nread != disk_blk_size) {
		MHVTL_ERR("read failed, %s", strerror(errno));
		sam_medium_error(E_UNRECOVERED_READ, sam_stat);
		free(cbuf);
		return 0;
	}

	rc			  = tgtsize;
	uncompress_sz = blk_size;

	/* If the scsi read buffer is at least as big as the size of
	   the uncompressed data then we can uncompress directly into
	   the read buffer.  If not, then we need an extra buffer to
	   uncompress into, then memcpy the subrange we need to the
	   read buffer.
	*/

	if (tgtsize >= blk_size) {
		/* block sizes match, uncompress directly into buf */
		z = lzo1x_decompress_safe(cbuf, disk_blk_size, buf, &uncompress_sz, NULL);
	} else {
		/* Initiator hasn't requested same size as data block */
		c2buf = (uint8_t *)malloc(uncompress_sz);
		if (c2buf == NULL) {
			MHVTL_ERR("Out of memory: %d", __LINE__);
			sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
			free(cbuf);
			return 0;
		}
		z = lzo1x_decompress_safe(cbuf, disk_blk_size, c2buf, &uncompress_sz, NULL);
		/* Only copy out decompressed data on success; otherwise c2buf
		 * contains uninitialized / partial data and would silently
		 * corrupt the caller's read buffer. The switch (z) below will
		 * set the appropriate sense for failure cases.
		 */
		if (z == LZO_E_OK)
			memcpy(buf, c2buf, tgtsize);
		free(c2buf);
	}

	switch (z) {
	case LZO_E_OK:
		MHVTL_DBG(2, "Read %u bytes of lzo compressed"
					 " data, have %u bytes for result",
				  (uint32_t)nread, blk_size);
		goto complete;
		break;
	case LZO_E_INPUT_NOT_CONSUMED:
		MHVTL_DBG(1, "The end of compressed block has been detected before all %d bytes", blk_size);
		break;
	case LZO_E_INPUT_OVERRUN:
		MHVTL_ERR("The decompressor requested more bytes from the compressed block");
		break;
	case LZO_E_OUTPUT_OVERRUN:
		MHVTL_ERR("The decompressor requested to write more bytes than the uncompressed block can hold");
		break;
	case LZO_E_LOOKBEHIND_OVERRUN:
		MHVTL_ERR("Look behind overrun - data is corrupted");
		break;
	case LZO_E_EOF_NOT_FOUND:
		MHVTL_ERR("No EOF code was found in the compressed block");
		break;
	case LZO_E_ERROR:
		MHVTL_ERR("Data is corrupt - generic lzo error received");
		break;
	}

	sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
	rc = 0;

complete:
	free(cbuf);

	return rc;
}

static int uncompress_zlib_block(uint8_t *buf, uint32_t tgtsize, uint8_t *sam_stat) {
	uint8_t *cbuf, *c2buf;
	loff_t	 nread = 0;
	uLongf	 uncompress_sz;
	uint32_t disk_blk_size, blk_size;
	int		 rc, z;

	/* The tape block is compressed.
	   Save field values we will need after the read which
	   causes the tape block to advance.
	*/
	blk_size	  = c_pos->blk_size;
	disk_blk_size = c_pos->disk_blk_size;

	/* Malloc a buffer to hold the compressed data, and read the
	   data into it.
	*/
	cbuf = (uint8_t *)malloc(disk_blk_size);
	if (!cbuf) {
		MHVTL_ERR("Out of memory: %d", __LINE__);
		sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
		return 0;
	}

	nread = read_tape_block(cbuf, disk_blk_size, sam_stat);
	if (nread != disk_blk_size) {
		MHVTL_ERR("read failed, %s", strerror(errno));
		sam_medium_error(E_UNRECOVERED_READ, sam_stat);
		free(cbuf);
		return 0;
	}

	rc			  = tgtsize;
	uncompress_sz = blk_size;

	/* If the scsi read buffer is at least as big as the size of
	   the uncompressed data then we can uncompress directly into
	   the read buffer.  If not, then we need an extra buffer to
	   uncompress into, then memcpy the subrange we need to the
	   read buffer.
	*/

	if (tgtsize >= blk_size) {
		/* block sizes match, uncompress directly into buf */
		z = uncompress(buf, &uncompress_sz, cbuf, disk_blk_size);
	} else {
		/* Initiator hasn't requested same size as data block */
		c2buf = (uint8_t *)malloc(uncompress_sz);
		if (c2buf == NULL) {
			MHVTL_ERR("Out of memory: %d", __LINE__);
			sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
			free(cbuf);
			return 0;
		}
		z = uncompress(c2buf, &uncompress_sz, cbuf, disk_blk_size);
		/* Only copy out decompressed data on success; otherwise c2buf
		 * contains uninitialized / partial data and would silently
		 * corrupt the caller's read buffer. The switch (z) below will
		 * set the appropriate sense for failure cases.
		 */
		if (z == Z_OK)
			memcpy(buf, c2buf, tgtsize);
		free(c2buf);
	}

	switch (z) {
	case Z_OK:
		MHVTL_DBG(2, "Read %u bytes of zlib compressed"
					 " data, have %u bytes for result",
				  (uint32_t)nread, blk_size);
		break;
	case Z_MEM_ERROR:
		MHVTL_ERR("Not enough memory to decompress");
		sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
		rc = 0;
		break;
	case Z_DATA_ERROR:
		MHVTL_ERR("Block corrupt or incomplete");
		sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
		rc = 0;
		break;
	case Z_BUF_ERROR:
		MHVTL_ERR("Not enough memory in destination buf");
		sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
		rc = 0;
		break;
	}

	free(cbuf);

	return rc;
}

static int uncompress_lz4_block(uint8_t *buf, uint32_t tgtsize, uint8_t *sam_stat) {
	uint8_t *cbuf, *c2buf;
	uint32_t disk_blk_size, blk_size;
	int		 rc, d;
	loff_t	 nread = 0;

	/* The tape block is compressed.
	   Save field values we will need after the read which
	   causes the tape block to advance.
	*/
	blk_size	  = c_pos->blk_size;
	disk_blk_size = c_pos->disk_blk_size;

	/* Malloc a buffer to hold the compressed data, and read the
	   data into it.
	*/
	cbuf = (uint8_t *)malloc(disk_blk_size);
	if (!cbuf) {
		MHVTL_ERR("Out of memory: %d", __LINE__);
		sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
		return 0;
	}

	nread = read_tape_block(cbuf, disk_blk_size, sam_stat);
	if (nread != disk_blk_size) {
		MHVTL_ERR("read failed, %s", strerror(errno));
		sam_medium_error(E_UNRECOVERED_READ, sam_stat);
		free(cbuf);
		return 0;
	}

	rc = tgtsize;

	/* If the scsi read buffer is at least as big as the size of
	   the uncompressed data then we can uncompress directly into
	   the read buffer.  If not, then we need an extra buffer to
	   uncompress into, then memcpy the subrange we need to the
	   read buffer.
	*/

	if (tgtsize >= blk_size) {
		/* block sizes match, uncompress directly into buf */
		d = mhvtl_decompress_block(LZ4, cbuf, disk_blk_size, buf, blk_size, blk_size);
	} else {
		/* Initiator hasn't requested same size as data block */
		c2buf = (uint8_t *)malloc(blk_size);
		if (c2buf == NULL) {
			MHVTL_ERR("Out of memory: %d", __LINE__);
			sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
			free(cbuf);
			return 0;
		}
		d = mhvtl_decompress_block(LZ4, cbuf, disk_blk_size, c2buf, blk_size, blk_size);
		/* Only copy out decompressed data on success; otherwise c2buf
		 * contains uninitialized / partial data and would silently
		 * corrupt the caller's read buffer.
		 */
		if (d >= 0)
			memcpy(buf, c2buf, tgtsize);
		free(c2buf);
	}

	if (d < 0) {
		MHVTL_ERR("LZ4 decompression failed for block of %u bytes", blk_size);
		sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
		rc = 0;
	} else {
		MHVTL_DBG(2, "Read %u bytes of lz4 compressed"
					 " data, have %u bytes for result",
				  (uint32_t)nread, blk_size);
	}

	free(cbuf);

	return rc;
}

static int uncompress_zstd_block(uint8_t *buf, uint32_t tgtsize, uint8_t *sam_stat) {
	uint8_t *cbuf, *c2buf;
	uint32_t disk_blk_size, blk_size;
	int		 rc, d;
	loff_t	 nread = 0;

	/* The tape block is compressed.
	   Save field values we will need after the read which
	   causes the tape block to advance.
	*/
	blk_size	  = c_pos->blk_size;
	disk_blk_size = c_pos->disk_blk_size;

	/* Malloc a buffer to hold the compressed data, and read the
	   data into it.
	*/
	cbuf = (uint8_t *)malloc(disk_blk_size);
	if (!cbuf) {
		MHVTL_ERR("Out of memory: %d", __LINE__);
		sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
		return 0;
	}

	nread = read_tape_block(cbuf, disk_blk_size, sam_stat);
	if (nread != disk_blk_size) {
		MHVTL_ERR("read failed, %s", strerror(errno));
		sam_medium_error(E_UNRECOVERED_READ, sam_stat);
		free(cbuf);
		return 0;
	}

	rc = tgtsize;

	/* If the scsi read buffer is at least as big as the size of
	   the uncompressed data then we can uncompress directly into
	   the read buffer.  If not, then we need an extra buffer to
	   uncompress into, then memcpy the subrange we need to the
	   read buffer.
	*/

	if (tgtsize >= blk_size) {
		/* block sizes match, uncompress directly into buf */
		d = mhvtl_decompress_block(ZSTD, cbuf, disk_blk_size, buf, blk_size, blk_size);
	} else {
		/* Initiator hasn't requested same size as data block */
		c2buf = (uint8_t *)malloc(blk_size);
		if (c2buf == NULL) {
			MHVTL_ERR("Out of memory: %d", __LINE__);
			sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
			free(cbuf);
			return 0;
		}
		d = mhvtl_decompress_block(ZSTD, cbuf, disk_blk_size, c2buf, blk_size, blk_size);
		/* Only copy out decompressed data on success; otherwise c2buf
		 * contains uninitialized / partial data and would silently
		 * corrupt the caller's read buffer.
		 */
		if (d >= 0)
			memcpy(buf, c2buf, tgtsize);
		free(c2buf);
	}

	if (d < 0) {
		MHVTL_ERR("ZSTD decompression failed for block of %u bytes", blk_size);
		sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
		rc = 0;
	} else {
		MHVTL_DBG(2, "Read %u bytes of zstd compressed"
					 " data, have %u bytes for result",
				  (uint32_t)nread, blk_size);
	}

	free(cbuf);

	return rc;
}

/* CRC32C */
static uint32_t mhvtl_crc32c(unsigned char const *buf, size_t size) {
	return crc32c(0, buf, size);
}

/*
 * Errors to inject, for testing how initiators handle them
 * ("vtlcmd <drive> inject ..."). Each is injected into the block which brings
 * the data read, or written, since it was armed to after_bytes bytes, and
 * then disarms itself.
 */
struct injection {
	uint64_t			 after_bytes;
	enum inject_severity severity; /* INJECT_NONE: nothing armed */
};

static struct injection inject_read;
static struct injection inject_write;
static struct injection inject_bad;

static void inject_arm(struct injection *inj, uint64_t after_bytes,
					   enum inject_severity severity) {
	inj->after_bytes = after_bytes;
	inj->severity	 = after_bytes ? severity : INJECT_NONE;
}

void inject_read_error(uint64_t after_bytes, enum inject_severity severity) {
	inject_arm(&inject_read, after_bytes, severity);
}

void inject_write_error(uint64_t after_bytes, enum inject_severity severity) {
	inject_arm(&inject_write, after_bytes, severity);
}

void inject_bad_data(uint64_t after_bytes) {
	inject_arm(&inject_bad, after_bytes, INJECT_HARD);
}

/* Count a block of blk_size bytes against inj. Return the severity of the
 * error, and disarm it, if it is due in this block; INJECT_NONE otherwise.
 */
static enum inject_severity inject_due(struct injection *inj, uint32_t blk_size) {
	enum inject_severity severity = inj->severity;

	if (severity == INJECT_NONE)
		return INJECT_NONE;
	if (inj->after_bytes <= blk_size) {
		inject_arm(inj, 0, INJECT_NONE);
		return severity;
	}
	inj->after_bytes -= blk_size;
	return INJECT_NONE;
}

/*
 * Return number of bytes read.
 *        0 on error with sense[] filled in...
 */
int readBlock(uint8_t *buf, uint32_t request_sz, int sili, int lbp_method, uint8_t *sam_stat) {
	uint32_t disk_blk_size, blk_size, blk_number;
	uint32_t rc;
	uint32_t save_sense;
	uint32_t pre_crc;
	uint32_t blk_flags;
	uint32_t post_crc;
	uint32_t lbp_crc;
	uint8_t *bounce_buffer;
	int		 lbp_sz;
	enum inject_severity read_error;

	MHVTL_DBG(3, "Request to read: %u bytes at partition/header %u/%u, SILI: %d, LBP_method: %s",
			  request_sz, c_pos->partition_id, c_pos->blk_number, sili,
			  (lbp_method == 0) ? "None" : (lbp_method == 1) ? "RS-CRC"
															 : "CRC32c");

	/* check for a zero length read
	 * This is not an error, and shouldn't change the tape position */
	if (request_sz == 0)
		return 0;

	/** Note: lbp_method will only be set if LBP_R is also set.
	 ** Logical Block Protection - account for 4 byte CRC
	 **/
	lbp_sz = (lbp_method) ? request_sz - 4 : request_sz;

	switch (c_pos->blk_type) {
	case B_DATA:
		break;
	case B_FILEMARK:
		MHVTL_DBG(1, "Expected to find DATA header, found: FILEMARK");
		position_blocks_forw(1, sam_stat);
		mk_sense_short_block(lbp_sz, 0, sam_stat);
		save_sense = get_unaligned_be32(&sense[3]);
		sam_no_sense(SD_FILEMARK, E_MARK, sam_stat);
		put_unaligned_be32(save_sense, &sense[3]);
		return 0;
		break;
	case B_EOD:
		MHVTL_DBG(1, "Expected to find DATA header, found: EOD");
		mk_sense_short_block(lbp_sz, 0, sam_stat);
		save_sense = get_unaligned_be32(&sense[3]);
		sam_blank_check(E_END_OF_DATA, sam_stat);
		put_unaligned_be32(save_sense, &sense[3]);
		return 0;
		break;
	default:
		MHVTL_ERR("Unknown blk header at offset %u"
				  " - Abort read cmd",
				  c_pos->blk_number);
		sam_medium_error(E_UNRECOVERED_READ, sam_stat);
		return 0;
		break;
	}

	/* The tape block is compressed.  Save field values we will need after
	   the read causes the tape block to advance.
	*/
	blk_size	  = c_pos->blk_size;
	blk_number	  = c_pos->blk_number;
	disk_blk_size = c_pos->disk_blk_size;
	pre_crc		  = c_pos->uncomp_crc;
	blk_flags	  = c_pos->blk_flags;

	/* The command buffer holds lu_ssc.bufsize bytes. A block that does not
	 * fit there together with the 4 bytes of protection information LBP_R
	 * appends (a 2 MiB block read with LBP_R, or a cartridge written
	 * elsewhere) cannot be returned: copying it would overrun the buffer.
	 */
	if ((uint64_t)blk_size + (lbp_method ? 4 : 0) > lu_ssc.bufsize) {
		MHVTL_ERR("Block %u: %u bytes%s do not fit the %u byte buffer",
				  blk_number, blk_size, lbp_method ? " and protection information" : "",
				  lu_ssc.bufsize);
		sam_medium_error(E_UNRECOVERED_READ, sam_stat);
		return 0;
	}

	/* An injected hard read error loses the block: the read fails and the
	 * tape is positioned after it, as after an unrecoverable read on a real
	 * drive.
	 */
	read_error = inject_due(&inject_read, blk_size);
	if (read_error == INJECT_HARD) {
		MHVTL_LOG("Injecting a read error at block %u", blk_number);
		position_blocks_forw(1, sam_stat);
		sam_medium_error(E_UNRECOVERED_READ, sam_stat);
		return 0;
	}

	/* With LBP the request includes the 4 bytes of protection information.
	 * A block that does not fit the request together with them goes through
	 * the bounce buffer, so that no more than request_sz bytes reach buf (a
	 * fixed-mode READ places the next block right after them).
	 */
	if ((uint64_t)blk_size + (lbp_method ? 4 : 0) > request_sz) {
		/* Add a fudge of 4 bytes in case LBP is calculated */
		bounce_buffer = malloc(blk_size + 4);
		if (!bounce_buffer) {
			MHVTL_ERR("Unable to allocate %d bytes for bounce buffer",
					  blk_size);
			sam_medium_error(E_UNRECOVERED_READ, sam_stat);
			return 0;
		}
	} else {
		bounce_buffer = buf;
	}

	if (blk_flags & BLKHDR_FLG_LZO_COMPRESSED)
		rc = uncompress_lzo_block(bounce_buffer, blk_size, sam_stat);
	else if (blk_flags & BLKHDR_FLG_ZLIB_COMPRESSED)
		rc = uncompress_zlib_block(bounce_buffer, blk_size, sam_stat);
	else if (blk_flags & BLKHDR_FLG_LZ4_COMPRESSED)
		rc = uncompress_lz4_block(bounce_buffer, blk_size, sam_stat);
	else if (blk_flags & BLKHDR_FLG_ZSTD_COMPRESSED)
		rc = uncompress_zstd_block(bounce_buffer, blk_size, sam_stat);
	else {
		/* If the tape block is uncompressed, we can read the number of bytes
		   we need directly into the scsi read buffer and we are done.
		*/
		if (read_tape_block(bounce_buffer, blk_size, sam_stat) != blk_size) {
			MHVTL_ERR("read failed, %s", strerror(errno));
			sam_medium_error(E_UNRECOVERED_READ, sam_stat);
			goto free_bounce_buf;
		}
		rc = blk_size;
	}

	/* At this point, rc should now contain the actual uncompressed size of the block just read */

	if (blk_flags & BLKHDR_FLG_CRC) {
		post_crc = mhvtl_crc32c(bounce_buffer, rc);

		if (pre_crc != post_crc) {
			MHVTL_ERR("Recorded CRC: 0x%08x, Calculated CRC: 0x%08x", pre_crc, post_crc);
			sam_medium_error(E_DECOMPRESSION_CRC, sam_stat);
			goto free_bounce_buf;
		}
		MHVTL_DBG(3, "Recorded CRC: 0x%08x, calculated CRC: 0x%08x", pre_crc, post_crc);
	}

	/* Injected bad data is returned without an error, after the block's own
	 * CRC check, so that only the initiator can notice it.
	 */
	if (inject_due(&inject_bad, blk_size) != INJECT_NONE) {
		static const uint8_t pattern[] = {0xde, 0xad, 0xbe, 0xef};
		uint32_t			 i;

		MHVTL_LOG("Injecting bad data into block %u", blk_number);
		for (i = 0; i < rc; i++)
			bounce_buffer[i] = pattern[i % sizeof(pattern)];
	}

	/* Update Logical Block Protection CRC */
	switch (lbp_method) {
	case 1:
		rc = BlockProtectRSCRC(bounce_buffer, rc, lbp_rscrc_be);
		if (rc == 0) {
			/* Nothing was appended, so there is no protection information to
			 * hand back and rc-relative indexing below would run off the
			 * front of the buffer.
			 */
			MHVTL_ERR("Failed to generate/append RSCRC: lbp_be: %d", lbp_rscrc_be);
			sam_hardware_error(E_LOGICAL_BLOCK_GUARD_FAILED, sam_stat);
			goto free_bounce_buf;
		}
		if (!(blk_flags & BLKHDR_FLG_GCM)) /* no plain-text CRC in the log */
			MHVTL_DBG(2, "READ block %d LBP RSCRC : 0x%02x 0x%02x 0x%02x 0x%02x", blk_number, bounce_buffer[rc - 4], bounce_buffer[rc - 3], bounce_buffer[rc - 2], bounce_buffer[rc - 1]);
		break;
	case 2:
		/* If we don't have a LBP CRC32C format, re-calculate now */
		lbp_crc = (blk_flags & BLKHDR_FLG_CRC) ? pre_crc : mhvtl_crc32c(bounce_buffer, rc);
		/* Protection information is a big-endian field on the wire */
		put_unaligned_be32(lbp_crc, &bounce_buffer[rc]);
		if (!(blk_flags & BLKHDR_FLG_GCM)) { /* as on writing: no plain-text CRC in the log */
			MHVTL_DBG(2, "Logical Block Protection - CRC32C, rc: %d, request_sz: %d, lbp_size: %d, CRC32C: 0x%8x", rc, request_sz, lbp_sz, lbp_crc);
			MHVTL_DBG(2, "READ block %d LBP CRC32C : 0x%02x 0x%02x 0x%02x 0x%02x", blk_number, bounce_buffer[rc], bounce_buffer[rc + 1], bounce_buffer[rc + 2], bounce_buffer[rc + 3]);
		}
		rc += 4; /* Account for LBP checksum */
		break;
	case 3:
		/* This should never occur - MODE 0a/f0 should not accept this value */
		MHVTL_ERR("LBP method 3 not supported : Returning E_LOGICAL_BLOCK_GUARD_FAILED");
		sam_hardware_error(E_LOGICAL_BLOCK_GUARD_FAILED, sam_stat);
		rc = 0;
		goto free_bounce_buf;
		break;
	default:
		break;
	}

	/* If bounce_buffer != buf then we're reading a large block and need to copy
	 * data back into buf
	 */
	if (bounce_buffer != buf) {
		MHVTL_DBG(1, "Bounce buffer in use: request_sz: %d", request_sz);
		memcpy(buf, bounce_buffer, request_sz);
		free(bounce_buffer);
		rc = request_sz;
	}

	lu_ssc.bytesRead_I += blk_size;
	lu_ssc.bytesRead_M += disk_blk_size;

	/*
	 * What SSC4-r01e says about incorrect length reads

	If the SILI bit is zero and an incorrect-length logical block is read,
	CHECK CONDITION status shall be returned.

	The ILI and VALID bits shall be set to one in the sense data and the
	additional sense code shall be set to NO ADDITIONAL SENSE INFORMATION.

	Upon termination, the logical position shall be after the
	incorrect-length logical block (i.e., end-of-partition side).

	If the FIXED bit is one, the INFORMATION field shall be set to the
	requested transfer length minus the actual number of logical blocks
	read, not including the incorrect-length logical block.
	If the FIXED bit is zero, the INFORMATION field shall be set to the
	requested transfer length minus the actual logical block length.
	Logical units that do not support negative values shall set the
	INFORMATION field to zero if the overlength condition exists.

		NOTE 35 - In the above case with the FIXED bit of one, only
		the position of the incorrect-length logical block may be
		determined from the sense data. The actual length of the
		incorrect logical block is not reported. Other means may
		be used to determine its actual length (e.g., read it again
		with the fixed bit set to zero).
	*/
	/*
	 * SILI (variable mode only - ssc_read_6() rejects SILI + FIXED):
	 * an underlength block returns GOOD; an overlength block still
	 * reports ILI unless the mode block descriptor BLOCK LENGTH is zero.
	 * GA32-0928-07 4.12.1 p.49 and Table 17 p.50.
	 */
	if (rc != request_sz) {
		if (!sili)
			mk_sense_short_block(request_sz, rc, sam_stat);
	} else if (lbp_sz < blk_size) {
		if (!sili || get_unaligned_be24(&modeBlockDescriptor[5]))
			mk_sense_short_block(lbp_sz, blk_size, sam_stat);
	}

	/* An injected soft read error returns the block as read, with RECOVERED
	 * ERROR, unless the read has something else to report.
	 */
	if (read_error == INJECT_SOFT && *sam_stat == SAM_STAT_GOOD) {
		MHVTL_LOG("Injecting a recovered read error at block %u", blk_number);
		sam_recovered_error(E_READ_ERROR, sam_stat);
		count_medium_error(MEDIUM_ERROR_READ_RECOVERED);
	}

	return rc;

free_bounce_buf:
	if (bounce_buffer != buf)
		free(bounce_buffer);

	return 0;
}

/*
 * AES-256-GCM (mhvtl_crypto.h)
 *
 * Nonce counter values are reserved in the cartridge MAM, durably, this many
 * at a time, before any of them is used: after a crash, or in another drive,
 * the counter resumes past every value that may have been handed out (NIST
 * SP 800-38D, 8.2.1). The fixed field of the IV is random for each
 * reservation, so a MAM put back to an older copy (a restored or cloned
 * cartridge) does not hand out the IVs of the blocks written since.
 */
#define GCM_NONCE_RESERVE (1ULL << 16)

static struct {
	struct gcm_keys keys;		 /* derived from app_key and key_salt */
	uint8_t			app_key[GCM_KEY_LEN];
	uint8_t			key_salt[CART_SALT_LEN];
	int				keys_valid;
	uint8_t			ctr_salt[CART_SALT_LEN]; /* cartridge next/limit belong to */
	uint64_t		next;					 /* next nonce counter value */
	uint64_t		limit;					 /* reserved below this */
	uint8_t			fixed[GCM_FIXED_LEN];	 /* IV fixed field of this reservation */
	uint8_t		   *buf;					 /* sealed data */
	size_t			buf_sz;
} gcm;

/* The keys of the loaded cartridge for 'key', derived once per key and salt */
static int gcm_load_keys(const struct encryption *key) {
	if (key->key_length != GCM_KEY_LEN)
		return -1;
	if (gcm.keys_valid && !memcmp(gcm.app_key, key->key, GCM_KEY_LEN) &&
		!memcmp(gcm.key_salt, mam.gcm_salt, CART_SALT_LEN))
		return 0;

	gcm.keys_valid = 0;
	if (gcm_derive_keys(key->key, mam.gcm_salt, &gcm.keys))
		return -1;
	memcpy(gcm.app_key, key->key, GCM_KEY_LEN);
	memcpy(gcm.key_salt, mam.gcm_salt, CART_SALT_LEN);
	gcm.keys_valid = 1;
	return 0;
}

/* Persist a new salt and/or nonce reservation; on failure the MAM in memory
 * goes back to what the cartridge holds */
static int gcm_commit_mam(const uint8_t *old_salt, uint64_t old_limit,
						  uint32_t old_fmt, uint8_t *sam_stat) {
	if (!rewriteMAM(sam_stat))
		return 0;
	MHVTL_ERR("Can't record the AES-GCM nonce reservation in the MAM");
	memcpy(mam.gcm_salt, old_salt, CART_SALT_LEN);
	mam.gcm_nonce_limit	 = old_limit;
	mam.tape_fmt_version = old_fmt;
	return -1;
}

static int gcm_have_salt(void) {
	static const uint8_t no_salt[CART_SALT_LEN];

	return memcmp(mam.gcm_salt, no_salt, CART_SALT_LEN) != 0;
}

static int gcm_next_counter(uint64_t *counter, uint8_t *sam_stat) {
	uint8_t				 old_salt[CART_SALT_LEN];
	uint64_t			 old_limit = mam.gcm_nonce_limit;
	uint32_t			 old_fmt   = mam.tape_fmt_version;

	memcpy(old_salt, mam.gcm_salt, CART_SALT_LEN);

	/* AES-GCM blocks but no salt: a release without AES-GCM rewrote the
	 * MAM. Those blocks are lost; a new salt is only safe where the write
	 * leaves none of them behind */
	if (!gcm_have_salt() &&
		mam.tape_fmt_version >= TAPE_FMT_VERSION_GCM &&
		(c_pos->blk_number || mam.num_partitions > 1)) {
		MHVTL_ERR("AES-GCM cartridge without its salt: "
				  "rewrite it from the beginning of the tape");
		sam_medium_error(E_MEDIUM_FMT_CORRUPT, sam_stat);
		return -1;
	}

	/* First GCM block on this cartridge: a salt on one still below format 7
	 * never had a reservation recorded, so it isn't trusted either */
	if (!gcm_have_salt() ||
		mam.tape_fmt_version < TAPE_FMT_VERSION_GCM) {
		if (gcm_random(mam.gcm_salt, CART_SALT_LEN)) {
			MHVTL_ERR("No random bytes for the cartridge salt");
			sam_hardware_error(E_INTERNAL_TARGET_FAILURE, sam_stat);
			return -1;
		}
		mam.gcm_nonce_limit = 0;
	}

	/* Another cartridge, or this one again: start past its reservation */
	if (memcmp(gcm.ctr_salt, mam.gcm_salt, CART_SALT_LEN) ||
		gcm.limit != mam.gcm_nonce_limit) {
		memcpy(gcm.ctr_salt, mam.gcm_salt, CART_SALT_LEN);
		gcm.next  = mam.gcm_nonce_limit;
		gcm.limit = gcm.next;
	}

	if (gcm.next == gcm.limit) {
		if (gcm.limit > UINT64_MAX - GCM_NONCE_RESERVE) {
			MHVTL_ERR("AES-GCM nonce counter exhausted");
			sam_data_protect(E_WRITE_PROTECT, sam_stat);
			return -1;
		}
		if (gcm_random(gcm.fixed, GCM_FIXED_LEN)) {
			MHVTL_ERR("No random bytes for the AES-GCM IV");
			sam_hardware_error(E_INTERNAL_TARGET_FAILURE, sam_stat);
			memcpy(mam.gcm_salt, old_salt, CART_SALT_LEN);
			mam.gcm_nonce_limit = old_limit;
			memset(gcm.ctr_salt, 0, CART_SALT_LEN);
			return -1;
		}
		mam.gcm_nonce_limit	 = gcm.limit + GCM_NONCE_RESERVE;
		mam.tape_fmt_version = TAPE_FMT_VERSION_GCM;
		if (gcm_commit_mam(old_salt, old_limit, old_fmt, sam_stat)) {
			memset(gcm.ctr_salt, 0, CART_SALT_LEN);
			return -1;
		}
		gcm.limit = mam.gcm_nonce_limit;
	}

	*counter = gcm.next++;
	return 0;
}

/* gcm_seal_hook: compress first, then this */
static const uint8_t *gcm_seal_block(const struct encryption *key,
									 struct blk_header *h,
									 const uint8_t *data, uint8_t *sam_stat) {
	uint64_t counter;
	size_t	 len = h->disk_blk_size;

	if (gcm.buf_sz < len) {
		uint8_t *p = realloc(gcm.buf, len);

		if (!p) {
			MHVTL_ERR("Out of memory for a %zu byte block", len);
			sam_hardware_error(E_INTERNAL_TARGET_FAILURE, sam_stat);
			return NULL;
		}
		gcm.buf	   = p;
		gcm.buf_sz = len;
	}

	if (gcm_next_counter(&counter, sam_stat))
		return NULL;
	if (gcm_load_keys(key)) {
		MHVTL_ERR("Can't derive the AES-GCM keys of this cartridge");
		sam_hardware_error(E_INTERNAL_TARGET_FAILURE, sam_stat);
		return NULL;
	}
	gcm_nonce(gcm.fixed, counter, h->blk_encryption_info.key + GCM_NONCE_OFF);
	if (gcm_seal(&gcm.keys, h, data, gcm.buf, len)) {
		MHVTL_ERR("AES-GCM encryption failed");
		sam_hardware_error(E_INTERNAL_TARGET_FAILURE, sam_stat);
		return NULL;
	}
	return gcm.buf;
}

/* gcm_open_hook; check_block_key() has accepted the application key */
static int gcm_open_block(const struct blk_header *h, uint8_t *data,
						  uint8_t *sam_stat) {
	(void)sam_stat; /* the caller reports a medium error */

	if (gcm_load_keys(&app_encryption_state))
		return -1;
	if (gcm_open(&gcm.keys, h, data, h->disk_blk_size)) {
		/* decrypted in place before the tag was checked */
		gcm_wipe(data, h->disk_blk_size);
		return -1;
	}
	return 0;
}

/* The application key is cleared: so are the copies kept here */
void gcm_forget_keys(void) {
	if (gcm.keys_valid)
		gcm_free_keys(&gcm.keys);
	gcm.keys_valid = 0;
	gcm_wipe(gcm.app_key, sizeof(gcm.app_key));
}

/*
 * Reading AES-GCM blocks needs only libcrypto, so every drive built with it
 * can; writing them only a drive set to 'Encryption: aes-gcm' ('encrypt').
 */
void gcm_init(int encrypt) {
	if (!mhvtl_crypto_available())
		return;
	gcm_open_hook = gcm_open_block;
	gcm_seal_hook = encrypt ? gcm_seal_block : NULL;
}

/*
 * Is 'key' the one the encrypted block at c_pos was written with?
 * 1 yes, 0 no, -1 the block can't be decrypted here: AES-GCM without
 * libcrypto, or a key-in-header block on a cartridge holding AES-GCM data.
 */
int block_key_matches(const struct encryption *key) {
	const struct encryption *blk = &c_pos->blk_encryption_info;

	if (c_pos->blk_flags & BLKHDR_FLG_GCM) {
		/* without the salt no key opens it (gcm_next_counter()) */
		if (!mhvtl_crypto_available() || !gcm_have_salt())
			return -1;
		return !gcm_load_keys(key) && gcm_kcv_matches(&gcm.keys, c_pos);
	}
	if (mam.tape_fmt_version >= TAPE_FMT_VERSION_GCM)
		return -1;
	return blk->key_length == key->key_length &&
		   !memcmp(blk->key, key->key, key->key_length);
}

/* block_key_matches() for READ: TRUE, or FALSE with sense set */
uint8_t check_block_key(const struct encryption *key, uint8_t *sam_stat) {
	switch (block_key_matches(key)) {
	case 1:
		return TRUE;
	case 0:
		sam_data_protect(E_INCORRECT_KEY, sam_stat);
		return FALSE;
	default:
		if (c_pos->blk_flags & BLKHDR_FLG_GCM)
			sam_data_protect(E_UNABLE_TO_DECRYPT, sam_stat);
		else
			sam_medium_error(E_UNRECOVERED_READ, sam_stat);
		return FALSE;
	}
}

static lzo_uint mhvtl_compressBound(lzo_uint src_sz) {
	return src_sz + src_sz / 16 + 67;
}

/* Determine whether or not to store the crypto info in the tape
 * blk_header.
 * We may adjust this decision for the 3592. (See ibm_3592_xx.pm)
 */
static void setup_crypto(struct scsi_cmd *cmd, struct priv_lu_ssc *lu_priv) {
	lu_priv->app_encr_info = lu_priv->ENCRYPT_MODE == 2 ? &app_encryption_state : NULL;

	if (lu_priv->pm->valid_encryption_media)
		lu_priv->pm->valid_encryption_media(cmd);
}

/** Call with
 ** LBP method, bufer and size, and CRC32C CRC which was already calculated
 **
 ** Return -1 on error or 0 on success (LBP CRC match)
 */
static int32_t verify_lbp_crc(int lbp_method, unsigned char const *buf, size_t src_sz, uint32_t crc32c) {
	uint32_t lbp_crc = 0;

	switch (lbp_method) {
	case 0: /* No method defined - skip check */
		break;
	case 1:
		MHVTL_DBG(2, "WRITE block %d LBP RSCRC : 0x%02x 0x%02x 0x%02x 0x%02x", c_pos->blk_number - 1, buf[src_sz], buf[src_sz + 1], buf[src_sz + 2], buf[src_sz + 3]);
		if (!BlockVerifyRSCRC(buf, src_sz + 4, lbp_rscrc_be)) {
			if (lbp_rscrc_be) {
				MHVTL_ERR("RSCRC mismatch: lbp_be: %d - LBP provided: 0x%08x, calculated RSCRC: 0x%08x", lbp_rscrc_be, get_unaligned_be32(&buf[src_sz]), GenerateRSCRC(0, src_sz, buf));
			} else {
				MHVTL_ERR("RSCRC mismatch: lbp_be: %d - LBP provided: 0x%08x, calculated RSCRC: 0x%08x", lbp_rscrc_be, get_unaligned_be32(&buf[src_sz]), __bswap_32(GenerateRSCRC(0, src_sz, buf)));
			}
			return -1; /* CRC mismatch */
		}
		break;
	case 2:
		MHVTL_DBG(2, "WRITE block %d LBP CRC32C : 0x%02x 0x%02x 0x%02x 0x%02x", c_pos->blk_number - 1, buf[src_sz], buf[src_sz + 1], buf[src_sz + 2], buf[src_sz + 3]);
		lbp_crc = get_unaligned_be32(&crc32c);
		if (lbp_crc != get_unaligned_be32(&buf[src_sz])) {
			MHVTL_ERR("CRC32C mismatch - LBP: 0x%08x, calculated: 0x%08x", get_unaligned_be32(&buf[src_sz]), lbp_crc);
			return -1; /* CRC mismatch */
		}
		break;
	default:
		MHVTL_ERR("Undefined LBP_method - failing check");
		return -1;
		break;
	}

	return 0;
}

static void log_crc_options(int lbp_method, unsigned char const *buf, size_t size, uint32_t crc) {
	MHVTL_ERR("Legacy CRC32C: 0x%08x", crc);

	switch (lbp_method) {
	case 1:
		MHVTL_ERR("Reed-Solomon CRC with seed 0: 0x%08x", GenerateRSCRC(0, size, buf));
		MHVTL_ERR("Inverted Reed-Solomon CRC with seed 0: 0x%08x", ~GenerateRSCRC(0, size, buf));
		MHVTL_ERR("Reed-Solomon CRC with seed 0xffffffff: 0x%08x", GenerateRSCRC(0xffffffff, size, buf));
		MHVTL_ERR("Inverted Reed-Solomon CRC with seed 0xffffffff: 0x%08x", ~GenerateRSCRC(0xffffffff, size, buf));
		break;
	case 2:
		MHVTL_ERR("CRC32C with seed 0: 0x%08x", crc32c(0, buf, size));
		MHVTL_ERR("Inverted CRC32C with seed 0: 0x%08x", ~crc32c(0, buf, size));
		MHVTL_ERR("CRC32C with seed 0xffffffff: 0x%08x", crc32c(0xffffffff, buf, size));
		MHVTL_ERR("Inverted CRC32C with seed 0xffffffff: 0x%08x", ~crc32c(0xffffffff, buf, size));
		break;
	default:
		MHVTL_ERR("No matching LBP method");
		break;
	}
}

static void log_lbp_method(int lbp_method) {
	switch (lbp_method) {
	case 1:
		MHVTL_DBG(2, "Drive supports RS-CRC Logical Block Protection, lbp_be: %d", lbp_rscrc_be);
		break;
	case 2:
		MHVTL_DBG(2, "Drive supports RS-CRC and CRC32C Logical Block Protection");
		break;
	default:
		MHVTL_DBG(2, "Drive supports Logical Block Protection (LBP) but unsupported LBP method provided: %d", lbp_method);
		break;
	}
}

/*
 * Return number of bytes written to 'file'
 *
 * Zero on error with sense buffer already filled in
 */
static int writeBlock_nocomp(struct scsi_cmd *cmd, uint32_t src_sz, uint32_t src_offset, uint8_t null_wr, int lbp_method) {
	uint8_t			   *sam_stat = &cmd->dbuf_p->sam_stat;
	uint8_t			   *src_buf	 = (uint8_t *)cmd->dbuf_p->data + src_offset;
	struct priv_lu_ssc *lu_priv;
	uint32_t			crc;
	int					rc;

	lu_priv = (struct priv_lu_ssc *)cmd->lu->lu_private;

	crc = mhvtl_crc32c((unsigned char const *)src_buf, (size_t)src_sz);
	setup_crypto(cmd, lu_priv);

	rc = write_tape_block(src_buf, src_sz, 0, lu_priv->app_encr_info, 0, null_wr, crc, sam_stat);

	if (lu_priv->pm->drive_supports_LBP && lbp_method) {
		log_lbp_method(lbp_method);
		if (verify_lbp_crc(lbp_method, src_buf, src_sz, crc) < 0) {
			MHVTL_ERR("LBP mis-compare on write : Returning E_LOGICAL_BLOCK_GUARD_FAILED");
			sam_hardware_error(E_LOGICAL_BLOCK_GUARD_FAILED, sam_stat);
			log_crc_options(lbp_method, src_buf, src_sz, crc);
			return 0;
		}
	}

	lu_priv->bytesWritten_M += src_sz;
	lu_priv->bytesWritten_I += src_sz;

	if (rc < 0)
		return 0;

	return src_sz;
}

/*
 * Return number of bytes written to 'file'
 *
 * Zero on error with sense buffer already filled in
 */
/* Reused for every compressed write - LZO1X_1_MEM_COMPRESS is fixed at
 * compile time and the daemon is single threaded.
 */
static lzo_align_t lzo_wrkmem[((LZO1X_1_MEM_COMPRESS) + (sizeof(lzo_align_t) - 1)) /
							  sizeof(lzo_align_t)];

static int writeBlock_lzo(struct scsi_cmd *cmd, uint32_t src_sz, uint32_t src_offset, uint8_t null_wr, int lbp_method) {
	lzo_uint  dest_len;
	lzo_uint  src_len = src_sz;
	lzo_bytep dest_buf;
	uint32_t  crc;

	lzo_bytep src_buf = (lzo_bytep)cmd->dbuf_p->data + src_offset;

	uint8_t *sam_stat = &cmd->dbuf_p->sam_stat;

	struct priv_lu_ssc *lu_priv;
	int					rc;
	int					z;

	lu_priv = (struct priv_lu_ssc *)cmd->lu->lu_private;

	crc = mhvtl_crc32c((unsigned char const *)src_buf, (size_t)src_sz);
	setup_crypto(cmd, lu_priv);

	dest_len = mhvtl_compressBound(src_sz);
	dest_buf = (lzo_bytep)malloc(dest_len);

	if (unlikely(!dest_buf)) {
		MHVTL_ERR("dest_buf malloc(%d) failed", (int)dest_len);
		sam_medium_error(E_WRITE_ERROR, sam_stat);
		return 0;
	}

	z = lzo1x_1_compress(src_buf, src_sz, dest_buf, &dest_len, lzo_wrkmem);
	if (unlikely(z != LZO_E_OK)) {
		MHVTL_ERR("LZO compression error");
		sam_hardware_error(E_COMPRESSION_CHECK, sam_stat);
		free(dest_buf);
		return 0;
	}

	MHVTL_DBG(2, "Compression: Orig %d, after comp: %ld", src_sz, (unsigned long)dest_len);

	rc = write_tape_block(dest_buf, src_len, dest_len, lu_priv->app_encr_info, LZO, null_wr, crc, sam_stat);

	free(dest_buf);
	lu_priv->bytesWritten_M += dest_len;
	lu_priv->bytesWritten_I += src_len;

	if (lu_priv->pm->drive_supports_LBP && lbp_method) {
		log_lbp_method(lbp_method);
		if (verify_lbp_crc(lbp_method, src_buf, src_sz, crc) < 0) {
			MHVTL_ERR("LBP mis-compare on write : Returning E_LOGICAL_BLOCK_GUARD_FAILED - but wrote block anyway...");
			sam_hardware_error(E_LOGICAL_BLOCK_GUARD_FAILED, sam_stat);
			log_crc_options(lbp_method, src_buf, src_sz, crc);
			return 0;
		}
	}

	if (rc < 0)
		return 0;

	return src_len;
}

/*
 * Return number of bytes written to 'file'
 *
 * Zero on error with sense buffer already filled in
 */
static int writeBlock_zlib(struct scsi_cmd *cmd, uint32_t src_sz, uint32_t src_offset, uint8_t null_wr, int lbp_method) {
	Bytef			   *dest_buf;
	uLong				dest_len;
	uLong				src_len	 = src_sz;
	uint8_t			   *sam_stat = &cmd->dbuf_p->sam_stat;
	uint8_t			   *src_buf	 = (uint8_t *)cmd->dbuf_p->data + src_offset;
	struct priv_lu_ssc *lu_priv;
	uint32_t			crc;
	int					rc;
	int					z;

	lu_priv = (struct priv_lu_ssc *)cmd->lu->lu_private;

	crc = mhvtl_crc32c((unsigned char const *)src_buf, (size_t)src_sz);
	setup_crypto(cmd, lu_priv);

	dest_len = compressBound(src_sz);
	dest_buf = (Bytef *)malloc(dest_len);
	if (!dest_buf) {
		MHVTL_ERR("malloc(%d) failed", (int)dest_len);
		sam_medium_error(E_WRITE_ERROR, sam_stat);
		return 0;
	}

	z = compress2(dest_buf, &dest_len, src_buf, src_sz,
				  *lu_priv->compressionFactor);
	if (z != Z_OK) {
		switch (z) {
		case Z_MEM_ERROR:
			MHVTL_ERR("Not enough memory to compress data");
			break;
		case Z_BUF_ERROR:
			MHVTL_ERR("Not enough memory in destination "
					  "buf to compress data");
			break;
		case Z_DATA_ERROR:
			MHVTL_ERR("Input data corrupt / incomplete");
			break;
		}
		sam_hardware_error(E_COMPRESSION_CHECK, sam_stat);
		return 0;
	}
	MHVTL_DBG(2, "Compression: Orig %d, after comp: %ld"
				 ", Compression factor: %d",
			  src_sz, (unsigned long)dest_len,
			  *lu_priv->compressionFactor);

	rc = write_tape_block(dest_buf, src_len, dest_len, lu_priv->app_encr_info, ZLIB, null_wr, crc, sam_stat);

	free(dest_buf);
	lu_priv->bytesWritten_M += dest_len;
	lu_priv->bytesWritten_I += src_len;

	if (lu_priv->pm->drive_supports_LBP && lbp_method) {
		log_lbp_method(lbp_method);
		if (verify_lbp_crc(lbp_method, src_buf, src_sz, crc) < 0) {
			MHVTL_ERR("LBP mis-compare on write : Returning E_LOGICAL_BLOCK_GUARD_FAILED");
			sam_hardware_error(E_LOGICAL_BLOCK_GUARD_FAILED, sam_stat);
			log_crc_options(lbp_method, src_buf, src_sz, crc);
			return 0;
		}
	}

	if (rc < 0)
		return 0;

	return src_len;
}

/*
 * Return number of bytes written to 'file'
 *
 * Zero on error with sense buffer already filled in
 */
static int writeBlock_lz4(struct scsi_cmd *cmd, uint32_t src_sz, uint32_t src_offset, uint8_t null_wr, int lbp_method) {
	uint8_t			   *dest_buf;
	uint32_t			dest_len;
	uint32_t			src_len	 = src_sz;
	uint8_t			   *sam_stat = &cmd->dbuf_p->sam_stat;
	uint8_t			   *src_buf	 = (uint8_t *)cmd->dbuf_p->data + src_offset;
	struct priv_lu_ssc *lu_priv;
	uint32_t			crc;
	int					rc;
	int					comp_len;

	lu_priv = (struct priv_lu_ssc *)cmd->lu->lu_private;

	crc = mhvtl_crc32c((unsigned char const *)src_buf, (size_t)src_sz);
	setup_crypto(cmd, lu_priv);

	dest_len = mhvtl_lz4_compress_bound(src_sz);
	dest_buf = (uint8_t *)malloc(dest_len);
	if (!dest_buf) {
		MHVTL_ERR("malloc(%d) failed", (int)dest_len);
		sam_medium_error(E_WRITE_ERROR, sam_stat);
		return 0;
	}

	comp_len = mhvtl_compress_block(LZ4, src_buf, src_sz, dest_buf, dest_len, 0);
	if (comp_len < 0) {
		MHVTL_ERR("LZ4 compression error");
		sam_hardware_error(E_COMPRESSION_CHECK, sam_stat);
		free(dest_buf);
		return 0;
	}

	if (comp_len == 0) {
		/* STORE-RAW fallback: compression did not shrink the block, so
		 * store it uncompressed (comp_type none). */
		MHVTL_DBG(2, "LZ4: block incompressible (%d bytes), storing raw", src_sz);
		rc = write_tape_block(src_buf, src_sz, 0, lu_priv->app_encr_info, 0, null_wr, crc, sam_stat);
		lu_priv->bytesWritten_M += src_sz;
	} else {
		MHVTL_DBG(2, "Compression: Orig %d, after comp: %d", src_sz, comp_len);
		rc = write_tape_block(dest_buf, src_len, (uint32_t)comp_len, lu_priv->app_encr_info, LZ4, null_wr, crc, sam_stat);
		lu_priv->bytesWritten_M += comp_len;
	}

	free(dest_buf);
	lu_priv->bytesWritten_I += src_len;

	if (lu_priv->pm->drive_supports_LBP && lbp_method) {
		log_lbp_method(lbp_method);
		if (verify_lbp_crc(lbp_method, src_buf, src_sz, crc) < 0) {
			MHVTL_ERR("LBP mis-compare on write : Returning E_LOGICAL_BLOCK_GUARD_FAILED");
			sam_hardware_error(E_LOGICAL_BLOCK_GUARD_FAILED, sam_stat);
			log_crc_options(lbp_method, src_buf, src_sz, crc);
			return 0;
		}
	}

	if (rc < 0)
		return 0;

	return src_len;
}

/*
 * Return number of bytes written to 'file'
 *
 * Zero on error with sense buffer already filled in
 */
static int writeBlock_zstd(struct scsi_cmd *cmd, uint32_t src_sz, uint32_t src_offset, uint8_t null_wr, int lbp_method) {
	uint8_t			   *dest_buf;
	uint32_t			dest_len;
	uint32_t			src_len	 = src_sz;
	uint8_t			   *sam_stat = &cmd->dbuf_p->sam_stat;
	uint8_t			   *src_buf	 = (uint8_t *)cmd->dbuf_p->data + src_offset;
	struct priv_lu_ssc *lu_priv;
	uint32_t			crc;
	int					rc;
	int					comp_len;
	int					level;

	lu_priv = (struct priv_lu_ssc *)cmd->lu->lu_private;

	crc = mhvtl_crc32c((unsigned char const *)src_buf, (size_t)src_sz);
	setup_crypto(cmd, lu_priv);

	dest_len = mhvtl_zstd_compress_bound(src_sz);
	dest_buf = (uint8_t *)malloc(dest_len);
	if (!dest_buf) {
		MHVTL_ERR("malloc(%d) failed", (int)dest_len);
		sam_medium_error(E_WRITE_ERROR, sam_stat);
		return 0;
	}

	level	 = (int)*lu_priv->compressionFactor;
	comp_len = mhvtl_compress_block(ZSTD, src_buf, src_sz, dest_buf, dest_len, level);
	if (comp_len < 0) {
		MHVTL_ERR("ZSTD compression error");
		sam_hardware_error(E_COMPRESSION_CHECK, sam_stat);
		free(dest_buf);
		return 0;
	}

	if (comp_len == 0) {
		/* STORE-RAW fallback: compression did not shrink the block, so
		 * store it uncompressed (comp_type none). */
		MHVTL_DBG(2, "ZSTD: block incompressible (%d bytes), storing raw", src_sz);
		rc = write_tape_block(src_buf, src_sz, 0, lu_priv->app_encr_info, 0, null_wr, crc, sam_stat);
		lu_priv->bytesWritten_M += src_sz;
	} else {
		MHVTL_DBG(2, "Compression: Orig %d, after comp: %d, level: %d", src_sz, comp_len, level);
		rc = write_tape_block(dest_buf, src_len, (uint32_t)comp_len, lu_priv->app_encr_info, ZSTD, null_wr, crc, sam_stat);
		lu_priv->bytesWritten_M += comp_len;
	}

	free(dest_buf);
	lu_priv->bytesWritten_I += src_len;

	if (lu_priv->pm->drive_supports_LBP && lbp_method) {
		log_lbp_method(lbp_method);
		if (verify_lbp_crc(lbp_method, src_buf, src_sz, crc) < 0) {
			MHVTL_ERR("LBP mis-compare on write : Returning E_LOGICAL_BLOCK_GUARD_FAILED");
			sam_hardware_error(E_LOGICAL_BLOCK_GUARD_FAILED, sam_stat);
			log_crc_options(lbp_method, src_buf, src_sz, crc);
			return 0;
		}
	}

	if (rc < 0)
		return 0;

	return src_len;
}

int writeBlock(struct scsi_cmd *cmd, uint32_t src_sz, uint32_t src_offset) {
	struct priv_lu_ssc *lu_priv;
	int					src_len;
	uint64_t			current_position;
	uint64_t			partition_capacity;
	uint64_t			early_warning_position;
	uint64_t			prog_early_warning_position;
	int64_t				remaining_capacity;
	uint8_t			   *sam_stat   = &cmd->dbuf_p->sam_stat;
	uint32_t			lbp_sz	   = src_sz;
	int					lbp_method = 0;
	enum inject_severity write_error;

	lu_priv = (struct priv_lu_ssc *)cmd->lu->lu_private;
	src_len = 0;

	if (lu_priv->pm->drive_supports_LBP) {
		if (lu_priv->LBP_W) {
			MHVTL_DBG(2, "Write using LBP (CRC: %s)",
					  (lu_priv->LBP_method == 0) ? "Off" : (lu_priv->LBP_method == 1) ? "RS-CRC"
													   : (lu_priv->LBP_method == 2)	  ? "CRC32C"
																					  : "Invalid");
			switch (lu_priv->LBP_method) {
			case 1:
				lbp_method = 1;
				lbp_sz	   = src_sz - 4;
				break;
			case 2:
				lbp_method = 2;
				lbp_sz	   = src_sz - 4;
				break;
			default:
				break;
			}
		}
	}

	/* Check if we hit EOT and fail before attempting to write.
	 *
	 * The limit is the capacity of the partition being written, not of the
	 * whole medium - otherwise every partition of a partitioned tape believes
	 * it can hold the entire cartridge.
	 */
	partition_capacity = medium_partition_capacity(lu_priv->pm->lu,
												   c_pos->partition_id);
	current_position   = current_tape_offset();
	if (current_position >= partition_capacity) {
		mam.remaining_capacity = 0L;
		MHVTL_DBG(1, "End of Medium - VOLUME_OVERFLOW/EOM");
		sam_no_sense(VOLUME_OVERFLOW | SD_EOM, E_EOM, sam_stat);
		/* Nothing was written: in variable-block mode INFORMATION is the
		 * transfer length in bytes (GA32-0928-07 Table 17 "Write at EOM",
		 * p.51). Left at 0 with VALID set, the initiator concludes the
		 * refused block was written.
		 * Fixed-block mode reports blocks not written, which only the
		 * caller's per-block loop knows.
		 */
		if (cmd->scb && !(cmd->scb[1] & 1))
			put_unaligned_be32(src_sz, &sense[3]);
		return src_len;
	}

	write_error = inject_due(&inject_write, lbp_sz);
	if (write_error == INJECT_HARD) {
		/* An injected hard write error writes nothing, and leaves the tape
		 * positioned before the block. As at EOM, INFORMATION in variable
		 * mode is the transfer length; the caller sets it in fixed mode.
		 */
		MHVTL_LOG("Injecting a write error at block %u", c_pos->blk_number);
		sam_medium_error(E_WRITE_ERROR, sam_stat);
		if (cmd->scb && !(cmd->scb[1] & 1))
			put_unaligned_be32(src_sz, &sense[3]);
	} else if (lu_priv->mamp->MediumType == MEDIA_TYPE_NULL) {
		/* Don't compress if null tape media */
		src_len = writeBlock_nocomp(cmd, lbp_sz, src_offset, TRUE, 0);
	} else if (*lu_priv->compressionFactor == MHVTL_NO_COMPRESSION) {
		/* No compression - use the no-compression function */
		src_len = writeBlock_nocomp(cmd, lbp_sz, src_offset, FALSE, lbp_method);
	} else {
		switch (lu_priv->compressionType) {
		case LZO:
			src_len = writeBlock_lzo(cmd, lbp_sz, src_offset, FALSE, lbp_method);
			break;
		case ZLIB:
			src_len = writeBlock_zlib(cmd, lbp_sz, src_offset, FALSE, lbp_method);
			break;
		case LZ4:
			src_len = writeBlock_lz4(cmd, lbp_sz, src_offset, FALSE, lbp_method);
			break;
		case ZSTD:
			src_len = writeBlock_zstd(cmd, lbp_sz, src_offset, FALSE, lbp_method);
			break;
		default:
			src_len = writeBlock_nocomp(cmd, lbp_sz, src_offset, FALSE, lbp_method);
			break;
		}
	}

	if (!src_len) {
		/* Set 'Read/Write error' TapeAlert flag */
		uint64_t fg = TA_HARD | TA_WRITE;
		set_TapeAlert(fg);
		/* A failed LBP check or compression is a HARDWARE ERROR, not one
		 * of the medium */
		if (*sam_stat && (sense[2] & 0x0f) == MEDIUM_ERROR)
			count_medium_error(MEDIUM_ERROR_WRITE_UNRECOVERED);
		return 0;
	}

	current_position = current_tape_offset();

	/* Early warning sits a fixed distance from the end of the partition */
	early_warning_position = (partition_capacity > (uint64_t)lu_priv->early_warning_sz)
								 ? partition_capacity - lu_priv->early_warning_sz
								 : 0;
	prog_early_warning_position =
		(early_warning_position > (uint64_t)lu_priv->prog_early_warning_sz)
			? early_warning_position - lu_priv->prog_early_warning_sz
			: 0;

	if ((lu_priv->pm->drive_supports_early_warning) &&
		(current_position >= early_warning_position)) {
		MHVTL_DBG(1, "End of Medium - Early Warning");
		/* Early warning is reported as END-OF-PARTITION/MEDIUM DETECTED with
		 * the EOM bit, not as an EOM bit on its own: an initiator reading
		 * ASC/ASCQ 00/00 is told there is nothing to report, and writes on
		 * until the medium is refused outright - too late to close out a
		 * filesystem which needs room for a final index.
		 */
		sam_no_sense(SD_EOM, E_EOM, sam_stat);
	} else if ((lu_priv->pm->drive_supports_prog_early_warning) &&
			   (current_position >= prog_early_warning_position)) {
		/* FIXME: Need to implement REW bit in Device Configuration Mode Page
		 *	  REW == Report Early Warning
		 */
		MHVTL_DBG(1, "End of Medium - Programmable Early Warning");
		sam_no_sense(SD_EOM, E_PROGRAMMABLE_EARLY_WARNING, sam_stat);
	}
	remaining_capacity = partition_capacity - current_position;
	if (remaining_capacity < 0)
		remaining_capacity = 0L;

	put_unaligned_be64(remaining_capacity, &mam.remaining_capacity);

	/* An injected soft write error leaves the block written, with RECOVERED
	 * ERROR, unless early warning has to be reported.
	 */
	if (write_error == INJECT_SOFT && *sam_stat == SAM_STAT_GOOD) {
		MHVTL_LOG("Injecting a recovered write error at block %u",
				  c_pos->blk_number - 1);
		sam_recovered_error(E_WRITE_ERROR, sam_stat);
		count_medium_error(MEDIUM_ERROR_WRITE_RECOVERED);
	}

	return src_len;
}
