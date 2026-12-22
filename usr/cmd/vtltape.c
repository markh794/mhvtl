/*
 * This daemon is the SCSI SSC target (Sequential device - tape drive)
 * portion of the vtl package.
 *
 * The vtl package consists of:
 *   a kernel module (vlt.ko) - Currently on 2.6.x Linux kernel support.
 *   SCSI target daemons for both SMC and SSC devices.
 *
 * Copyright (C) 2005 - 2025 Mark Harvey       markh794@gmail.com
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

 * v0.1 -> Proof (proof of concept) that this may actually work (just)
 * v0.2 -> Get queueCommand() callback working -
 *         (Note to self: Sleeping in kernel is bad!)
 * v0.3 -> Message queues + make into daemon
 *	   changed lseek to lseek64
 * v0.4 -> First copy given to anybody,
 * v0.10 -> First start of a Solaris x86 port.. Still underway.
 * v0.11 -> First start of a Linux 2.4 kernel port.. Still underway.
 *	    However I'm scrapping this kfifo stuff and passing a pointer
 *	    and using copy{to|from}_user routines instead.
 * v0.12 -> Forked into 'stable' (0.12) and 'devel' (0.13).
 *          My current thinking : This is a dead end anyway.
 *          An iSCSI target done in user-space is now my perferred solution.
 *          This means I don't have to do any kernel level drivers
 *          and leaverage the hosts native iSCSI initiator.
 * 0.14 13 Feb 2008
 *	Since ability to define device serial number, increased ver from
 *	0.12 to 0.14
 *
 * 0.16 Jun 2009
 *	Moved SCSI Inquiry into user-space.
 *	SCSI lu are created/destroyed as the daemon is started/shutdown
 */

#define _FILE_OFFSET_BITS 64
#define _XOPEN_SOURCE	  500

#define __STDC_FORMAT_MACROS /* for PRId64 */

#include <unistd.h>
#include <sys/ipc.h>
#include <string.h>
#include <sys/msg.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <strings.h>
#include <syslog.h>
#include <inttypes.h>
#include <signal.h>
#include <ctype.h>
#include "mhvtl_list.h"
#include "be_byteshift.h"
#include "vtl_common.h"
#include "mhvtl_scsi.h"
#include "q.h"
#include "logging.h"
#include "vtllib.h"
#include "vtlcart.h"
#include "spc.h"
#include "ssc.h"
#include "mhvtl_log.h"
#include "mode.h"
#include "transport.h"
#include "mhvtl_crypto.h"

char mhvtl_driver_name[] = "vtltape";

/* Variables for simple, logical only SCSI Encryption system.
 * app_encryption_state is defined in the library (vtllib.c) and declared
 * extern in vtllib.h; the macros below reference that single instance. A
 * second definition here produced two distinct objects (an ODR violation),
 * benign only because of ELF symbol interposition.
 */

#define UKAD_LENGTH app_encryption_state.ukad_length
#define AKAD_LENGTH app_encryption_state.akad_length
#define UKAD		app_encryption_state.ukad
#define AKAD		app_encryption_state.akad

#include <zlib.h>
#include "minilzo.h"

#define ENCRYPTION_SCOPE_PUBLIC		   0
#define ENCRYPTION_SCOPE_ALL_I_T_NEXUS 2

static void clear_sensitive(void *ptr, size_t len) {
	volatile uint8_t *p = ptr;

	while (len--)
		*p++ = 0;
}

static void clear_encryption_parameters(struct priv_lu_ssc *lu_priv) {
	clear_sensitive(&app_encryption_state, sizeof(app_encryption_state));
	gcm_forget_keys();
	lu_priv->KEY_INSTANCE_COUNTER++; /* parameters changed */
	lu_priv->DECRYPT_MODE	 = 0;
	lu_priv->ENCRYPT_MODE	 = 0;
	lu_priv->encryption_ckod = 0;
	lu_priv->app_encr_info	 = &app_encryption_state;
}

static uint8_t last_cmd;

/* Suppress Incorrect Length Indicator */
#define SILI 0x2
/* Fixed block format */
#define FIXED 0x1

#ifndef Solaris
/* I'm sure there must be a header where lseek64() is defined */
loff_t lseek64(int, loff_t, int);
#endif

#define SEND_MSG_AND_LOG(s, id)                                                        \
	{                                                                                  \
		send_msg(s, id);                                                               \
		MHVTL_DBG(1, "%ld: Replying to snd_id %" PRIu64 " with \"%s\"", my_id, id, s); \
	}

/* Backoff algrithm..
 * Each empty poll of kernel module, add backoff to sleep time
 * and call usleep() before polling again.
 */
static long backoff;

static useconds_t cumul_pollInterval;

static int library_id = 0;

#define MEDIA_WRITABLE 0
#define MEDIA_READONLY 1

static struct tape_drives_table {
	char *name;
	void (*init)(struct lu_phy_attr *);
} tape_drives[] = {
	{"ULT3580-TD1     ", init_ult3580_td1},
	{"ULT3580-TD2     ", init_ult3580_td2},
	{"ULT3580-TD3     ", init_ult3580_td3},
	{"ULT3580-TD4     ", init_ult3580_td4},
	{"ULT3580-TD5     ", init_ult3580_td5},
	{"ULT3580-TD6     ", init_ult3580_td6},
	{"ULT3580-TD7     ", init_ult3580_td7},
	{"ULT3580-HH7     ", init_ult3580_td7},
	{"ULT3580-TD8     ", init_ult3580_td8},
	{"ULT3580-HH8     ", init_ult3580_td8},
	{"ULT3580-TD9     ", init_ult3580_td9},
	{"ULT3580-HH9     ", init_ult3580_td9},
	{"ULT3580-TDA     ", init_ult3580_tda},
	{"ULT3580-HHA     ", init_ult3580_tda},
	{"ULTRIUM-TD1     ", init_ult3580_td1},
	{"ULTRIUM-TD2     ", init_ult3580_td2},
	{"ULTRIUM-HH2     ", init_ult3580_td2},
	{"ULTRIUM-TD3     ", init_ult3580_td3},
	{"ULTRIUM-HH3     ", init_ult3580_td3},
	{"ULTRIUM-TD4     ", init_ult3580_td4},
	{"ULTRIUM-HH4     ", init_ult3580_td4},
	{"ULTRIUM-TD5     ", init_ult3580_td5},
	{"ULTRIUM-HH5     ", init_ult3580_td5},
	{"ULTRIUM-TD6     ", init_ult3580_td6},
	{"ULTRIUM-HH6     ", init_ult3580_td6},
	{"ULTRIUM-TD7     ", init_ult3580_td7},
	{"ULTRIUM-HH7     ", init_ult3580_td7},
	{"ULTRIUM-TD8     ", init_ult3580_td8},
	{"ULTRIUM-HH8     ", init_ult3580_td8},
	{"ULTRIUM-TD9     ", init_ult3580_td9},
	{"ULTRIUM-HH9     ", init_ult3580_td9},
	{"ULTRIUM-TDA     ", init_ult3580_tda},
	{"ULTRIUM-HHA     ", init_ult3580_tda},
	{"Ultrium 1-SCSI  ", init_hp_ult_1},
	{"Ultrium 2-SCSI  ", init_hp_ult_2},
	{"Ultrium 3-SCSI  ", init_hp_ult_3},
	{"Ultrium 4-SCSI  ", init_hp_ult_4},
	{"Ultrium 5-SCSI  ", init_hp_ult_5},
	{"Ultrium 6-SCSI  ", init_hp_ult_6},
	{"Ultrium 7-SCSI  ", init_hp_ult_7},
	{"Ultrium 8-SCSI  ", init_hp_ult_8},
	{"SDX-300C        ", init_ait1_ssc},
	{"SDX-500C        ", init_ait2_ssc},
	{"SDX-500V        ", init_ait2_ssc},
	{"SDX-700C        ", init_ait3_ssc},
	{"SDX-700V        ", init_ait3_ssc},
	{"SDX-900V        ", init_ait4_ssc},
	{"03592J1A        ", init_3592_j1a},
	{"03592E05        ", init_3592_E05},
	{"03592E06        ", init_3592_E06},
	{"03592E07        ", init_3592_E07},
	{"T10000C         ", init_t10kC_ssc},
	{"T10000B         ", init_t10kB_ssc},
	{"T10000A         ", init_t10kA_ssc},
	{"T9840D          ", init_9840D_ssc},
	{"T9840C          ", init_9840C_ssc},
	{"T9840B          ", init_9840B_ssc},
	{"T9840A          ", init_9840A_ssc},
	{"T9940B          ", init_9940B_ssc},
	{"T9940A          ", init_9940A_ssc},
	{"DLT7000         ", init_dlt7000_ssc},
	{"DLT8000         ", init_dlt8000_ssc},
	{"SDLT 320        ", init_sdlt320_ssc},
	{"SDLT600         ", init_sdlt600_ssc},
	{NULL, NULL},
};

static void (*drive_init)(struct lu_phy_attr *) = init_default_ssc;

static void usage(char *progname) {
	printf("Usage: %s [OPTIONS] -q <Q-number>\n", progname);
	printf("Where:\n");
	printf("       '-q <Q-number>' is the queue priority number\n");
	printf("and where OPTIONS are from:\n");
	printf("       '-d'       enable debug mode -> Don't run as daemon\n");
	printf("       'v[N]'     enable verbose syslog messages level N [1]\n");
	printf("       '-f FIFO'  use FIFO to report real-time data\n");
	printf("       '-F'       run in the foreground\n");
}

static int lookup_media_int(struct name_to_media_info *media_info, char *s) {
	unsigned int i;

	MHVTL_DBG(2, "looking for media type %s", s);

	for (i = 0; media_info[i].media_density != 0; i++)
		if (!strcmp(media_info[i].name, s))
			return media_info[i].media_type;

	return Media_undefined;
}

#ifdef MHVTL_DEBUG
static const char *lookup_density_name(
	struct name_to_media_info *media_info,
	int						   den) {
	unsigned int i;

	MHVTL_DBG(2, "looking for density type 0x%02x", den);

	for (i = 0; media_info[i].media_density != 0; i++)
		if (media_info[i].media_density == den)
			return media_info[i].name;

	return "(UNKNOWN density)";
}
#endif

static const char *lookup_media_type(struct name_to_media_info *media_info,
									 int						med) {
	unsigned int i;

	MHVTL_DBG(2, "looking for media type 0x%02x", med);

	for (i = 0; media_info[i].media_density != 0; i++)
		if (media_info[i].media_type == med)
			return media_info[i].name;

	return "(UNKNOWN media type)";
}

int lookup_mode_media_type(struct name_to_media_info *media_info, int med) {
	unsigned int i;

	MHVTL_DBG(2, "looking for mode media type for 0x%02x", med);

	for (i = 0; media_info[i].media_density != 0; i++) {
		MHVTL_DBG(3, "%s : 0x%02x mode media type 0x%02x",
				  media_info[i].name,
				  media_info[i].media_type,
				  media_info[i].mode_media_type);
		if (media_info[i].media_type == med)
			return media_info[i].mode_media_type;
	}

	return media_type_unknown;
}

static volatile sig_atomic_t mount_complete;

/* Only raise a flag here - apply_mount_complete() does the work from the
 * main loop, where the log pages are not being read by a command.
 */
static void finish_mount(int sig) {
	(void)sig;
	mount_complete = 1;
}

static void apply_mount_complete(void) {
	if (!mount_complete)
		return;
	mount_complete = 0;
	if (get_tape_load_status() == TAPE_LOADING)
		set_tape_load_status(TAPE_LOADED);
}

static void set_mount_timer(int t) {
	MHVTL_DBG(3, "+++ Trace +++ Setting alarm for %d", t);
	signal(SIGALRM, finish_mount);
	alarm(t);
}

void delay_opcode(int what, int value) {
	MHVTL_DBG(3, "+++ Trace --> what: %d, value: %d", what, value);

	switch (what) {
	case DELAY_LOAD:
		if (value) {
			set_mount_timer(value);
		} else {
			mount_complete = 1;
			apply_mount_complete();
		}
		break;
	default:
		sleep(value);
		break;
	}
	MHVTL_DBG(2, "Completed %d, sleep(%d)", what, value);
}

/***********************************************************************/

/*
 * Report supported densities
 */

#define REPORT_DENSITY_LEN 52
int resp_report_density(struct priv_lu_ssc *lu_priv, uint8_t media,
						struct mhvtl_ds *dbuf_p) {
	uint8_t						  *buf = (uint8_t *)dbuf_p->data;
	struct list_head			  *l_head;
	struct density_info			  *di;
	struct supported_density_list *den;
	int							   count;
	uint32_t					   a;
	uint8_t						  *ds; /* Density Support Data Block Descriptor */

	l_head = &lu_priv->pm->lu->den_list;

	/* Zero out buf */
	ds	  = &buf[4];
	count = 0;

	buf[2] = 0; /* Reserved */
	buf[3] = 0; /* Reserved */

	/* Assigning Oranization (8 chars long) */
	if (media) { /* Report supported density by this media */
		count = 1;

		ds[0] = mam.MediumDensityCode;
		ds[1] = mam.MediumDensityCode;
		ds[2] = (OK_to_write) ? 0xa0 : 0x20; /* Set write OK flg */

		a = get_unaligned_be32(&mam.media_info.bits_per_mm);
		put_unaligned_be24(a, &ds[5]);

		a = get_unaligned_be32(&mam.MediumWidth);
		put_unaligned_be16(a, &ds[8]);

		a = get_unaligned_be16(&mam.media_info.tracks);
		put_unaligned_be16(a, &ds[10]);

		a = get_unaligned_be32(&mam.max_capacity);
		put_unaligned_be32(a, &ds[12]);

		snprintf((char *)&ds[16], 9, "%-8s",
				 mam.AssigningOrganization_1);
		snprintf((char *)&ds[24], 9, "%-8s",
				 mam.media_info.density_name);
		snprintf((char *)&ds[32], 21, "%-20.20s",
				 mam.media_info.description);
		/* Fudge.. Now 'fix' up the spaces. */
		for (a = 16; a < REPORT_DENSITY_LEN; a++)
			if (!ds[a])
				ds[a] = 0x20; /* replace 0 with ' ' */
	} else {				  /* Report supported density by this drive */
		list_for_each_entry(den, l_head, siblings) {
			di = den->density_info;
			count++;

			MHVTL_DBG(2, "%s -> %s", di->description,
					  (den->rw) ? "RW" : "RO");

			ds[0] = di->density;
			ds[1] = di->density;
			ds[2] = (den->rw) ? 0xa0 : 0x20; /* Set write OK flg */
			put_unaligned_be16(REPORT_DENSITY_LEN, &ds[3]);
			put_unaligned_be24(di->bits_per_mm, &ds[5]);
			put_unaligned_be16(di->media_width, &ds[8]);
			put_unaligned_be16(di->tracks, &ds[10]);
			put_unaligned_be32(di->capacity, &ds[12]);
			snprintf((char *)&ds[16], 9, "%-8s", di->assigning_org);
			snprintf((char *)&ds[24], 9, "%-8s", di->density_name);
			snprintf((char *)&ds[32], 21, "%-20s",
					 di->description);
			/* Fudge.. Now 'fix' up the spaces. */
			for (a = 16; a < REPORT_DENSITY_LEN; a++)
				if (!ds[a])
					ds[a] = 0x20; /* replace 0 with ' ' */
			ds += REPORT_DENSITY_LEN;
		}
	}
	put_unaligned_be16((REPORT_DENSITY_LEN * count) + 2, &buf[0]);
	return REPORT_DENSITY_LEN * count + 4;
}

