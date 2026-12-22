/*
 * The shared library libvtlscsi.so function defs
 *
 * Copyright (C) 2005-2025 Mark Harvey markh794@gmail.com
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
#ifndef _VTLLIB_H_
#define _VTLLIB_H_

#ifndef Solaris
#include <endian.h>
#include <byteswap.h>
#endif

#include <stdio.h>
#include <inttypes.h>
#include <sys/types.h>
#include <unistd.h>

#include "vtl_common.h"
#include "mhvtl_list.h"
#include "vtlcart.h"

#ifndef MHVTL_CONFIG_PATH
#define MHVTL_CONFIG_PATH "/etc/mhvtl"
#endif

#ifndef MHVTL_HOME_PATH
/* Where all the tape data files belong. Both build systems (config.mk and
 * meson) define this to /var/lib/mhvtl; keep this fallback in agreement so a
 * build that does not pass -DMHVTL_HOME_PATH still uses the real default. */
#define MHVTL_HOME_PATH "/var/lib/mhvtl"
#endif

/*
http://scaryreasoner.wordpress.com/2009/02/28/checking-sizeof-at-compile-time/
 */
#define BUILD_BUG_ON(condition) ((void)sizeof(char[1 - 2 * !!(condition)]))

/* libtcmu_common.h defines the same three helpers; the TCMU handler includes
 * it first, so keep its definitions there instead of redefining them. */
#ifndef min
#define min(x, y) ({		\
	typeof(x) _x = (x);	\
	typeof(y) _y = (y);	\
	(void) (&_x == &_y);	\
	_x < _y ? _x : _y; })
#endif

#ifndef max
#define max(x, y) ({		\
	typeof(x) _x = (x);	\
	typeof(y) _y = (y);	\
	(void) (&_x == &_y);	\
	_x > _y ? _x : _y; })
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#endif

#define likely(x)	__builtin_expect((x), 1)
#define unlikely(x) __builtin_expect((x), 0)

#define STATUS_OK 0

#define STATUS_QUEUE_CMD 0xfe

#define SCSI_SN_LEN 16

/* Longest drive serial number kept: a T10 vendor ID based identifier is
 * vendor (8) + product (16) + serial, and the widest identifier area a
 * library reports in READ ELEMENT STATUS is 64 bytes (Quantum Scalar).
 */
#define MAX_DRIVE_SN_LEN 40

#define MAX_BARCODE_LEN	 16
#define LEFT_JUST_16_STR "%-16.16s"

#define MAX_INQ_ARR_SZ 64
#define MALLOC_SZ	   512

#define TAPE_UNLOADED 0
#define TAPE_LOADED	  1
#define TAPE_LOADING  2

#define MIN_SLEEP_TIME		5
#define DEFLT_BACKOFF_VALUE 400

#define HOME_DIR_PATH_SZ 1024
#define CONF_DIR_PATH_SZ 1024
#define CONF_FILE_SZ	 1024 + 256

#define MAX_PARTITIONS 4

typedef enum {
	DEVICE_CONF,
	LIBCONTENTS,
	LIBCONTENTS_PERSIST,
} conf_file;

/*
 * Medium Type Definitions
 */
#define MEDIA_TYPE_DATA		  0
#define MEDIA_TYPE_WORM		  1
#define MEDIA_TYPE_NULL		  2
#define MEDIA_TYPE_DIAGNOSTIC 3
#define MEDIA_TYPE_FIRMWARE	  4
#define MEDIA_TYPE_CLEAN	  6

#define MHVTL_NO_COMPRESSION 0

/* status definitions (byte[2] in the element descriptor) */
#define STATUS_Full		 0x01
#define STATUS_ImpExp	 0x02
#define STATUS_Except	 0x04
#define STATUS_Access	 0x08
#define STATUS_ExEnab	 0x10
#define STATUS_InEnab	 0x20
#define STATUS_Reserved6 0x40
#define STATUS_Reserved7 0x80
/* internal_status definitions: */
#define INSTATUS_NO_BARCODE 0x01

#define VOLTAG_LEN 36 /* size of voltag area in RES descriptor */
/* Of which the leading bytes are the volume identifier. The remainder is
 * the identification field qualifier, a reserved byte and the sequence
 * number (SMC-2 5.4.3).
 */
#define VOLTAG_ID_LEN 32
/* Volume identification field qualifier values (SMC-2 table 2) */
#define VOLTAG_VIQ_DETERMINED 0x00
#define VOLTAG_VIQ_UNREADABLE 0x02
/* Volume identification template in a SEND VOLUME TAG parameter list
 * (SMC-2 table 26). Shorter than VOLTAG_LEN: the template carries no
 * qualifier byte and no sequence number.
 */
