/*
 * This handles any SCSI OP codes defined in the standards as 'STREAM'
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
 *
 * See comments in vtltape.c for a more complete version release...
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <sys/time.h>
#include "be_byteshift.h"
#include "mhvtl_scsi.h"
#include "mhvtl_list.h"
#include "vtl_common.h"
#include "logging.h"
#include "vtllib.h"
#include "spc.h"
#include "ssc.h"
#include "vtlcart.h"
#include "mhvtl_log.h"
#include "mode.h"

#ifdef MHVTL_DEBUG
static struct allow_overwrite_state {
	char *desc;
} allow_overwrite_desc[] = {
	{
		"Disabled",
	},
	{
		"Current Position",
	},
	{
		"Format",
	},
	{
		"Opps, Invalid field in CDB",
	},
};
#endif

#define declare_ssc_vars                                                            \
	struct lu_phy_attr *lu __attribute__((unused))		 = cmd->lu;                 \
	struct priv_lu_ssc *lu_priv __attribute__((unused))	 = lu->lu_private;          \
	struct encryption  *encr __attribute__((unused))	 = lu_priv->app_encr_info;  \
	uint8_t			   *cdb __attribute__((unused))		 = cmd->scb;                \
	struct mhvtl_ds	   *dbuf_p __attribute__((unused))	 = cmd->dbuf_p;             \
	uint8_t			   *buf __attribute__((unused))		 = (uint8_t *)dbuf_p->data; \
	uint8_t			   *sam_stat __attribute__((unused)) = &dbuf_p->sam_stat;       \
	*sam_stat											 = SAM_STAT_GOOD;

/* Clear the first alloc_len bytes of the command buffer, at most all of it.
 * alloc_len comes from a 32-bit CDB field: compare it without narrowing.
 */
void memset_ssc_buf(struct scsi_cmd *cmd, uint64_t alloc_len) {
	declare_ssc_vars;

	memset(buf, 0, (size_t)min(alloc_len, (uint64_t)lu_priv->bufsize));
}

/*
 * Update the Volume Change Reference (MAM attribute 0x0009)
 *
 * SSC has the drive change this value whenever the contents of the medium
 * change. Applications which cache index information in the MAM coherency
 * attribute (0x080c) - LTFS being the obvious one - store the VCR next to the
 * position of the last index they wrote, then compare it against the current
 * VCR when the medium is mounted again. Same value means nothing has written
 * to the medium since, so the recorded index position can be trusted and a
 * full scan of the medium skipped.
 *
 * A VCR of zero, or of all ones, means 'not available' and makes every
 * coherency record on the medium worthless.
 *
 * The value is bumped once per load, by the first command which modifies the
 * medium, and then left alone for the rest of the session. That ordering
 * matters: the coherency record is written after the data it describes, so the
 * VCR it captures has to be the one still in place at the next load.
 */
static void update_volume_change_reference(struct priv_lu_ssc *lu_priv, uint8_t *sam_stat) {
	uint32_t vcr;

	if (lu_priv->vcr_updated)
		return;

	vcr = get_unaligned_be32(&lu_priv->mamp->VolumeChangeReference) + 1;
	if (!vcr) /* zero is reserved for 'not available' */
		vcr = 1;

	put_unaligned_be32(vcr, &lu_priv->mamp->VolumeChangeReference);
	lu_priv->vcr_updated = 1;

	MHVTL_DBG(2, "Volume change reference is now %u", vcr);

	rewriteMAM(sam_stat);
}