/*
 * Where the value of a MAM attribute lives for a given partition.
 *
 * Most attributes describe the whole medium, so the partition number in the CDB
 * makes no difference and the value is returned straight out of the MAM.
 *
 * Two kinds of attribute are per-partition and handled here:
 *
 * - The volume coherency information (0x080c) records where the last index was
 *   written, so one record is kept per partition.
 *
 * - The remaining and maximum capacity (0x0000 and 0x0001) describe one
 *   partition each, and SSC specifies them in megabytes where the MAM holds
 *   capacities in bytes. Both are built into 'scratch', which the caller
 *   supplies and which must be at least eight bytes.
 */
static void *mam_attr_value(struct lu_phy_attr *lu, int indx, uint8_t partition,
							uint8_t *scratch) {
	uint64_t cap, used;

	switch (mam.attributes[indx].attribute_id) {
	case 0x000: /* Remaining capacity in partition */
		cap	 = medium_partition_capacity(lu, partition);
		used = partition_data_offset(partition);
		put_unaligned_be64((used < cap) ? (cap - used) >> 20 : 0, scratch);
		return scratch;

	case 0x001: /* Maximum capacity in partition */
		put_unaligned_be64(medium_partition_capacity(lu, partition) >> 20, scratch);
		return scratch;

	case 0x80c: /* Volume coherency information */
		if (partition < MAX_PARTITIONS)
			return mam.VolumeCoherencyInformation[partition];
		break;

	default:
		break;
	}

	return mam.attributes[indx].value;
}

/*
 * Read Attribute
 *
 * Fill in 'buf' with data and return number of bytes
 */
/* One attribute of the merged view over the static table and the host vendor
 * specific store, both sorted by attribute id.
 */
struct mam_attr_view {
	uint16_t					  id;
	uint16_t					  len;
	uint8_t						  ro;
	uint8_t						  format;
	int							  indx;	  /* static table position, vendor == NULL */
	const struct MAM_vendor_attr *vendor; /* NULL when from the static table */
};

/* Yield the next attribute in ascending id order and advance the cursor.
 * Returns 0 when both sequences are exhausted.
 */
static int next_mam_attribute(int *indx, uint16_t *vndx,
							  struct mam_attr_view *out) {
	const struct MAM_vendor_attr *vattr =
		(*vndx < mam.vendor_attr_count) ? &mam.vendor_attr[*vndx] : NULL;
	int use_vendor;

	if (!mam.attributes[*indx].length && !vattr)
		return 0;

	use_vendor = vattr && (!mam.attributes[*indx].length ||
						   vattr->attribute_id < mam.attributes[*indx].attribute_id);
	if (use_vendor) {
		out->id		= vattr->attribute_id;
		out->len	= vattr->length;
		out->ro		= 0;
		out->format = vattr->format;
		out->vendor = vattr;
		(*vndx)++;
	}
	else {
		out->id		= mam.attributes[*indx].attribute_id;
		out->len	= mam.attributes[*indx].length;
		out->ro		= mam.attributes[*indx].read_only;
		out->format = mam.attributes[*indx].format;
		out->indx	= *indx;
		out->vendor = NULL;
		(*indx)++;
	}
	return 1;
}

int resp_read_attribute(struct scsi_cmd *cmd) {
	uint8_t		*cdb	  = cmd->scb;
	uint8_t		*buf	  = cmd->dbuf_p->data;
	uint8_t		*sam_stat = &cmd->dbuf_p->sam_stat;
	uint16_t	 attrib;
	uint32_t	 alloc_len;
	uint32_t	 ret_val	= 4; /* Available data length */
	unsigned int byte_index = 4;
	int			 indx, found_attribute = 0;
	uint16_t	 vndx;
	struct mam_attr_view attr_view;
	struct s_sd	 sd;
	uint8_t		 scratch[8]; /* Holds values which are computed per partition */

	attrib	  = get_unaligned_be16(&cdb[8]);
	alloc_len = get_unaligned_be32(&cdb[10]);
	MHVTL_DBG(2, "Attribute : 0x%04x, allocation len: %d",
			  attrib, alloc_len);

	memset_ssc_buf(cmd, alloc_len); /* Clear memory */

	/* The static table and the host vendor specific attributes are two sorted
	 * sequences whose id ranges overlap, so both branches below walk them
	 * through next_mam_attribute(): SSC requires READ ATTRIBUTE to report
	 * attributes in ascending attribute id order.
	 */
	indx = 0;
	vndx = 0;
	if (cdb[1] == 0) {
		/* Attribute Values */
		found_attribute = 0;
		while (next_mam_attribute(&indx, &vndx, &attr_view)) {
			if (attrib == attr_view.id)
				found_attribute = 1;

			if (found_attribute) {
				/* calculate available data length */
				ret_val += attr_view.len + 5;
				if (ret_val <= alloc_len) {
					/* add it to output */
					buf[byte_index++] = attr_view.id >> 8;
					buf[byte_index++] = attr_view.id;
					buf[byte_index++] = (attr_view.ro << 7) | attr_view.format;
					buf[byte_index++] = attr_view.len >> 8;
					buf[byte_index++] = attr_view.len;
					memcpy(&buf[byte_index],
						   attr_view.vendor
							   ? attr_view.vendor->value
							   : mam_attr_value(cmd->lu, attr_view.indx, cdb[7], scratch),
						   attr_view.len);
					byte_index += attr_view.len;
				}
			}
		}
		if (!found_attribute) {
			MHVTL_DBG(2, "Attribute not found");
			sd.byte0		 = SKSV | CD;
			sd.field_pointer = 8;
			sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd,
								sam_stat);
			return SAM_STAT_CHECK_CONDITION;
		}
	} else {
		/* Attribute List */
		while (next_mam_attribute(&indx, &vndx, &attr_view)) {
			/* calculate available data length */
			ret_val += 2;
			if (ret_val <= alloc_len) {
				/* add it to output */
				buf[byte_index++] = attr_view.id >> 8;
				buf[byte_index++] = attr_view.id;
			}
		}
	}

	/* Available data length excludes its own 4-byte field (see SPC). */
	put_unaligned_be32(ret_val - 4, &buf[0]);

	return ret_val;
}

/*
 * Process WRITE ATTRIBUTE scsi command
 * Returns 0 if OK
 *         or 1 if MAM needs to be written.
 *         or -1 on failure.
 */
int resp_write_attribute(struct scsi_cmd *cmd) {
	uint8_t			   *sam_stat = &cmd->dbuf_p->sam_stat;
	uint8_t			   *cdb		 = cmd->scb;
	uint8_t			   *buf		 = (uint8_t *)cmd->dbuf_p->data;
	struct priv_lu_ssc *lu_priv	 = cmd->lu->lu_private;
	struct MAM		   *mamp	 = lu_priv->mamp;

	struct MAM	 mam_backup;
	uint32_t	 alloc_len;
	uint16_t	 attrib;
	uint16_t	 attribute_length;
	unsigned int byte_index = 4;
	int			 indx, found_attribute = 0;
	struct s_sd	 sd;
	uint8_t		 scratch[8];

	alloc_len = get_unaligned_be32(&cdb[10]);
	attrib	  = get_unaligned_be16(&buf[byte_index]);

	MHVTL_DBG(2, "Write Attribute: 0x%x, allocation len: %d",
			  attrib, alloc_len);

	memcpy(&mam_backup, mamp, sizeof(struct MAM)); /* In case of error, keep former state of mam */

	for (byte_index = 4; byte_index < alloc_len;) {
		/* Each entry carries at least the five byte header */
		if (byte_index + 5 > alloc_len) {
			memcpy(mamp, &mam_backup, sizeof(struct MAM));
			sd.byte0		 = SKSV;
			sd.field_pointer = byte_index;
			sam_illegal_request(E_PARAMETER_LIST_LENGTH_ERR, &sd, sam_stat);
			return 0;
		}
		attrib = get_unaligned_be16(&buf[byte_index]);

		for (indx = found_attribute = 0; mam.attributes[indx].length; indx++) {
			if (attrib == mam.attributes[indx].attribute_id) {
				found_attribute	 = 1;
				attribute_length = get_unaligned_be16(&buf[byte_index + 3]);
				byte_index += 5;		 /* positioning to the actual value */
				if (byte_index + attribute_length > alloc_len) {
					memcpy(mamp, &mam_backup, sizeof(struct MAM));
					sd.byte0		 = SKSV;
					sd.field_pointer = byte_index - 2;
					sam_illegal_request(E_PARAMETER_LIST_LENGTH_ERR, &sd,
										sam_stat);
					return 0;
				}
				if ((attrib == 0x408) && /* Attribute == Medium Type */
					(attribute_length == 1) &&
					(buf[byte_index] == 0x80)) {
					/* set media to worm */
					MHVTL_LOG("Converted media to WORM");
					mamp->MediumType = MEDIA_TYPE_WORM;
				} else if (mam.attributes[indx].read_only) {
					/* Device and medium attributes belong to the drive and
					 * the cartridge, and cannot be written by an initiator.
					 */
					MHVTL_DBG(1, "Attribute 0x%04x is read only", attrib);
					memcpy(mamp, &mam_backup, sizeof(struct MAM));
					sd.byte0		 = SKSV;
					sd.field_pointer = byte_index - 5;
					sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd,
										sam_stat);
					return 0;
				} else {
					/* Never take more than the initiator sent, nor more
					 * than the field can hold.
					 */
					uint16_t len = mam.attributes[indx].length;
					if (len > attribute_length)
						len = attribute_length;

					memcpy(mam_attr_value(cmd->lu, indx, cdb[7], scratch),
						   &buf[byte_index],
						   len);
				}
				byte_index += attribute_length; /* Positioning to the next attribute if any */
				break;
			} else {
				found_attribute	 = 0;
				sd.field_pointer = indx;
			}
		}
		if (!found_attribute && mam_vendor_attr_range(attrib)) {
			/* Not described by the static table, but the application owns
			 * this range and may store what it likes there.
			 */
			const uint8_t format = buf[byte_index + 2] & 0x03;
			int			  res;

			attribute_length = get_unaligned_be16(&buf[byte_index + 3]);
			byte_index += 5;
			if (byte_index + attribute_length > alloc_len) {
				memcpy(mamp, &mam_backup, sizeof(struct MAM));
				sd.byte0		 = SKSV;
				sd.field_pointer = byte_index - 2;
				sam_illegal_request(E_PARAMETER_LIST_LENGTH_ERR, &sd, sam_stat);
				return 0;
			}

			res = mam_vendor_attr_set(mamp, attrib, format, &buf[byte_index],
									  attribute_length);
			if (res) {
				MHVTL_LOG("Cannot store vendor attribute 0x%04x, length %d: %s",
						  attrib, attribute_length,
						  (res == -1) ? "value too long" : "no space in MAM");
				memcpy(mamp, &mam_backup, sizeof(struct MAM));
				sd.byte0		 = SKSV;
				sd.field_pointer = byte_index - 5;
				sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
				return 0;
			}
			MHVTL_DBG(2, "Stored vendor attribute 0x%04x, length %d",
					  attrib, attribute_length);
			byte_index += attribute_length;
			found_attribute = 1;
		}

		if (!found_attribute) {
			memcpy(mamp, &mam_backup, sizeof(struct MAM));
			sd.byte0 = SKSV;
			sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd,
								sam_stat);
			return 0;
		}
	}
	return found_attribute;
}

/*
 * Space over (to) x filemarks. Setmarks not supported as yet.
 */
void resp_space(int64_t count, int code, uint8_t *sam_stat) {
	struct s_sd sd;

	switch (code) {
	/* Space 'count' blocks */
	case 0:
		if (count >= 0)
			position_blocks_forw(count, sam_stat);
		else
			position_blocks_back(-count, sam_stat);
		break;
	/* Space 'count' filemarks */
	case 1:
		if (count >= 0)
			position_filemarks_forw(count, sam_stat);
		else
			position_filemarks_back(-count, sam_stat);
		break;
	/* Space to end-of-data - Ignore 'count' */
	case 3:
		position_to_eod(sam_stat);
		break;

	default:
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		break;
	}
	delay_opcode(DELAY_POSITION, lu_ssc.delay_position);
}

#ifdef MHVTL_DEBUG
static char *sps_pg0	  = "Tape Data Encyrption in Support page";
static char *sps_pg1	  = "Tape Data Encyrption Out Support Page";
static char *sps_pg16	  = "Data Encryption Capabilities page";
static char *sps_pg17	  = "Supported key formats page";
static char *sps_pg18	  = "Data Encryption management capabilities page";
static char *sps_pg32	  = "Data Encryption Status page";
static char *sps_pg33	  = "Next Block Encryption Status Page";
static char *sps_pg48	  = "Random Number Page";
static char *sps_pg49	  = "Device Server Key Wrapping Public Key page";
static char *sps_reserved = "Security Protcol Specific : reserved value";

static char *lookup_sp_specific(uint16_t field) {
	MHVTL_DBG(3, "Lookup %d", field);
	switch (field) {
	case 0: return sps_pg0;
	case 1: return sps_pg1;
	case 16: return sps_pg16;
	case 17: return sps_pg17;
	case 18: return sps_pg18;
	case 32: return sps_pg32;
	case 33: return sps_pg33;
	case 48: return sps_pg48;
	case 49: return sps_pg49;
	default:
		return sps_reserved;
		break;
	}
}
#endif

#define SUPPORTED_SECURITY_PROTOCOL_LIST 0
#define CERTIFICATE_DATA				 1
#define SECURITY_PROTOCOL_INFORMATION	 0
#define TAPE_DATA_ENCRYPTION			 0x20

/* FIXME:
 * Took this certificate from my Ubuntu install
 *          /usr/share/doc/libssl-dev/demos/tunala/CA.pem
 *		I wonder if RIAA is in NZ ?
 *
 * Need to insert a valid certificate of my own here...
 */
#include "vtltape_pem.h"

/*
 * Returns number of bytes in struct
 */
static int resp_spin_page_0(uint8_t *buf, uint16_t sps, uint32_t alloc_len, uint8_t *sam_stat) {
	int			ret = SAM_STAT_GOOD;
	struct s_sd sd;

	MHVTL_DBG(2, "%s", lookup_sp_specific(sps));

	switch (sps) {
	case SUPPORTED_SECURITY_PROTOCOL_LIST:
		buf[6] = 0; /* list length (MSB) */
		buf[7] = 2; /* list length (LSB) */
		buf[8] = SECURITY_PROTOCOL_INFORMATION;
		buf[9] = TAPE_DATA_ENCRYPTION;
		ret	   = 10;
		break;

	case CERTIFICATE_DATA:
		strncpy((char *)&buf[4], certificate, alloc_len - 4);
		if (strlen(certificate) >= alloc_len - 4) {
			put_unaligned_be16(alloc_len - 4, &buf[2]);
			ret = alloc_len;
		} else {
			put_unaligned_be16(strlen(certificate), &buf[2]);
			ret = strlen(certificate) + 4;
		}
		break;

	default:
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 2;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		ret = SAM_STAT_CHECK_CONDITION;
	}
	return ret;
}