#define SVT_TEMPLATE_LEN 32

#define VPD_86_SZ 0x3c
#define VPD_B0_SZ 4
#define VPD_B1_SZ SCSI_SN_LEN
#define VPD_B2_SZ 8
#define VPD_B5_SZ 8
#define VPD_C0_SZ 0x28

struct smc_type_slot {
	char	 type;
	uint32_t start;
	uint32_t number;
};

struct mode {
	struct list_head siblings;
	uint8_t			 pcode;				 /* Page code */
	uint8_t			 subpcode;			 /* Sub page code */
	int32_t			 pcodeSize;			 /* Size of page code data. */
	uint8_t			*pcodePointerBitMap; /* bitmap for changeable data */
	uint8_t			*pcodePointer;		 /* Pointer to page code data */
	uint8_t			*pcodePointerDefault; /* frozen default values (PC=2) */
	char			*description;		 /* ASCII text 'description' */
};

/* v2 of the tape media
 * Between BOT & blk #1, is the MAM (Medium Auxiliary Memory)
 */
#define MAM_VERSION 4

/* Length of the VOLUME COHERENCY INFORMATION attribute (0x080c).
 * SSC defines this as 0x46 bytes: a one byte VCR length, the 8 byte volume
 * change reference, an 8 byte coherency count, an 8 byte coherency set
 * identifier, a two byte application client specific information length
 * followed by 43 bytes of that information (LTFS stores "LTFS", the volume
 * uuid and a format version byte there).
 */
#define MAM_COHERENCY_LEN 0x46

/* Host vendor specific attributes (0x1400 - 0x17ff).
 *
 * Everything else in the MAM is described by the static attribute table, which
 * binds each attribute id to a field of struct MAM. This range belongs to the
 * application: it may store any attribute it likes there, so the attributes
 * have to be kept as data rather than as fields. Archive applications use it to
 * label a cartridge - a barcode, a volume uuid, an initialisation timestamp -
 * and expect to read the label back after a reload.
 *
 * They are held in a fixed size array so that struct MAM remains a plain value
 * type: resp_write_attribute() takes a copy of the whole struct to roll back a
 * write that turns out to be invalid, which a pointer-based store would break.
 */
#define MAM_VENDOR_ATTR_FIRST	  0x1400
#define MAM_VENDOR_ATTR_LAST	  0x17ff
#define MAM_VENDOR_ATTR_MAX		  32
#define MAM_VENDOR_ATTR_VALUE_LEN 256

struct MAM_vendor_attr {
	uint16_t attribute_id;
	uint16_t length; /* 0 => unused slot */
	uint8_t	 format;
	uint8_t	 value[MAM_VENDOR_ATTR_VALUE_LEN];
};

enum MAM_attribute_idx {
	/* 0x0000 – 0x03ff : Device */
	MAM_REMAINING_CAPACITY,
	MAM_MAX_CAPACITY,
	MAM_TAPE_ALERT,
	MAM_LOAD_COUNT,
	MAM_MAM_SPACE_REMAINING,
	MAM_ASSIGNING_ORG_1,
	MAM_FORMATTED_DENSITY_CODE,
	MAM_INITIALIZATION_COUNT,

	/* 0x008 Not supported */

	MAM_VOLUME_CHANGE_REFERENCE,
	MAM_DEV_MAKE_SERIAL_LAST_LOAD,
	MAM_DEV_MAKE_SERIAL_LAST_LOAD1,
	MAM_DEV_MAKE_SERIAL_LAST_LOAD2,
	MAM_DEV_MAKE_SERIAL_LAST_LOAD3,
	MAM_WRITTEN_IN_MEDIUM_LIFE,
	MAM_READ_IN_MEDIUM_LIFE,
	MAM_WRITTEN_IN_LAST_LOAD,
	MAM_READ_IN_LAST_LOAD,

	/* 0x0400 – 0x07ff : Medium */
	MAM_MEDIUM_MANUFACTURER,
	MAM_MEDIUM_SERIAL_NUMBER,
	MAM_MEDIUM_LENGTH,
	MAM_MEDIUM_WIDTH,
	MAM_ASSIGNING_ORG_2,
	MAM_MEDIUM_DENSITY_CODE,
	MAM_MEDIUM_MANUFACTURE_DATE,
	MAM_MAM_CAPACITY,
	MAM_MEDIUM_TYPE,
	MAM_MEDIUM_TYPE_INFORMATION,