uint8_t ssc_allow_overwrite(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	struct s_sd sd;
	uint64_t	allow_overwrite_block;
	uint8_t		allow_overwrite = cdb[2] & 0x0f;
	uint8_t		partition		= cdb[3];

	if (allow_overwrite > 2) /* Truncate bad values 3 to 15 -> '3' */
		allow_overwrite = 3;

	MHVTL_DBG(1, "ALLOW OVERWRITE (%ld) : %s **",
			  (long)dbuf_p->serialNo,
			  allow_overwrite_desc[allow_overwrite].desc);

	lu_priv->allow_overwrite = FALSE;

	switch (allow_overwrite) {
	case 0:
		break;
	case 1:				 /* current position */
		if (partition) { /* Partitions not supported at this stage */
			MHVTL_LOG("Partitions not implemented at this time");
			sd.byte0		 = SKSV | CD;
			sd.field_pointer = 3;
			sam_illegal_request(E_INVALID_FIELD_IN_CDB,
								&sd, sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
		allow_overwrite_block = get_unaligned_be64(&cdb[4]);
		MHVTL_DBG(1, "Allow overwrite block: %lld",
				  (long long)allow_overwrite_block);
		if (allow_overwrite_block == current_tape_block()) {
			lu_priv->allow_overwrite_block = allow_overwrite_block;
			lu_priv->allow_overwrite	   = TRUE;
		} else {
			/* Set allow_overwrite position to an invalid number */
			lu_priv->allow_overwrite_block = 0;
			lu_priv->allow_overwrite_block--;
			sam_illegal_request(E_SEQUENTIAL_POSITIONING_ERROR,
								NULL, sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
		break;
	case 2:
		lu_priv->allow_overwrite = 2;
		break;
	default:
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 2;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	}

	return SAM_STAT_GOOD;
}

uint8_t ssc_log_select(struct scsi_cmd *cmd) {
	declare_ssc_vars;
	uint8_t pcr = cdb[1] & 0x2; /* Parameter code reset */

	*sam_stat = spc_log_select(cmd);
	if (*sam_stat) /* spc_log_select() failed - return */
		return *sam_stat;

	if (pcr) {
		switch ((cdb[2] & 0xc0) >> 6) {
		case 3:
			lu_priv->bytesRead_I	= 0;
			lu_priv->bytesRead_M	= 0;
			lu_priv->bytesWritten_I = 0;
			lu_priv->bytesWritten_M = 0;
			memset(lu_priv->counter_errors, 0, sizeof(lu_priv->counter_errors));
			break;
		}
	}
	return SAM_STAT_GOOD;
}

/*
 * A fixed-mode READ, VERIFY or WRITE moves count blocks of the block length
 * through the command buffer at once, so the product must fit in it; with
 * LBP the block length includes the protection information, and readBlock()
 * never returns more than it. The limit is mhVTL's buffer, the same size as
 * the MAXIMUM BLOCK LENGTH LIMIT reported by READ BLOCK LIMITS (GA32-0928-07
 * §5.2.17.1, Table 78, p.113); the transports already cap a transfer at it.
 * A larger transfer is refused with INVALID FIELD IN CDB on TRANSFER LENGTH,
 * and nothing is read or written.
 */
static int transfer_fits(struct scsi_cmd *cmd, uint32_t block_bytes, int count) {
	struct priv_lu_ssc *lu_priv = (struct priv_lu_ssc *)cmd->lu->lu_private;
	struct s_sd			sd		= {.byte0 = SKSV | CD, .field_pointer = 2};

	if ((uint64_t)block_bytes * (uint32_t)count <= (uint64_t)lu_priv->bufsize)
		return 1;
	MHVTL_DBG(1, "Transfer of %d blocks of %u bytes exceeds the %d byte buffer",
			  count, block_bytes, lu_priv->bufsize);
	cmd->dbuf_p->sz = 0;
	sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, &cmd->dbuf_p->sam_stat);
	return 0;
}

/* Whether the command ends with MEDIUM ERROR, as far as it has got */
static int is_medium_error(uint8_t sam_stat) {
	return sam_stat == SAM_STAT_CHECK_CONDITION && (sense[2] & 0x0f) == MEDIUM_ERROR;
}

uint8_t complete_read_6(struct scsi_cmd *cmd, int sz, int count) {
	declare_ssc_vars;

	int lbp_method;
	int k;
	int retval = 0;
	int fixed  = cdb[1] & FIXED_BLOCK;

	/* Variable mode reads one block whatever the transfer length (GA32-0928-07
	 * §4.11, p.48); readBlock() keeps it within the buffer. Fixed mode reads
	 * count blocks one after another into it.
	 */
	if (fixed && !transfer_fits(cmd, (uint32_t)sz, count))
		return SAM_STAT_CHECK_CONDITION;

	switch (get_tape_load_status()) {
	case TAPE_LOADING:
		sam_not_ready(E_BECOMING_READY, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	case TAPE_LOADED:
		if (mam.MediumType == MEDIA_TYPE_CLEAN) {
			MHVTL_DBG(3, "Cleaning cart loaded");
			sam_not_ready(E_CLEANING_CART_INSTALLED,
						  sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
		break;
	case TAPE_UNLOADED:
		MHVTL_DBG(3, "No media loaded");
		sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	default:
		MHVTL_DBG(1, "Media format corrupt");
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	}

	for (k = 0; k < count; k++) {
		if (!lu_priv->pm->valid_encryption_blk(cmd))
			return SAM_STAT_CHECK_CONDITION;
		/* If LBP Read bit is set, pass through the LBP_method 0: off, 1 RS-CRC, 2 CRC32C */
		lbp_method = (lu_priv->LBP_R) ? lu_priv->LBP_method : 0;
		retval	   = readBlock(buf, sz, cdb[1] & SILI, lbp_method, sam_stat);
		if (!retval && is_medium_error(*sam_stat)) {
			count_medium_error(MEDIUM_ERROR_READ_UNRECOVERED);
			set_TapeAlert(TA_HARD | TA_READ);
		}
		if (!retval && fixed) {
			/* Fixed block read hack:
			 *
			 * Overwrite INFORMATION field with:
			 *
			 * SSC4r01e states:
			 * The INFORMATION field shall be set to the requested
			 * transfer length minus the actual number of logical
			 * blocks read (not including the incorrect-length
			 * logical block).

			 * NOTE 35 - In the above case with the FIXED bit of
			 * one, only the position of the incorrect-length
			 * logical block may be determined from the sense
			 * data. The actual length of the incorrect logical
			 * block is not reported. Other means may be used to
			 * determine its actual length (e.g., read it again
			 * with the fixed bit set to zero).
			 */
			MHVTL_DBG(2, "Fixed block read short by %d blocks",
					  count - k);
			put_unaligned_be32(count - k, &sense[3]);
			break;
		}
		buf += retval;
		dbuf_p->sz += retval;
	}
	if (retval > (sz * count))
		retval = sz * count;

	return *sam_stat;
}

/* VERIFY_6:
 *
 * Here is what the IBM_LTO SCSI Reference (18Aug2021) says about the op code.
 * GA32-0928-04 18 August 2021
 *
 * The following parameters apply:
 *
 * • VTE (verify to end-of-data): If the VTE bit is set to zero, then a verify to EOD is not requested.
 *  If the VTE bit is set to one, then the expected verification sequence termination condition is met
 *  when EOD is encountered. If a filemark is encountered during the sequence, processing continues.
 *  If the verify command fails, then the VALID bit and the INFORMATION field of sense data are set
 *  to zero. The VBF bit shall be set to zero. The VERIFICATION LENGTH field is ignored.
 *
 * • VLBPM (verify logical block protection method): This bit has no effect. The result is the same for either setting.
 *
 * • VBF (verify by filemarks): If the VBF bit is set to zero, then a verify of n filemarks is not requested.
 *  If the VBF bit is set to one, then the expected verification sequence termination condition is met
 *  if the number of filemarks specified by the VERIFICATION LENGTH field have been traversed. If a
 *  filemark is encountered during the sequence, processing continues. If EOD is encountered, the
 *  sense key is set to BLANK CHECK, the EOM bit is set to one if the logical position is at or
 *  after early warning, and the additional sense code is set to END-OF-DATA DETECTED. If a verify
 *  operation fails, then the verification sequence terminates and the VALID bit is set to one and
 *  the INFORMATION FIELD is set to the requested verification length minus the actual number of
 *  filemarks successfully traversed. The VTE bit shall be set to zero.
 *  NOTE 30 - Following the completion of a verify with the VBF bit set to one, the application
 *  client should issue a READ POSITION command to determine the logical object identifier associated
 *  with the current logical position.
 *
 * • IMMED (immediate) : An IMMED bit set to zero specifies the command shall not return status until
 *  the verify sequence has completed.
 *  An IMMED bit set to one specifies status shall be returned as soon as the command descriptor block
 *  has been validated. Verification sequences that complete unsuccessfully generate deferred sense data
 *  indicating the reason for termination (e.g., .an incorrect length logical block is encountered and
 *  the sense data is set to indicate an incorrect length block was encountered).
 *  NOTE 31 - In order to ensure that no errors are lost, the application client should set the IMMED
 *  bit to zero on the last VERIFY (6) command of a series of VERIFY (6) commands.
 *
 * • BYTCMP (byte compare): Byte compare is not supported by this device. The BYTCMP bit shall be set to
 *  zero to specify the verification shall be a verification of logical blocks on the medium (e.g., CRC, ECC).
 *   No data shall be transferred from the application client to the device server.
 *
 * • FIXED: If the VTE bit and the VBF bit are set to zero and the FIXED bit is set to one, then the
 *  expected verification sequence termination condition is met when the number of logical blocks
 *  specified in the VERIFICATION LENGTH field have been traversed. If the VERIFICATION LENGTH field
 *  is set to zero, then no logical objects are verified and the current logical position is not changed.
 *  This condition is not an error. If a file-mark is encountered during the sequence, processing
 *  terminates with filemark encountered as specified in the READ(6) command (see 5.2.15).
 *  If EOD is encountered, the sense key is set to BLANK CHECK, the EOM bit is set to one if the logical
 *  position is at or after early warning, and the additional sense code is set to END-OF-DATA DETECTED.
 *  If a verify operation fails, then the verification sequence terminates and the VALID bit is set to
 *  one and the INFORMATION FIELD is set to the requested verification length minus the actual number
 *  of logical blocks successfully traversed.
 *  If the VTE bit and the VBF bit are set to zero and the FIXED bit is set to zero, then the expected
 *  verification sequence termination condition is met when one logical block has been traversed.
 *  The length of the verified logical block is equal to the value specified in the VERIFICATION LENGTH field.
 *  If the VERIFICATION LENGTH field is set to zero, then no logical objects are verified and the
 *  current logical position is not changed. This condition is not considered an error. If a filemark
 *  is encountered during the sequence, pro- cessing terminates with filemark encountered as specified in the
 *  READ(6) command (see 5.2.15). If EOD is encountered, the sense key is set to BLANK CHECK, the EOM bit is
 *  set to one if the logical position is at or after early warning, and the additional sense code is set to
 *  END-OF-DATA DETECTED. If a verify oper- ation fails, then the verification sequence terminates and the
 *  VALID bit is set to one and the INFORMATION FIELD is set to the requested verification length minus
 *  the actual number of bytes successfully traversed.
 *  A FIXED bit set to zero and either the VTE bit set to one or the VBF bit set to one specifies that the
 *  block length shall not be checked.
 *  A FIXED bit set to one specifies that the length of verified logical blocks shall be equal to the the
 *  current block length reported in the mode parameters block descriptor. Refer to the READ(6) command
 *  (see 5.2.15) for a description of the FIXED bit and any error conditions that may result from incorrect usage.
 *
 * • VERIFICATION LENGTH: The VERIFICATION LENGTH field specifies the number of bytes, logical blocks,
 *  or file-marks to traverse during verification, as specified by the VBF bit and the FIXED bit.
 *  If the VTE bit is set to one, then the VERIFICATION LENGTH field is ignored.
 *  If the VERIFICATION LENGTH field is set to zero and the VTE bit is set to zero, then no logical objects
 *  are verified and the current logical position is not changed. This condition is not considered an error.
 */
uint8_t ssc_verify_6(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	int					  blocks;
	int					  sz;
	struct s_sd			  sd;
	struct verify_6_bits *cdb1 = (struct verify_6_bits *)&cdb[1];

	set_current_state(MHVTL_STATE_VERIFY);

	dbuf_p->sz = 0; /* zero data xfer between application and target */

	opcode_6_params(cmd, &blocks, &sz);
	MHVTL_DBG(1, "VERIFY 6 : %s: %d, fixed: %d, bytcmp: %d, immed: %d, vbf: %d, vlbpm: %d, vte: %d, cdb[1]: 0x%02x (%ld) **",
			  (cdb1->FIXED) ? "Num blks" : "byte count",
			  (cdb1->FIXED) ? blocks : sz,
			  cdb1->FIXED, cdb1->BYTCMP, cdb1->IMMED, cdb1->VBF, cdb1->VLBPM, cdb1->VTE, cdb[1],
			  (long)dbuf_p->serialNo);

	if (cdb1->VTE) { /* To be implemented */
		MHVTL_DBG(1, "Verify to end of data is currently not implemented");
		sd.byte0		 = SKSV | CD | BPV | 0x6;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}
	if (cdb1->VBF) {
		int count;

		count = (cdb1->FIXED) ? blocks : sz;
		MHVTL_DBG(1, "Verify %d filemarks", count);
		resp_space(count, 1, sam_stat); /* Lets try and move 'count' number of filemarks */
		return *sam_stat;
	}

	return complete_read_6(cmd, sz, blocks);
}

uint8_t ssc_read_6(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	int			count;
	int			sz;
	struct s_sd sd;

	set_current_state(MHVTL_STATE_READING);

	opcode_6_params(cmd, &count, &sz);
	MHVTL_DBG(3, "READ 6 (%ld) ** %d block%s of %d bytes ",
			  (long)dbuf_p->serialNo,
			  count, count == 1 ? "" : "s",
			  sz);

	/* If both FIXED & SILI bits set, invalid combo.. */
	if ((cdb[1] & (SILI | FIXED_BLOCK)) == (SILI | FIXED_BLOCK)) {
		MHVTL_DBG(1, "Suppress ILI and Fixed block "
					 "read not allowed by SSC3");
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}
	return complete_read_6(cmd, sz, count);
}

uint8_t ssc_write_6(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	int count;
	int sz;
	int k;
	int recovered = 0;

	set_current_state(MHVTL_STATE_WRITING);

	opcode_6_params(cmd, &count, &sz);
	MHVTL_DBG(3, "WRITE 6 : %d block%s of %d bytes (%ld) **",
			  count, count == 1 ? "" : "s",
			  sz,
			  (long)dbuf_p->serialNo);

	if (!transfer_fits(cmd, (uint32_t)sz, count))
		return SAM_STAT_CHECK_CONDITION;

	dbuf_p->sz = sz * count;

	/* Retrieve data from kernel - unless media type is 'null'. If the
	 * transfer fails, the buffer holds an earlier command's data: write
	 * nothing. No block was written, so INFORMATION is the requested
	 * transfer length in fixed and variable mode alike (GA32-0928-07
	 * 4.12.2 Table 17, pp.50-51: every "no write" row). */
	if (likely(mam.MediumType != MEDIA_TYPE_NULL) &&
		retrieve_CDB_data_all(cmd->cdev, dbuf_p) < 0) {
		put_unaligned_be32(get_unaligned_be24(&cdb[2]), &sense[3]);
		return SAM_STAT_CHECK_CONDITION;
	}

	if (!lu_priv->pm->check_restrictions(cmd))
		return SAM_STAT_CHECK_CONDITION;

	if (OK_to_write) {
		update_volume_change_reference(lu_priv, sam_stat);

		/* Each iteration must write the k'th block of the transfer, so the
		 * offset into the command buffer has to be passed down: writeBlock()
		 * always reads from cmd->dbuf_p->data, so advancing a local pointer
		 * here would leave every block a copy of the first.
		 */
		for (k = 0; k < count; k++) {
			int written = writeBlock(cmd, sz, (uint32_t)k * sz) ? 1 : 0;

			if (*sam_stat && (sense[2] & 0x0f) == RECOVERED_ERROR) {
				/* The block was written: the rest of the transfer
				 * goes on, and the command reports the error.
				 */
				recovered = 1;
			} else if (*sam_stat) {
				/* Fixed block mode: the command stops here, so
				 * INFORMATION is the transfer length minus the
				 * blocks written - including the block that
				 * reached early warning, excluding one refused
				 * at EOM (GA32-0928-07 Table 17, p.51).
				 */
				if (cdb[1] & FIXED_BLOCK) {
					MHVTL_DBG(2, "Fixed block write short by %d blocks",
							  count - k - written);
					put_unaligned_be32(count - k - written, &sense[3]);
				}
				return *sam_stat;
			}
		}
	}
	return recovered ? SAM_STAT_CHECK_CONDITION : SAM_STAT_GOOD;
}

/*
 * Check for any write restrictions - e.g. WORM, or Clean Cartridge mounted.
 * Return 1 = OK to write, zero -> Can't write.
 */
uint8_t check_restrictions(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	/* Check that there is a piece of media loaded.. */
	switch (get_tape_load_status()) {
	case TAPE_LOADING:
		sam_not_ready(E_BECOMING_READY, sam_stat);
		*lu_priv->OK_2_write = 0;
		return *lu_priv->OK_2_write;
		break;
	case TAPE_LOADED: /* Do nothing */
		break;
	case TAPE_UNLOADED:
		sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
		*lu_priv->OK_2_write = 0;
		return *lu_priv->OK_2_write;
		break;
	default:
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		*lu_priv->OK_2_write = 0;
		return *lu_priv->OK_2_write;
		break;
	}

	switch (mam.MediumType) {
	case MEDIA_TYPE_CLEAN:
		sam_not_ready(E_CLEANING_CART_INSTALLED, sam_stat);
		MHVTL_DBG(2, "Can not write - Cleaning cart");
		*lu_priv->OK_2_write = 0;
		break;
	case MEDIA_TYPE_WORM:
		/* If we are not at end of data for a write
		 * and media is defined as WORM, fail...
		 */

		/* OK to append to end of 'tape' */
		if (c_pos->blk_type == B_EOD)
			*lu_priv->OK_2_write = 1;

		if (!*lu_priv->OK_2_write) {
			MHVTL_DBG(1, "Failed attempt to overwrite WORM data");
			sam_data_protect(E_MEDIUM_OVERWRITE_ATTEMPT, sam_stat);
		}
		break;
	case MEDIA_TYPE_DATA:
		*lu_priv->OK_2_write = 1;
		break;
	case MEDIA_TYPE_NULL:
		*lu_priv->OK_2_write = 1;
		/* Special case - no need for more checks */
		return *lu_priv->OK_2_write;
		break;
	default:
		*lu_priv->OK_2_write = 0;
		sam_illegal_request(E_MEDIUM_INCOMPATIBLE, NULL, sam_stat);
	}

	/* over-ride the above IF the virtual write protect switch is on */
	if (*lu_priv->OK_2_write && lu_priv->MediaWriteProtect) {
		*lu_priv->OK_2_write = 0;
		sam_data_protect(E_WRITE_PROTECT, sam_stat);
	}

	/* over-ride the above IF running in append_only mode and this write
	 * isn't authorized.
	 * Some writes would be OK, like the first write to an empty tape or
	 * WORM media overwriting a filemark that is next to EOD
	 */
	if (*lu_priv->OK_2_write && lu_priv->append_only_mode) {
		if ((c_pos->blk_number != lu_priv->allow_overwrite_block) &&
			(c_pos->blk_type != B_EOD)) {

			uint64_t TAflag;

			*lu_priv->OK_2_write	 = 0;
			lu_priv->allow_overwrite = FALSE;
			sam_data_protect(E_MEDIUM_OVERWRITE_ATTEMPT, sam_stat);
			/* And set TapeAlert flg 09 -> WRITE PROTECT */
			TAflag = TA_WRITE_PROTECT;
			update_TapeAlert(TAflag);
		}
	}

	MHVTL_DBG(2, "returning:%s writable",
			  (*lu_priv->OK_2_write) ? "" : " not");
	return *lu_priv->OK_2_write;
}

/*
 * Returns true if blk header has correct encryption key data
 */
#define UKAD_LENGTH (encr->ukad_length)
#define AKAD_LENGTH (encr->akad_length)
#define UKAD		(encr->ukad)
#define AKAD		(encr->akad)
uint8_t valid_encryption_blk(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint8_t correct_key;

	/* The key the application loaded, even if this drive is not encrypting
	 * writes (setup_crypto() clears app_encr_info then) */
	encr = &app_encryption_state;

	/* decryption logic */
	correct_key = TRUE;

	if (c_pos->blk_flags & BLKHDR_FLG_ENCRYPTED) {
		/* compare the keys */
		if (lu_priv->DECRYPT_MODE > 1) {
			correct_key = check_block_key(encr, sam_stat);
		} else {
			sam_data_protect(E_UNABLE_TO_DECRYPT, sam_stat);
			correct_key = FALSE;
		}
	} else if (lu_priv->DECRYPT_MODE == 2 && c_pos->blk_type == B_DATA) {
		/* Only a logical block can be unencrypted data; a filemark or
		 * end of data is reported by readBlock() as on any other tape.
		 */
		sam_data_protect(E_UNENCRYPTED_DATA, sam_stat);
		correct_key = FALSE;
	}
	return correct_key;
}

uint8_t valid_encryption_media(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	if (c_pos->blk_number == 0) {
		modeBlockDescriptor[0]	 = lu_priv->pm->native_drive_density->density;
		mam.MediumDensityCode	 = modeBlockDescriptor[0];
		mam.FormattedDensityCode = modeBlockDescriptor[0];
		rewriteMAM(sam_stat);
	} else {
		if (mam.MediumDensityCode !=
			lu_priv->pm->native_drive_density->density) {
			sam_data_protect(E_WRITE_PROTECT, sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
	}

	return SAM_STAT_GOOD;
}

/*
 * mhVTL keeps no per-I_T-nexus state, so the last PREVENT ALLOW MEDIUM
 * REMOVAL from any host decides, rather than removal staying prevented until
 * every host that prevented it allows it again (GA32-0928-07 5.2.14.1,
 * p.107). A power-on reset (the daemon starting) allows removal.
 */
uint8_t ssc_allow_prevent_removal(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	MHVTL_DBG(1, "%s MEDIA REMOVAL (%ld) **",
			  (cdb[4] & 0x01) ? "PREVENT" : "ALLOW",
			  (long)dbuf_p->serialNo);

	lu_priv->prevent_removal = cdb[4] & 0x01;
	set_lp_11_pamr(lu_priv->prevent_removal);
	return *sam_stat;
}

/* Table 51 "Medium removal prevented behavior" (GA32-0928-07 p.93) */
static int removal_prevented(struct priv_lu_ssc *lu_priv, uint8_t cdb4) {
	int load = cdb4 & 0x01;
	int hold = cdb4 & 0x08;

	if (!lu_priv->prevent_removal)
		return 0;
	switch (get_tape_load_status()) {
	case TAPE_LOADED: /* Threaded */
		return hold || !load;
	case TAPE_UNLOADED: /* Mounted but not threaded, if a cartridge is present */
		return lu_priv->barcode && !hold && !load;
	default:
		return 0;
	}
}

uint8_t ssc_format_medium(struct scsi_cmd *cmd) {
	declare_ssc_vars;
	int rc;

	MHVTL_DBG(1, "FORMAT MEDIUM (%ld) **", (long)dbuf_p->serialNo);

	/* Not allowed on WORM, even blank (GA32-0928-07 5.2.3, p.82) */
	if (get_tape_load_status() == TAPE_LOADED &&
		mam.MediumType == MEDIA_TYPE_WORM) {
		MHVTL_DBG(1, "FORMAT MEDIUM refused on WORM media");
		sam_data_protect(E_MEDIUM_OVERWRITE_ATTEMPT, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	if (!lu_priv->pm->check_restrictions(cmd))
		return SAM_STAT_CHECK_CONDITION;

	if (c_pos->blk_number != 0) {
		MHVTL_DBG(2, "Failed - Not at beginning");
		sam_illegal_request(E_POSITION_PAST_BOM, NULL, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	update_volume_change_reference(lu_priv, sam_stat);

	/* 0h = format the volume to a single partition */
	/* 1h = use medium partition mode page to format the partitions */
	/* 2h = do 0h then 1h */
	switch (cmd->scb[2] & 0x0F) /* Format */
	{
	case 0x00:
		rc = format_tape(1, sam_stat);
		break;
	case 0x01: /* TODO : take MODE_MEDIUM_PARTITION into account */
		rc = format_tape(mam.num_partitions, sam_stat);
		break;
	case 0x02: /* TODO : do 0x00 then 0x01 */
		rc = format_tape(mam.num_partitions, sam_stat);
		break;
	default:
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, NULL, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}
	if (rc)
		return SAM_STAT_CHECK_CONDITION;

	/* Formatting is the only thing which changes the geometry, so record it on
	 * the medium now: the partition layout has to be readable by whichever
	 * drive loads this cartridge next, exactly as it would be on real tape.
	 */
	set_medium_partition_capacity(lu);
	rewriteMAM(sam_stat);

	return SAM_STAT_GOOD;
}

uint8_t ssc_locate(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint64_t blk_no;
	uint8_t	 partition_no = c_pos->partition_id;
	int		 change_part  = cdb[1] & 0b00000010; /* CP - Change Partition */

	set_current_state(MHVTL_STATE_LOCATE);

	MHVTL_DBG(1, "LOCATE %d (%ld) **", (cdb[0] == LOCATE_16) ? 16 : 10,
			  (long)dbuf_p->serialNo);

	/* A medium-access command on an empty drive is NOT READY. Check this
	 * before touching any cartridge state: the position, filemark and EOD
	 * tables are not valid without a loaded tape.
	 */
	switch (get_tape_load_status()) {
	case TAPE_LOADED:
		break;
	case TAPE_LOADING:
		sam_not_ready(E_BECOMING_READY, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	case TAPE_UNLOADED:
		MHVTL_DBG(3, "No media loaded");
		sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	default:
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	/* The partition to work in: from the CDB when CP is set, else current. */
	if (change_part)
		partition_no = (cdb[0] == LOCATE_16) ? cdb[3] : cdb[8];

	/* Partition numbers are zero based, so num_partitions is one past the
	 * last valid partition. Validate before using partition_no to index the
	 * filemark or EOD tables.
	 */
	if (change_part && (partition_no >= mam.num_partitions ||
						partition_no >= MAX_PARTITIONS)) {
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, NULL, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	switch (cdb[0]) {
	case LOCATE_10:
		blk_no = (uint64_t)get_unaligned_be32(&cdb[3]);
		break;
	case LOCATE_16:
		switch ((cdb[1] >> 3) & 0b00000011) { /* Destination Type */
		case 0b00:							  /* with logical object identifier */
			blk_no = get_unaligned_be64(&cdb[4]);
			/* mhvtl only supports u32 blk_numbers so blk_no will be truncated */
			break;
		case 0b01: /* with logical file identifier */
			blk_no = block_from_filemark(partition_no, get_unaligned_be64(&cdb[4]));
			break;
		case 0b11: /* finish with EOD */
			blk_no = last_block(partition_no);
			break;
		default:
			sam_illegal_request(E_INVALID_FIELD_IN_CDB, NULL, sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
		break;
	default:
		return SAM_STAT_CHECK_CONDITION;
	}

	/* If we want to seek closer to beginning of file than
	 * we currently are, rewind and seek from there
	 */
	MHVTL_DBG(2, "Current partition/blk: %u/%u, seek: %u/%u",
			  c_pos->partition_id, c_pos->blk_number, partition_no, (uint32_t)blk_no);
	if (change_partition(partition_no)) {
		MHVTL_ERR("Could not change to partition %u", partition_no);
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}
	position_to_block((uint32_t)blk_no, sam_stat);

	return *sam_stat;
}

uint8_t ssc_load_display(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	char str1[9];
	char str2[9];

	MHVTL_DBG(1, "LOAD DISPLAY (%ld) - T10000 specific **",
			  (long)dbuf_p->serialNo);

	dbuf_p->sz = cdb[4];
	if (retrieve_CDB_data_all(cmd->cdev, dbuf_p) < 0)
		return SAM_STAT_CHECK_CONDITION;
	memcpy(str1, &buf[1], 8);
	str1[8] = 0;
	memcpy(str2, &buf[9], 8);
	str2[8] = 0;

	MHVTL_DBG(3, "Raw data: %02x  "
				 "%02x %02x %02x %02x %02x %02x %02x %02x  "
				 "%02x %02x %02x %02x %02x %02x %02x %02x",
			  buf[0], buf[1], buf[2], buf[3], buf[4],
			  buf[5], buf[6], buf[7], buf[8],
			  buf[9], buf[10], buf[11], buf[12],
			  buf[13], buf[14], buf[15], buf[16]);

	switch (buf[0] >> 5) { /* Bits 5, 6 & 7 are overlay */
	case 0:
		MHVTL_DBG(1, "Display \'%s\' until next"
					 " command that initiates tape motion",
				  /* Low/High bit */ (buf[0] & 2) ? str2 : str1);
		break;
	case 1:
		MHVTL_DBG(1, "Maintain \'%s\' until the"
					 " cartridge is unloaded",
				  /* Low/High bit */ (buf[0] & 2) ? str2 : str1);
		break;
	case 2:
		MHVTL_DBG(1, "Maintain \'%s\' until the drive"
					 " is next loaded",
				  str1);
		break;
	case 3:
		MHVTL_DBG(1, "Physically access tape drive with"
					 "out changing the msg");
		break;
	case 7:
		MHVTL_DBG(1, "Display \'%s\' until the tape"
					 " drive is unloaded then \'%s\'",
				  str1, str2);
		break;
	}
	MHVTL_DBG(2, "Load display: msg1: %s msg2: %s",
			  str1, str2);

	dbuf_p->sz = 0;
	return SAM_STAT_GOOD;
}

#define REPORT_TIMESTAMP_DATA_LEN 0x0a

/* If timestamp_source == 0 : timestamp is num of uS at logical unit initialization - get_timestamp will return delta of mS between init and now
 * If timestamp_source == 2 : timestamp is set to that provided by initiator - get_timestamp will return delta + timestamp
 */

static uint64_t timestamp;		  /* Used for device clock - number uS since initialization */
static int64_t	timestamp_offset; /* Used for device clock - offset of local clock and initiator 'set timestamp' value */
static uint8_t	timestamp_source;

void set_timestamp(uint8_t source, uint64_t ts) {
	struct timeval tv;
	uint64_t	   now;

	timestamp_source = source;
	gettimeofday(&tv, NULL);
	now = 1000000 * tv.tv_sec + tv.tv_usec;
	if (source) {
		timestamp		 = ts * 1000; /* save as uSec */
		timestamp_offset = now - timestamp;
	} else {
		timestamp		 = now;
		timestamp_offset = 0;
	}
	MHVTL_DBG(1, "SET timestamp: source %u, timestamp is %lu, offset is %ld", source, timestamp, timestamp_offset);
}

static uint64_t get_timestamp() {
	struct timeval tv;
	uint64_t	   now;

	gettimeofday(&tv, NULL);
	now = 1000000 * tv.tv_sec + tv.tv_usec;

	if (timestamp_source) {
		MHVTL_DBG(1, "now: %lx, offset: %ld, ret val:  0x%lx", now, timestamp_offset, (now - timestamp_offset) / 1000);
		return (now - timestamp_offset) / 1000; /* Account for any offset between local time and initiator set time */
	} else {
		MHVTL_DBG(1, "now: %lx, timestamp: %lx, ret val: 0x%lx", now, timestamp, (now - timestamp) / 1000);
		return (now - timestamp) / 1000; /* Num of mS since init */
	}
}

static uint8_t report_timestamp(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	memset(buf, 0, REPORT_TIMESTAMP_DATA_LEN + 2);

	put_unaligned_be16(REPORT_TIMESTAMP_DATA_LEN, &buf[0]);
	buf[2] = timestamp_source; /* Timestamp origin - Timestamp initialised to zero at power-on */
	put_unaligned_be48(get_timestamp() & 0xffffffffffff, &buf[4]);

	MHVTL_DBG(1, "Returning timestamp 0x%08lx (%lu)", get_unaligned_be48(&buf[4]), get_unaligned_be48(&buf[4]));
	dbuf_p->sz = REPORT_TIMESTAMP_DATA_LEN + 2;
	*sam_stat  = SAM_STAT_GOOD;
	return SAM_STAT_GOOD;
}

static uint8_t configure_timestamp(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	struct s_sd sd;

	dbuf_p->sz = get_unaligned_be32(&cdb[6]);
	if (dbuf_p->sz == 0)
		return SAM_STAT_GOOD;
	if (dbuf_p->sz != 0x0c) {
		dbuf_p->sz		 = 0;
		sd.byte0		 = SKSV;
		sd.field_pointer = 6;
		MHVTL_LOG("Unexpected timestamp parameter length..");
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	if (retrieve_CDB_data_all(cmd->cdev, cmd->dbuf_p) < 0)
		return SAM_STAT_CHECK_CONDITION;

	if (buf[4] > 0xf0) { /* overflow - Illegal request */
		dbuf_p->sz		 = 0;
		sd.byte0		 = SKSV;
		sd.field_pointer = 4;
		MHVTL_LOG("Unexpected set timestamp value.. Value too large");
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	set_timestamp(2, get_unaligned_be48(&buf[4]));

	dbuf_p->sz = 0;
	*sam_stat  = SAM_STAT_GOOD;
	return SAM_STAT_GOOD;
}

/* An operation code that is defined but whose service action is not supported.
 * SPC-6 5.6 puts the field in error at the service action, not at the
 * operation code, so this cannot use log_opcode().
 */
static uint8_t unsupported_service_action(char *name, struct scsi_cmd *cmd) {
	struct s_sd sd;

	MHVTL_DBG(1, "*** Unsupported service action: %s ***", name);
	sd.byte0		 = SKSV | CD;
	sd.field_pointer = 1;
	sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, &cmd->dbuf_p->sam_stat);
	MHVTL_DBG_PRT_CDB(1, cmd);
	return SAM_STAT_CHECK_CONDITION;
}

uint8_t ssc_a3_service_action(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	switch (cdb[1] & 0x1f) {
	case MANAGEMENT_PROTOCOL_IN:
		return unsupported_service_action("MANAGEMENT PROTOCOL IN", cmd);
	case REPORT_ALIASES:
		return unsupported_service_action("REPORT ALIASES", cmd);
	case REPORT_SUPPORTED_OPCODES:
		return spc_report_supported_opcodes(cmd);
	case REPORT_TIMESTAMP:
		MHVTL_DBG(1, "REPORT TIMESTAMP (%ld) **", (long)dbuf_p->serialNo);
		return report_timestamp(cmd);
		break;
	default:
		return unsupported_service_action("UNKNOWN SERVICE ACTION A3", cmd);
	}
	return *sam_stat;
}

uint8_t ssc_a4_service_action(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	switch (cdb[1] & 0x1f) {
	case MANAGEMENT_PROTOCOL_OUT:
		return unsupported_service_action("MANAGEMENT PROTOCOL OUT", cmd);
	case CHANGE_ALIASES:
		return unsupported_service_action("CHANGE ALIASES", cmd);
	case FORCED_EJECT:
		return unsupported_service_action("FORCED EJECT", cmd);
	case SET_TIMESTAMP:
		MHVTL_DBG(1, "SET TIMESTAMP (%ld) **", (long)dbuf_p->serialNo);
		return configure_timestamp(cmd);
		break;
	default:
		return unsupported_service_action("UNKNOWN SERVICE ACTION A4", cmd);
	}
	return *sam_stat;
}

uint8_t ssc_spout(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	MHVTL_DBG(1, "SECURITY PROTOCOL OUT (%ld) **",
			  (long)dbuf_p->serialNo);

	/* Check for '512 increment' bit & multiply sz by 512 if set */
	uint64_t sz = (uint64_t)get_unaligned_be32(&cdb[6]) * ((cdb[4] & 0x80) ? 512 : 1);

	/* resp_spout() reads and wipes dbuf_p->sz bytes of the data buffer */
	if (sz > lu_priv->bufsize) {
		struct s_sd sd = {.byte0 = SKSV | CD, .field_pointer = 6};

		MHVTL_LOG("SPOUT transfer length %" PRIu64 " exceeds buffer size", sz);
		dbuf_p->sz = 0;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}
	dbuf_p->sz = sz;

	/* A stale buffer must not be parsed: it could set an encryption key */
	if (retrieve_CDB_data_all(cmd->cdev, dbuf_p) < 0)
		return SAM_STAT_CHECK_CONDITION;

	return resp_spout(cmd);
}

uint8_t ssc_spin(struct scsi_cmd *cmd) {
	MHVTL_DBG(1, "SECURITY PROTOCOL IN (%ld) **",
			  (long)cmd->dbuf_p->serialNo);

	return resp_spin(cmd);
}

uint8_t ssc_pr_out(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	MHVTL_DBG(1, "PERSISTENT RESERVE OUT (%ld) **",
			  (long)dbuf_p->serialNo);
	if (lu_priv->I_am_SPC_2_Reserved) {
		MHVTL_DBG(1, "SPC 2 reserved");
		*sam_stat = SAM_STAT_RESERVATION_CONFLICT;
		return SAM_STAT_RESERVATION_CONFLICT;
	}
	dbuf_p->sz = get_unaligned_be32(&cdb[5]);
	if (retrieve_CDB_data_all(cmd->cdev, dbuf_p) < 0)
		return SAM_STAT_CHECK_CONDITION;
	return resp_spc_pro(cdb, dbuf_p);
}

/*
 * Process the MODE_SELECT command
 */
uint8_t ssc_mode_select(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint8_t	   *bdb				= NULL;
	int			page_len		= 0;
	int			mode_param_h_sz = 0;
	int			i, j;
	int			count;
	int			save_pages;
	int			page_format;
	int			mselect_6 = 0;
	int			page;
	int			subpage;
	int			offset;
	int			mode_medium_type;
	int			mode_dev_spec_param;
	int			mode_block_descriptor_len;
	struct s_sd sd;

	save_pages	= cdb[1] & 0x01;
	page_format = (cdb[1] & (1 << 4)) ? 1 : 0;

	switch (cdb[0]) {
	case MODE_SELECT:
		mselect_6		= 1;
		dbuf_p->sz		= cdb[4];
		mode_param_h_sz = 4;
		break;
	case MODE_SELECT_10:
		dbuf_p->sz		= get_unaligned_be16(&cdb[7]);
		mode_param_h_sz = 8;
		break;
	default:
		dbuf_p->sz = 0;
	}

	MHVTL_DBG(1, "MODE SELECT %d (%ld) **",
			  (mselect_6) ? 6 : 10, (long)dbuf_p->serialNo);
	MHVTL_DBG(1, " Save Pages: %d, Page Format conforms to %s standard",
			  save_pages, (page_format) ? "T10" : "Vendor uniq");

	/*
	 * As per t10.org SPC4r31 (6.9)
	 *
	 * A save pages (SP) bit set to zero specifies that the device server
	 * shall perform the specified MODE SELECT operation, and shall not
	 * save any mode pages. If the logical unit implements no distinction
	 * between current and saved mode pages and the SP bit is set to zero,
	 * the command shall be terminated with CHECK CONDITION status,
	 * with the sense key set to ILLEGAL REQUEST, and the additional
	 * sense code set to INVALID FIELD IN CDB.
	 * An SP bit set to one specifies that the device server shall perform
	 * the specified MODE SELECT operation, and shall save to a nonvolatile
	 * vendor specific location all the saveable mode pages including any
	 * sent in the Data-Out Buffer.
	 * Mode pages that are saved are specified by the parameter saveable
	 * (PS) bit that is returned in the first byte of each mode page by
	 * the MODE SENSE command (see 7.5). If the PS bit is set to one in
	 * the MODE SENSE data, then the mode page shall be saveable by
	 * issuing a MODE SELECT command with the SP bit set to one. If the
	 * logical unit does not implement saved mode pages and the SP bit is
	 * set to one, then the command shall be terminated with CHECK CONDITION
	 * status, with the sense key set to ILLEGAL REQUEST, and the additional
	 * sense code set to INVALID FIELD IN CDB.
	 */
	if (save_pages) {
		MHVTL_DBG(1, " Save pages bit set. Not supported");
		sd.byte0		 = SKSV | CD | BPV | 1; /* bit 1 is invalid */
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	/* A parameter list length of zero transfers nothing and is not an error
	 * (GA32-0928-07 §5.2.10, p.97). Nothing is parsed: the buffer still holds
	 * an earlier command's data.
	 */
	if (!dbuf_p->sz)
		return SAM_STAT_GOOD;

	if (retrieve_CDB_data_all(cmd->cdev, dbuf_p) < 0)
		return SAM_STAT_CHECK_CONDITION;
	count = dbuf_p->sz;

	/* Check the header and block descriptor before anything is read from or
	 * copied out of them, so these errors change nothing (p.97).
	 * BLOCK DESCRIPTOR LENGTH is 0 or 8 (§5.6.1.1, Tables 330-331, pp.360-361),
	 * a list that truncates the header or the descriptor is a PARAMETER LIST
	 * LENGTH ERROR (p.97), and BLOCK LENGTH is 0 or within the READ BLOCK
	 * LIMITS range, whose maximum is the command buffer (§5.6.1.2, p.362).
	 */
	if (count < mode_param_h_sz) {
		sam_illegal_request(E_PARAMETER_LIST_LENGTH_ERR, NULL, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}
	mode_block_descriptor_len = mselect_6 ? buf[3] : get_unaligned_be16(&buf[6]);
	if (mode_block_descriptor_len != 0 && mode_block_descriptor_len != 8) {
		sd.byte0		 = SKSV;
		sd.field_pointer = mselect_6 ? 3 : 6;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}
	if (count < mode_param_h_sz + mode_block_descriptor_len) {
		sam_illegal_request(E_PARAMETER_LIST_LENGTH_ERR, NULL, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}
	if (mode_block_descriptor_len &&
		get_unaligned_be24(&buf[mode_param_h_sz + 5]) > (uint32_t)lu_priv->bufsize) {
		sd.byte0		 = SKSV;
		sd.field_pointer = mode_param_h_sz + 5;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	switch (cmd->scb[0]) {
	case MODE_SELECT:
		page_len = buf[5];
		break;
	case MODE_SELECT_10:
		page_len = get_unaligned_be16(&buf[9]);
		break;
	}

	/*
	 * As per t10.org SPC4r31 (6.9)
	 *
	 * A page format (PF) bit set to zero specifies that all parameters after
	 * the block descriptors are vendor specific. A PF bit set to one specifies
	 * that the MODE SELECT parameters following the header and block
	 * descriptor(s) are structured as pages of related parameters and are
	 * as defined in this standard.
	 */
	if (!page_format && page_len) {
		MHVTL_DBG(1, "PF bit cleared, yet page data supplied. Len: %d",
				  page_len);
		sd.byte0		 = SKSV | CD | BPV | 4; /* bit 4 is invalid */
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

#ifdef MHVTL_DEBUG
	if (debug)
		hex_dump(buf, cmd->dbuf_p->sz);
#endif

	/* T10 spec => MODE DATA LEN is reserved for MODE SELECT */
	MHVTL_DBG(3, "count: %d, param header len: %d", count, mode_param_h_sz);
	switch (mode_param_h_sz) {
	case 4: /* MODE SELECT 6 */
		mode_medium_type		  = buf[1];
		mode_dev_spec_param		  = buf[2];
		mode_block_descriptor_len = buf[3];
		bdb						  = &buf[4];
		break;
	case 8: /* MODE SELECT 10 */
		mode_medium_type		  = buf[2];
		mode_dev_spec_param		  = buf[3];
		mode_block_descriptor_len = get_unaligned_be16(&buf[6]);
		bdb						  = &buf[8];
		break;
	default: /* Shouldn't be possible */
		MHVTL_LOG("Should never see this: line %d", __LINE__);
		mode_medium_type		  = 0;
		mode_dev_spec_param		  = 0;
		mode_block_descriptor_len = 0;
	}

	i = j = 0;
	MHVTL_DBG(3, " %02d: %02x %02x %02x %02x"
				 "  %02x %02x %02x %02x"
				 "  %02x %02x %02x %02x"
				 "  %02x %02x %02x %02x",
			  j,
			  buf[i + 0], buf[i + 1], buf[i + 2], buf[i + 3],
			  buf[i + 4], buf[i + 5], buf[i + 6], buf[i + 7],
			  buf[i + 8], buf[i + 9], buf[i + 10], buf[i + 11],
			  buf[i + 12], buf[i + 13], buf[i + 14], buf[i + 15]);

	MHVTL_DBG(3, "Mode Param header: Medium type 0x%02x, "
				 "Device spec param 0x%02x, "
				 "Blk Descr Len 0x%02x, "
				 "Buff mode %d, Speed %d",
			  mode_medium_type,
			  mode_dev_spec_param,
			  mode_block_descriptor_len,
			  (mode_dev_spec_param & 0x70) >> 4,
			  (mode_dev_spec_param & 0x0f));

	i = mode_param_h_sz;
	if (mode_block_descriptor_len) {
		memcpy(modeBlockDescriptor, bdb, mode_block_descriptor_len);
		MHVTL_DBG(3, "Descriptor block: density code 0x%02x, "
					 "No. of blocks 0x%02x, "
					 "Block length 0x%02x",
				  buf[i],
				  get_unaligned_be24(&buf[i + 1]),
				  get_unaligned_be24(&buf[i + 5]));
	}

	i += mode_block_descriptor_len;
	j = 0;
	while (i < count) {
		/* A page with SPF set carries the subpage code in byte 1 and a two
		 * byte page length in bytes 2-3; a page_0 page has a one byte
		 * length in byte 1 and no subpage.
		 */
		if (buf[i] & 0x40) {
			page	 = buf[i] & 0x3f;
			subpage	 = buf[i + 1];
			page_len = get_unaligned_be16(&buf[i + 2]);
			offset	 = 4;
		} else {
			page	 = buf[i] & 0x3f;
			subpage	 = 0;
			page_len = buf[i + 1];
			offset	 = 2;
		}

		MHVTL_DBG(2, " Page: 0x%02x, Subpage: 0x%02x, Page Len: 0x%02x",
				  page, subpage, page_len);

		if (page_len) {
			MHVTL_DBG(3, " %02d: %02x %02x %02x %02x"
						 "  %02x %02x %02x %02x",
					  j,
					  buf[i + 0], buf[i + 1], buf[i + 2], buf[i + 3],
					  buf[i + 4], buf[i + 5], buf[i + 6], buf[i + 7]);
		}
		if (page_len > 8) {
			if (page_len == 0x0e) { /* Common page len */
				MHVTL_DBG(3, " %02d: %02x %02x %02x %02x"
							 "  %02x %02x",
						  j + 8,
						  buf[i + 8], buf[i + 9], buf[i + 10], buf[i + 11],
						  buf[i + 12], buf[i + 13]);
			} else {
				MHVTL_DBG(3, " %02d: %02x %02x %02x %02x"
							 "  %02x %02x %02x %02x",
						  j + 8,
						  buf[i + 8], buf[i + 9], buf[i + 10], buf[i + 11],
						  buf[i + 12], buf[i + 13], buf[i + 14], buf[i + 15]);
			}
		}
		if (page_len > 16) {
			MHVTL_DBG(3, " %02d: %02x %02x %02x %02x"
						 "  %02x %02x %02x %02x",
					  j + 16,
					  buf[i + 16], buf[i + 17], buf[i + 18], buf[i + 19],
					  buf[i + 20], buf[i + 21], buf[i + 22], buf[i + 23]);
		}
		if (page_len > 24) {
			MHVTL_DBG(3, " %02d: %02x %02x %02x %02x"
						 "  %02x %02x %02x %02x",
					  j + 24,
					  buf[i + 24], buf[i + 25], buf[i + 26], buf[i + 27],
					  buf[i + 28], buf[i + 29], buf[i + 30], buf[i + 31]);
		}

		switch (page) {
		case MODE_DATA_COMPRESSION:
			if (page_len == 0x0e)
				set_mode_compression(cmd, &buf[i]);
			break;

		case MODE_DEVICE_CONFIGURATION:
			if (subpage == 0x01) { /* DEVICE CONFIGURATION EXTENSION */
				if (set_device_configuration_extension(cmd, &buf[i]))
					return SAM_STAT_CHECK_CONDITION;
			} else if (subpage) {
				MHVTL_DBG(2, "Device Configuration - Subpage: 0x%02x not supported",
						  subpage);
				sd.byte0		 = SKSV;
				sd.field_pointer = i + 1;
				sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
				return SAM_STAT_CHECK_CONDITION;
			} else if (page_len >= 0x0e) {
				set_device_configuration(cmd, &buf[i]);
			} else {
				MHVTL_DBG(2, "Invalid page len: 0x%02x",
						  page_len);
				sd.byte0		 = SKSV;
				sd.field_pointer = i + 1;
				sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
				return SAM_STAT_CHECK_CONDITION;
			}
			break;

		case MODE_CONTROL:
			/* Only accept the control (sub)pages this drive emulation advertises */
			if (!lookup_mode_pg(&lu->mode_pg, page, subpage)) {
				MHVTL_DBG(2, "Mode Control - Subpage: 0x%02x not supported", subpage);
				sd.byte0		 = SKSV;
				sd.field_pointer = i;
				sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
				return SAM_STAT_CHECK_CONDITION;
			}
			if (subpage == 0xf0) {
				/* Logical Block Protection */
				MHVTL_DBG(2, "Setting LBP method: %d, LBP length: %d, LBP_W: %s, LBP_R: %s",
						  buf[4 + i], buf[5 + i],
						  (buf[6 + i] & 0x80) ? "True" : "False",
						  (buf[6 + i] & 0x40) ? "True" : "False");
				if (set_lbp(cmd, &buf[i], page_len))
					return SAM_STAT_CHECK_CONDITION;
			} else {
				/* Silently accept this worked, but really did not change anything */
				MHVTL_DBG(3, "Setting Mode Control - Subpage: 0x%02x", subpage);
			}
			return SAM_STAT_GOOD;
			break;

		case MODE_MEDIUM_PARTITION:
			set_medium_partition(cmd, &buf[i]);
			return SAM_STAT_GOOD;

		default:
			MHVTL_DBG_PRT_CDB(1, cmd);
			MHVTL_LOG("Mode page 0x%02x not handled", page);
			sd.byte0		 = SKSV;
			sd.field_pointer = i;
			sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
			return SAM_STAT_CHECK_CONDITION;
			break;
		}
		if (page_len == 0) { /* Something wrong with data structure */
			page_len = dbuf_p->sz;
			MHVTL_LOG("Problem with mode select data structure");
			sd.byte0		 = SKSV;
			sd.field_pointer = i + 1;
			sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
		i += page_len + offset; /* Next mode page */
		j += page_len;
	}

	return SAM_STAT_GOOD;
}

uint8_t ssc_write_attributes(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint32_t	param_len;
	struct s_sd sd;

	MHVTL_DBG(1, "WRITE ATTRIBUTES (%ld) **", (long)dbuf_p->serialNo);

	switch (get_tape_load_status()) {
	case TAPE_UNLOADED:
		sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	case TAPE_LOADED:
		/* GA32-0928-07 §4.0.12, Tables 150-151 (pp.176-177): a PARAMETER
		 * LIST LENGTH of zero is not an error, and one that truncates an
		 * attribute is a PARAMETER LIST LENGTH ERROR; resp_write_attribute()
		 * walks the attributes within it. The list must fit the command
		 * buffer, an mhVTL limit far above any MAM, or the walk would read
		 * past it.
		 */
		param_len = get_unaligned_be32(&cdb[10]);
		if (!param_len)
			return SAM_STAT_GOOD;
		if (param_len > (uint32_t)lu_priv->bufsize) {
			MHVTL_DBG(1, "Parameter list of %u bytes exceeds the %d byte buffer",
					  param_len, lu_priv->bufsize);
			sd.byte0		 = SKSV | CD;
			sd.field_pointer = 10;
			sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
		dbuf_p->sz = param_len;
		if (retrieve_CDB_data_all(cmd->cdev, dbuf_p) < 0)
			return SAM_STAT_CHECK_CONDITION;
		if (param_len < 4) { /* truncated PARAMETER DATA LENGTH */
			sam_illegal_request(E_PARAMETER_LIST_LENGTH_ERR, NULL, sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
		if (resp_write_attribute(cmd) > 0)
			rewriteMAM(sam_stat);
		break;
	default:
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	}
	/* resp_write_attribute() and rewriteMAM() report failures through the
	 * sense buffer, so returning GOOD unconditionally would hide them.
	 */
	return *sam_stat;
}

uint8_t ssc_tur(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	char		 str[128];
	const char	*suffix;
	size_t		 prefix_len;

	/* Large serial numbers + longest suffix ("No, Media format
	 * corrupt") can exceed the original 64-byte buffer. Use a 128-byte
	 * buffer with snprintf for both the prefix and the suffix append.
	 */
	prefix_len = snprintf(str, sizeof(str), "TEST UNIT READY (%ld) ** : ",
						  (long)dbuf_p->serialNo);
	if (prefix_len >= sizeof(str))
		prefix_len = sizeof(str) - 1;

	suffix = NULL;
	switch (get_tape_load_status()) {
	case TAPE_UNLOADED:
		suffix = "No, No tape loaded";
		sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
		break;
	case TAPE_LOADING:
		suffix = "No, Tape loading";
		sam_not_ready(E_BECOMING_READY, sam_stat);
		break;
	case TAPE_LOADED:
		if (mam.MediumType == MEDIA_TYPE_CLEAN) {
			int state;

			suffix = "No, Cleaning cart loaded";

			if (lu_priv->cleaning_media_state)
				state = *lu_priv->cleaning_media_state;
			else
				state = 0;

			switch (state) {
			case CLEAN_MOUNT_STAGE1:
				sam_not_ready(E_CLEANING_CART_INSTALLED, sam_stat);
				break;
			case CLEAN_MOUNT_STAGE2:
				sam_not_ready(E_CAUSE_NOT_REPORTABLE, sam_stat);
				break;
			case CLEAN_MOUNT_STAGE3:
				sam_not_ready(E_INITIALIZING_REQUIRED, sam_stat);
				break;
			default:
				MHVTL_ERR("Unknown cleaning media mount state");
				sam_not_ready(E_CLEANING_CART_INSTALLED, sam_stat);
				break;
			}
		} else
			suffix = "Yes";
		break;
	default:
		suffix = "No, Media format corrupt";
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		break;
	}

	if (suffix)
		snprintf(str + prefix_len, sizeof(str) - prefix_len, "%s", suffix);

	MHVTL_DBG(1, "%s", str);

	return *sam_stat;
}

uint8_t ssc_rewind(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	int retval;

	MHVTL_DBG(1, "REWINDING (%ld) **", (long)dbuf_p->serialNo);

	set_current_state(MHVTL_STATE_REWIND);

	switch (get_tape_load_status()) {
	case TAPE_UNLOADED:
		sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
		break;
	case TAPE_LOADED:
		retval = rewind_tape(sam_stat);
		delay_opcode(DELAY_REWIND, lu_priv->delay_rewind);
		if (retval < 0) {
			sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		}
		break;
	default:
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		break;
	}

	return *sam_stat;
}

uint8_t ssc_read_attributes(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint8_t		service_action = cmd->scb[1] & 0b00011111;
	struct s_sd sd;

	MHVTL_DBG(1, "READ ATTRIBUTE (%ld) ** %s",
			  (long)cmd->dbuf_p->serialNo,
			  (service_action == 0)	  ? "Attribute Values"
			  : (service_action == 1) ? "Attribute List"
			  : (service_action == 2) ? "Logical Volume List"
			  : (service_action == 3) ? "Partition List"
			  : (service_action == 5) ? "Supported Attributes"
									  : "Unknown service action");

	switch (get_tape_load_status()) {
	case TAPE_UNLOADED:
		MHVTL_DBG(1, "Failed due to \"no media loaded\"");
		sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	case TAPE_LOADED:
		break;
	default:
		MHVTL_DBG(1, "Failed due to \"media corrupt\"");
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	}

	/* Partition numbers are zero based */
	if (cdb[7] >= mam.num_partitions) {
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, NULL, sam_stat);
		MHVTL_DBG(1, "Not enough partitions : requested partition %d over %d ", cdb[7], mam.num_partitions);
		return SAM_STAT_CHECK_CONDITION;
	}

	switch (service_action) {
	case 0x00: /* Attribute values */
	case 0x01: /* Attribute list */
		/* resp_read_attribute() returns the available data length, which
		 * may exceed what the initiator asked for.
		 */
		dbuf_p->sz = min((uint32_t)resp_read_attribute(cmd),
						 get_unaligned_be32(&cdb[10]));
		break;
	case 0x03: {							  /* Partition list */
		uint32_t alloc_len = get_unaligned_be32(&cdb[10]);

		/* AVAILABLE DATA is a four byte field and excludes itself; the
		 * list is one byte of first partition number plus one of count.
		 */
		put_unaligned_be32(2, &buf[0]);
		buf[4]	   = 0;					  /* First partition number */
		buf[5]	   = mam.num_partitions;  /* Number of partitions available */
		dbuf_p->sz = min((uint32_t)6, alloc_len);
		break;
	}
	default:
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
	}

	return *sam_stat;
}

uint8_t ssc_read_block_limits(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	MHVTL_DBG(1, "READ BLOCK LIMITS (%ld) **",
			  (long)dbuf_p->serialNo);

	switch (get_tape_load_status()) {
	case TAPE_LOADED:
	case TAPE_UNLOADED:
		dbuf_p->sz = resp_read_block_limits(dbuf_p, lu_priv->bufsize);
		break;
	case TAPE_LOADING:
		sam_not_ready(E_BECOMING_READY, sam_stat);
		break;
	default:
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		break;
	}

	return *sam_stat;
}

/* SPC 6.17 - READ MEDIA SERIAL NUMBER */
uint8_t ssc_read_media_sn(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint32_t	alloc_len = get_unaligned_be32(&cdb[6]);
	struct s_sd sd;

	MHVTL_DBG(1, "READ MEDIUM SERIAL NO. (%ld) **",
			  (long)dbuf_p->serialNo);

	if (cdb[1] != 1) { /* Service Action 1 only */
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	memset_ssc_buf(cmd, alloc_len);

	switch (get_tape_load_status()) {
	case TAPE_LOADED:
		/* Return no more than the ALLOCATION LENGTH (SPC-4 r37 §4.2.5.6) */
		dbuf_p->sz = min((uint32_t)resp_read_media_serial(lu_priv->mediaSerialNo,
														  buf, sam_stat),
						 alloc_len);
		break;
	case TAPE_UNLOADED:
		sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
		break;
	default:
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		break;
	}
	return *sam_stat;
}

#define READ_POSITION_SERVICE_ACTION 0b000111111
#define READ_POSITION_SHORT_LEN		 20
#define READ_POSITION_LONG_LEN		 32
#define READ_POSITION_EXTENDED_LEN	 32

#define SET_BOP(ptr, blk_number)                                  \
	do {                                                          \
		if ((blk_number) == 0) {                                  \
			(ptr)->BOP = 1;                                       \
			MHVTL_DBG(3, "Setting Beginning of Partition (BOP)"); \
		}                                                         \
	} while (0)

#define SET_BPEW(ptr, offset, lu_priv)                                                                                  \
	do {                                                                                                                \
		if ((lu_priv->pm->drive_supports_prog_early_warning) && ((offset) >= (lu_priv->prog_early_warning_position))) { \
			(ptr)->BPEW = 1;                                                                                            \
			MHVTL_DBG(3, "Drive supports prog early warning : Setting prog_early_warning of Partition");                \
		} else {                                                                                                        \
			(ptr)->BPEW = 0;                                                                                            \
		}                                                                                                               \
	} while (0)

#define SET_EOP(ptr, offset, eop_pos)                       \
	do {                                                    \
		if ((offset) > (eop_pos)) {                         \
			(ptr)->EOP = 1;                                 \
			MHVTL_DBG(3, "Setting End of Partition (EOP)"); \
		} else {                                            \
			(ptr)->EOP = 0;                                 \
		}                                                   \
	} while (0)

#define SET_PERR(ptr, blk_number)                                                                  \
	do {                                                                                           \
		if ((blk_number) > 0xFFFFFFFF) {                                                           \
			(ptr)->PERR = 1;                                                                       \
			MHVTL_DBG(1, "More than supported number of blocks - Setting Logical Block overflow"); \
		}                                                                                          \
	} while (0)

uint8_t ssc_read_position(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint8_t									   service_action = cdb[1] & READ_POSITION_SERVICE_ACTION;
	struct s_sd								   sd;
	uint64_t								   filemarks = 0;
	struct read_position_information_short	  *sp;
	struct read_position_information_long	  *lp;
	struct read_position_information_extended *ep;

	MHVTL_DBG(1, "READ POSITION (%ld) ** %s form",
			  (long)cmd->dbuf_p->serialNo,
			  (service_action == 0)	  ? "Short"
			  : (service_action == 6) ? "Long"
			  : (service_action == 8) ? "Extended"
									  : "Unknown");

	switch (get_tape_load_status()) {
	case TAPE_LOADED:
		switch (service_action) {
		case 0:
		case 1:
		sp = (struct read_position_information_short *)&buf[0];

			memset(buf, 0, READ_POSITION_SHORT_LEN); /* Clear 'array' */

			SET_BOP(sp, c_pos->blk_number);	 /* Beginning of partition */
			sp->LOCU = 0;					 /* Logical object count unknown - 0: Block count is exact */
			sp->BYCU = 1;					 /* Logical byte count unknown - 1: Byte count is estimate */
			sp->LOLU = 0;					 /* Logical Object Location Unknown - 0: Count is exact */
			SET_PERR(sp, c_pos->blk_number); /* logical block address overflow - currently not possible as blk_number is a uint32_t */
			if (sp->LOLU == 0)
				SET_BPEW(sp, current_tape_offset(), lu_priv);
			SET_EOP(sp, current_tape_offset(), lu_priv->early_warning_position);

			buf[1] = c_pos->partition_id;
			put_unaligned_be32(c_pos->blk_number, &buf[4]); /* First Logical Object Location - (current location) */
			put_unaligned_be32(c_pos->blk_number, &buf[8]); /* After a write, Logical Object Location of the new write - If buffer empty: == first logical objecct */
			// &buf[13] nb logical objects in object buffer
			// &buf[16] nb bytes in object buffer

			MHVTL_DBG(1, "Positioned at partition/block %u/%u", c_pos->partition_id, c_pos->blk_number);
			dbuf_p->sz = READ_POSITION_SHORT_LEN;
			break;

		case 6:
			lp = (struct read_position_information_long *)&buf[0];

			memset(buf, 0, READ_POSITION_LONG_LEN); /* Clear 'array' */

			SET_BOP(lp, c_pos->blk_number); /* Beginning of partition */
			lp->LONU = 0;					/* Set 'Logical Object Number Unknown' bit valid (block location info is valid) */
			lp->MPU	 = 0;					/* Mark Position Unknown : 0 = num filemarks is known */
			SET_BPEW(lp, current_tape_offset(), lu_priv);
			SET_EOP(lp, current_tape_offset(), lu_priv->early_warning_position);

			filemarks = count_filemarks(c_pos->blk_number);

			put_unaligned_be32(c_pos->partition_id, &buf[4]);
			put_unaligned_be64(c_pos->blk_number, &buf[8]);
			put_unaligned_be64(filemarks, &buf[16]);
			// &buf[24] Logical Set Identifier - Obsolete...

			MHVTL_DBG(1, "Positioned at partition/block %u/%u, %lu filemarks after BOP",
					  c_pos->partition_id, c_pos->blk_number, filemarks);
			dbuf_p->sz = READ_POSITION_LONG_LEN;
			break;

		case 8:
			ep = (struct read_position_information_extended *)&buf[0];

			memset(buf, 0, READ_POSITION_EXTENDED_LEN); /* Clear 'array' */

			SET_BOP(ep, c_pos->blk_number); /* Beginning of partition */
			ep->BYCU = 1;					/* Logical byte count unknown - 1: Byte count is estimate */
			ep->LOLU = 0;					/* Logical Object Location Unknown - 0: Count is exact */
			if (ep->LOLU == 0)
				SET_BPEW(ep, current_tape_offset(), lu_priv);
			SET_EOP(ep, current_tape_offset(), lu_priv->early_warning_position);

			buf[1] = (uint8_t)c_pos->partition_id;
			put_unaligned_be16(0x1C, &buf[2]); /* Additional length */
			// &buf[5] nb logical objects in object buffer
			put_unaligned_be64(c_pos->blk_number, &buf[8]);	 /* First Logical Object Location - (current location) */
			put_unaligned_be64(c_pos->blk_number, &buf[16]); /* After a write, Logical Object Location of the new write - If buffer empty: == first logical objecct */
			// &buf[24] nb bytes in object buffer

			MHVTL_DBG(1, "Positioned at partition/block %u/%u", c_pos->partition_id, c_pos->blk_number);
			cmd->dbuf_p->sz = READ_POSITION_EXTENDED_LEN;
			break;

		default:
			MHVTL_DBG(1, "service_action not supported");
			sd.byte0		 = SKSV | CD;
			sd.field_pointer = 1;
			sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd,
								sam_stat);
		}
		break;
	case TAPE_UNLOADED:
		sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
		break;
	default:
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		break;
	}
	return *sam_stat;
}

uint8_t ssc_release(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	MHVTL_DBG(1, "RELEASE (%ld) **", (long)dbuf_p->serialNo);

	if (!SPR_Reservation_Type && SPR_Reservation_Key)
		return SAM_STAT_RESERVATION_CONFLICT;

	lu_priv->I_am_SPC_2_Reserved = 0;
	return SAM_STAT_GOOD;
}

uint8_t ssc_report_density_support(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	struct s_sd sd;
	uint8_t		media = cdb[1] & 0x01;

	dbuf_p->sz = 0;

	MHVTL_DBG(1, "REPORT %s DENSITY SUPPORT (%ld) **",
			  (media) ? "MOUNTED MEDIA" : "DRIVE",
			  (long)dbuf_p->serialNo);

	if (cdb[1] & 0x02) { /* Don't support Medium Type (yet) */
		MHVTL_DBG(1, "Medium Type - not currently supported");
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	if (media == 1 && get_tape_load_status() != TAPE_LOADED) {
		MHVTL_DBG(1, "Media has to be mounted to return media density");
		sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	memset_ssc_buf(cmd, get_unaligned_be16(&cdb[7]));

	dbuf_p->sz = resp_report_density(lu_priv, media, dbuf_p);

	return SAM_STAT_GOOD;
}

uint8_t ssc_reserve(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	MHVTL_DBG(1, "RESERVE (%ld) **", (long)dbuf_p->serialNo);

	if (!SPR_Reservation_Type && !SPR_Reservation_Key)
		lu_priv->I_am_SPC_2_Reserved = 1;
	if (!SPR_Reservation_Type && SPR_Reservation_Key)
		return SAM_STAT_RESERVATION_CONFLICT;
	return SAM_STAT_GOOD;
}

uint8_t ssc_erase(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	MHVTL_DBG(1, "ERASING (%ld) **", (long)dbuf_p->serialNo);

	set_current_state(MHVTL_STATE_ERASE);

	if (!lu_priv->pm->check_restrictions(cmd))
		return SAM_STAT_CHECK_CONDITION;

	/* ERASE writes EOD at the current position, from any position
	 * (GA32-0928-07 5.2.2 ERASE, p.81). A long erase (LONG=1) also
	 * overwrites the rest of the partition; mhVTL discards everything
	 * after the new EOD in both cases, so LONG needs no separate path.
	 */
	if (OK_to_write) {
		update_volume_change_reference(lu_priv, sam_stat);
		format_partition(sam_stat);
	} else {
		/* DATA PROTECT, WRITE PROTECTED (GA32-0928-07 B.8, p.483) */
		MHVTL_LOG("Attempt to erase Write-protected media");
		sam_data_protect(E_WRITE_PROTECT, sam_stat);
	}
	return *sam_stat;
}

uint8_t ssc_space_6(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint32_t	count;
	int32_t		icount;
	uint8_t		code;
	struct s_sd sd;

	set_current_state(MHVTL_STATE_POSITIONING);

	count = get_unaligned_be24(&cdb[2]);
	code  = cdb[1] & 0x07;

	/* 'count' is only a 24-bit value.  If the top bit is set, it
	   should be treated as a twos-complement negative number.
	*/

	if (cdb[2] >= 0x80) /* MSB of the count field */
		icount = -(0xffffff - count + 1);
	else
		icount = (int32_t)count;

	switch (code) {
	case 0: /* Logical blocks - supported */
	case 1: /* filemarks - supported */
		MHVTL_DBG(1, "SPACE 6 (%ld) ** %s %d %s%s",
				  (long)dbuf_p->serialNo,
				  (icount >= 0) ? "forward " : "back ", abs(icount),
				  (code == 0) ? "block" : "filemark",
				  (abs(icount) != 1) ? "s" : "");
		break;
	case 3: /* End of Data - supported */
		MHVTL_DBG(1, "SPACE 6 (%ld) ** %s ",
				  (long)dbuf_p->serialNo, "to End-of-data");
		break;
	case 2:	 /* Sequential filemarks currently not supported */
	default: /* Unsupported or reserved option */
		MHVTL_DBG(1, "SPACE 6 (%ld) ** - Unsupported option %d",
				  (long)dbuf_p->serialNo, code);
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	}

	if (icount != 0 || code == 3)
		resp_space(icount, code, sam_stat);

	return *sam_stat;
}

uint8_t ssc_space_16(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint8_t		code = cdb[1] & 0x0f;
	struct s_sd sd;
	int64_t		icount = get_unaligned_be64(&cmd->scb[4]);

	set_current_state(MHVTL_STATE_POSITIONING);

	switch (code) {
	case 0: /* Logical blocks - supported */
	case 1: /* filemarks - supported */
		MHVTL_DBG(1, "SPACE 16 (%ld) ** %s %d %s%s",
				  (long)dbuf_p->serialNo,
				  (icount >= 0) ? "forward " : "back ", abs(icount),
				  (code == 0) ? "block" : "filemark",
				  (abs(icount) != 1) ? "s" : "");
		break;
	case 3: /* End of Data - supported */
		MHVTL_DBG(1, "SPACE 16 (%ld) ** %s ",
				  (long)dbuf_p->serialNo, "to End-of-data");
		break;
	case 2:	 /* Sequential filemarks currently not supported */
	default: /* Unsupported or reserved option */
		MHVTL_DBG(1, "SPACE 16 (%ld) ** - Unsupported option %d",
				  (long)dbuf_p->serialNo, code);
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	}

	if (icount != 0 || code == 3)
		resp_space(icount, code, sam_stat);

	return *sam_stat;
}

uint8_t ssc_load_unload(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	struct s_sd sd;
	int			load_request = cdb[4] & 0x01;

	set_current_state((load_request) ? MHVTL_STATE_LOADING : MHVTL_STATE_UNLOADING);

	if (cdb[4] & 0x04) { /* EOT bit */
		MHVTL_ERR("EOT bit set on load. Not supported");
		sd.byte0		 = SKSV | CD | BPV | 4;
		sd.field_pointer = 4;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	MHVTL_DBG(1, "TAPE %s (%ld) **",
			  (load_request) ? "LOADING" : "UNLOADING", (long)cmd->dbuf_p->serialNo);

	if (removal_prevented(lu_priv, cdb[4])) {
		MHVTL_DBG(1, "Medium removal prevented");
		sam_illegal_request(E_MEDIUM_REMOVAL_PREVENTED, NULL, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	/*
	 * Nothing is mounted while TAPE_UNLOADED, so there is no partition to
	 * change to or rewind: do that only once the medium is loaded.
	 * LOAD with no cartridge in the drive is NOT READY, MEDIUM NOT PRESENT
	 * (IBM LTO SCSI Reference GA32-0928-07, 5.2.6 LOAD/UNLOAD, p.91).
	 */
	switch (get_tape_load_status()) {
	case TAPE_UNLOADED:
		if (!lu_priv->barcode) {
			sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
		if (!load_request) {
			/* Cartridge present but already unloaded: GOOD (Table 50, p.92) */
			return SAM_STAT_GOOD;
		} else {
			/*
			 * Unloaded but still in the mouth of the drive: mount it again.
			 * loadTape() posts NOT READY TO READY TRANSITION (6/28/00)
			 * for a load. That unit attention belongs to other initiators
			 * (GA32-0928-07 4.19.4 b), p.66: "LOAD command from another
			 * initiator"), and mhVTL keeps no per-I_T-nexus unit attention
			 * state, so it is dropped: this LOAD ends READY (Table 50, p.92).
			 */
			uint8_t	 load_stat	= SAM_STAT_GOOD;
			uint8_t *sense_buf	= (uint8_t *)dbuf_p->sense_buf;
			int		 load_state = loadTape(lu_priv->barcode, &load_stat);

			if (load_state == 3) {
				sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
				return SAM_STAT_CHECK_CONDITION;
			} else if (load_state == LOAD_INCOMPATIBLE_MEDIUM) {
				/* MEDIUM ERROR, INCOMPATIBLE MEDIUM INSTALLED (Table B.4, p.478) */
				sam_medium_error(E_MEDIUM_INCOMPATIBLE, sam_stat);
				return SAM_STAT_CHECK_CONDITION;
			} else if (load_state) {
				sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
				return SAM_STAT_CHECK_CONDITION;
			}
			lu_priv->pending_ua = 0;
			/* This LOAD ends GOOD: leave no earlier sense for REQUEST SENSE */
			memset(sense_buf, 0, 18);
			sense_buf[0] = SD_CURRENT_INFORMATION_FIXED;
		}
		set_lp11_medium_present(1);
		break;

	case TAPE_LOADED:
		change_partition(0);
		rewind_tape(sam_stat);
		if (!load_request) {
			/* Send library an update status 'true' */
			unloadTape(TRUE, sam_stat);
			set_lp11_medium_present(0);
		} else {
			set_lp11_medium_present(1);
		}
		break;

	default:
		sam_not_ready(E_MEDIUM_FMT_CORRUPT, sam_stat);
		break;
	}
	return *sam_stat;
}

uint8_t ssc_write_filemarks(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint32_t count = get_unaligned_be24(&cdb[2]);

	MHVTL_DBG(1, "WRITE %d FILEMARKS (%ld) **",
			  count, (long)cmd->dbuf_p->serialNo);

	/* A count of zero only flushes, so it returns GOOD on WORM media even
	 * at a position that is not writable (GA32-0928-07 4.0.15 WRITE
	 * FILEMARKS, p.181).
	 */
	if (!count && mam.MediumType == MEDIA_TYPE_WORM &&
		get_tape_load_status() == TAPE_LOADED) {
		if (write_filemarks(count, sam_stat) && is_medium_error(*sam_stat))
			count_medium_error(MEDIUM_ERROR_WRITE_UNRECOVERED);
		return *sam_stat;
	}

	/* check_restrictions() sets the sense, including DATA PROTECT,
	 * WORM MEDIUM - OVERWRITE ATTEMPTED when the WORM rules refuse the
	 * write (GA32-0928-07 4.14.1, p.54 and Table B.8, p.483).
	 */
	if (!lu_priv->pm->check_restrictions(cmd))
		return SAM_STAT_CHECK_CONDITION;

	if (count) /* A count of zero is a buffer flush, not a change of content */
		update_volume_change_reference(lu_priv, sam_stat);

	if (write_filemarks(count, sam_stat)) {
		if (is_medium_error(*sam_stat))
			count_medium_error(MEDIUM_ERROR_WRITE_UNRECOVERED);
		return *sam_stat;	/* already set, with the sense */
	}
	if (count) {
		if (current_tape_offset() >=
			medium_partition_capacity(lu, c_pos->partition_id)) {
			mam.remaining_capacity = 0L;
			MHVTL_DBG(2, "Setting EOM flag");
			sam_no_sense(SD_EOM, E_EOM, sam_stat);
		}
	}

	return *sam_stat;
}

uint8_t ssc_pr_in(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	MHVTL_DBG(1, "PERSISTENT RESERVE IN (%ld) **",
			  (long)dbuf_p->serialNo);

	if (lu_priv->I_am_SPC_2_Reserved)
		return SAM_STAT_RESERVATION_CONFLICT;
	else
		return resp_spc_pri(cdb, dbuf_p);
}

uint8_t ssc_log_sense(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint8_t				page = cdb[2] & 0x3f;
	struct log_pg_list *l;
	struct s_sd			sd;

	MHVTL_DBG(1, "LOG SENSE (%ld) ** %s",
			  (long)dbuf_p->serialNo, log_page_name(page));

	if (page == SUPPORTED_LOG_PAGES) { /* Send supported pages */
		int i = 4;
		memset(buf, 0, 4); /* Clear first few (4) bytes */
		buf[i++] = 0;	   /* b[0] is log page '0' (this one) */
		list_for_each_entry(l, &lu->log_pg, siblings) {
			MHVTL_DBG(3, "found page 0x%02x : %s", l->log_page_num, log_page_name(l->log_page_num));
			buf[i] = l->log_page_num;
			i++;
		}
		put_unaligned_be16(i - 4, &buf[2]); /* number of entries stored in b*/
		dbuf_p->sz = i;
	} else {
		l = lookup_log_pg(&lu->log_pg, page, NO_SUBPAGE);
		if (!l)
			goto log_page_not_found;
		dbuf_p->sz = l->size;
		buf		   = memcpy(buf, l->p, l->size);
	}

	switch (page) {
	case SUPPORTED_LOG_PAGES:
		break;

	case WRITE_ERROR_COUNTER:
		update_ErrorCounter((struct ErrorCounter_pg *)buf,
							MEDIUM_ERROR_WRITE_UNRECOVERED,
							MEDIUM_ERROR_WRITE_RECOVERED);
		break;

	case READ_ERROR_COUNTER:
		update_ErrorCounter((struct ErrorCounter_pg *)buf,
							MEDIUM_ERROR_READ_UNRECOVERED,
							MEDIUM_ERROR_READ_RECOVERED);
		break;

	case SEQUENTIAL_ACCESS_DEVICE:
		update_SequentialAccessDevice((struct SequentialAccessDevice_pg *)buf);
		break;

	case TEMPERATURE_PAGE:
	case SELFTEST_RESULTS:
	case DEVICE_STATUS:
	case DEVICE_STATISTICS:
		break;

	case VOLUME_STATISTICS:
		dbuf_p->sz = update_VolumeStatistics((struct VolumeStatistics_pg *)buf, lu_priv);
		break;

	case TAPE_ALERT:
		if (get_unaligned_be16(&cdb[7]) > 4) /* Checking Allocation Length */
			set_TapeAlert(TA_NONE);
		else
			MHVTL_DBG(1, "TapeAlert : Alloc len short -"
						 " Not clearing TapeAlert flags.");
		break;

	case TAPE_USAGE:
		update_TapeUsage((struct TapeUsage_pg *)buf);
		break;

	case TAPE_CAPACITY:
		update_TapeCapacity((struct TapeCapacity_pg *)buf);
		break;

	case DATA_COMPRESSION:
		break;

	case PERFORMANCE_CHARACTERISTICS:
		break;

	default:
		MHVTL_DBG(1, "Unknown/Unimplemented log page : 0x%02x", page);
		goto log_page_not_found;
		break;
	}

	return SAM_STAT_GOOD;

log_page_not_found:
	dbuf_p->sz		 = 0;
	sd.byte0		 = SKSV | CD;
	sd.field_pointer = 2;
	sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
	return SAM_STAT_CHECK_CONDITION;
}

uint8_t ssc_recv_diagnostics(struct scsi_cmd *cmd) {
	declare_ssc_vars;
	struct s_sd sd;

	MHVTL_DBG(1, "SSC RECEIVE DIAGNOSTICS (%ld) **", (long)dbuf_p->serialNo);

	dbuf_p->sz		 = 0;
	sd.byte0		 = SKSV | CD;
	sd.field_pointer = 2;
	sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
	return SAM_STAT_CHECK_CONDITION;
}

uint32_t GenerateRSCRC(uint32_t seed, int sz, const uint8_t *buf);
uint32_t crc32c(uint32_t seed, const uint8_t *buf, size_t sz);

uint8_t ssc_send_diagnostics(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	uint32_t	  computedCRC1;
	uint32_t	  computedCRC2;
	uint32_t	  computedCRC3;
	int			  crc_check_failed = 0;
	const uint8_t block1[]		   = {2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37, 41, 43,
									  47, 53, 59, 61, 67, 71, 73, 79, 83, 89, 97, 101, 103, 107, 109, 113, 127,
									  131, 137, 139, 149, 151, 157};

	const uint8_t block2[] = {163, 167, 173, 179, 181, 191, 193, 197, 199, 211,
							  223, 227, 229, 233, 239, 241, 251};

	MHVTL_DBG(1, "SSC SEND DIAGNOSTICS (%ld) **", (long)cmd->dbuf_p->serialNo);

	/* Now check the CRC32C routines pass basic sanity check */
	computedCRC1 = crc32c(0, block1, sizeof(block1));
	computedCRC2 = crc32c(~computedCRC1, block2, sizeof(block2));
	computedCRC3 = crc32c(~crc32c(0, block1, sizeof(block1)), block2, sizeof(block2));

	if (computedCRC1 != 0xE8174F48) {
		MHVTL_ERR("CRC32C #1 error");
		crc_check_failed = 1;
	}
	if (computedCRC2 != 0x56DAB0A6) {
		MHVTL_ERR("CRC32C #2 error");
		crc_check_failed = 1;
	}
	if (computedCRC3 != 0x56DAB0A6) {
		MHVTL_ERR("CRC32C #3 error");
		crc_check_failed = 1;
	}

	/* Now check the Reed/Solomon CRC routines pass basic sanity check */
	computedCRC1 = GenerateRSCRC(0, sizeof(block1), block1);
	computedCRC2 = GenerateRSCRC(computedCRC1, sizeof(block2), block2);
	computedCRC3 = GenerateRSCRC(GenerateRSCRC(0, sizeof(block1), block1), sizeof(block2), block2);

	if (computedCRC1 != 0x733D4DCA) {
		MHVTL_ERR("RS-CRC #1 error");
		crc_check_failed = 1;
	}
	if (computedCRC2 != 0x754ED37E) {
		MHVTL_ERR("RS-CRC #2 error");
		crc_check_failed = 1;
	}
	if (computedCRC3 != 0x754ED37E) {
		MHVTL_ERR("RS-CRC #3 error");
		crc_check_failed = 1;
	}

	if (crc_check_failed) {
		sam_hardware_error(E_INTERNAL_TARGET_FAILURE, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}
	return SAM_STAT_GOOD;
}

uint8_t ssc_set_capacity(struct scsi_cmd *cmd) {
	declare_ssc_vars;

	/* TODO : implement medium_for_use_proportion_value */
	/* uint16_t medium_for_use_proportion_value = get_unaligned_be16(&cmd->scb[3]); */

	/* SET CAPACITY loses all data, and is a write-type command
	 * (GA32-0928-07 4.0.6, p.169 and Table 31, p.78), so media load
	 * status, write protect and the WORM rules apply as for a write.
	 */
	if (!lu_priv->pm->check_restrictions(cmd))
		return SAM_STAT_CHECK_CONDITION;

	if (c_pos->blk_number != 0) { /* not at Beginnning Of Partition (BOP) */
		sam_illegal_request(E_POSITION_PAST_BOM, NULL, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	if (format_tape(1, sam_stat))
		return SAM_STAT_CHECK_CONDITION;

	return SAM_STAT_GOOD;
}