/*
 * Return number of valid bytes in data structure
 */
static int resp_spin_page_20(struct scsi_cmd *cmd) {
	int					ret = 0;
	int					i, correct_key;
	unsigned int		count;
	uint8_t			   *buf		 = (uint8_t *)cmd->dbuf_p->data;
	uint8_t			   *sam_stat = &cmd->dbuf_p->sam_stat;
	uint16_t			sps		 = get_unaligned_be16(&cmd->scb[2]);
	struct priv_lu_ssc *lu_priv;
	lu_priv = (struct priv_lu_ssc *)cmd->lu->lu_private;
	struct s_sd sd;

	MHVTL_DBG(2, "%s", lookup_sp_specific(sps));

	switch (sps) {
	case ENCR_IN_SUPPORT_PAGES:
		put_unaligned_be16(ENCR_IN_SUPPORT_PAGES, &buf[0]);
		put_unaligned_be16(14, &buf[2]); /* List length */
		put_unaligned_be16(ENCR_IN_SUPPORT_PAGES, &buf[4]);
		put_unaligned_be16(ENCR_OUT_SUPPORT_PAGES, &buf[6]);
		put_unaligned_be16(ENCR_CAPABILITIES, &buf[8]);
		put_unaligned_be16(ENCR_KEY_FORMATS, &buf[10]);
		put_unaligned_be16(ENCR_KEY_MGT_CAPABILITIES, &buf[12]);
		put_unaligned_be16(ENCR_DATA_ENCR_STATUS, &buf[14]);
		put_unaligned_be16(ENCR_NEXT_BLK_ENCR_STATUS, &buf[16]);
		ret = 18;
		break;

	case ENCR_OUT_SUPPORT_PAGES:
		put_unaligned_be16(ENCR_OUT_SUPPORT_PAGES, &buf[0]);
		put_unaligned_be16(2, &buf[2]); /* List length */
		put_unaligned_be16(ENCR_SET_DATA_ENCRYPTION, &buf[4]);
		ret = 6;
		break;

	case ENCR_CAPABILITIES:
		ret = lu_priv->pm->encryption_capabilities(cmd);
		break;

	case ENCR_KEY_FORMATS:
		put_unaligned_be16(ENCR_KEY_FORMATS, &buf[0]);
		put_unaligned_be16(2, &buf[2]); /* List length */
		put_unaligned_be16(0, &buf[4]); /* Plain text */
		ret = 6;
		break;

	case ENCR_KEY_MGT_CAPABILITIES:
		put_unaligned_be16(ENCR_KEY_MGT_CAPABILITIES, &buf[0]);
		put_unaligned_be16(0x0c, &buf[2]); /* List length */
		/* One daemon-wide state is shared by all I_T nexuses, so
		 * PUBLIC is exact and LOCAL is not (see resp_spout()).
		 */
		buf[4] = 0;						   /* LOCK_C */
		buf[5] = 0x04;					   /* CKOD_C */
		buf[6] = 0;						   /* Reserved */
		buf[7] = 0x05;					   /* AITN_C, PUBLIC_C */
		/* buf 8 - 15 reserved */
		ret = 16;
		break;

	case ENCR_DATA_ENCR_STATUS:
		put_unaligned_be16(ENCR_DATA_ENCR_STATUS, &buf[0]);
		put_unaligned_be16(20, &buf[2]); /* List length */
		buf[4] = (ENCRYPTION_SCOPE_ALL_I_T_NEXUS << 5) |
				 ENCRYPTION_SCOPE_ALL_I_T_NEXUS;
		buf[5] = lu_priv->ENCRYPT_MODE;
		buf[6] = lu_priv->DECRYPT_MODE;
		buf[7] = 0x01; /* Algorithm Index */
		put_unaligned_be32(lu_priv->KEY_INSTANCE_COUNTER, &buf[8]);
		ret = 24;
		i	= 24;
		if ((lu_priv->ENCRYPT_MODE || lu_priv->DECRYPT_MODE) && UKAD_LENGTH) {
			buf[3] += 4 + UKAD_LENGTH;
			buf[i++] = 0x00;
			buf[i++] = 0x00;
			buf[i++] = 0x00;
			buf[i++] = UKAD_LENGTH;
			for (count = 0; count < UKAD_LENGTH; ++count)
				buf[i++] = UKAD[count];

			ret += 4 + UKAD_LENGTH;
		}
		if ((lu_priv->ENCRYPT_MODE || lu_priv->DECRYPT_MODE) && AKAD_LENGTH) {
			buf[3] += 4 + AKAD_LENGTH;
			buf[i++] = 0x01;
			buf[i++] = 0x00;
			buf[i++] = 0x00;
			buf[i++] = AKAD_LENGTH;
			for (count = 0; count < AKAD_LENGTH; ++count)
				buf[i++] = AKAD[count];

			ret += 4 + AKAD_LENGTH;
		}
		break;

	case ENCR_NEXT_BLK_ENCR_STATUS:
		if (get_tape_load_status() != TAPE_LOADED) {
			sam_not_ready(E_MEDIUM_NOT_PRESENT, sam_stat);
			break;
		}
		/* c_pos contains the NEXT block's header info already */
		put_unaligned_be16(ENCR_NEXT_BLK_ENCR_STATUS, &buf[0]);
		buf[2] = 0;	 /* List length (MSB) */
		buf[3] = 12; /* List length (MSB) */
		if (sizeof(loff_t) > 32)
			put_unaligned_be64(c_pos->blk_number, &buf[4]);
		else
			put_unaligned_be32(c_pos->blk_number, &buf[8]);
		if (c_pos->blk_type != B_DATA)
			buf[12] = 0x2; /* not a logical block */
		else
			buf[12] = 0x3; /* not encrypted */
		buf[13] = 0x01;	   /* Algorithm Index */
		ret		= 16;
		if (c_pos->blk_flags & BLKHDR_FLG_ENCRYPTED) {
			correct_key = TRUE;
			i			= 16;
			if (c_pos->blk_encryption_info.ukad_length) {
				buf[3] += 4 + c_pos->blk_encryption_info.ukad_length;
				buf[i++] = 0x00;
				buf[i++] = 0x01;
				buf[i++] = 0x00;
				buf[i++] = c_pos->blk_encryption_info.ukad_length;
				for (count = 0; count < c_pos->blk_encryption_info.ukad_length; ++count)
					buf[i++] = c_pos->blk_encryption_info.ukad[count];
				ret += 4 + c_pos->blk_encryption_info.ukad_length;
			}
			if (c_pos->blk_encryption_info.akad_length) {
				buf[3] += 4 + c_pos->blk_encryption_info.akad_length;
				buf[i++] = 0x01;
				buf[i++] = 0x03;
				buf[i++] = 0x00;
				buf[i++] = c_pos->blk_encryption_info.akad_length;
				for (count = 0; count < c_pos->blk_encryption_info.akad_length; ++count)
					buf[i++] = c_pos->blk_encryption_info.akad[count];
				ret += 4 + c_pos->blk_encryption_info.akad_length;
			}
			correct_key = block_key_matches(&app_encryption_state) > 0;
			if (correct_key)
				buf[12] = 0x5; /* encrypted, correct key */
			else
				buf[12] = 0x6; /* encrypted, need key */
		}
		break;

	default:
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 2;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
	}
	return ret;
}

/*
 * Retrieve Security Protocol Information
 */
uint8_t resp_spin(struct scsi_cmd *cmd) {
	uint8_t			   *sam_stat  = &cmd->dbuf_p->sam_stat;
	uint8_t			   *buf		  = (uint8_t *)cmd->dbuf_p->data;
	uint8_t			   *cdb		  = cmd->scb;
	uint16_t			sps		  = get_unaligned_be16(&cmd->scb[2]);
	uint32_t			alloc_len = get_unaligned_be32(&cdb[6]);
	uint8_t				inc_512	  = (cdb[4] & 0x80) ? 1 : 0;
	struct priv_lu_ssc *lu_priv;
	struct s_sd			sd;

	lu_priv = (struct priv_lu_ssc *)cmd->lu->lu_private;

	cmd->dbuf_p->sz = 0;

	if (inc_512)
		alloc_len = alloc_len * 512;

	if (alloc_len > lu_priv->bufsize) {
		MHVTL_LOG("buffer too large - aborting");
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 6;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		return SAM_STAT_CHECK_CONDITION;
	}

	memset_ssc_buf(cmd, alloc_len);

	switch (cdb[1]) {
	case SECURITY_PROTOCOL_INFORMATION:
		cmd->dbuf_p->sz = resp_spin_page_0(buf, sps, alloc_len, sam_stat);
		break;
	case TAPE_DATA_ENCRYPTION:
		cmd->dbuf_p->sz = resp_spin_page_20(cmd);
		break;
	default:
		MHVTL_DBG(1, "Security protocol 0x%04x unknown", cdb[1]);
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
	}
	return *sam_stat;
}

uint8_t resp_spout(struct scsi_cmd *cmd) {
	uint8_t			   *sam_stat = &cmd->dbuf_p->sam_stat;
	uint8_t			   *buf		 = (uint8_t *)cmd->dbuf_p->data;
	struct lu_phy_attr *lu;
	struct priv_lu_ssc *lu_priv;
	struct s_sd			sd;
	struct encryption	new_encryption;
	uint32_t			new_encrypt_mode;
	uint32_t			new_decrypt_mode;
	size_t				page_len;
	size_t				offset;
	uint8_t				seen_kad = 0;
	uint8_t				drop_key = 0;
	uint8_t				ret		 = SAM_STAT_CHECK_CONDITION;
#ifdef MHVTL_DEBUG
	uint16_t sps	 = get_unaligned_be16(&cmd->scb[2]);
	uint8_t	 inc_512 = (cmd->scb[4] & 0x80) ? 1 : 0;
#endif

	lu		= cmd->lu;
	lu_priv = (struct priv_lu_ssc *)cmd->lu->lu_private;
	memset(&new_encryption, 0, sizeof(new_encryption));

	if (cmd->scb[1] != TAPE_DATA_ENCRYPTION) {
		MHVTL_DBG(1, "Security protocol 0x%02x unknown", cmd->scb[1]);
		sd.byte0		 = SKSV | CD;
		sd.field_pointer = 1;
		sam_illegal_request(E_INVALID_FIELD_IN_CDB, &sd, sam_stat);
		goto out;
	}
	MHVTL_DBG(2, "Tape Data Encryption, %s, "
				 " alloc len: 0x%02x, inc_512: %s",
			  lookup_sp_specific(sps),
			  cmd->dbuf_p->sz, (inc_512) ? "Set" : "Unset");

	if (cmd->dbuf_p->sz < 20) {
		sam_illegal_request(E_PARAMETER_LIST_LENGTH_ERR, NULL, sam_stat);
		goto out;
	}
	/* check for a legal "set data encryption page" */
	if ((buf[0] != 0x00) || (buf[1] != 0x10) ||
		(buf[2] != 0x00) || (buf[3] < 16)) {
		sd.byte0 = SKSV;
		/* Make sure the 'byte closest to [0]' is the one reported */
		if (buf[3] < 16)
			sd.field_pointer = 3;
		if (buf[2])
			sd.field_pointer = 2;
		if (buf[1] != 0x10)
			sd.field_pointer = 1;
		if (buf[0])
			sd.field_pointer = 0;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		goto out;
	}

	page_len = get_unaligned_be16(&buf[2]) + 4;
	if (page_len < 20 || page_len > cmd->dbuf_p->sz) {
		sd.byte0		 = SKSV;
		sd.field_pointer = 2;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		goto out;
	}
	/* SCOPE values 3h-7h are reserved (GA32-0928-07 Table 417, p.462) */
	if ((buf[4] >> 5) > ENCRYPTION_SCOPE_ALL_I_T_NEXUS) {
		sd.byte0		 = SKSV;
		sd.field_pointer = 4;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		goto out;
	}
	/* SCOPE PUBLIC: the I_T nexus uses the parameters shared by the other
	 * nexuses, and every field other than SCOPE and LOCK is ignored (HPE
	 * LTO-8 TRM Vol. 3, Set Data Encryption page 0010h; scope codes in IBM
	 * GA32-0928-07 Table 417, p.462). Every nexus already shares the one
	 * daemon-wide state, so the page changes nothing. LOCK would bind the
	 * nexus to those parameters, which needs per-nexus state: it is not
	 * advertised (LOCK_C = 0) and is refused.
	 */
	if ((buf[4] >> 5) == ENCRYPTION_SCOPE_PUBLIC) {
		if (buf[4] & 0x01) {
			sd.byte0		 = SKSV;
			sd.field_pointer = 4;
			sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
			goto out;
		}
		MHVTL_DBG(1, "SCOPE PUBLIC: keeping the shared encryption parameters");
		ret = SAM_STAT_GOOD;
		goto out;
	}
	/* ALGORITHM INDEX and KEY FORMAT are only checked when the page turns
	 * encryption or decryption on: a page that turns both off uses no
	 * algorithm and no key. IBM drives enforce this field only where it is
	 * incompatible with the medium (GA32-0928-07 §5.8.3.1, p.463), and
	 * stenc 1.x sends ALGORITHM INDEX 0 for "-e off" without "-a".
	 */
	if ((buf[6] || buf[7]) && ((buf[8] != 0x01) || (buf[9] != 0x00))) {
		sd.byte0		 = SKSV;
		sd.field_pointer = (buf[8] != 0x01) ? 8 : 9;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		goto out;
	}
	/* A process-wide key can only implement an all-I_T-nexus scope, and
	 * LOCK, CKORP and CKORL are not advertised. CEEM, RDMC and SDK are
	 * accepted and ignored as before (stenc always sends CEEM = 01b).
	 *
	 * One exception: a LOCAL page that turns encryption and decryption off
	 * installs no key, so it is applied to the shared state. Commvault
	 * sends one before it reads or writes the label of every cartridge,
	 * under a reservation, and refusing it fails each mount. For the
	 * sending nexus this is what a drive with LOCAL_C = 1 does (IBM LTO
	 * drives report it, GA32-0928-07 Table 407, p.452); other nexuses lose
	 * their ALL I_T NEXUS parameters, which a drive would keep. Telling
	 * the nexuses apart needs the initiator identity, which neither the
	 * kernel module nor TCMU passes to vtltape.
	 */
	if (((buf[4] >> 5) != ENCRYPTION_SCOPE_ALL_I_T_NEXUS || (buf[4] & 0x01)) &&
		(buf[6] || buf[7])) {
		sd.byte0		 = SKSV;
		sd.field_pointer = 4;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		goto out;
	}
	if ((buf[5] & 0x03) ||
		((buf[5] & 0x04) && get_tape_load_status() != TAPE_LOADED)) {
		sd.byte0		 = SKSV;
		sd.field_pointer = 5;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		goto out;
	}
	new_encrypt_mode = buf[6];
	new_decrypt_mode = buf[7];
	if (new_encrypt_mode > 2 || new_decrypt_mode > 3) {
		sd.byte0		 = SKSV;
		sd.field_pointer = new_encrypt_mode > 2 ? 6 : 7;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		goto out;
	}

	/* LOGICAL BLOCK ENCRYPTION KEY LENGTH is 0000h or 0020h for key format
	 * 00h; anything longer would run off the end of the key field.
	 */
	new_encryption.key_length = get_unaligned_be16(&buf[18]);
	if (new_encryption.key_length != 0 &&
		new_encryption.key_length != ENCR_KEY_MAX_LEN) {
		MHVTL_DBG(1, "Key length %d exceeds %d",
				  get_unaligned_be16(&buf[18]), ENCR_KEY_MAX_LEN);
		sd.byte0		 = SKSV;
		sd.field_pointer = 18;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		goto out;
	}
	if (20 + new_encryption.key_length > page_len) {
		sd.byte0		 = SKSV;
		sd.field_pointer = 18;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		goto out;
	}
	/* GA32-0928-07 Table 418 (p.464): a key is mandatory to encrypt or decrypt */
	if (!new_encryption.key_length &&
		(new_encrypt_mode == 2 || new_decrypt_mode >= 2)) {
		sd.byte0		 = SKSV;
		sd.field_pointer = 18;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		goto out;
	}
	/* ... and prohibited when neither mode uses one, e.g. Disable/Disable.
	 * Other drives document only the mandatory case (HPE LTO-8 TRM Vol. 3,
	 * Set Data Encryption page 0010h) and accept an unused key.
	 *
	 * One exception: stenc 1.x (scsiencrypt.cpp, SCSIWriteEncryptOptions)
	 * and Bareos (scsi_crypto.cc, ClearScsiEncryptionKey) turn encryption
	 * off with Disable/Disable and a 32-byte all-zero key. That page is
	 * accepted and the key dropped, so neither stops working.
	 */
	if (lu_priv->pm->drive_rejects_unused_key && new_encryption.key_length &&
		new_encrypt_mode != 2 && new_decrypt_mode < 2) {
		static const uint8_t zero_key[ENCR_KEY_MAX_LEN];

		if (new_encrypt_mode || new_decrypt_mode ||
			new_encryption.key_length != ENCR_KEY_MAX_LEN ||
			memcmp(&buf[20], zero_key, ENCR_KEY_MAX_LEN)) {
			sd.byte0		 = SKSV;
			sd.field_pointer = 18;
			sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
			goto out;
		}
		drop_key = 1;
	}
	memcpy(new_encryption.key, &buf[20], new_encryption.key_length);

	MHVTL_DBG(2, "Encrypt mode: %d Decrypt mode: %d, "
				 "ukad len: %d akad len: %d",
			  new_encrypt_mode, new_decrypt_mode,
			  new_encryption.ukad_length, new_encryption.akad_length);

	offset = 20 + new_encryption.key_length;
	while (offset < page_len) {
		uint16_t kad_len;
		uint8_t	 kad_type;

		if (page_len - offset < 4) {
			sd.byte0		 = SKSV;
			sd.field_pointer = offset;
			sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
			goto out;
		}
		kad_type = buf[offset];
		kad_len	 = get_unaligned_be16(&buf[offset + 2]);
		if (buf[offset + 1] || kad_type > 1 || (seen_kad & (1 << kad_type)) ||
			kad_len > ENCR_KEY_MAX_LEN || kad_len > page_len - offset - 4) {
			sd.byte0 = SKSV;
			if (kad_type > 1 || (seen_kad & (1 << kad_type)))
				sd.field_pointer = offset;
			else if (buf[offset + 1])
				sd.field_pointer = offset + 1;
			else
				sd.field_pointer = offset + 2;
			sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
			goto out;
		}
		seen_kad |= 1 << kad_type;
		if (kad_type == 0) {
			new_encryption.ukad_length = kad_len;
			memcpy(new_encryption.ukad, &buf[offset + 4], kad_len);
		} else {
			new_encryption.akad_length = kad_len;
			memcpy(new_encryption.akad, &buf[offset + 4], kad_len);
		}
		offset += 4 + kad_len;
	}
	/* GA32-0928-07 Table 418 (p.464): U-KAD and A-KAD descriptors are
	 * prohibited unless ENCRYPTION MODE is Encrypt, even with no data
	 */
	if (lu_priv->pm->drive_rejects_unused_key && seen_kad &&
		new_encrypt_mode != 2) {
		sd.byte0		 = SKSV;
		sd.field_pointer = 20 + new_encryption.key_length;
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, &sd, sam_stat);
		goto out;
	}
	if (lu_priv->pm->kad_validation(new_encrypt_mode,
									new_encryption.ukad_length,
									new_encryption.akad_length)) {
		sam_illegal_request(E_INVALID_FIELD_IN_PARMS, NULL, sam_stat);
		goto out;
	}
	if (drop_key) {
		MHVTL_DBG(1, "Ignoring the all-zero key sent with Disable/Disable");
		clear_sensitive(new_encryption.key, sizeof(new_encryption.key));
		new_encryption.key_length = 0;
	}
	clear_sensitive(&app_encryption_state, sizeof(app_encryption_state));
	gcm_forget_keys();
	memcpy(&app_encryption_state, &new_encryption, sizeof(new_encryption));
	lu_ssc.KEY_INSTANCE_COUNTER++;
	lu_ssc.ENCRYPT_MODE	   = new_encrypt_mode;
	lu_ssc.DECRYPT_MODE	   = new_decrypt_mode;
	lu_ssc.encryption_ckod = (buf[5] & 0x04) != 0;
	lu_ssc.app_encr_info   = &app_encryption_state;
	if (lu_priv->pm->update_encryption_mode)
		lu_priv->pm->update_encryption_mode(&lu->mode_pg, NULL, new_encrypt_mode);
	ret = SAM_STAT_GOOD;