	/* 0x0800 – 0x0bff : Host */
	MAM_APPLICATION_VENDOR,
	MAM_APPLICATION_NAME,
	MAM_APPLICATION_VERSION,
	MAM_USER_MEDIUM_TEXT_LABEL,
	MAM_DATE_TIME_LAST_WRITTEN,
	MAM_LOCALIZATION_IDENTIFIER,
	MAM_BARCODE,
	MAM_OWNING_HOST_TEXTUAL_NAME,
	MAM_MEDIA_POOL,
	MAM_APPLICATION_FORMAT_VERSION,
	MAM_VOLUME_COHERENCY_INFORMATION,

	/* 0x0c00 - 0x0fff - Device - Vendor Specific */
	/* 0x1000 - 0x13ff - Medium - Vendor Specific */
	/* 0x1400 - 0x17ff -  Host  - Vendor Specific */
	MAM_VOLUME_LOCK,

	MAM_ATTRIBUTE_END,
};

enum MHVTL_attribute_idx {
	MAM_MHVTL_RECORD_DIRTY,
	MAM_MHVTL_FLAGS,
	MAM_MHVTL_MAX_PARTITIONS,
	MAM_MHVTL_NUM_PARTITIONS,
	MAM_MHVTL_MEDIA_TYPE,

	/* Volume coherency information for partitions 1 and up. Partition 0 is
	 * carried by the standard 0x080c attribute, but the coherency record is
	 * per-partition and only one of them fits in the SSC attribute space.
	 */
	MAM_MHVTL_VOLUME_COHERENCY_P1,
	MAM_MHVTL_VOLUME_COHERENCY_P2,
	MAM_MHVTL_VOLUME_COHERENCY_P3,

	/* Size of each partition, written at format time */
	MAM_MHVTL_PARTITION_CAPACITY_P0,
	MAM_MHVTL_PARTITION_CAPACITY_P1,
	MAM_MHVTL_PARTITION_CAPACITY_P2,
	MAM_MHVTL_PARTITION_CAPACITY_P3,

	/* media_info */
	MAM_MHVTL_MEDIAINFO_BITS_PER_MM,
	MAM_MHVTL_MEDIAINFO_TRACKS,
	MAM_MHVTL_MEDIAINFO_DENSITY_NAME,
	MAM_MHVTL_MEDIAINFO_DESCRIPTION,

	/* AES-256-GCM (mhvtl_crypto.h) */
	MAM_MHVTL_GCM_SALT,
	MAM_MHVTL_GCM_NONCE_LIMIT,

	/* Medium errors over the life of the cartridge */
	MAM_MHVTL_WRITE_UNRECOVERED,
	MAM_MHVTL_WRITE_RECOVERED,
	MAM_MHVTL_READ_UNRECOVERED,
	MAM_MHVTL_READ_RECOVERED,

	MAM_MHVTL_ATTRIBUTE_END,
};

/* The medium errors a drive counts, see count_medium_error() */
enum medium_error {
	MEDIUM_ERROR_WRITE_UNRECOVERED,
	MEDIUM_ERROR_WRITE_RECOVERED,
	MEDIUM_ERROR_READ_UNRECOVERED,
	MEDIUM_ERROR_READ_RECOVERED,

	MEDIUM_ERROR_END,
};

struct MAM_attr {
	uint16_t attribute_id;
	uint16_t length;
	uint8_t	 read_only; /* 0: Not RO 1: RO */
	uint8_t	 format;	/* 0: binary 1: ASCII 2: TEXT */
	void	*value;
};

struct MHVTL_attr {
	uint16_t attribute_id;
	uint16_t length;
	void	*value;
};

struct MAM {
	struct MAM_attr	  attributes[MAM_ATTRIBUTE_END + 1];
	struct MHVTL_attr mhvtl_attr[MAM_MHVTL_ATTRIBUTE_END + 1];
	uint32_t		  tape_fmt_version;
	uint32_t		  mam_fmt_version;

	/* Device (0x0000 - 0x03ff) */
	uint64_t remaining_capacity;
	uint64_t max_capacity;
	uint64_t TapeAlert;
	uint64_t LoadCount;
	uint64_t MAMSpaceRemaining;
	uint8_t	 AssigningOrganization_1[8];
	uint8_t	 FormattedDensityCode;
	uint8_t	 InitializationCount[2];

	uint32_t VolumeChangeReference;
	uint8_t	 DevMakeSerialLastLoad[40];
	uint8_t	 DevMakeSerialLastLoad1[40];
	uint8_t	 DevMakeSerialLastLoad2[40];
	uint8_t	 DevMakeSerialLastLoad3[40];
	uint64_t WrittenInMediumLife;
	uint64_t ReadInMediumLife;
	uint64_t WrittenInLastLoad;
	uint64_t ReadInLastLoad;

