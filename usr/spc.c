/*
 * This handles any SCSI OP codes defined in the standards as 'PRIMARY'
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
#include <assert.h>
#include <errno.h>
#include "be_byteshift.h"
#include "mhvtl_scsi.h"
#include "vtl_common.h"
#include "vtllib.h"
#include "logging.h"
#include "ssc.h"
#include "smc.h"

extern unsigned char sense[];

uint32_t SPR_Reservation_Generation;
uint8_t	 SPR_Reservation_Type;
uint64_t SPR_Reservation_Key;

struct vpd *alloc_vpd(uint16_t sz) {
	struct vpd *vpd_pg;

	vpd_pg = zalloc(sizeof(struct vpd));
	if (!vpd_pg) {
		MHVTL_ERR("Could not malloc %d bytes of mem",
				  (int)sizeof(struct vpd));
		return NULL;
	}
	vpd_pg->data = zalloc(sz);
	if (!vpd_pg->data) {
		MHVTL_ERR("Could not malloc %d bytes of mem", sz);
		free(vpd_pg);
		return NULL;
	}
	vpd_pg->sz = sz;

	return vpd_pg;
}

void dealloc_vpd(struct vpd *pg) {
	free(pg->data);
	free(pg);
}

/* Allocate a VPD page and install it in the logical unit. Personality
 * modules build their pages during start up, where there is nothing
 * sensible to do about an allocation failure, so this keeps the
 * abort-on-failure behaviour every call site had written out by hand.
 */
struct vpd *add_vpd_page(struct lu_phy_attr *lu, uint8_t pcode, uint16_t sz) {
	int pg = PCODE_OFFSET(pcode);

	lu->lu_vpd[pg] = alloc_vpd(sz);
	if (!lu->lu_vpd[pg]) {
		MHVTL_ERR("Failed to allocate %d bytes for VPD page 0x%02x",
				  sz, pcode);
		exit(-ENOMEM);
	}
	return lu->lu_vpd[pg];
}