out:
	clear_sensitive(&new_encryption, sizeof(new_encryption));
	if (cmd->scb[1] == TAPE_DATA_ENCRYPTION)
		clear_sensitive(buf, cmd->dbuf_p->sz);
	cmd->dbuf_p->sz = 0; /* no data-in */
	return ret;
}

/*
 * Update MAM contents with current counters
 */
static void updateMAM(uint8_t *sam_stat, int load) {
	uint64_t bw;		 /* Bytes Written */
	uint64_t br;		 /* Bytes Read */
	uint64_t load_count; /* load count */

	MHVTL_DBG(2, "updateMAM(%s)", (load) ? "load" : "unload");

	/* Update on load */
	if (load) {
		mam.record_dirty = 1;
		/* The volume change reference is bumped once per load, by the first
		 * command which modifies the medium.
		 */
		lu_ssc.vcr_updated = 0;

		/* Recalculate the cartridge memory usage, which also fills in the
		 * memory size for media created before it was recorded.
		 */
		mam_space_remaining(&mam);

		/* How many partitions a cartridge can hold follows from its media
		 * type, so take it from there rather than from whatever was recorded
		 * when the medium was created.
		 */
		mam.max_partitions = media_max_partitions(mam.MediaType);

		load_count = get_unaligned_be64(&mam.LoadCount);
		load_count++;
		put_unaligned_be64(load_count, &mam.LoadCount);

		memcpy(&mam.DevMakeSerialLastLoad3, &mam.DevMakeSerialLastLoad2,
			   40);
		memcpy(&mam.DevMakeSerialLastLoad2, &mam.DevMakeSerialLastLoad1,
			   40);
		memcpy(&mam.DevMakeSerialLastLoad1, &mam.DevMakeSerialLastLoad,
			   40);
		/* Initialise with ' ' space char */
		memset(&mam.DevMakeSerialLastLoad, 0x20, 40);
		memcpy(&mam.DevMakeSerialLastLoad, &lunit.vendor_id,
			   VENDOR_ID_LEN);
		memcpy(&mam.DevMakeSerialLastLoad[8], &lunit.lu_serial_no,
			   SCSI_SN_LEN);
	} else { /* Update on unload */
		mam.record_dirty = 0;
		/* Update bytes written this load. */
		put_unaligned_be64(lu_ssc.bytesWritten_I,
						   &mam.WrittenInLastLoad);
		put_unaligned_be64(lu_ssc.bytesRead_I, &mam.ReadInLastLoad);

		/* Update total bytes read/written */
		bw = get_unaligned_be64(&mam.WrittenInMediumLife);
		bw += lu_ssc.bytesWritten_I;
		put_unaligned_be64(bw, &mam.WrittenInMediumLife);

		br = get_unaligned_be64(&mam.ReadInMediumLife);
		br += lu_ssc.bytesRead_I;
		put_unaligned_be64(br, &mam.ReadInMediumLife);
	}

	rewriteMAM(sam_stat);
}

/*
 * Commands the drive does not report a unit attention to: the UAT column of
 * Table 31 is '-' for them (IBM LTO SCSI Reference GA32-0928-07, 5.1.2,
 * p.77-78). A3h/A4h with service action 1Eh are READ/WRITE DYNAMIC RUNTIME
 * ATTRIBUTE, A3h with 1Fh READ END OF WRAP POSITION and READ LOGGED-IN HOST
 * TABLE. The IBM table is used for every drive personality. REQUEST SENSE,
 * also '-', is left out: it returns the unit attention as its sense data.
 */
static int ua_exempt(const uint8_t *cdb) {
	switch (cdb[0]) {
	case INQUIRY:
	case LOG_SENSE:
	case READ_BUFFER:
	case REPORT_LUNS:
	case 0xd1:
	case 0xd2:
		return 1;
	case A3_SA:
		return (cdb[1] & 0x1f) == 0x1e || (cdb[1] & 0x1f) == 0x1f;
	case A4_SA:
		return (cdb[1] & 0x1f) == 0x1e;
	}
	return 0;
}

/*
 *
 * Process the SCSI command
 *
 * Called with:
 *	cdev     -> Char dev file handle,
 *	cdb      -> SCSI Command buffer pointer,
 *	dbuf     -> struct mhvtl_ds *
 */
static void processCommand(int cdev, uint8_t *cdb, struct mhvtl_ds *dbuf_p,
						   useconds_t pollInterval) {
	static int		 last_count;
	static uint64_t	 tot_delay;
	int				 err = 0;
	struct scsi_cmd	 _cmd;
	struct scsi_cmd *cmd;
	cmd = &_cmd;

	cmd->scb		  = cdb;
	cmd->scb_len	  = 16; /* fixme */
	cmd->dbuf_p		  = dbuf_p;
	cmd->lu			  = &lunit;
	cmd->cdev		  = cdev;
	cmd->pollInterval = pollInterval;

	if ((cdb[0] == READ_6 || cdb[0] == WRITE_6) && cdb[0] == last_cmd) {
		MHVTL_DBG_PRT_CDB(2, cmd);
		tot_delay += cmd->pollInterval;
		if ((++last_count % 50) == 0) {
			MHVTL_DBG(1, "%dth contiguous %s request (%ld) "
						 "(delay %" PRId64 ")",
					  last_count,
					  last_cmd == READ_6 ? "READ_6" : "WRITE_6",
					  (long)dbuf_p->serialNo, tot_delay);
			tot_delay = 0;
		}
	} else {
		MHVTL_DBG_PRT_CDB(1, cmd);
		last_count = 0;
		tot_delay  = 0;
	}

	/* Limited subset of commands don't need to check for power-on reset */
	switch (cdb[0]) {
	case INQUIRY: /* Inquiry does not need power-on/reset, however the inquiry data may have changed */
		if (check_inquiry_data_has_changed(&dbuf_p->sam_stat))
			return;
	case REPORT_LUNS:
	case REQUEST_SENSE:
	case MODE_SELECT:
		dbuf_p->sam_stat = SAM_STAT_GOOD;
		break;
	default:
		if (check_reset(&dbuf_p->sam_stat))
			return;
	}

	/* The unit attention of a load ends the next command that reports unit
	 * attentions without running it; REQUEST SENSE returns it as its sense
	 * data (GA32-0928-07 4.19.4 b), p.66). Either way it is then cleared. */
	if (lu_ssc.pending_ua && !ua_exempt(cdb)) {
		sam_unit_attention(lu_ssc.pending_ua, &dbuf_p->sam_stat);
		lu_ssc.pending_ua = 0;
		if (cdb[0] != REQUEST_SENSE)
			return;
		dbuf_p->sam_stat = SAM_STAT_GOOD;
	}

	/* Skip main op code processing if pre-cmd returns non-zero */
	if (cmd->lu->scsi_ops->ops[cdb[0]].pre_cmd_perform)
		err = cmd->lu->scsi_ops->ops[cdb[0]].pre_cmd_perform(cmd, NULL);

	if (!err)
		dbuf_p->sam_stat = cmd->lu->scsi_ops->ops[cdb[0]].cmd_perform(cmd);
	/* Post op code processing regardless */
	if (cmd->lu->scsi_ops->ops[cdb[0]].post_cmd_perform)
		cmd->lu->scsi_ops->ops[cdb[0]].post_cmd_perform(cmd, NULL);

	last_cmd = cdb[0];

	return;
}

static struct media_details *check_media_can_load(struct list_head *mdl, int mt) {
	struct media_details *m_detail;

	MHVTL_DBG(2, "Looking for media_type: 0x%02x", mt);

	list_for_each_entry(m_detail, mdl, siblings) {
		MHVTL_DBG(3, "testing against m_detail->media_type (0x%02x)",
				  m_detail->media_type);
		if (m_detail->media_type == (unsigned int)mt)
			return m_detail;
	}
	return NULL;
}

/*
 * Attempt to load PCL - i.e. Open datafile and read in BOT header & MAM
 *
 * Returns:
 * == 0 -> Load OK
 * == 1 -> Tape already loaded.
 * == 2 -> format corrupt.
 * == 3 -> cartridge does not exist or cannot be opened.
 */