	/* Medium (0x0400 - 0x07ff) */
	uint8_t	 MediumManufacturer[8];
	uint8_t	 MediumSerialNumber[32];
	uint32_t MediumLength;
	uint32_t MediumWidth;
	uint8_t	 AssigningOrganization_2[8];
	uint8_t	 MediumDensityCode;
	uint8_t	 MediumManufactureDate[12];
	uint64_t MAMCapacity;
	uint8_t	 MediumType;			/* 0 -> Data, 1 -> WORM, 6 -> Clean */
	uint16_t MediumTypeInformation; /* If Clean, max mount */

	/* Host (0x0800 - 0x0bff) */
	uint8_t ApplicationVendor[8];
	uint8_t ApplicationName[32];
	uint8_t ApplicationVersion[8];
	uint8_t UserMediumTextLabel[160];
	uint8_t DateTimeLastWritten[12];
	uint8_t LocalizationIdentifier;
	uint8_t Barcode[32];
	uint8_t OwningHostTextualName[80];
	uint8_t MediaPool[160];
	uint8_t ApplicationFormatVersion[16];
	uint8_t VolumeCoherencyInformation[MAX_PARTITIONS][MAM_COHERENCY_LEN];

	/* 0x0c00 - 0x0fff - Device - Vendor Specific */
	/* 0x1000 - 0x13ff - Medium - Vendor Specific */
	/* 0x1400 - 0x17ff -  Host  - Vendor Specific */
	uint8_t VolumeLock;

	/* Attributes in the host vendor specific range that the static table does
	 * not describe. Kept sorted by attribute id, as READ ATTRIBUTE has to
	 * report attributes in ascending order.
	 */
	uint16_t			   vendor_attr_count;
	struct MAM_vendor_attr vendor_attr[MAM_VENDOR_ATTR_MAX];

	/* mhvtl attributes */
	uint8_t	 record_dirty; /* 0 = Record clean, non-zero umount failed. */
	uint16_t Flags;
	uint8_t	 MediaType; /* LTO1, LTO2, AIT etc (Media_Type_list) */
	uint8_t	 max_partitions;
	uint8_t	 num_partitions;

	/* Capacity of each partition in bytes, as laid down when the medium was
	 * formatted. Partitioning belongs to the medium - a real drive reads the
	 * geometry back off the tape when a cartridge is loaded - so it has to
	 * outlive the drive it was formatted in. Zero for media formatted before
	 * this was recorded, or never partitioned.
	 */
	uint64_t partition_capacity[MAX_PARTITIONS];

	struct uniq_media_info {
		uint32_t bits_per_mm;
		uint16_t tracks;
		char	 density_name[8];
		char	 description[32];
	} media_info;

	/* AES-256-GCM: the salt of this cartridge's keys (all zero until the
	 * first GCM block), and the first nonce counter value not yet
	 * reserved. A drive takes counter values below it only. */
	uint8_t	 gcm_salt[32];
	uint64_t gcm_nonce_limit;

	/* Errors over the life of the cartridge, big-endian, by enum medium_error */
	uint32_t medium_errors[MEDIUM_ERROR_END];
};

#define MAM_FLAGS_ENCRYPTION_FORMAT	  0x0001
#define MAM_FLAGS_MEDIA_WRITE_PROTECT 0x0002

#define PCODE_SHIFT		7
#define PCODE_OFFSET(x) (x & ((1 << PCODE_SHIFT) - 1))

struct lu_phy_attr;

/* Vital Product Data (VPD) */
struct vpd {
	uint16_t sz;
	uint8_t *data;
};

enum drive_type_list {
	drive_undefined,
	drive_LTO1,
	drive_LTO2,
	drive_LTO3,
	drive_LTO4,
	drive_LTO5,
	drive_LTO6,
	drive_LTO7,
	drive_LTO8,
	drive_3592_J1A,
	drive_3592_E05,
	drive_3592_E06,
	drive_3592_E07,
	drive_DDS1,
	drive_DDS2,
	drive_DDS3,
	drive_DDS4,
	drive_DDS5,
	drive_AIT1,
	drive_AIT2,
	drive_AIT3,
	drive_AIT4,
	drive_10K_A,
	drive_10K_B,
	drive_10K_C,
	drive_DLT7K,
	drive_DLT8K,
	drive_SDLT,
	drive_SDLT220,
	drive_SDLT320,
	drive_SDLT600,
	drive_SDLT_S4,
	drive_9840_A,
	drive_9840_B,
	drive_9840_C,
	drive_9840_D,
	drive_9940_A,
	drive_9940_B,
	drive_UNKNOWN /* Always last */
};