uint8_t spc_inquiry(struct scsi_cmd *cmd) {
	int					len = 0;
	struct vpd		   *vpd_pg;
	uint8_t			   *data	 = (uint8_t *)cmd->dbuf_p->data;
	uint8_t			   *cdb		 = cmd->scb;
	uint8_t			   *sam_stat = &cmd->dbuf_p->sam_stat;
	struct lu_phy_attr *lu		 = cmd->lu;
	struct s_sd			sd;

	MHVTL_DBG(1, "INQUIRY ** (%ld)", (long)cmd->dbuf_p->serialNo);

	if (((cdb[1] & 0x3) == 0x3) || (!(cdb[1] & 0x3) && cdb[2])) {
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	if (cdb[1] & 0x3) { /* VPD bit set - clear memory */
		memset(data, 0, MAX_INQUIRY_SZ);
	} else { /* Standard inquiry - copy in-mem data struct */
		memcpy(cmd->dbuf_p->data, lu->inquiry, MAX_INQUIRY_SZ);
		len = lu->inquiry[4] + 5;
	}
	if (cdb[1] & 0x2) {
		/* CmdDt bit is set */
		/* We do not support it now. */
		data[1] = 0x1;
		data[5] = 0;
		len		= 6;

	} else if (cdb[1] & 0x1) { /* VPD */
		uint8_t pcode = cdb[2];

		MHVTL_DBG(2, "VPD Page code 0x%02x", pcode);

		if (pcode == 0x00) {
			uint8_t		*p;
			unsigned int i, cnt;

			data[0] = lu->ptype;
			data[1] = 0;
			data[2] = 0;

			cnt = 1;
			p	= data + 5;
			for (i = 0; i < ARRAY_SIZE(lu->lu_vpd); i++) {
				if (lu->lu_vpd[i]) {
					*p++ = i | 0x80;
					cnt++;
				}
			}
			data[3] = cnt;
			data[4] = 0x0;
			len		= cnt + 4;
			hex_dump(data, len);
		} else if ((pcode & 0x80) && lu->lu_vpd[PCODE_OFFSET(pcode)]) {
			/* PCODE_OFFSET() masks off the top bit, so without the test
			 * above page 0x03 would be answered with page 0x83's data.
			 */
			vpd_pg = lu->lu_vpd[PCODE_OFFSET(pcode)];

			MHVTL_DBG(2, "VPD Found page 0x%x", pcode);

			data[0] = lu->ptype;
			data[1] = pcode;
			data[2] = (vpd_pg->sz >> 8);
			data[3] = vpd_pg->sz & 0xff;
			memcpy(&data[4], vpd_pg->data, vpd_pg->sz);
			len = vpd_pg->sz + 4;
			hex_dump(data, len);
		} else {
			MHVTL_DBG(2, "VPD page 0x%02x not supported", pcode);
			sd.byte0		 = SKSV | CD;
			sd.field_pointer = 2;
			sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
	}
	cmd->dbuf_p->sz = len;
	return SAM_STAT_GOOD;
}

#ifdef MHVTL_DEBUG
/*
 * Process PERSITENT RESERVE OUT scsi command
 * Returns 0 if OK
 *         or -1 on failure.
 */
static char *type_str[] = {
	"Obsolete",
	"Write exclusive",
	"Obsolete",
	"Exclusive access",
	"Obsolete",
};

static char *type_unknown = "Undefined";

static char *lookup_type(uint8_t type) {
	if (type > 4)
		return type_unknown;
	else
		return type_str[type];
}

static char *serv_action_str[] = {
	"Register",
	"Reserve",
	"Release",
	"Clear",
	"Preempt",
	"Preempt & abort",
	"Register & ignore existing key",
	"Register & move",
};
static char *sa_unknown = "Undefined";

static char *lookup_sa(uint8_t sa) {
	if (sa > 7)
		return sa_unknown;
	else
		return serv_action_str[sa];
}
#endif

#define SPR_EXCLUSIVE_ACCESS 3
uint8_t resp_spc_pro(uint8_t *cdb, struct mhvtl_ds *dbuf_p) {
	uint64_t	RK;
	uint64_t	SARK;
	uint16_t	SA;
	uint8_t		TYPE;
	uint8_t	   *sam_stat = &dbuf_p->sam_stat;
	uint8_t	   *buf		 = (uint8_t *)dbuf_p->data;
	struct s_sd sd;

	if (dbuf_p->sz != 24) {
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 5;
		sam_illegal_request(E_PARAMETER_LIST_LENGTH_ERR, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	*sam_stat = SAM_STAT_GOOD;

	SA	 = cdb[1] & 0x1f;
	TYPE = cdb[2] & 0x0f;

	RK	 = get_unaligned_be64(&buf[0]);
	SARK = get_unaligned_be64(&buf[8]);

	MHVTL_DBG(2, "Key 0x%.8x %.8x SA Key 0x%.8x %.8x "
				 "Service Action: %s, Type: %s",
			  (uint32_t)(RK >> 32) & 0xffffffff,
			  (uint32_t)RK & 0xffffffff,
			  (uint32_t)(SARK >> 32) & 0xffffffff,
			  (uint32_t)SARK & 0xffffffff,
			  lookup_sa(SA), lookup_type(TYPE));
	MHVTL_DBG(2, "Reservation key was: 0x%.8x 0x%.8x",
			  (uint32_t)(SPR_Reservation_Key >> 32) & 0xffffffff,
			  (uint32_t)(SPR_Reservation_Key & 0xffffffff));

	switch (SA) {
	case 0: /* REGISTER */
		if (SPR_Reservation_Key) {
			if (RK == SPR_Reservation_Key) {
				if (SARK) {
					SPR_Reservation_Key = SARK;
				} else {
					SPR_Reservation_Key	 = 0UL;
					SPR_Reservation_Type = 0;
				}
				SPR_Reservation_Generation++;
			} else {
				*sam_stat = SAM_STAT_RESERVATION_CONFLICT;
			}
		} else {
			if (RK) {
				*sam_stat = SAM_STAT_RESERVATION_CONFLICT;
			} else {
				SPR_Reservation_Key = SARK;
				SPR_Reservation_Generation++;
			}
		}
		break;
	case 1: /* RESERVE */
		if (SPR_Reservation_Key)
			if (RK == SPR_Reservation_Key)
				if (TYPE == SPR_EXCLUSIVE_ACCESS) {
					SPR_Reservation_Type = TYPE;
					break;
				}
		*sam_stat = SAM_STAT_RESERVATION_CONFLICT;
		break;
	case 2: /* RELEASE */
		if (SPR_Reservation_Key)
			if (RK == SPR_Reservation_Key)
				if (TYPE == SPR_EXCLUSIVE_ACCESS) {
					SPR_Reservation_Type = 0;
					break;
				}
		*sam_stat = SAM_STAT_RESERVATION_CONFLICT;
		break;
	case 3: /* CLEAR */
		if (!SPR_Reservation_Key) {
			*sam_stat = SAM_STAT_RESERVATION_CONFLICT;
		} else {
			if (RK == SPR_Reservation_Key) {
				SPR_Reservation_Key	 = 0UL;
				SPR_Reservation_Type = 0;
				SPR_Reservation_Generation++;
			} else {
				*sam_stat = SAM_STAT_RESERVATION_CONFLICT;
			}
		}
		break;
	case 4: /* PREEMT */
	case 5: /* PREEMPT AND ABORT */
		/* this is pretty weird,
		 * in that we can only have a single key registered,
		 * so preempt is pretty simplified */
		if ((!SPR_Reservation_Key) && (!RK) && (!SARK)) {
			*sam_stat = SAM_STAT_RESERVATION_CONFLICT;
		} else {
			if (SPR_Reservation_Type) {
				if (SARK == SPR_Reservation_Key) {
					SPR_Reservation_Key	 = RK;
					SPR_Reservation_Type = TYPE;
					SPR_Reservation_Generation++;
				}
			} else {
				if (SARK == SPR_Reservation_Key) {
					SPR_Reservation_Key = 0UL;
					SPR_Reservation_Generation++;
				}
			}
		}

		break;
	case 6: /* REGISTER AND IGNORE EXISTING KEY */
		if (SPR_Reservation_Key) {
			if (SARK) {
				SPR_Reservation_Key = SARK;
			} else {
				SPR_Reservation_Key	 = 0UL;
				SPR_Reservation_Type = 0;
			}
		} else {
			SPR_Reservation_Key = SARK;
		}
		SPR_Reservation_Generation++;
		break;
	case 7: /* REGISTER AND MOVE */
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, NULL, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	default:
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, NULL, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
		break;
	}
	MHVTL_DBG(2, "Reservation key now: 0x%.8x 0x%.8x",
			  (uint32_t)(SPR_Reservation_Key >> 32) & 0xffffffff,
			  (uint32_t)(SPR_Reservation_Key & 0xffffffff));
	return *sam_stat;
}

/*
 * Process PERSITENT RESERVE IN scsi command
 */
uint8_t resp_spc_pri(uint8_t *cdb, struct mhvtl_ds *dbuf_p) {
	uint16_t	alloc_len;
	uint16_t	SA;
	uint8_t	   *buf		 = (uint8_t *)dbuf_p->data;
	uint8_t	   *sam_stat = &dbuf_p->sam_stat;
	uint8_t		sam_status;
	struct s_sd sd;

	SA = cdb[1] & 0x1f;

	alloc_len = get_unaligned_be16(&cdb[7]);

	memset(buf, 0, alloc_len); /* Clear memory */

	MHVTL_DBG(1, "service action: %d", SA);

	sam_status = SAM_STAT_GOOD;
	switch (SA) {
	case 0: /* READ KEYS */
		put_unaligned_be32(SPR_Reservation_Generation, &buf[0]);
		if (!SPR_Reservation_Key) {
			dbuf_p->sz = 8;
			break;
		}
		buf[7] = 8;
		put_unaligned_be64(SPR_Reservation_Key, &buf[8]);
		dbuf_p->sz = 16;
		break;
	case 1: /* READ RESERVATON */
		put_unaligned_be32(SPR_Reservation_Generation, &buf[0]);
		if (!SPR_Reservation_Type) {
			dbuf_p->sz = 8;
			break;
		}
		buf[7] = 16;
		put_unaligned_be64(SPR_Reservation_Key, &buf[8]);
		buf[21]	   = SPR_Reservation_Type;
		dbuf_p->sz = 24;
		break;
	case 2: /* REPORT CAPABILITIES */
		buf[1]	   = 8;
		/* CRH=0: this device does not implement the SPC-3 (5.6.3) compatible
		 * reservation handling exceptions for RESERVE/RELEASE that CRH=1 would
		 * promise. TMV=1 (buf[3]) with a type mask (buf[4]) of Exclusive
		 * Access only (0x08) -- the one type PR OUT RESERVE/RELEASE accept. */
		buf[2]	   = 0x00;
		buf[3]	   = 0x80;
		buf[4]	   = 0x08;
		dbuf_p->sz = 8;
		break;
	case 3: /* READ FULL STATUS */
		/* One registrant at most: its key, whether it holds the reservation,
		 * and a SAS TransportID of 24 bytes */
		put_unaligned_be32(SPR_Reservation_Generation, &buf[0]);
		if (!SPR_Reservation_Key) {
			dbuf_p->sz = 8;
			break;
		}
		if (alloc_len < 56) {
			buf[7]	   = 48;
			dbuf_p->sz = alloc_len < 8 ? alloc_len : 8;
			break;
		}
		buf[7] = 48;
		put_unaligned_be64(SPR_Reservation_Key, &buf[8]);
		if (SPR_Reservation_Type) {
			buf[20] = 0x01; /* R_HOLDER */
			buf[21] = SPR_Reservation_Type;
		}
		put_unaligned_be32(24, &buf[28]);
		buf[32]	   = 0x06; /* protocol identifier: SAS */
		dbuf_p->sz = 56;
		break;
	default:
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 1;
		dbuf_p->sz		 = 0;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		sam_status = SAM_STAT_CHECK_CONDITION;
		break;
	}
	return sam_status;
}

uint8_t spc_tur(struct scsi_cmd *cmd) {
	MHVTL_DBG(1, "** %s (%ld) %s **", "TEST UNIT READY : Returning => ",
			  (long)cmd->dbuf_p->serialNo,
			  (cmd->lu->online) ? "Online" : "Offline");
	if (cmd->lu->online)
		return SAM_STAT_GOOD;

	sam_not_ready(NO_ADDITIONAL_SENSE, &cmd->dbuf_p->sam_stat);
	return SAM_STAT_CHECK_CONDITION;
}

uint8_t spc_illegal_op(struct scsi_cmd *cmd) {
	uint8_t	   *sam_stat = &cmd->dbuf_p->sam_stat;
	struct s_sd sd;

	MHVTL_DBG(1, "UNSUPPORTED OP CODE **");

	sd.byte0		 = SKSV | CD;
	sd.field_pointer = 0; /* byte 0 in cdb is invalid (the op code) */

	sam_illegal_request(E_INVALID_OP_CODE, &sd, sam_stat);

	return SAM_STAT_CHECK_CONDITION;
}

uint8_t spc_request_sense(struct scsi_cmd *cmd) {
	uint8_t *sense_buf = (uint8_t *)cmd->dbuf_p->sense_buf;
	uint8_t *cdb	   = cmd->scb;

	MHVTL_DBG(1, "REQUEST SENSE (%ld) : KEY/ASC/ASCQ "
				 "[0x%02x 0x%02x 0x%02x]"
				 " Filemark: %s, EOM: %s, ILI: %s",
			  (long)cmd->dbuf_p->serialNo,
			  sense_buf[2] & 0x0f,
			  sense_buf[12],
			  sense_buf[13],
			  (sense_buf[2] & SD_FILEMARK) ? "yes" : "no",
			  (sense_buf[2] & SD_EOM) ? "yes" : "no",
			  (sense_buf[2] & SD_ILI) ? "yes" : "no");

	assert(cmd->dbuf_p->data);
	/* Clear out the request sense flag */
	cmd->dbuf_p->sam_stat = 0;

	/* set buf size */
	cmd->dbuf_p->sz = min(cdb[4], (uint8_t)SENSE_BUF_SIZE);
	memcpy(cmd->dbuf_p->data, sense_buf, cmd->dbuf_p->sz);
	memset(sense_buf, 0, 18); /* First 18bytes contain usual suspect */
	sense_buf[0] = SD_CURRENT_INFORMATION_FIXED;
	return SAM_STAT_GOOD;
}

/*
 * Log Select
 *
 * Set the logs to a known state.
 *
 * Currently a no-op
 */
static char LOG_SELECT_00[] = "Current threshold values";
static char LOG_SELECT_01[] = "Current cumulative values";
static char LOG_SELECT_10[] = "Default threshold values";
static char LOG_SELECT_11[] = "Default cumulative values";

uint8_t spc_log_select(struct scsi_cmd *cmd) {
	uint8_t	   *cdb		 = cmd->scb;
	uint8_t	   *sam_stat = &cmd->dbuf_p->sam_stat;
	char		sp		 = cdb[1] & 0x1; /* Save Parameters */
	char		pcr		 = cdb[1] & 0x2; /* Parameter Code Reset */
	uint16_t	parmList;
	char	   *parmString = "Undefined";
	struct s_sd sd;

	parmList = get_unaligned_be16(&cdb[7]); /* bytes 7 & 8 are parm list. */

	MHVTL_DBG(1, "LOG SELECT (%ld)%s **",
			  (long)cmd->dbuf_p->serialNo,
			  (pcr) ? " : Parameter Code Reset " : "");
	if (sp) {
		MHVTL_DBG(1, " Log Select - Save Parameters not supported");
		sd.byte0		 = SKSV | CD | BPV | 1; /* bit 1 */
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	if (pcr) {			/* Check for Parameter code reset */
		if (parmList) { /* If non-zero, error */
			sd.byte0		 = SKSV | CD;
			sd.field_pointer = 7;
			sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd,
								sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
		switch ((cdb[2] & 0xc0) >> 6) {
		case 0:
			parmString = LOG_SELECT_00;
			break;
		case 1:
			parmString = LOG_SELECT_01;
			break;
		case 2:
			parmString = LOG_SELECT_10;
			break;
		case 3:
			parmString = LOG_SELECT_11;
			break;
		}
		MHVTL_DBG(1, "  %s", parmString);
	}
	return SAM_STAT_GOOD;
}

/*
 * Validate an element address assignment page (1Dh) supplied by MODE
 * SELECT against the current one.
 *
 * SMC-2 7.3.3 requires two things of a media changer: the element counts
 * may not exceed the values reported by MODE SENSE, and the four address
 * ranges may not overlap, since every element needs a unique address.
 *
 * 'req' and 'cur' point at the page code byte of the requested and the
 * current page. Returns 0 if acceptable, otherwise the sense code, with
 * the offending byte offset within the page stored in *bad.
 */
static int check_element_address_page(uint8_t *req, uint8_t *cur, int *bad) {
	/* Field offsets within the page: address then count, per type */
	static const int addr_off[] = {2, 6, 10, 14};
	static const int cnt_off[]	= {4, 8, 12, 16};
	uint32_t		 start[4], count[4];
	int				 i, j;

	for (i = 0; i < 4; i++) {
		start[i] = get_unaligned_be16(&req[addr_off[i]]);
		count[i] = get_unaligned_be16(&req[cnt_off[i]]);

		if (count[i] > get_unaligned_be16(&cur[cnt_off[i]])) {
			*bad = cnt_off[i];
			return E_PARAMETER_VALUE_INVALID;
		}
	}

	for (i = 0; i < 4; i++) {
		if (!count[i])
			continue;
		for (j = i + 1; j < 4; j++) {
			if (!count[j])
				continue;
			if (start[i] < start[j] + count[j] &&
				start[j] < start[i] + count[i]) {
				*bad = addr_off[j];
				return E_INVALID_ELEMENT_ADDR;
			}
		}
	}

	return 0;
}

/*
 * Process the MODE_SELECT command
 */
uint8_t spc_mode_select(struct scsi_cmd *cmd) {
	struct mhvtl_ds *dbuf_p	  = cmd->dbuf_p;
	uint8_t			*cdb	  = cmd->scb;
	uint8_t			*buf	  = (uint8_t *)dbuf_p->data;
	uint8_t			*sam_stat = &dbuf_p->sam_stat;
	struct mode		*mp;
	struct s_sd		 sd;
	int				 mode_param_h_sz;
	int				 block_descriptor_len;
	int				 count;
	int				 i;
	int				 ec;
	int				 bad;

	switch (cdb[0]) {
	case MODE_SELECT:
		dbuf_p->sz		= cdb[4];
		mode_param_h_sz = 4;
		break;
	case MODE_SELECT_10:
		dbuf_p->sz		= get_unaligned_be16(&cdb[7]);
		mode_param_h_sz = 8;
		break;
	default:
		dbuf_p->sz		= 0;
		mode_param_h_sz = 0;
	}

	MHVTL_DBG(1, "MODE SELECT %d (%ld) **",
			  (cdb[0] == MODE_SELECT) ? 6 : 10,
			  (long)dbuf_p->serialNo);

	if (cdb[1] & 0x01) { /* SP (Save Pages): saved mode pages not supported.
			      * Match the tape path (ssc_mode_select) which rejects
			      * this with INVALID FIELD IN CDB. */
		sd.byte0		 = SKSV | CD | BPV | 1;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	if (!dbuf_p->sz) /* Nothing to apply */
		return SAM_STAT_GOOD;

	count = retrieve_CDB_data(cmd->cdev, dbuf_p);
	if (count < mode_param_h_sz) {
		sam_illegal_request(E_PARAMETER_LIST_LENGTH_ERR, NULL, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	if (cdb[0] == MODE_SELECT)
		block_descriptor_len = buf[3];
	else
		block_descriptor_len = get_unaligned_be16(&buf[6]);

	i = mode_param_h_sz + block_descriptor_len;

	while (i + 2 <= count) {
		uint8_t page	= buf[i] & 0x3f;
		uint8_t subpage = 0;
		int		page_len;
		int		hdr;

		if (buf[i] & 0x40) { /* SPF - sub page format */
			if (i + 4 > count)
				break;
			subpage	 = buf[i + 1];
			page_len = get_unaligned_be16(&buf[i + 2]);
			hdr		 = 4;
		} else {
			page_len = buf[i + 1];
			hdr		 = 2;
		}

		if (i + hdr + page_len > count) {
			sam_illegal_request(E_PARAMETER_LIST_LENGTH_ERR, NULL,
								sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}

		mp = lookup_mode_pg(&cmd->lu->mode_pg, page, subpage);
		if (!mp) {
			MHVTL_DBG(1, "MODE SELECT of unsupported page 0x%02x/0x%02x",
					  page, subpage);
			sd.byte0		 = SKSV | BPV | 7;
			sd.field_pointer = i;
			sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd,
								sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}

		if (page == MODE_ELEMENT_ADDRESS && !subpage &&
			page_len + hdr >= 18) {
			bad = 0;
			ec	= check_element_address_page(&buf[i],
											 mp->pcodePointer, &bad);
			if (ec) {
				MHVTL_DBG(1, "Bad element address assignment page");
				sd.byte0		 = SKSV | BPV | 7;
				sd.field_pointer = i + bad;
				sam_illegal_request(ec, &sd, sam_stat);
				return SAM_STAT_CHECK_CONDITION;
			}
		}

		/* The changeable bitmap decides what a host may alter. mhvtl
		 * builds every page from its configuration, so a request to
		 * change a field that is not marked changeable is refused
		 * rather than silently ignored.
		 */
		{
			int n = min(page_len + hdr, mp->pcodeSize);
			int k;

			for (k = hdr; k < n; k++) {
				uint8_t diff = buf[i + k] ^ mp->pcodePointer[k];

				if (diff & ~mp->pcodePointerBitMap[k]) {
					MHVTL_DBG(1, "Page 0x%02x byte %d not changeable",
							  page, k);
					sd.byte0		 = SKSV | BPV | 7;
					sd.field_pointer = i + k;
					sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd,
										sam_stat);
					return SAM_STAT_CHECK_CONDITION;
				}
				mp->pcodePointer[k] =
					(mp->pcodePointer[k] & ~mp->pcodePointerBitMap[k]) |
					(buf[i + k] & mp->pcodePointerBitMap[k]);
			}
		}

		i += hdr + page_len;
	}

	return SAM_STAT_GOOD;
}

/*
 * Add data for pcode to buffer pointed to by p
 * Return: Number of chars moved.
 */
static int add_pcode(struct mode *m, uint8_t pc, uint8_t *p) {
	if (pc == 1) /* Report Changeable bitmap */
		memcpy(p, m->pcodePointerBitMap, m->pcodeSize);
	else if (pc >= 2 && m->pcodePointerDefault) /* Default or Saved values */
		memcpy(p, m->pcodePointerDefault, m->pcodeSize);
	else /* Report Current values (pc 0; pc 2/3 before defaults are frozen) */
		memcpy(p, m->pcodePointer, m->pcodeSize);
	return m->pcodeSize;
}

/*
 * Does the emulated device report saved mode values (MODE SENSE PC=11b)?
 */
static int lu_reports_saved_mode_pages(struct lu_phy_attr *lu) {
	switch (lu->ptype) {
	case TYPE_TAPE:
		return ((struct priv_lu_ssc *)lu->lu_private)->pm->drive_supports_saved_mode_pages;
	case TYPE_MEDIUM_CHANGER:
		return ((struct smc_priv *)lu->lu_private)->pm->library_supports_saved_mode_pages;
	}
	return 0;
}

/*
 * Build mode sense data into *buf
 * Return SAM STATUS
 */
uint8_t spc_mode_sense(struct scsi_cmd *cmd) {
	int					pc, pcode, subpcode;
	int					alloc_len, msense_6;
	int					len	   = 0;
	int					offset = 0;
	uint8_t			   *ap;
	struct mode		   *smp; /* Struct mode pointer... */
	struct priv_lu_ssc *ssc;
	int					i, j;
	int					WriteProtect = 0;
	struct s_sd			sd;

	uint8_t			 *buf	   = (uint8_t *)cmd->dbuf_p->data;
	uint8_t			 *scb	   = cmd->scb;
	uint8_t			 *sam_stat = &cmd->dbuf_p->sam_stat;
	struct list_head *m		   = &cmd->lu->mode_pg;

	if (cmd->lu->ptype == TYPE_TAPE) {
		ssc			 = cmd->lu->lu_private;
		WriteProtect = ssc->MediaWriteProtect;
	}

#ifdef MHVTL_DEBUG
	char *pcString[] = {
		"Current values",
		"Changeable values",
		"Default values",
		"Saved values",
	};
#endif

	/* Disable Block Descriptors */
	uint8_t blockDescriptorLen = (scb[1] & 0x8) ? 0 : 8;

	/*
	 pc => page control
		00 -> 0: Report Current values
		01 -> 1: Report Changeable values
		10 -> 2: Report Default values
		11 -> 3: Report Saved values
	*/
	pc = (scb[2] & 0xc0) >> 6;
	/* pcode -> Page Code */
	pcode	 = scb[2] & 0x3f;
	subpcode = scb[3];
	msense_6 = (MODE_SENSE == scb[0]);

	alloc_len = msense_6 ? scb[4] : ((scb[7] << 8) | scb[8]);
	offset	  = msense_6 ? 4 : 8;

	MHVTL_DBG(1, "MODE SENSE %d (%ld) **",
			  (msense_6) ? 6 : 10,
			  (long)cmd->dbuf_p->serialNo);
	MHVTL_DBG(2, " Page Control     : %s(0x%02x)",
			  pcString[pc], pc);
	MHVTL_DBG(2, " Page/Subpage Code: 0x%02x/0x%02x", pcode, subpcode);
	MHVTL_DBG(2, " %s Block Descriptor",
			  (blockDescriptorLen) ? "Report" : "Disable");
	MHVTL_DBG(2, " Allocation len   : %d", alloc_len);

	/*
	 * mhVTL never saves mode pages (MODE SELECT rejects SP=1), so the
	 * saved values are the power-on values, i.e. the frozen defaults.
	 * Devices that support saved values report them; IBM LTO drives do
	 * (GA32-0928-07 4.7.2 and Table 14, p.41-42) and IBM i asks for them.
	 * Everyone else gets SAVING PARAMETERS NOT SUPPORTED as SPC-4 requires
	 * of a device that does not implement saved values.
	 */
	if (0x3 == pc && !lu_reports_saved_mode_pages(cmd->lu)) {
		MHVTL_DBG(2, "Reporting on Saved Values not supported");
		sam_illegal_request(E_SAVING_PARMS_UNSUP, NULL, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	if (pcode == 0x3f && (subpcode != 0x0 && subpcode != 0xff)) {
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 3;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	memset(buf, 0, alloc_len); /* Set return data to null */

	offset += blockDescriptorLen;
	ap = buf + offset;

	switch (pcode) {
	case 0:
		len = 0;
		break;
	case 0x3f:
		/* Walk thru all possibilities */
		if (subpcode == 0) {
			for (i = 1; i < 0x3f; i++) {
				smp = lookup_mode_pg(m, i, subpcode);
				if (smp)
					len += add_pcode(smp, pc,
									 (uint8_t *)ap + len);
			}
		} else { /* 0x01 - 0xfe are reserved. Should only be 0xff */
			for (i = 1; i < 0x3f; i++) {
				for (j = 0; j < 0xff; j++) {
					smp = lookup_mode_pg(m, i, j);
					if (smp)
						len += add_pcode(smp, pc,
										 (uint8_t *)ap + len);
				}
			}
		}
		break;
	default:
		if (subpcode == 0xff) { /* All sub-pcodes for this pcode */
			for (i = 0; i < 0xff; i++) {
				smp = lookup_mode_pg(m, pcode, i);
				if (smp)
					len += add_pcode(smp, pc,
									 (uint8_t *)ap + len);
			}
		} else {
			smp = lookup_mode_pg(m, pcode, subpcode);
			if (smp)
				len = add_pcode(smp, pc, (uint8_t *)ap);
		}
		break;
	}

	offset += len;

	if (pcode != 0)		/* 0 = No page code requested */
		if (0 == len) { /* Page not found.. */
			MHVTL_DBG(2, "Unknown mode page: 0x%02x sub-page code: 0x%02x",
					  pcode, subpcode);
			sd.byte0		 = SKSV | CD;
			sd.field_pointer = 2; /* Byte 2 page code */
			sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}

	/* Fill in header.. */
	if (msense_6) {
		buf[0] = offset - 1; /* size - sizeof(buf[0]) field */
		buf[1] = cmd->lu->mode_media_type;
		buf[2] = (WriteProtect ? 0x80 : 0x00) | 0x10;
		buf[3] = blockDescriptorLen;
		/* If the length > 0, copy Block Desc. */
		if (blockDescriptorLen) {
			switch (pc) {
			case 0:
			case 2:
			case 3:
				memcpy(&buf[4], modeBlockDescriptor,
					   blockDescriptorLen);
				break;
			case 1:
				buf[9]	= 0xff;
				buf[10] = 0xff;
				buf[11] = 0xff;
				break;
			}
		}
	} else {
		put_unaligned_be16(offset - 2, &buf[0]);
		buf[2] = cmd->lu->mode_media_type;
		buf[3] = (WriteProtect ? 0x80 : 0x00) | 0x10;
		put_unaligned_be16(blockDescriptorLen, &buf[6]);
		/* If the length > 0, copy Block Desc. */
		if (blockDescriptorLen) {
			switch (pc) {
			case 0:
			case 2:
			case 3:
				memcpy(&buf[8], modeBlockDescriptor,
					   blockDescriptorLen);
				break;
			case 1:
				buf[13] = 0xff;
				buf[14] = 0xff;
				buf[15] = 0xff;
				break;
			}
		}
	}

#ifdef MHVTL_DEBUG
	if (debug) {
		printf("mode sense: Returning %d bytes\n", offset);
		hex_dump(buf, offset);
	}
#endif

	cmd->dbuf_p->sz = offset;

	return SAM_STAT_GOOD;
}

uint8_t spc_release(struct scsi_cmd *cmd) {
	MHVTL_DBG(1, "RELEASE UNIT (%ld) **", (long)cmd->dbuf_p->serialNo);
	return SAM_STAT_GOOD;
}

uint8_t spc_reserve(struct scsi_cmd *cmd) {
	MHVTL_DBG(1, "RESERVE UNIT (%ld) **", (long)cmd->dbuf_p->serialNo);
	return SAM_STAT_GOOD;
}

uint8_t spc_send_diagnostics(struct scsi_cmd *cmd) {
	MHVTL_DBG(1, "SEND DIAGNOSTICS (%ld) **", (long)cmd->dbuf_p->serialNo);
	return SAM_STAT_GOOD;
}

uint8_t spc_recv_diagnostics(struct scsi_cmd *cmd) {
	uint8_t	   *data;
	uint8_t		pc;
	uint8_t	   *sam_stat = &cmd->dbuf_p->sam_stat;
	struct s_sd sd;

	MHVTL_DBG(1, "RECEIVE DIAGNOSTIC (%ld) **",
			  (long)cmd->dbuf_p->serialNo);

	if (cmd->scb[1] & 0x01) { /* Page Code Valid bit */
		pc = cmd->scb[2];

		MHVTL_DBG(3, "Page code: %d", pc);
		if (pc == 0) {
			data = cmd->dbuf_p->data;

			memset(data, 0, 10); /* Clear any junk */
			put_unaligned_be16(1, &data[2]);
			cmd->dbuf_p->sz = 5;

			return SAM_STAT_GOOD;
		}
	}

	sd.byte0		 = SKSV | CD;
	sd.field_pointer = 1;
	cmd->dbuf_p->sz	 = 0;
	sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
	return SAM_STAT_CHECK_CONDITION;
}

uint8_t spc_read_buffer(struct scsi_cmd *cmd) {
	/* 	uint8_t *cdb = cmd->scb;
		uint8_t *sam_stat = &cmd->dbuf_p->sam_stat;

		uint8_t mode = cdb[1] & 0x11111;
		uint8_t buf_id = cdb[2];
		uint16_t buf_offset = get_unaligned_be16(&cdb[3]);
		uint16_t alloc_length = get_unaligned_be16(&cdb[6]); */

	return SAM_STAT_GOOD;
}

/*
 * Update ops[xx] with new/updated/custom function 'f'.
 *
 * Personality modules add and remove commands at start up, so the marker
 * REPORT SUPPORTED OPERATION CODES reports is kept in step here.
 */
void register_ops(struct lu_phy_attr *lu, int op,
				  void *f, void *g, void *h) {
	lu->scsi_ops->ops[op].cmd_perform	   = f;
	lu->scsi_ops->ops[op].pre_cmd_perform  = g;
	lu->scsi_ops->ops[op].post_cmd_perform = h;
	lu->scsi_ops->ops[op].timeout		   = MHVTL_DEF_CMD_TIMEOUT;
}

/* Remove a command a personality does not implement. Kept separate from
 * register_ops() so supportedness never rests on comparing function pointers
 * across the shared library boundary, which -Bsymbolic-functions breaks.
 */
void unregister_ops(struct lu_phy_attr *lu, int op) {
	lu->scsi_ops->ops[op].cmd_perform	   = spc_illegal_op;
	lu->scsi_ops->ops[op].pre_cmd_perform  = NULL;
	lu->scsi_ops->ops[op].post_cmd_perform = NULL;
	lu->scsi_ops->ops[op].timeout		   = 0;
}

/* REPORT SUPPORTED OPERATION CODES reports a CDB length per op code. Derive it
 * from the group code (SPC-6 4.3.4) rather than keeping a second table.
 */
static int cdb_len_from_opcode(uint8_t op) {
	switch (op >> 5) {
	case 0:
		return 6;
	case 1:
	case 2:
		return 10;
	case 4:
		return 16;
	case 5:
		return 12;
	default:
		/* 3 is reserved and 6 and 7 are vendor specific, so there is no
		 * defined length. mhvtl's only such command is INITIALIZE ELEMENT
		 * STATUS WITH RANGE (0xe7), which SMC gives a 10 byte CDB.
		 */
		return 10;
	}
}

/* One 'command timeouts descriptor' (SPC-6 6.34.2), always emitted because the
 * only initiator that asks - LTFS - sets RCTD and rejects 8 byte descriptors.
 */
static void rsoc_timeout_descriptor(uint8_t *p, uint32_t timeout) {
	put_unaligned_be16(0x000a, &p[0]); /* descriptor length */
	put_unaligned_be32(timeout, &p[4]);	 /* nominal timeout */
	put_unaligned_be32(timeout, &p[8]);	 /* recommended timeout */
}

#define RSOC_TIMEOUT_DESC_SZ 12
#define RSOC_MAX_SA			 8

/* Operation codes whose CDB byte 1 carries a service action, with the actions
 * this implementation answers. The timestamp service actions are handled by
 * the tape daemon only, so they are reported for sequential access devices
 * alone. Returns the number of actions, 0 for a plain operation code.
 */
static int rsoc_service_actions(struct lu_phy_attr *lu, uint8_t op,
								uint16_t *sa) {
	int		 n = 0;
	uint16_t a;

	switch (op) {
	case PERSISTENT_RESERVE_IN:
		for (a = 0; a <= 3; a++) /* READ KEYS to READ FULL STATUS */
			sa[n++] = a;
		break;
	case PERSISTENT_RESERVE_OUT:
		for (a = 0; a <= 6; a++) /* REGISTER to REGISTER AND IGNORE */
			sa[n++] = a;
		break;
	case READ_POSITION:
		if (lu->ptype == TYPE_TAPE) {
			sa[n++] = 0x00; /* short form - block id */
			sa[n++] = 0x01; /* short form - vendor specific */
			sa[n++] = 0x06; /* long form */
			sa[n++] = 0x08; /* extended form */
		}
		break;
	case READ_ATTRIBUTE:
		if (lu->ptype == TYPE_TAPE) {
			sa[n++] = 0x00; /* attribute values */
			sa[n++] = 0x01; /* attribute list */
			sa[n++] = 0x03; /* partition list */
		}
		break;
	case 0xa3: /* MAINTENANCE IN */
		sa[n++] = REPORT_SUPPORTED_OPCODES;
		if (lu->ptype == TYPE_TAPE)
			sa[n++] = REPORT_TIMESTAMP;
		break;
	case 0xa4: /* MAINTENANCE OUT */
		if (lu->ptype == TYPE_TAPE)
			sa[n++] = SET_TIMESTAMP;
		break;
	case 0xab: /* SERVICE ACTION IN (12) */
		sa[n++] = 0x01; /* READ MEDIA SERIAL NUMBER */
		break;
	}
	return n;
}

static uint8_t *rsoc_descriptor(uint8_t *p, uint8_t op, uint16_t sa,
								int servactv, int rctd, uint32_t timeout) {
	int desc_sz = rctd ? 8 + RSOC_TIMEOUT_DESC_SZ : 8;

	memset(p, 0, desc_sz);
	p[0] = op;
	put_unaligned_be16(sa, &p[2]);
	p[5] = (rctd ? 0x02 : 0x00) | (servactv ? 0x01 : 0x00);
	put_unaligned_be16(cdb_len_from_opcode(op), &p[6]);
	if (rctd)
		rsoc_timeout_descriptor(&p[8], timeout);

	return p + desc_sz;
}

static int rsoc_all_commands(struct lu_phy_attr *lu, uint8_t *data, int rctd) {
	uint8_t *p = &data[4];
	uint16_t sa[RSOC_MAX_SA];
	int		 op, nsa, i;

	for (op = 0; op < 256; op++) {
		if (!lu->scsi_ops->ops[op].timeout)
			continue;

		/* One descriptor per service action for the commands that have
		 * them, as SPC requires, and one plain descriptor otherwise.
		 */
		nsa = rsoc_service_actions(lu, op, sa);
		if (nsa)
			for (i = 0; i < nsa; i++)
				p = rsoc_descriptor(p, op, sa[i], 1, rctd,
									lu->scsi_ops->ops[op].timeout);
		else
			p = rsoc_descriptor(p, op, 0, 0, rctd,
								lu->scsi_ops->ops[op].timeout);
	}

	put_unaligned_be32(p - &data[4], &data[0]);
	return p - data;
}

static int rsoc_one_command(struct lu_phy_attr *lu, uint8_t *data, uint8_t op,
							int rctd, int supported) {
	uint32_t timeout = lu->scsi_ops->ops[op].timeout;
	int		 cdb_len = cdb_len_from_opcode(op);
	int		 sz		 = 4 + cdb_len;
	int		 i;

	memset(data, 0, sz + RSOC_TIMEOUT_DESC_SZ);

	/* SUPPORT is 011b 'supported per a SCSI standard' or 001b 'not supported',
	 * with CTDP set only when a timeouts descriptor is appended.
	 */
	data[1] = (supported ? 0x03 : 0x01) | (rctd ? 0x80 : 0x00);
	put_unaligned_be16(cdb_len, &data[2]);
	data[4] = op;
	for (i = 5; i < 4 + cdb_len; i++)
		data[i] = 0xff; /* every CDB bit may be set */

	if (rctd) {
		rsoc_timeout_descriptor(&data[sz], timeout);
		sz += RSOC_TIMEOUT_DESC_SZ;
	}

	return sz;
}

static uint8_t rsoc_invalid_field(struct scsi_cmd *cmd, int field_pointer) {
	struct s_sd sd;

	sd.byte0		 = SKSV | CD;
	sd.field_pointer = field_pointer;
	cmd->dbuf_p->sz	 = 0;
	sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, &cmd->dbuf_p->sam_stat);
	return SAM_STAT_CHECK_CONDITION;
}

uint8_t spc_report_supported_opcodes(struct scsi_cmd *cmd) {
	uint8_t	   *cdb		 = cmd->scb;
	uint8_t	   *sam_stat = &cmd->dbuf_p->sam_stat;
	uint8_t	   *data	 = cmd->dbuf_p->data;
	uint32_t	alloc_len = get_unaligned_be32(&cdb[6]);
	int			rctd	  = cdb[2] & 0x80;
	uint8_t		op		  = cdb[3];
	uint16_t	reqsa	  = get_unaligned_be16(&cdb[4]);
	uint16_t	sa[RSOC_MAX_SA];
	int			nsa, i, supported;
	int			sz;

	MHVTL_DBG(1, "REPORT SUPPORTED OPERATION CODES (%ld) **",
			  (long)cmd->dbuf_p->serialNo);

	nsa = rsoc_service_actions(cmd->lu, op, sa);

	switch (cdb[2] & 0x07) {
	case 0x00: /* All commands */
		sz = rsoc_all_commands(cmd->lu, data, rctd);
		break;
	case 0x01: /* One command; invalid for commands with service actions */
		if (nsa)
			return rsoc_invalid_field(cmd, 2);
		sz = rsoc_one_command(cmd->lu, data, op, rctd,
							  cmd->lu->scsi_ops->ops[op].timeout != 0);
		break;
	case 0x02: /* One command and service action; invalid without them */
	case 0x03: /* As 0x02 when there are service actions, else as 0x01 */
		if (!nsa) {
			if ((cdb[2] & 0x07) == 0x02)
				return rsoc_invalid_field(cmd, 2);
			if (reqsa)
				return rsoc_invalid_field(cmd, 4);
			sz = rsoc_one_command(cmd->lu, data, op, rctd,
								  cmd->lu->scsi_ops->ops[op].timeout != 0);
			break;
		}
		supported = 0;
		if (cmd->lu->scsi_ops->ops[op].timeout)
			for (i = 0; i < nsa; i++)
				if (sa[i] == reqsa)
					supported = 1;
		sz = rsoc_one_command(cmd->lu, data, op, rctd, supported);
		break;
	default:
		return rsoc_invalid_field(cmd, 2);
	}

	cmd->dbuf_p->sz = min((uint32_t)sz, alloc_len);
	*sam_stat		= SAM_STAT_GOOD;
	return SAM_STAT_GOOD;
}

/* MAINTENANCE IN service action dispatch for device types that have no
 * type-specific handler of their own.
 */
uint8_t spc_maintenance_in(struct scsi_cmd *cmd) {
	uint8_t service_action = cmd->scb[1] & 0x1f;

	switch (service_action) {
	case REPORT_SUPPORTED_OPCODES:
		return spc_report_supported_opcodes(cmd);
	default:
		/* The op code is valid, the service action is not */
		MHVTL_DBG(1, "MAINTENANCE IN, unsupported service action 0x%02x",
				  service_action);
		return rsoc_invalid_field(cmd, 1);
	}
}