int loadTape(char *PCL, uint8_t *sam_stat) {
	int					  rc;
	uint64_t			  fg = TA_NONE; /* TapeAlert flags */
	int					  overflow;
	struct media_details *m_detail;
	struct lu_phy_attr	 *lu;
	uint16_t			  ua = 0; /* unit attention to post once loaded */

	lu_ssc.bytesWritten_I = 0; /* Global - Bytes written this load */
	lu_ssc.bytesWritten_M = 0; /* Global - Bytes written this load */
	lu_ssc.bytesRead_I	  = 0; /* Global - Bytes read this load */
	lu_ssc.bytesRead_M	  = 0; /* Global - Bytes read this load */
	memset(lu_ssc.load_errors, 0, sizeof(lu_ssc.load_errors));
	memset(lu_ssc.counter_errors, 0, sizeof(lu_ssc.counter_errors));
	lu					  = lu_ssc.pm->lu;

	rc = load_tape(PCL, sam_stat);
	if (rc) {
		MHVTL_ERR("Media load failed.. Unsupported format");
		lu_ssc.mediaSerialNo[0] = '\0';
		if (rc == 2) {
			/* TapeAlert - Unsupported format */
			fg = TA_MEDIA_NOT_SUPPORTED;
			update_TapeAlert(fg);
		}
		MHVTL_LOG("Tape Load (%s) failed with status: %d", PCL, rc);
		return rc;
	}

	set_tape_load_status(TAPE_LOADING);
	lu_ssc.pm->media_load(lu, TAPE_LOADED);

	overflow = snprintf((char *)lu_ssc.mediaSerialNo,
						sizeof(mam.MediumSerialNumber) - 1,
						"%s",
						(char *)mam.MediumSerialNumber);
	if (overflow >= sizeof(mam.MediumSerialNumber) - 1) {
		MHVTL_ERR("MAM medium serial number truncated to %s", mam.MediumSerialNumber);
	}

	MHVTL_DBG(1, "Media type '%s' loaded with S/No. : %s",
			  lookup_media_type(lu_ssc.pm->media_handling,
								mam.MediaType),
			  mam.MediumSerialNumber);

	rewind_tape(sam_stat);

	lu_ssc.max_capacity = get_unaligned_be64(&mam.max_capacity);

	switch (mam.MediumType) {
	case MEDIA_TYPE_DATA:
		set_current_state(MHVTL_STATE_LOADING);
		OK_to_write = 1; /* Reset flag to OK. */
		if (lu_ssc.pm->clear_WORM)
			lu_ssc.pm->clear_WORM(&lu->mode_pg);
		ua = E_NOT_READY_TO_TRANSITION;
		break;
	case MEDIA_TYPE_CLEAN:
		set_current_state(MHVTL_STATE_LOADING_CLEAN);
		OK_to_write = 0;
		if (lu_ssc.pm->clear_WORM)
			lu_ssc.pm->clear_WORM(&lu->mode_pg);
		if (lu_ssc.pm->cleaning_media)
			lu_ssc.pm->cleaning_media(&lu_ssc);
		fg |= TA_CLEANING_MEDIA;
		MHVTL_DBG(1, "Cleaning media loaded");
		ua = E_CLEANING_CART_INSTALLED;
		break;
	case MEDIA_TYPE_WORM:
		set_current_state(MHVTL_STATE_LOADING_WORM);
		/* Special condition...
		 * If we
		 * - rewind,
		 * - write filemark
		 * - EOD
		 * We set this as writable media as the tape is blank.
		 */
		if (!lu_ssc.pm->set_WORM) { /* PM doesn't support WORM */
			MHVTL_DBG(1, "load failed - WORM media,"
						 " but drive doesn't support WORM");
			goto mismatchmedia;
		}

		if (c_pos->blk_type == B_EOD) {
			OK_to_write = 1;
		} else if (c_pos->blk_type != B_FILEMARK) {
			OK_to_write = 0;

			/* Check that this header is a filemark and
			 * the next header is End of Data.
			 * If it is, we are OK to write
			 */
		} else if (position_to_block(1, sam_stat)) {
			OK_to_write = 0;
		} else {
			if (c_pos->blk_type == B_EOD)
				OK_to_write = 1;
			else
				OK_to_write = 0;
			rewind_tape(sam_stat);
		}
		lu_ssc.pm->set_WORM(&lu->mode_pg);
		MHVTL_DBG(1, "Write Once Read Many (WORM) media loaded");
		ua = E_NOT_READY_TO_TRANSITION;
		break;
	case MEDIA_TYPE_NULL: /* Special - don't save data, just metadata */
		set_current_state(MHVTL_STATE_LOADING);
		OK_to_write = 1; /* Reset flag to OK. */
		ua = E_NOT_READY_TO_TRANSITION;
		break;
	}

	/* Set TapeAlert flg 32h => */
	/*	Lost Statics */
	if (mam.record_dirty != 0) {
		fg = TA_LOST_STATISTICS;
		MHVTL_DBG(1, "Previous unload was not clean");
	}

	if (lu_ssc.max_capacity) {
		lu_ssc.early_warning_position =
			lu_ssc.max_capacity -
			lu_ssc.early_warning_sz;

		lu_ssc.prog_early_warning_position =
			lu_ssc.early_warning_position -
			lu_ssc.prog_early_warning_sz;
	}

	if (lu_ssc.pm->drive_supports_early_warning) {
		if (lu_ssc.pm->drive_supports_prog_early_warning) {
			MHVTL_DBG(2, "Tape capacity: %" PRId64 " + Early Warning %" PRId64 " + Prog Early Warning %" PRId64,
					  lu_ssc.max_capacity,
					  lu_ssc.early_warning_sz,
					  lu_ssc.prog_early_warning_sz);

		} else {
			MHVTL_DBG(2, "Tape capacity: %" PRId64 " + Early Warning %" PRId64,
					  lu_ssc.max_capacity,
					  lu_ssc.early_warning_sz);
		}
	} else {
		MHVTL_DBG(2, "Tape capacity: %" PRId64, lu_ssc.max_capacity);
	}

	/* Increment load count */
	updateMAM(sam_stat, 1);

	m_detail = check_media_can_load(&lu_ssc.supported_media_list,
									mam.MediaType);

	if (!m_detail) { /* Media not defined.. Reject */
		MHVTL_DBG(3, "Undefined Media rejected");
		goto mismatchmedia;
	}

	MHVTL_DBG(2, "Load Capability: 0x%02x", m_detail->load_capability);

	/* Now check for WORM support */
	switch (mam.MediumType) {
	case MEDIA_TYPE_WORM:
		/* If media is WORM, check drive will allow mount */
		if (m_detail->load_capability & (LOAD_WORM | LOAD_RW)) {
			/* Prev check will correctly set OK_to_write flag */
			MHVTL_DBG(2, "Allow LOAD as R/W WORM");
		} else if (m_detail->load_capability & (LOAD_WORM | LOAD_RO)) {
			MHVTL_DBG(2, "Allow LOAD as R/O WORM");
			OK_to_write = 0;
		} else {
			MHVTL_ERR("Load failed: Unable to load as WORM");
			goto mismatchmedia;
		}
		break;
	case MEDIA_TYPE_DATA:
		/* Allow media to be either RO or RW */
		if (m_detail->load_capability & LOAD_RO) {
			MHVTL_DBG(2, "Mounting READ ONLY");
			lu_ssc.MediaWriteProtect = MEDIA_READONLY;
			OK_to_write				 = 0;
		} else if (m_detail->load_capability & LOAD_RW) {
			if (mam.Flags & MAM_FLAGS_MEDIA_WRITE_PROTECT) {
				set_lp_11_wp(1); /* Update WriteProtect bit in LogPage 0x11 */
				MHVTL_DBG(2, "Mounting READ ONLY - WP set");
				lu_ssc.MediaWriteProtect = MEDIA_READONLY;
				OK_to_write				 = 0;
			} else {
				MHVTL_DBG(2, "Mounting READ/WRITE");
				set_lp_11_wp(0); /* Update WriteProtect bit in LogPage 0x11 */
				lu_ssc.MediaWriteProtect = MEDIA_WRITABLE;
				OK_to_write				 = 1;
			}
		} else if (m_detail->load_capability & LOAD_FAIL) {
			MHVTL_ERR("Load failed: Data format not suitable for "
					  "read/write or read-only");
			goto mismatchmedia;
		}
		break;
	case MEDIA_TYPE_NULL:
		break;
	default: /* Can't write to cleaning media */
		OK_to_write = 0;
		break;
	}

	/* Update TapeAlert flags */
	update_TapeAlert(fg);

	MHVTL_DBG(1, "Media is%s writable", (OK_to_write) ? "" : " not");

	modeBlockDescriptor[0] = mam.MediumDensityCode;

	MHVTL_DBG(1, "Setting MediumDensityCode to %s (0x%02x)"
				 " Media type: 0x%02x",
			  lookup_density_name(lu_ssc.pm->media_handling,
								  mam.MediumDensityCode),
			  mam.MediumDensityCode,
			  (uint8_t)lu->mode_media_type);

	delay_opcode(DELAY_LOAD, lu_ssc.delay_load);
	/* The medium has gone from demounted to mounted, which is where SSC has
	 * the drive set the partition fields of the medium partition mode page
	 * from the volume now loaded.
	 */
	update_medium_partition_page(lu);

	set_current_state(MHVTL_STATE_LOADED);
	lu_ssc.pending_ua = ua;
	return 0; /* Return successful load */

mismatchmedia:
	unload_tape(sam_stat);
	fg |= TA_MEDIA_NOT_SUPPORTED; /* Unsupported format */
	update_TapeAlert(fg);
	MHVTL_ERR("Tape %s failed to load with type '%s' in drive type '%s'",
			  PCL,
			  lookup_media_type(lu_ssc.pm->media_handling,
								mam.MediaType),
			  lu_ssc.pm->name);
	set_tape_load_status(TAPE_UNLOADED);
	lu_ssc.pm->media_load(lu, TAPE_UNLOADED);
	delay_opcode(DELAY_LOAD, lu_ssc.delay_load);
	set_current_state(MHVTL_STATE_LOAD_FAILED);
	return LOAD_INCOMPATIBLE_MEDIUM;
}

static void dump_linked_list(void) {
	struct media_details *m_detail;
	struct list_head	 *mdl;

	MHVTL_DBG(3, "Dumping media type support");

	mdl = &lu_ssc.supported_media_list;

	list_for_each_entry(m_detail, mdl, siblings) {
		MHVTL_DBG(3, "Media type: 0x%02x, status: 0x%02x",
				  m_detail->media_type,
				  m_detail->load_capability);
	}
}

/* Strip (recover) the 'Physical Cartridge Label'
 *   Well at least the data filename which relates to the same thing
 */
static char *strip_PCL(char *str, int start) {
	char *q;
	char *p;
	int	  a;

	p = str + start;

	/* p += 'start' (skip over 'load' string)
	 * Then keep going until '*p' is a space or NULL
	 */
	for (a = 0, q = p; a < strlen(str) - start; a++, q++) {
		if (isspace(*q) || *q == '\0') {
			*q = '\0';
			break;
		}
	}
	MHVTL_DBG(3, "Returning: \"%s\"", p);
	return p;
}

void unloadTape(int update_library, uint8_t *sam_stat) {
	struct lu_phy_attr *lu = lu_ssc.pm->lu;

	/* The cartridge a pending unit attention was about is gone */
	lu_ssc.pending_ua = 0;

	switch (get_tape_load_status()) {
	case TAPE_LOADING:
	case TAPE_LOADED:
		/* Don't update load count on unload -done at load time */
		updateMAM(sam_stat, 0);
		unload_tape(sam_stat);
		if (lu_ssc.pm->clear_WORM)
			lu_ssc.pm->clear_WORM(&lu->mode_pg);
		if (lu_ssc.cleaning_media_state)
			lu_ssc.cleaning_media_state = NULL;
		lu_ssc.pm->media_load(lu, TAPE_UNLOADED);
		delay_opcode(DELAY_UNLOAD, lu_ssc.delay_unload);
		break;
	default:
		MHVTL_DBG(2, "Tape not mounted");
		break;
	}
	if (lu_ssc.encryption_ckod) {
		clear_encryption_parameters(&lu_ssc);
		if (lu_ssc.pm->update_encryption_mode)
			lu_ssc.pm->update_encryption_mode(&lu->mode_pg, NULL, 0);
	}
	if (update_library && lu_ssc.inLibrary && library_id > 0) {
		SEND_MSG_AND_LOG(msg_eject, (uint64_t)library_id);
	}
	set_tape_load_status(TAPE_UNLOADED);
	OK_to_write = 0;
}

static const char *compression_name(uint8_t type) {
	switch (type) {
	case LZO:
		return "LZO";
	case ZLIB:
		return "ZLIB";
	case LZ4:
		return "LZ4";
	case ZSTD:
		return "ZSTD";
	default:
		return "NONE";
	}
}

/* "inject [hard|soft] read_error|write_error <n>" or "inject bad_data <n>",
 * as vtlcmd checked them; n of 0 disarms the error.
 */
static void process_inject(const char *text) {
	char				 word[2][32];
	const char			*type;
	uint64_t			 after_bytes;
	enum inject_severity severity = INJECT_HARD;
	int					 has_severity;

	if (sscanf(text, "inject %31s %31s %" SCNu64, word[0], word[1], &after_bytes) == 3) {
		has_severity = 1;
		type		 = word[1];
		if (!strcmp(word[0], "soft"))
			severity = INJECT_SOFT;
		else if (strcmp(word[0], "hard"))
			goto invalid;
	} else if (sscanf(text, "inject %31s %" SCNu64, word[0], &after_bytes) == 2) {
		has_severity = 0;
		type		 = word[0];
	} else {
		goto invalid;
	}

	if (!strcmp(type, "read_error"))
		inject_read_error(after_bytes, severity);
	else if (!strcmp(type, "write_error"))
		inject_write_error(after_bytes, severity);
	else if (!strcmp(type, "bad_data") && !has_severity)
		inject_bad_data(after_bytes);
	else
		goto invalid;
	MHVTL_LOG("%s: %s", after_bytes ? "Armed" : "Cancelled", text);
	return;

invalid:
	MHVTL_LOG("Invalid inject command: %s", text);
}