/* Uniquely define each media type known */
enum Media_Type_list {
	Media_undefined,
	Media_LTO1,
	Media_LTO1_CLEAN,
	Media_LTO2,
	Media_LTO2_CLEAN,
	Media_LTO3,
	Media_LTO3_CLEAN,
	Media_LTO3_WORM,
	Media_LTO4,
	Media_LTO4_CLEAN,
	Media_LTO4_WORM,
	Media_LTO5,
	Media_LTO5_CLEAN,
	Media_LTO5_WORM,
	Media_LTO6,
	Media_LTO6_CLEAN,
	Media_LTO6_WORM,
	Media_LTO7,
	Media_LTO7_CLEAN,
	Media_LTO7_WORM,
	Media_LTO8,
	Media_LTO8_CLEAN,
	Media_LTO8_WORM,
	Media_LTO9,
	Media_LTO9_CLEAN,
	Media_LTO9_WORM,
	Media_3592_JA,
	Media_3592_JA_CLEAN,
	Media_3592_JW,
	Media_3592_JB,
	Media_3592_JB_CLEAN,
	Media_3592_JX,
	Media_3592_JX_CLEAN,
	Media_3592_JK,		 /* E07 */
	Media_3592_JK_CLEAN, /* E07 */
	Media_AIT1,
	Media_AIT1_CLEAN,
	Media_AIT2,
	Media_AIT2_CLEAN,
	Media_AIT3,
	Media_AIT3_CLEAN,
	Media_AIT4,
	Media_AIT4_CLEAN,
	Media_AIT4_WORM,
	Media_T10KA,
	Media_T10KA_CLEAN,
	Media_T10KA_WORM,
	Media_T10KB,
	Media_T10KB_CLEAN,
	Media_T10KB_WORM,
	Media_T10KC,
	Media_T10KC_CLEAN,
	Media_T10KC_WORM,
	Media_DLT2,
	Media_DLT2_CLEAN,
	Media_DLT3,
	Media_DLT3_CLEAN,
	Media_DLT4,
	Media_DLT4_CLEAN,
	Media_SDLT,
	Media_SDLT_CLEAN,
	Media_SDLT220,
	Media_SDLT220_CLEAN,
	Media_SDLT320,
	Media_SDLT320_CLEAN,
	Media_SDLT600,
	Media_SDLT600_CLEAN,
	Media_SDLT600_WORM,
	Media_SDLT_S4,
	Media_SDLT_S4_CLEAN,
	Media_SDLT_S4_WORM,
	Media_DDS1,
	Media_DDS1_CLEAN,
	Media_DDS2,
	Media_DDS2_CLEAN,
	Media_DDS3,
	Media_DDS3_CLEAN,
	Media_DDS4,
	Media_DDS4_CLEAN,
	Media_DDS5,
	Media_DDS5_CLEAN,
	Media_9840A,
	Media_9840A_CLEAN,
	Media_9840B,
	Media_9840B_CLEAN,
	Media_9840C,
	Media_9840C_CLEAN,
	Media_9840D,
	Media_9840D_CLEAN,
	Media_9940A,
	Media_9940A_CLEAN,
	Media_9940B,
	Media_9940B_CLEAN,
	/* New media types are appended here rather than grouped with their own
	 * generation: the value is stored as MediaType in the MAM of every
	 * cartridge, so inserting one would re-type existing media on disk.
	 */
	Media_LTO10,
	Media_LTO10_CLEAN,
	Media_LTO10_WORM,
	Media_LTO10P,
	Media_LTO8_M8, /* LTO-7 media written in the LTO-8 Type M format */
	Media_UNKNOWN /* always last */
};

struct scsi_cmd {
	uint8_t			   *scb; /* SCSI Command Block */
	int					scb_len;
	int					cdev;		  /* filepointer to char dev */
	useconds_t			pollInterval; /* Poor mans Performance counter */
	struct mhvtl_ds	   *dbuf_p;
	struct lu_phy_attr *lu;
};

/* A non-zero timeout (vtl_common.h) also marks the op code as supported,
 * which is what SCSI_OP_RANGE(0x00, 0xff, spc_illegal_op) leaves at zero.
 */
#define SCSI_OP(opcode, fn)                    \
	[opcode] = {                               \
		.cmd_perform = fn,                     \
		.timeout	 = MHVTL_DEF_CMD_TIMEOUT,  \
	}

/* As SCSI_OP(), for commands that can keep the drive busy for a long time */
#define SCSI_OP_TO(opcode, fn, to) \
	[opcode] = {                   \
		.cmd_perform = fn,         \
		.timeout	 = to,         \
	}

#define SCSI_OP_RANGE(lo_op, hi_op, fn) \
	[lo_op... hi_op] = {                \
		.cmd_perform = fn,              \
	}