static int processMessageQ(struct q_msg *msg, uint8_t *sam_stat) {
	char			   *pcl;
	char				s[128];
	char			   *z;
	int					rc;
	struct lu_phy_attr *lu;
	int					pcl_len;
	uint64_t			fg = TA_NONE; /* TapeAlert flags */

	lu = lu_ssc.pm->lu;

	MHVTL_DBG(1, "%ld: Received message \"%s\" from snd_id %ld",
			  my_id, msg->text, msg->snd_id);

	/* Tape Load message from Library */
	if (!strncmp(msg->text, "lload", 5)) {
		/* Only the library sends "lload", and only to its own drives.
		 * From the library this drive is configured in, it counts as
		 * "Register": the load may come before the library has read
		 * this daemon's "Register request".
		 */
		if (!lu_ssc.inLibrary && library_id > 0 && msg->snd_id == library_id) {
			MHVTL_LOG("Load from library %d before \"Register\": "
					  "registering", library_id);
			lu_ssc.inLibrary = 1;
		}
		if (!lu_ssc.inLibrary) {
			MHVTL_DBG(2, "lload & drive not in library");
			/* The library waits for an answer: give it one */
			snprintf(s, sizeof(s), "%s - drive is not in a library", msg_load_failed);
			SEND_MSG_AND_LOG(s, msg->snd_id);
			return 0;
		}

		if (lu_ssc.barcode) {
			MHVTL_ERR("%ld: snd_id %ld: Tape \"%s\" already in mouth of drive",
					  my_id, msg->snd_id, lu_ssc.barcode);
			snprintf(s, sizeof(s), "Load failed - %s is already in mouth of drive", lu_ssc.barcode);
		} else {
			/* 'lload ' => offset of 6 */
			pcl		= strip_PCL(msg->text, 6);
			pcl_len = strlen(pcl) + 2;

			lu_ssc.barcode = malloc(pcl_len);
			if (!lu_ssc.barcode) {
				MHVTL_ERR("Ugghhh... out of memory allocating buffer for barcode: %s", pcl);
				snprintf(s, sizeof(s), "%s: %s", msg_load_failed, pcl);
			} else {
				rc = loadTape(pcl, sam_stat);
				strncpy(lu_ssc.barcode, pcl, pcl_len);
				if (rc == LOAD_INCOMPATIBLE_MEDIUM)
					snprintf(s, sizeof(s), "%s: %s", msg_load_failed_incompatible, pcl);
				else
					snprintf(s, sizeof(s), "%s: %s", (get_tape_load_status() == TAPE_UNLOADED) ? msg_load_failed : msg_load_ok, pcl);
				/* If load fails - clean up 'barcode' */
				if (rc) {
					MHVTL_LOG("Mount of %s failed, return code: %d", pcl, rc);
					free(lu_ssc.barcode);
					lu_ssc.barcode = NULL;
					if (rc == 2) {
						/* TapeAlert - Unsupported format */
						fg = TA_MEDIA_NOT_SUPPORTED;
						update_TapeAlert(fg);
					}
				}
			}
		}
		SEND_MSG_AND_LOG(s, msg->snd_id);
		if (lu_ssc.barcode)
			set_lp11_medium_present(1);
		else
			set_lp11_medium_present(0);
	}

	/* Tape Load message from User space */
	if (!strncmp(msg->text, "load", 4)) {
		pcl		= strip_PCL(msg->text, 5);
		pcl_len = strlen(pcl) + 2;
		if (lu_ssc.prevent_removal && lu_ssc.barcode) {
			MHVTL_LOG("Load of %s refused: medium removal of %s is prevented",
					  pcl, lu_ssc.barcode);
			return 0;
		}
		if (lu_ssc.inLibrary)
			MHVTL_ERR("Warn: Tape assigned to library - The library can't remove this tape !");
		if (get_tape_load_status() == TAPE_LOADED) {
			MHVTL_DBG(2, "A tape is already mounted");
		} else {
			loadTape(pcl, sam_stat);
		}
		/* Prevent a manual load, and the library moving another in it's place
		 * Feature: There is no logic to remove the tape from 'mouth' of drive
		 *          A restart of the daemon will be required..
		 */
		if (lu_ssc.barcode) {
			free(lu_ssc.barcode);
		}
		lu_ssc.barcode = malloc(pcl_len);
		if (lu_ssc.barcode) {
			strncpy(lu_ssc.barcode, pcl, pcl_len);
			set_lp11_medium_present(1);
		} else {
			MHVTL_ERR("Ugghhh... out of memory allocating buffer for barcode: %s", pcl);
		}
	}

	/* This needs to be called if an 'mt -f /dev/st* offline' rather than an 'unload' from library daemon */
	if (!strncmp(msg->text, msg_set_empty, strlen(msg_set_empty))) {
		/* string define in q.h */
		unloadTape(FALSE, sam_stat); /* Unload - in case something is loaded */
		free(lu_ssc.barcode);
		lu_ssc.barcode = NULL;
		SEND_MSG_AND_LOG(msg_unload_ok, msg->snd_id);
		set_lp11_medium_present(0);
	}

	if (!strncmp(msg->text, msg_mount_state, strlen(msg_mount_state))) {
		/* string define in q.h */
		sprintf(s, "%s", (lu_ssc.barcode) ? msg_occupied : msg_not_occupied);
		SEND_MSG_AND_LOG(s, msg->snd_id);
	}

	if (!strncmp(msg->text, "unload", 6)) {
		/* The library's unload is never prevented; an operator's is
		 * (GA32-0928-07 5.2.14.1, p.107, and Table 51, p.93).
		 */
		if (lu_ssc.prevent_removal && lu_ssc.barcode &&
			!(library_id > 0 && msg->snd_id == library_id)) {
			SEND_MSG_AND_LOG("Unload failed - medium removal prevented",
							 msg->snd_id);
			return 0;
		}
		unloadTape(FALSE, sam_stat);
		SEND_MSG_AND_LOG(msg_unload_ok, msg->snd_id);
		free(lu_ssc.barcode);
		lu_ssc.barcode = NULL;
		set_lp11_medium_present(0);
	}

	if (!strncmp(msg->text, "exit", 4))
		return 1;

	if (!strcmp(msg->text, "Register")) {
		lu_ssc.inLibrary = 1;
		MHVTL_DBG(1, "Notice from Library controller : %s", msg->text);
		/*		find_media_home_directory(NULL, library_id); */
	}

	if (!strncmp(msg->text, "verbose", 7)) {
		if (verbose)
			verbose--;
		else
			verbose = 3;
		MHVTL_LOG("Verbose: %s at level %d",
				  verbose ? "enabled" : "disabled", verbose);
	}

	if (!strncmp(msg->text, "InquiryDataChange", 17))
		set_inquiry_data_changed();

	if (!strncmp(msg->text, "TapeAlert", 9)) {
		uint64_t flg = TA_NONE;
		sscanf(msg->text, "TapeAlert %" PRIx64, &flg);
		update_TapeAlert(flg);
	}

	if (!strncmp(msg->text, "compression", 11)) {
		sscanf(msg->text, "compression %s", &s[0]);
		if (!strncasecmp(s, "lzo", 3))
			lu_ssc.compressionType = LZO;
		if (!strncasecmp(s, "zlib", 4))
			lu_ssc.compressionType = ZLIB;
		if (!strncasecmp(s, "lz4", 3))
			lu_ssc.compressionType = LZ4;
		if (!strncasecmp(s, "zstd", 4))
			lu_ssc.compressionType = ZSTD;
		MHVTL_DBG(1, "Compression set to %s",
				  compression_name(lu_ssc.compressionType));
	}

	if (!strncasecmp(msg->text, "append", 6)) {
		s[0] = '\0';
		sscanf(msg->text, "Append Only %s", &s[0]);
		if (strlen(s) < 2)
			sscanf(msg->text, "APPEND ONLY %s", &s[0]);
		if (strlen(s) < 2)
			sscanf(msg->text, "append only %s", &s[0]);

		if (lu_ssc.pm->drive_supports_append_only_mode) {
			struct mode *m;

			m = lookup_mode_pg(&lu->mode_pg, 0x10, 1);
			if (!m) {
				MHVTL_LOG("Can't find Append Only mode page"
						  ", Drive should support Append Only");
				return 0;
			}

			if (!strncasecmp(s, "Yes", 3)) {
				m->pcodePointer[5] |= 0x10;
				lu_ssc.append_only_mode = 1;
				MHVTL_DBG(1, "Append Only set to \"Yes\"");
			} else if (!strncasecmp(s, "No", 2)) {
				m->pcodePointer[5] &= 0x0f;
				lu_ssc.append_only_mode = 0;
				MHVTL_DBG(1, "Append Only set to \"No\"");
			} else {
				MHVTL_LOG("Append Only value: %s unknown,"
						  " Leaving unchanged at: %s",
						  s,
						  (m->pcodePointer[5] & 0xf0) ? "Yes" : "No");
			}
		} else
			MHVTL_LOG("This drive does not support Append Only mode");
	}
	if (!strncasecmp(msg->text, "delay load", 10)) {
		z = strtok(msg->text, " ");
		z = strtok(NULL, " ");
		z = strtok(NULL, " ");
		if (atoi(z) > 0)
			lu_ssc.delay_load = min(atoi(z), MAX_DELAY_LOAD);
		else
			lu_ssc.delay_load = 0;
		MHVTL_DBG(2, "Setting delay_load to %d", lu_ssc.delay_load);
	}
	if (!strncasecmp(msg->text, "delay unload", 12)) {
		z = strtok(msg->text, " ");
		z = strtok(NULL, " ");
		z = strtok(NULL, " ");
		if (atoi(z) > 0)
			lu_ssc.delay_unload = min(atoi(z), MAX_DELAY_UNLOAD);
		else
			lu_ssc.delay_unload = 0;
		MHVTL_DBG(2, "Setting delay_unload to %d", lu_ssc.delay_unload);
	}
	if (!strncasecmp(msg->text, "delay rewind", 12)) {
		z = strtok(msg->text, " ");
		z = strtok(NULL, " ");
		z = strtok(NULL, " ");
		if (atoi(z) > 0)
			lu_ssc.delay_rewind = min(atoi(z), MAX_DELAY_REWIND);
		else
			lu_ssc.delay_rewind = 0;
		MHVTL_DBG(2, "Setting delay_rewind to %d", lu_ssc.delay_rewind);
	}
	if (!strncasecmp(msg->text, "delay thread", 12)) {
		z = strtok(msg->text, " ");
		z = strtok(NULL, " ");
		z = strtok(NULL, " ");
		if (atoi(z) > 0)
			lu_ssc.delay_thread = min(atoi(z), MAX_DELAY_THREAD);
		else
			lu_ssc.delay_thread = 0;
		MHVTL_DBG(2, "Setting delay_thread to %d", lu_ssc.delay_thread);
	}
	if (!strncasecmp(msg->text, "delay position", 14)) {
		z = strtok(msg->text, " ");
		z = strtok(NULL, " ");
		z = strtok(NULL, " ");
		if (atoi(z) > 0)
			lu_ssc.delay_position = min(atoi(z), MAX_DELAY_POSITION);
		else
			lu_ssc.delay_position = 0;
		MHVTL_DBG(2, "Setting delay_position to %d", lu_ssc.delay_position);
	}
	if (!strncmp(msg->text, "inject", 6))
		process_inject(msg->text);

	if (!strncmp(msg->text, "debug", 5)) {
		if (debug > 4) {
			debug = 1;
		} else if (debug > 1) {
			debug++;
		} else {
			debug++;
			verbose = 4;
		}
		printf("Debug: %d\n", debug);
	}

	if (!strncmp(msg->text, "dump", 4))
		dump_linked_list();

	return 0;
}

/*
 * A place to setup any customisations (WORM / Security handling)
 */
/*
 * 'Encryption: aes-gcm', the default, needs libcrypto. Built without it the
 * drive offers no encryption at all rather than fall back to storing the
 * key in every block header.
 */
static void setup_encryption(struct lu_phy_attr *lu) {
	struct mode *m;

	gcm_init(!lu_ssc.simulated_encryption);
	if (lu_ssc.simulated_encryption || mhvtl_crypto_available() ||
		!lu_ssc.pm->drive_supports_SP)
		return;

	MHVTL_LOG("%s: built without OpenSSL, no AES-GCM: encryption disabled. "
			  "'Encryption: simulated' restores the key-in-header kind",
			  lu_ssc.pm->name);
	unregister_ops(lu, SECURITY_PROTOCOL_IN);
	unregister_ops(lu, SECURITY_PROTOCOL_OUT);
	lu_ssc.pm->drive_supports_SP = 0;
	m = lookup_mode_pg(&lu->mode_pg, MODE_VENDOR_SPECIFIC_24H, 0);
	if (m)
		m->pcodePointer[7] &= ~ENCR_C;
	dealloc_mode_page(lu, MODE_ENCRYPTION_MODE, 0x20);
}

static void config_lu(struct lu_phy_attr *lu) {
	int i;

	for (i = 0; tape_drives[i].name; i++) {
		if (!strncmp(tape_drives[i].name, lu->product_id,
					 max(strlen(tape_drives[i].name),
						 strlen(lu->product_id)))) {

			drive_init = tape_drives[i].init;
			break;
		}
	}

	lu_ssc.early_warning_sz		 = EARLY_WARNING_SZ;
	lu_ssc.prog_early_warning_sz = 0;

	drive_init(lu);

	if (lu_ssc.configCompressionEnabled) {
		lu_ssc.pm->set_compression(&lu->mode_pg, lu_ssc.configCompressionFactor);
		set_lp11_compression(1);
	} else {
		lu_ssc.pm->clear_compression(&lu->mode_pg);
		set_lp11_compression(0);
	}

	setup_encryption(lu);

	/* Pages are fully built (including the compression override); snapshot
	 * them as the default values returned for MODE SENSE PC=2. */
	freeze_mode_page_defaults(lu);

	MHVTL_DBG(1, "%s: supports WORM : %s", lu_ssc.pm->name, lu_ssc.pm->drive_supports_WORM ? "Yes" : "No");
	MHVTL_DBG(1, "%s: supports append-only mode : %s", lu_ssc.pm->name, lu_ssc.pm->drive_supports_append_only_mode ? "Yes" : "No");
	MHVTL_DBG(1, "%s: supports Security Protocol : %s", lu_ssc.pm->name, lu_ssc.pm->drive_supports_SP ? "Yes" : "No");
	MHVTL_DBG(1, "%s: supports early warning mode : %s", lu_ssc.pm->name, lu_ssc.pm->drive_supports_early_warning ? "Yes" : "No");
	MHVTL_DBG(1, "%s: supports prog early warning mode : %s", lu_ssc.pm->name, lu_ssc.pm->drive_supports_prog_early_warning ? "Yes" : "No");
	MHVTL_DBG(1, "%s: supports SCSI Persistent Reservation : %s", lu_ssc.pm->name, lu_ssc.pm->drive_supports_SPR ? "Yes" : "No");
	MHVTL_DBG(1, "%s: supports Data Integrity Validation (Logical Block Protection) : %s", lu_ssc.pm->name,
			  lu_ssc.pm->drive_supports_LBP == 0 ? "No" : lu_ssc.pm->drive_supports_LBP == 1 ? "RS-CRC only"
													  : lu_ssc.pm->drive_supports_LBP == 2	 ? "RS-CRC and CRC32C"
																							 : "Invalid");
	set_timestamp(0, 0); /* timestamp source - num mS from initialisation */
}

static void cleanup_drive_media_list(struct lu_phy_attr *lu) {
	struct priv_lu_ssc	 *lu_tape;
	struct media_details *mdp, *ndp;
	struct list_head	 *den_list;

	lu_tape	 = (struct priv_lu_ssc *)lu->lu_private;
	den_list = &lu_tape->supported_media_list;

	list_for_each_entry_safe(mdp, ndp, den_list, siblings) {
		list_del(&mdp->siblings);
		free(mdp);
	}
}

int add_drive_media_list(struct lu_phy_attr *lu, int status, char *s) {
	struct priv_lu_ssc	 *lu_tape;
	struct media_details *m_detail;
	struct list_head	 *den_list;
	int					  media_type;

	lu_tape	 = (struct priv_lu_ssc *)lu->lu_private;
	den_list = &lu_tape->supported_media_list;

	MHVTL_DBG(2, "Adding %s, status: 0x%02x", s, status);
	media_type = lookup_media_int(lu_tape->pm->media_handling, s);
	m_detail   = check_media_can_load(den_list, media_type);

	if (m_detail) {
		MHVTL_DBG(2, "Existing status for %s, status: 0x%02x",
				  s, m_detail->load_capability);
		m_detail->load_capability |= status;
		MHVTL_DBG(2, "Already have an entry for %s, new status: 0x%02x",
				  s, m_detail->load_capability);
	} else {
		MHVTL_DBG(2, "Adding new entry for %s", s);
		m_detail = zalloc(sizeof(struct media_details));
		if (!m_detail) {
			MHVTL_ERR("Failed to allocate %d bytes",
					  (int)sizeof(m_detail));
			return -ENOMEM;
		}
		m_detail->media_type	  = media_type;
		m_detail->load_capability = status;
		list_add_tail(&m_detail->siblings, den_list);
	}

	set_TapeAlert(0);
	return 0;
}

static struct device_type_template ssc_ops = {
	.ops = {
		SCSI_OP_RANGE(0x00, 0xff, spc_illegal_op),

		/* 0x00 -> 0x0f */
		SCSI_OP(0x00, ssc_tur),
		SCSI_OP_TO(0x01, ssc_rewind, MHVTL_LONG_CMD_TIMEOUT),
		SCSI_OP(0x03, spc_request_sense),
		SCSI_OP_TO(0x04, ssc_format_medium, MHVTL_LONG_CMD_TIMEOUT),
		SCSI_OP(0x05, ssc_read_block_limits),
		SCSI_OP(0x08, ssc_read_6),
		SCSI_OP(0x0a, ssc_write_6),
		SCSI_OP(0x0b, ssc_set_capacity),

		/* 0x10 -> 0x1f */
		SCSI_OP_TO(0x10, ssc_write_filemarks, MHVTL_LONG_CMD_TIMEOUT),
		SCSI_OP_TO(0x11, ssc_space_6, MHVTL_LONG_CMD_TIMEOUT),
		SCSI_OP(0x12, spc_inquiry),
		SCSI_OP(0x13, ssc_verify_6),
		SCSI_OP(0x15, ssc_mode_select),
		SCSI_OP(0x16, ssc_reserve),
		SCSI_OP(0x17, ssc_release),
		SCSI_OP_TO(0x19, ssc_erase, MHVTL_LONG_CMD_TIMEOUT),
		SCSI_OP(0x1a, spc_mode_sense),
		SCSI_OP_TO(0x1b, ssc_load_unload, MHVTL_LONG_CMD_TIMEOUT),
		SCSI_OP(0x1c, ssc_recv_diagnostics),
		SCSI_OP(0x1d, ssc_send_diagnostics),
		SCSI_OP(0x1e, ssc_allow_prevent_removal),

		/* 0x20 -> 0x2f */
		SCSI_OP_TO(0x2b, ssc_locate, MHVTL_LONG_CMD_TIMEOUT),

		/* 0x30 -> 0x3f */
		SCSI_OP(0x34, ssc_read_position),
		SCSI_OP(0x3c, spc_read_buffer),

		/* 0x40 -> 0x4f */
		SCSI_OP(0x44, ssc_report_density_support),
		SCSI_OP(0x4c, ssc_log_select),
		SCSI_OP(0x4d, ssc_log_sense),

		/* 0x50 -> 0x5f */
		SCSI_OP(0x55, ssc_mode_select),
		SCSI_OP(0x56, ssc_reserve),
		SCSI_OP(0x57, ssc_release),
		SCSI_OP(0x5a, spc_mode_sense),

		/* 0x60 -> 0x6f */
		/* 0x70 -> 0x7f */
		/* 0x80 -> 0x8f */
		SCSI_OP(0x82, ssc_allow_overwrite),
		SCSI_OP(0x8c, ssc_read_attributes),
		SCSI_OP(0x8d, ssc_write_attributes),

		/* 0x90 -> 0x9f */
		SCSI_OP_TO(0x91, ssc_space_16, MHVTL_LONG_CMD_TIMEOUT),
		SCSI_OP_TO(0x92, ssc_locate, MHVTL_LONG_CMD_TIMEOUT),

		/* 0xa0 -> 0xaf */
		SCSI_OP(0xa0, spc_illegal_op), /* processed in the kernel module */
		SCSI_OP(0xa3, ssc_a3_service_action),
		SCSI_OP(0xa4, ssc_a4_service_action),
		SCSI_OP(0xab, ssc_read_media_sn),

		/* 0xb0 -> 0xbf */
		/* 0xc0 -> 0xcf */
		/* 0xd0 -> 0xdf */
		/* 0xe0 -> 0xef */
		/* 0xf0 -> 0xff */
	}};

#define MALLOC_SZ 512
static int init_lu(struct lu_phy_attr *lu, unsigned minor, struct mhvtl_ctl *ctl) {
	struct vpd **lu_vpd = lu->lu_vpd;

	char			 device_conf[CONF_FILE_SZ];
	FILE			*conf;
	char			*b; /* Read from file into this buffer */
	int				 indx = 0xff;
	struct mhvtl_ctl tmpctl;
	int				 found = 0;
	int				 linecount;
	int				 n;

	if (get_config(device_conf, DEVICE_CONF, my_id) < 0) {
		exit(1);
	}

	INIT_LIST_HEAD(&lu->den_list);
	INIT_LIST_HEAD(&lu->log_pg);
	INIT_LIST_HEAD(&lu->mode_pg);

	lu->scsi_ops = &ssc_ops;

	strncpy(home_directory, MHVTL_HOME_PATH, HOME_DIR_PATH_SZ);

	lu->fifoname  = NULL;
	lu->fifo_fd	  = NULL;
	lu->fifo_flag = 0;
	lu->ptype	  = TYPE_TAPE;

	backoff		 = DEFLT_BACKOFF_VALUE;
	lbp_rscrc_be = 1; /* Default RSCRC is big-endian */

	lu->sense_p = &sense[0];

	/* Default inquiry bits */
	memset(&lu->inquiry, 0, MAX_INQUIRY_SZ);
	lu->inquiry[0] = TYPE_TAPE; /* SSC device */
	lu->inquiry[1] = 0x80;		/* Removable bit set */
	lu->inquiry[2] = 0x05;		/* SCSI Version (v3) */
	lu->inquiry[3] = 0x02;		/* Response Data Format */
	lu->inquiry[4] = 59;		/* Additional Length */
	lu->inquiry[6] = 0x01;		/* Addr16 */
	lu->inquiry[7] = 0x20;		/* Wbus16 */

	put_unaligned_be16(0x0300, &lu->inquiry[58]); /* SPC-3 No ver claimed */
	put_unaligned_be16(0x0960, &lu->inquiry[60]); /* iSCSI */
	put_unaligned_be16(0x0200, &lu->inquiry[62]); /* SSC */

	conf = fopen(device_conf, "r");
	if (!conf) {
		MHVTL_ERR("Can not open config file %s : %s",
				  device_conf, strerror(errno));
		perror("Can not open config file");
		exit(1);
	}
	b = zalloc(MALLOC_SZ);
	if (!b) {
		perror("Could not allocate memory");
		exit(1);
	}

	/* While read in a line */
	linecount = 0;
	while (readline(b, MALLOC_SZ, conf) != NULL) {
		linecount++;
		if (b[0] == '#') /* Ignore comments */
			continue;
		if (strlen(b) == 1) /* Reset drive number of blank line */
			indx = 0xff;
		/* sscanf() returns EOF or a partial count on a short line (C99
		 * 7.19.6.7p3), so only a header with all four fields may set the
		 * drive's address
		 */
		n = sscanf(b, "Drive: %d CHANNEL: %d TARGET: %d LUN: %d",
				   &indx, &tmpctl.channel,
				   &tmpctl.id, &tmpctl.lun);
		if (n == 4) {
			MHVTL_DBG(2, "Looking for %d, Found drive %u",
					  minor, indx);
			if (indx == minor) {
				found = 1;
				memcpy(ctl, &tmpctl, sizeof(tmpctl));
			}
		} else if (n > 0) {
			if ((unsigned int)indx == minor)
				MHVTL_ERR("Line %d: Drive: %d has no CHANNEL: TARGET: LUN:"
						  " - ignoring this drive",
						  linecount, indx);
			indx = 0xff;
		}
		if (indx == minor) {
			unsigned int c, d, e, f, g, h, j, k;
			int			 i;
			char		*v;

			v = conf_value(b, "Unit serial number");
			if (v) {
				conf_clamp_string(v, MAX_DRIVE_SN_LEN, linecount);
				snprintf(lu->lu_serial_no, sizeof(lu->lu_serial_no), "%-10s", v);
			}
			v = conf_value(b, "Vendor identification");
			if (v) {
				conf_clamp_string(v, VENDOR_ID_LEN, linecount);
				snprintf(lu->vendor_id, VENDOR_ID_LEN + 1, "%-8s", v);
				snprintf(&lu->inquiry[8], VENDOR_ID_LEN + 1, "%-8s", v);
			}
			v = conf_value(b, "Product identification");
			if (v) {
				conf_clamp_string(v, PRODUCT_ID_LEN, linecount);
				snprintf(lu->product_id, PRODUCT_ID_LEN + 1, "%-16s", v);
				snprintf(&lu->inquiry[16], PRODUCT_ID_LEN + 1, "%-16s", v);
			}
			v = conf_value(b, "Product revision level");
			if (v) {
				conf_clamp_string(v, PRODUCT_REV_LEN, linecount);
				snprintf(&lu->inquiry[32], PRODUCT_REV_LEN + 1, "%-4s", v);
			}
			v = conf_value(b, "Library ID");
			if (v && 1 == sscanf(v, "%d", &library_id)) {
				MHVTL_DBG(2, "Library ID: %d", library_id);
			}
			v = conf_value(b, "LBP RSCRC BE");
			if (v && 1 == sscanf(v, "%d", &lbp_rscrc_be)) {
				MHVTL_DBG(2, "Logical Block Protection RSCRC: %d", lbp_rscrc_be);
			}
			v = conf_value(b, "Backoff");
			if (v && 1 == sscanf(v, "%d", &i)) {
				if ((i > 1) && (i < 10000)) {
					MHVTL_DBG(1, "Backoff value: %d", i);
					backoff = i;
				}
			}
			v = conf_value(b, "Compression type");
			if (v) {
				if (!strncasecmp(v, "lzo", 3))
					lu_ssc.compressionType = LZO;
				if (!strncasecmp(v, "zlib", 4))
					lu_ssc.compressionType = ZLIB;
				if (!strncasecmp(v, "lz4", 3))
					lu_ssc.compressionType = LZ4;
				if (!strncasecmp(v, "zstd", 4))
					lu_ssc.compressionType = ZSTD;
				MHVTL_DBG(2, "Compression set to %s",
						  compression_name(lu_ssc.compressionType));
			}
			v = conf_value(b, "Encryption");
			if (v) {
				if (!strcasecmp(v, "simulated"))
					lu_ssc.simulated_encryption = 1;
				else if (!strcasecmp(v, "aes-gcm"))
					lu_ssc.simulated_encryption = 0;
				else
					MHVTL_ERR("Line %d: Encryption: expects 'aes-gcm' or 'simulated'"
							  " - ignored",
							  linecount);
			}
			if (sscanf(b, " Compression: factor %d enabled %d",
					   &i, &j) == 2) {
				lu_ssc.configCompressionFactor	= i;
				lu_ssc.configCompressionEnabled = j;
			} else if (sscanf(b, " Compression: %d", &i) == 1) {
				if ((i > Z_NO_COMPRESSION) && (i <= Z_BEST_COMPRESSION))
					lu_ssc.configCompressionFactor = i;
				else
					lu_ssc.configCompressionFactor = 0;
			} else if (conf_value(b, "Compression")) {
				MHVTL_ERR("Line %d: Compression: expects 'factor N enabled 0|1'"
						  " or 'N' - ignored",
						  linecount);
			}
			v = conf_value(b, "fifo");
			if (v)
				process_fifoname(lu, v, 0);
			i = sscanf(b,
					   " NAA: %02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
					   &c, &d, &e, &f, &g, &h, &j, &k);
			if (i == 8) {
				free(lu->naa);
				lu->naa = zalloc(48);
				if (lu->naa)
					sprintf((char *)lu->naa,
							"%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x",
							c, d, e, f, g, h, j, k);
				MHVTL_DBG(2, "Setting NAA: to %s", lu->naa);
			} else if (i > 0) {
				int y;

				free(lu->naa);
				lu->naa = NULL;
				for (y = 0; y < MALLOC_SZ; y++)
					if (b[y] == '\n')
						b[y] = 0;
				MHVTL_DBG(1, "NAA: Incorrect params %s"
							 " : using defaults",
						  b);
			}
		}
	}
	fclose(conf);
	free(b);

	if (found && !lu->inquiry[32]) {
		char *v;

		/* Default rev with mhvtl release info */
		v = get_version();
		MHVTL_DBG(1, "Adding default vers info: %s", v);
		snprintf(&lu->inquiry[32], PRODUCT_REV_LEN + 1, "%-4s", v);
		free(v);
	}

	/* Unit Serial Number */
	ibm_lto_serial_pad(lu->vendor_id, lu->product_id, lu->lu_serial_no,
					   sizeof(lu->lu_serial_no));
	lu_vpd[PCODE_OFFSET(0x80)] = alloc_vpd(strlen(lu->lu_serial_no));
	update_vpd_80(lu, lu->lu_serial_no);

	/* Device Identification */
	lu_vpd[PCODE_OFFSET(0x83)] = alloc_vpd(vpd_83_size(lu));
	update_vpd_83(lu, NULL);

	if (library_id)
		find_media_home_directory(NULL, library_id);

	if ((backoff < 10) || (backoff > 10000)) {
		backoff = DEFLT_BACKOFF_VALUE;
		MHVTL_LOG("Set default backoff value to %ld", backoff);
	}

	return found;
}

static void process_cmd(int cdev, uint8_t *buf, struct mhvtl_header *mhvtl_cmd,
						useconds_t pollInterval) {
	struct mhvtl_ds dbuf;
	uint8_t		   *cdb;

	/* Get the SCSI cdb from vtl driver
	 * - Returns SCSI command S/No. */

	cdb = (uint8_t *)&mhvtl_cmd->cdb;

	/* Interpret the SCSI command & process
	-> Returns no. of bytes to send back to kernel
	 */
	dbuf.sz		   = 0;
	dbuf.serialNo  = mhvtl_cmd->serialNo;
	dbuf.data	   = buf;
	dbuf.sam_stat  = lu_ssc.sam_status;
	dbuf.sense_buf = &sense;

	processCommand(cdev, cdb, &dbuf, pollInterval);

	/* Complete SCSI cmd processing */
	completeSCSICommand(cdev, &dbuf);

	/* dbuf.sam_stat was zeroed in completeSCSICommand */
	lu_ssc.sam_status = dbuf.sam_stat;
}

static void init_lu_ssc(struct priv_lu_ssc *lu_priv) {
	clear_sensitive(&app_encryption_state, sizeof(app_encryption_state));
	lu_priv->bufsize				 = 2 * 1024 * 1024;
	lu_priv->load_status			 = TAPE_UNLOADED;
	lu_priv->inLibrary				 = 0;
	lu_priv->sam_status				 = SAM_STAT_GOOD;
	lu_priv->pending_ua				 = 0;
	lu_priv->prevent_removal		 = 0;
	lu_priv->MediaWriteProtect		 = MEDIA_WRITABLE;
	lu_priv->capacity_unit			 = 1;
	lu_priv->configCompressionFactor = Z_BEST_SPEED;
	lu_priv->bytesRead_I			 = 0;
	lu_priv->bytesRead_M			 = 0;
	lu_priv->bytesWritten_I			 = 0;
	lu_priv->bytesWritten_M			 = 0;
	memset(lu_priv->load_errors, 0, sizeof(lu_priv->load_errors));
	memset(lu_priv->counter_errors, 0, sizeof(lu_priv->counter_errors));
	lu_priv->c_pos					 = c_pos;
	lu_priv->KEY_INSTANCE_COUNTER	 = 0;
	lu_priv->DECRYPT_MODE			 = 0;
	lu_priv->ENCRYPT_MODE			 = 0;
	lu_priv->encryption_ckod		 = 0;
	lu_priv->app_encr_info			 = &app_encryption_state;
	lu_priv->OK_2_write				 = &OK_to_write;
	lu_priv->barcode				 = NULL;
	lu_priv->mamp					 = &mam;
	INIT_LIST_HEAD(&lu_priv->supported_media_list);
	lu_priv->pm		   = NULL;
	lu_priv->state_msg = NULL;

	cumul_pollInterval = 0L;

	lu_priv->delay_load		= 0;
	lu_priv->delay_unload	= 0;
	lu_priv->delay_thread	= 0;
	lu_priv->delay_position = 0;
	lu_priv->delay_rewind	= 0;
}