struct device_type_operations {
	uint8_t (*cmd_perform)(struct scsi_cmd *cmd);
	int (*pre_cmd_perform)(struct scsi_cmd *cmd, void *p);
	int (*post_cmd_perform)(struct scsi_cmd *cmd, void *p);
	uint32_t timeout; /* Seconds; 0 => op code not supported */
};

struct device_type_template {
	struct device_type_operations ops[256];
};

#define MAX_INQUIRY_SZ 256

/* Logical Unit information */
struct lu_phy_attr {
	char ptype;
	char mode_media_type;
	char online;
	char inquiry[MAX_INQUIRY_SZ];
	char vendor_id[VENDOR_ID_LEN + 1];
	char product_id[PRODUCT_ID_LEN + 1];
	char lu_serial_no[MAX_DRIVE_SN_LEN + 1];

	struct list_head den_list;

	struct list_head mode_pg;

	struct list_head log_pg;

	struct device_type_template *scsi_ops;

	uint8_t	   *naa;
	struct vpd *lu_vpd[1 << (PCODE_SHIFT + 1)];

	FILE *fifo_fd;
	char *fifoname;
	int	  fifo_flag;
	int	  persist; /* Save changes across restarts */

	uint8_t *sense_p; /* Pointer to sense buffer */

	void *lu_private; /* Private data struct per lu */
};

/* Drive Info */
struct d_info {
	struct list_head siblings;
	char			 inq_vendor_id[10];
	char			 inq_product_id[18];
	char			 inq_product_rev[6];
	char			 inq_product_sno[MAX_DRIVE_SN_LEN + 1];
	long			 drv_id; /* drive's send_msg queue ID */
	char			 online; /* Physical status of drive */
	int				 SCSI_BUS;
	int				 SCSI_ID;
	int				 SCSI_LUN;
	char			 load_status; /* Tape is 'loaded' by drive */
	struct s_info	*slot;
};

struct m_info { /* Media Info */
	struct list_head siblings;
	uint32_t		 last_location;
	char			 barcode[MAX_BARCODE_LEN + 1];
	uint8_t			 media_domain;
	uint8_t			 media_type;
	uint8_t			 cart_type;
	uint8_t			 internal_status; /* internal states */
};

struct s_info { /* Slot Info */
	struct list_head siblings;
	uint32_t		 slot_location;
	uint32_t		 last_location;
	struct d_info	*drive;
	struct m_info	*media;
	/* Additional Sense Code & Additional Sense Code Qualifier */
	uint16_t asc_ascq;
	uint8_t	 status; /* Used for MAP status. */
	/* 1 Media Transport, 2 Storage, 3 MAP, 4 Data transfer */
	uint8_t element_type;
	uint8_t media_domain; /* L700 */
	uint8_t media_type;	  /* L700 */
};

/* Large enough to hold any formatted state message produced by
 * move_slot2drive / move_slot2slot / move_drive2slot / move_drive2drive.
 * A 12-byte barcode + ~20-byte slot type name + two slot numbers fit
 * comfortably in 128 bytes; all formatters use snprintf() bounded by
 * this length.
 */
#define DEF_SMC_PRIV_STATE_MSG_LENGTH 128

struct smc_priv {
	uint32_t		 bufsize;
	struct list_head drive_list;
	struct list_head slot_list;
	struct list_head media_list;
	int				 commandtimeout; /* Timeout for 'movecommand' */
	int				 num_drives;
	int				 num_picker;
	int				 num_map;
	int				 num_storage;
	char			 cap_closed;
	/* A host has prevented medium removal: the operator cannot take
	 * cartridges out of the MAP */
	uint8_t			 prevent_removal;
	char			*state_msg;	  /* Custom State message */
	char			*movecommand; /* 3rd party command to call */

	/* Search set up by the last SEND VOLUME TAG translate, reported by
	 * REQUEST VOLUME ELEMENT ADDRESS (SMC-2 6.11, 6.12).
	 */
	uint8_t	 svt_action_code;
	uint8_t	 svt_element_type;
	uint16_t svt_min_seq;
	uint16_t svt_max_seq;
	char	 svt_template[SVT_TEMPLATE_LEN + 1];

	struct smc_personality_template *pm;
};

struct density_info {
	uint32_t bits_per_mm;
	uint16_t media_width;
	uint16_t tracks;
	uint32_t capacity;
	uint16_t density;
	char	 assigning_org[9];
	char	 density_name[9];
	char	 description[21]; /* 20-byte DESCRIPTION field + NUL */
};

struct supported_density_list {
	struct list_head	 siblings;
	struct density_info *density_info;
	int					 rw;
};

extern uint8_t sense[SENSE_BUF_SIZE];