/*
 * Be nice and free all malloc() on exit
 */
static void cleanup_lu(struct lu_phy_attr *lu) {
	int i;

	/* Free all VPD pages */
	for (i = 0x80; i < 0x100; i++) {
		if (lu->lu_vpd[PCODE_OFFSET(i)]) {
			dealloc_vpd(lu->lu_vpd[PCODE_OFFSET(i)]);
			lu->lu_vpd[PCODE_OFFSET(i)] = NULL;
		}
	}

	dealloc_all_mode_pages(lu);
	dealloc_all_log_pages(lu);

	cleanup_drive_media_list(lu);
	cleanup_density_support(&lu->den_list);

	free(lu->naa);

	cart_deinit();
}

void ssc_personality_module_register(struct ssc_personality_template *pm) {
	MHVTL_DBG(2, "%s", pm->name);
	lu_ssc.pm = pm;

	if (pm->drive_supports_SP) {
		register_ops(pm->lu, SECURITY_PROTOCOL_IN,
					 ssc_spin, NULL, NULL);
		register_ops(pm->lu, SECURITY_PROTOCOL_OUT,
					 ssc_spout, NULL, NULL);
	}
	if (pm->drive_supports_SPR) {
		register_ops(pm->lu, PERSISTENT_RESERVE_IN,
					 ssc_pr_in, NULL, NULL);
		register_ops(pm->lu, PERSISTENT_RESERVE_OUT,
					 ssc_pr_out, NULL, NULL);
	}
}

/* Neither printf() nor syslog() is async-signal-safe, so just note the
 * signal and let the main loop report it.
 */
static volatile sig_atomic_t caught_signo;

static void caught_signal(int signo) {
	caught_signo = signo;
}

static void report_caught_signal(void) {
	int signo = caught_signo;

	if (!signo)
		return;
	caught_signo = 0;
	MHVTL_LOG("Please use 'vtlcmd <index> exit' to shutdown nicely,"
			  " Received signal: %d",
			  signo);
}

int main(int argc, char *argv[]) {
	int				 cdev;
	int				 ret;
	int				 last_state = MHVTL_STATE_UNKNOWN;
	useconds_t		 sleep_time = 50000L; /* Used as backoff counter */
	uint8_t			*buf;
	pid_t			 child_cleanup, pid, ppid, sid;
	struct sigaction new_action, old_action;
	int				 fifo_retval;
	int				 opt;
	int				 foreground	  = 0;
	const pid_t		 not_started  = -2;
	int				 time_to_exit = 0;
	int				 exit_status = 0;

	char	   *progname = argv[0];
	char	   *fifoname = NULL;
	unsigned	minor	 = 0;

	struct mhvtl_header	 mhvtl_cmd;
	struct mhvtl_ctl	 ctl;

	/* Message Q */
	int mlen, r_qid;

	memset(&mhvtl_cmd, 0, sizeof(struct mhvtl_header));
	memset(&ctl, 0, sizeof(struct mhvtl_ctl));

	current_state = MHVTL_STATE_INIT;

	while ((opt = getopt(argc, argv, "dv::q:f::F")) != -1) {
		switch (opt) {
		case 'd':
			/* If debug, make verbose... */
			debug	   = 4;
			verbose	   = 9;
			foreground = 1;
			break;
		case 'v':
			if (optarg)
				verbose = atoi(optarg);
			else
				verbose++;
			/* limit verbosity to single digit */
			if (verbose > 9)
				verbose = 9;
			break;
		case 'q':
			my_id = atoi(optarg);
			/* The queue id becomes the char device minor, and the kernel
			 * module indexes a MAXPRIOR-entry array with it.
			 */
			if ((my_id < 0) || (my_id >= MAXPRIOR)) {
				fprintf(stderr, "error: queue ID out of range [1..%u]\n",
						MAXPRIOR - 1);
				usage(progname);
				exit(1);
			}
			break;
		case 'f':
			if (optarg)
				fifoname = strdup(optarg);
			break;
		case 'F':
			foreground = 1;
			break;
		default:
			usage(progname);
			exit(1);
		}
	}

	if (my_id < 0) {
		fprintf(stderr, "error: must supply queue ID\n");
		usage(progname);
		exit(1);
	}

	minor = my_id; /* Minor == Message Queue priority */

	openlog(progname, LOG_PID, LOG_DAEMON | LOG_WARNING);

	if (check_for_running_daemons(minor)) {
		printf("check_for_running_daemons(%d) returned true\n", minor);
		MHVTL_LOG("%s: version %s %s %s, found another running daemon... exiting", progname, MHVTL_VERSION, MHVTL_GITHASH, MHVTL_GITDATE);
		exit(2);
	} else {
		MHVTL_DBG(1, "No lock file found... Continuing");
	}

	if (lzo_init() != LZO_E_OK) {
		MHVTL_ERR("Could not initialize LZO... Exiting");
		exit(1);
	}

	/* Clear Sense arr */
	memset(sense, 0, sizeof(sense));

	/* Powered on / reset flag */
	reset_device();

	/* Initialise lu_ssc 'global vars' used by this daemon */
	init_lu_ssc(&lu_ssc);

	lunit.lu_private = &lu_ssc;

	/* Parse config file and build up each device */
	if (!init_lu(&lunit, minor, &ctl)) {
		fprintf(stderr, "error: Can not find entry for '%u' in config file\n",
				minor);
		exit(1);
	}

	/*
	 * Determine drive type
	 * register personality module
	 * Indirectly, mode page tables are initialised
	 */
	config_lu(&lunit);

	/* Select and initialize the transport backend */
	transport_select();

	/* Initialise message queue as necessary */
	if ((r_qid = init_queue()) == -1) {
		fprintf(stderr, "error: Could not initialise message queue\n");
		exit(1);
	}

	cdev = vtl_transport->open(minor, &ctl);
	if (cdev == -1) {
		MHVTL_ERR("Could not open transport for minor %u: %s",
			   minor, strerror(errno));
		fflush(NULL);
		exit(1);
	}

	buf = (uint8_t *)zalloc(lu_ssc.bufsize);
	if (NULL == buf) {
		perror("Problems allocating memory");
		exit(1);
	}

	{
		const char *hp = getenv("MHVTL_HOME_PATH");
		if (!hp || !hp[0]) hp = MHVTL_HOME_PATH;
		if ((chdir(hp)) < 0) {
			fprintf(stderr, "Unable to change directory to %s: %s\n",
				hp, strerror(errno));
			exit(-1);
		}
	}

	/* If debug or 'F' specified don't fork/run in background */
	if (!foreground) {
		ppid = getpid();

		switch (pid = fork()) {
		case 0: /* Child */
			break;
		case -1:
			perror("Failed to fork daemon");
			exit(-1);
			break;
		default:
			MHVTL_DBG(1, "Parent PID: %ld successfully started daemon: PID %ld",
					  (long)ppid, (long)pid);
			exit(0);
			break;
		}

		umask(0); /* Change the file mode mask */

		sid = setsid();
		if (sid < 0)
			exit(-1);

		close(STDIN_FILENO);
		close(STDERR_FILENO);
	}

	MHVTL_LOG("[%ld] Started %s: version %s %s %s verbose log lvl: %d, lu [%d:%d:%d]",
			  (long)getpid(), progname, MHVTL_VERSION, MHVTL_GITHASH, MHVTL_GITDATE, verbose,
			  ctl.channel, ctl.id, ctl.lun);
	MHVTL_DBG(1, "Size of buffer is %d", lu_ssc.bufsize);

#ifdef __x86_64__
	if (__builtin_cpu_supports("sse4.2")) {
		MHVTL_DBG(1, "crc32c using Intel sse4.2 hardware optimization");
	} else {
		MHVTL_DBG(1, "crc32c not using Intel sse4.2 optimization");
	}
#endif

	oom_adjust();

	new_action.sa_handler = caught_signal;
	new_action.sa_flags	  = 0;
	sigemptyset(&new_action.sa_mask);
	sigaction(SIGALRM, &new_action, &old_action);
	sigaction(SIGHUP, &new_action, &old_action);
	sigaction(SIGINT, &new_action, &old_action);
	sigaction(SIGPIPE, &new_action, &old_action);
	sigaction(SIGTERM, &new_action, &old_action);
	sigaction(SIGUSR1, &new_action, &old_action);
	sigaction(SIGUSR2, &new_action, &old_action);

	/* If fifoname passed as switch */
	if (fifoname)
		process_fifoname(&lunit, fifoname, 1);
	/* fifoname can be defined in device.conf */
	if (lunit.fifoname)
		open_fifo(&lunit.fifo_fd, lunit.fifoname);

	fifo_retval = inc_fifo_count();
	if (fifo_retval == -ENOMEM) {
		MHVTL_ERR("shared memory setup failed - exiting...");
		goto exit;
	} else if (fifo_retval < 0) {
		MHVTL_ERR("Failed to set fifo count()...");
	}

	child_cleanup = not_started;

	/* Handle what was queued for this drive before it started. The queue
	 * is shared by all daemons and outlives any one of them, so an "exit"
	 * sent while no vtltape ran on this id (e.g. "vtlcmd 11 exit" for a
	 * drive that is already stopped while the library runs) is still
	 * there and would stop this new daemon once it is idle. Drop it;
	 * vtllibrary drains its whole queue at startup for the same reason.
	 * Keep the rest, such as the library's "Register", which it sends at
	 * startup, usually before the drives are up.
	 *
	 * Take everything off the queue before handling any of it: a command
	 * can take a while (an unload waits for the drive), and an "exit"
	 * sent meanwhile is a live request for the main loop.
	 */
	{
		struct q_msg *pending = NULL, *p;
		size_t		  n		  = 0;

		while (msgrcv(r_qid, &lu_ssc.r_entry, MAXOBN, my_id, IPC_NOWAIT) > 0) {
			if (!strncmp(lu_ssc.r_entry.msg.text, "exit", 4)) {
				MHVTL_LOG("Ignoring \"exit\" queued before this daemon started");
				continue;
			}
			p = realloc(pending, (n + 1) * sizeof(*pending));
			if (!p) {
				MHVTL_ERR("Out of memory reading the message queue");
				break;
			}
			pending		 = p;
			pending[n++] = lu_ssc.r_entry.msg;
		}
		for (size_t i = 0; i < n; i++)
			processMessageQ(&pending[i], &lu_ssc.sam_status);
		free(pending);
	}

	/* The library sends "Register" only when it starts, and the queue
	 * holds it for a drive that starts later. A daemon that starts after
	 * an earlier one on this id took it (a restart) has none: ask the
	 * library for it, or every load from the library would be refused.
	 * If the library is not running, it drops the request when it starts
	 * and sends "Register" then.
	 */
	if (library_id > 0 && !lu_ssc.inLibrary) {
		/* At most one request waits: a library that never starts does
		 * not collect one from every restart of this daemon.
		 */
		withdraw_msg(r_qid, library_id, msg_register_request);
		MHVTL_DBG(1, "%ld: Asking library %d for \"Register\"", my_id, library_id);
		send_msg(msg_register_request, library_id);
	}

	for (;;) {
		/* Check for anything in the messages Q */
		mlen = msgrcv(r_qid, &lu_ssc.r_entry, MAXOBN, my_id, IPC_NOWAIT);
		if (mlen > 0) {
			/* Poll again soon, as after a SCSI command: another
			 * message may be waiting. Not for "exit", which must
			 * wait for the interval to back off past the exit gate.
			 */
			if (processMessageQ(&lu_ssc.r_entry.msg, &lu_ssc.sam_status)) {
				time_to_exit = 1; /* Flag that we need to exit */
				MHVTL_DBG(1, "Exit called");
			} else {
				sleep_time = MIN_SLEEP_TIME;
			}
		} else if (mlen < 0 && errno != ENOMSG && errno != EINTR) {
			if ((r_qid = init_queue()) == -1) {
				MHVTL_ERR("Can not open message queue: %s",
						  strerror(errno));
			}
		}
		ret = vtl_transport->poll_cmd(cdev, &mhvtl_cmd);
		if (ret == VTL_TRANSPORT_LOST) {
			exit_status = VTL_EXIT_TRANSPORT_LOST;
			goto exit;
		}
		if (ret < 0) {
			MHVTL_DBG(2,
					  "poll_cmd: %d : %s",
					  ret, strerror(errno));
		} else {
			if (debug)
				printf("poll_cmd "
					   "returned: %d, interval: %ld\n",
					   ret, (long)sleep_time);
			if (child_cleanup) {
				if (child_cleanup == not_started) {
					child_cleanup = vtl_transport->add_lu(my_id, &ctl);
					if (!child_cleanup) {
						MHVTL_ERR("Failed to create logical unit - exiting...");
						goto exit;
					}
				}
				if (waitpid(child_cleanup, NULL, WNOHANG)) {
					MHVTL_DBG(1,
							  "[%ld] Cleaning up after add_lu "
							  "child pid: %d",
							  (long)getpid(), child_cleanup);
					child_cleanup = 0;
				} else {
					MHVTL_DBG(2, "[%ld] Child cleanup of %ld still outstanding", (long)getpid(), (long)child_cleanup);
				}
			}
			if (debug)
				fflush(NULL);
			switch (ret) {
			case VTL_QUEUE_CMD: /* A cdb to process */
				process_cmd(cdev, buf, &mhvtl_cmd, sleep_time);
				/* Something to do, reduce poll time */
				sleep_time = MIN_SLEEP_TIME;
				break;

			case VTL_IDLE:
				apply_mount_complete();
				report_caught_signal();
				usleep(sleep_time);

				/* While nothing to do, increase
				 * time we sleep before polling again.
				 */
				if (sleep_time < 1000000)
					sleep_time += backoff;

				break;

			default:
				MHVTL_LOG("poll_cmd returned %d", ret);
				sleep(1);
				break;
			}
			if (current_state != last_state) {
				status_change(lunit.fifo_fd,
							  current_state,
							  my_id,
							  &lu_ssc.state_msg);
				last_state = current_state;
			}
			if (sleep_time > 0xf000) {
				if (sleep_time < (0xf000 + backoff)) {
					if (get_tape_load_status() == TAPE_LOADED)
						set_current_state(MHVTL_STATE_LOADED_IDLE);
					else
						set_current_state(MHVTL_STATE_IDLE);
				}
				if (time_to_exit) /* enough cycles to ensure no outstanding work remains */
					goto exit;
			}
		}
	}

exit:
	vtl_transport->remove_lu(cdev, &ctl);
	cleanup_lu(&lunit);
	vtl_transport->close(cdev);
	free(buf);
	dec_fifo_count();
	if (lunit.fifo_fd) {
		fclose(lunit.fifo_fd);
		unlink(lunit.fifoname);
		free(lunit.fifoname);
	}
	free_lock(minor);
	exit(exit_status);
}