/* Sense Specific Data - SPC4.5.5.2.4
 * For those sense keys where the invalid byte/field is known
 */
struct s_sd {
	uint8_t	 byte0;
	uint16_t field_pointer;
};

/* Used by Mode Sense - if set, return block descriptor */
extern uint8_t modeBlockDescriptor[8];

enum MHVTL_STATE {
	MHVTL_STATE_INIT,
	MHVTL_STATE_IDLE,
	/* Drive operation states */
	MHVTL_STATE_UNLOADED,
	MHVTL_STATE_LOADING,
	MHVTL_STATE_LOADING_CLEAN,
	MHVTL_STATE_LOADING_WORM,
	MHVTL_STATE_LOADED,
	MHVTL_STATE_LOADED_IDLE,
	MHVTL_STATE_LOAD_FAILED,
	MHVTL_STATE_REWIND,
	MHVTL_STATE_POSITIONING,
	MHVTL_STATE_LOCATE,
	MHVTL_STATE_READING,
	MHVTL_STATE_WRITING,
	MHVTL_STATE_UNLOADING,
	MHVTL_STATE_ERASE,
	MHVTL_STATE_VERIFY,

	/* Library operation states */
	MHVTL_STATE_MOVING_DRIVE_2_SLOT,
	MHVTL_STATE_MOVING_SLOT_2_DRIVE,
	MHVTL_STATE_MOVING_DRIVE_2_MAP,
	MHVTL_STATE_MOVING_MAP_2_DRIVE,
	MHVTL_STATE_MOVING_SLOT_2_MAP,
	MHVTL_STATE_MOVING_MAP_2_SLOT,
	MHVTL_STATE_MOVING_DRIVE_2_DRIVE,
	MHVTL_STATE_MOVING_SLOT_2_SLOT,
	MHVTL_STATE_OPENING_MAP,
	MHVTL_STATE_CLOSING_MAP,
	MHVTL_STATE_INVENTORY,
	MHVTL_STATE_INITIALISE_ELEMENTS,
	MHVTL_STATE_ONLINE,
	MHVTL_STATE_OFFLINE,
	MHVTL_STATE_UNKNOWN,
};

int	 get_config(char *buf, conf_file conf, long my_id);
void init_mam(struct MAM* mamp);
int mam_vendor_attr_range(uint16_t attribute_id);
struct MAM_vendor_attr *mam_vendor_attr_find(struct MAM *mamp, uint16_t attribute_id);
void mam_vendor_attr_remove(struct MAM *mamp, uint16_t attribute_id);
int mam_vendor_attr_set(struct MAM *mamp, uint16_t attribute_id, uint8_t format,
						const uint8_t *value, uint16_t length);

int	 check_reset(uint8_t *);
int	 check_inquiry_data_has_changed(uint8_t *);
void reset_device(void);
void set_inquiry_data_changed(void);

void sam_recovered_error(uint16_t ascq, uint8_t *sam_stat);
void sam_unit_attention(uint16_t ascq, uint8_t *sam_stat);
void sam_not_ready(uint16_t ascq, uint8_t *sam_stat);
void sam_illegal_request(uint16_t ascq, struct s_sd *sd, uint8_t *sam_stat);
void sam_medium_error(uint16_t ascq, uint8_t *sam_stat);
void sam_blank_check(uint16_t ascq, uint8_t *sam_stat);
void sam_data_protect(uint16_t ascq, uint8_t *sam_stat);
void sam_hardware_error(uint16_t ascq, uint8_t *sam_stat);
void sam_aborted_command(uint16_t ascq, uint8_t *sam_stat);
void sam_no_sense(uint8_t key, uint16_t ascq, uint8_t *sam_stat);

void		 resp_log_select(uint8_t *, uint8_t *);
int			 resp_read_position_long(loff_t, uint8_t *, uint8_t *);
int			 resp_read_position(loff_t, uint8_t *, uint8_t *);
uint32_t	 resp_read_media_serial(uint8_t *, uint8_t *, uint8_t *);
int			 resp_mode_sense(uint8_t *, uint8_t *, struct mode *, uint8_t, uint8_t *);
struct mode *lookup_mode_pg(struct list_head *l, uint8_t pcode, uint8_t subpcode);
uint64_t	 medium_partition_capacity(struct lu_phy_attr *lu, int partition);
uint64_t	 medium_partition_capacity_from_mode_page(struct lu_phy_attr *lu, int partition);
void		 set_medium_partition_capacity(struct lu_phy_attr *lu);
void		 update_medium_partition_page(struct lu_phy_attr *lu);
int			 resp_read_block_limits(struct mhvtl_ds *dbuf_p, int sz);

void  hex_dump(uint8_t *, int);
void *zalloc(int sz);
int	  oom_adjust(void);
int	  open_fifo(FILE **fifo_fd, char *fifoname);
void  status_change(FILE *fifo_fd, int current_status, int my_id, char **msg);

char *readline(char *s, int len, FILE *f);
char *conf_value(char *line, const char *field);
void conf_clamp_string(char *s, unsigned int len, int lineno);
void  blank_fill(uint8_t *dest, char *src, int len);

void log_opcode(char *opcode, struct scsi_cmd *cmd);

struct vpd *alloc_vpd(uint16_t sz);
void		dealloc_vpd(struct vpd *pg);
struct vpd *add_vpd_page(struct lu_phy_attr *lu, uint8_t pcode, uint16_t sz);
void		cleanup_density_support(struct list_head *l);

void completeSCSICommand(int, struct mhvtl_ds *ds);
int	 retrieve_CDB_data(int cdev, struct mhvtl_ds *dbuf_p);
int	 retrieve_CDB_data_all(int cdev, struct mhvtl_ds *dbuf_p);
int	 check_for_running_daemons(unsigned minor);
int	 free_lock(unsigned minor);

void	   mhvtl_prt_cdb(int l, struct scsi_cmd *cmd);
void	   checkstrlen(char *s, unsigned int len, int linecount);
extern int device_type_register(struct lu_phy_attr			*lu,
								struct device_type_template *t);

void process_fifoname(struct lu_phy_attr *lu, char *s, int flag);

uint8_t clear_WORM(struct list_head *l);
uint8_t set_WORM(struct list_head *l);
uint8_t clear_compression_mode_pg(struct list_head *l);
uint8_t set_compression_mode_pg(struct list_head *l, int lvl);

void  rmnl(char *s, unsigned char c, int len);
void  truncate_spaces(char *s, int maxlen);
char *get_version(void);

void ibm_lto_serial_pad(const char *vendor, const char *product, char *sn,
						size_t size);
void update_vpd_80(struct lu_phy_attr *lu, void *p);
uint16_t vpd_83_size(struct lu_phy_attr *lu);
void update_vpd_83(struct lu_phy_attr *lu, void *p);
void update_vpd_86(struct lu_phy_attr *lu, void *p);
void update_vpd_b0(struct lu_phy_attr *lu, void *p);
void update_vpd_b1(struct lu_phy_attr *lu, void *p);
void update_vpd_b2(struct lu_phy_attr *lu, void *p);
void update_vpd_c0(struct lu_phy_attr *lu, void *p);
void update_vpd_c1(struct lu_phy_attr *lu, void *p);

int	 get_fifo_count(void);
int	 dec_fifo_count(void);
int	 inc_fifo_count(void);
void cleanup_msg(void);

int add_density_support(struct list_head *l, struct density_info *di, int rw);
int add_drive_media_list(struct lu_phy_attr *lu, int status, char *s);

void		 find_media_home_directory(char *config_directory, long lib_id);
unsigned int set_media_params(struct MAM *mamp, char *density);
uint8_t		 media_max_partitions(uint8_t media_type);
uint64_t	 media_native_capacity(uint8_t media_type);
uint64_t	 media_mam_capacity(uint8_t media_type);
void		 mam_space_remaining(struct MAM *mamp);

char *slot_type_str(int type);
void  init_smc_log_pages(struct lu_phy_attr *lu);
void  init_smc_mode_pages(struct lu_phy_attr *lu);
void  sort_library_slot_type(struct lu_phy_attr *lu, struct smc_type_slot *type);

void ymd(int *year, int *month, int *day, int *hh, int *min, int *sec);
void opcode_6_params(struct scsi_cmd *cmd, int *num, int *sz);

/* ======== Global variables ========*/
/* In vtllib.c */
extern struct MAM		  mam;
extern struct priv_lu_ssc lu_ssc;
extern struct lu_phy_attr lunit;
extern struct encryption  app_encryption_state; /* Stores the encryption info the application sent us */
extern int				  current_state;		/* Last status sent to fifo */
extern int				  lbp_rscrc_be;			/* Logical Block Protection: RS-CRC big-endian */
extern int				  OK_to_write;
extern uint8_t			  sense[SENSE_BUF_SIZE];
extern uint8_t			  modeBlockDescriptor[8]; /* Used by Mode Sense - if set, return block descriptor */
extern char				  home_directory[HOME_DIR_PATH_SZ + 1];

extern uint8_t verbose;
extern uint8_t debug;
extern long	   my_id;

/* In vtlcart.c */
extern struct blk_header *c_pos; /* current position, declared and initialised in vtlcart.c */

#endif /*  _VTLLIB_H_ */
