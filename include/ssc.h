#ifndef SSC_H
#define SSC_H

#include <signal.h>
#include <stdint.h>
#include <sys/types.h>
#include "mhvtl_list.h"
#include "q.h"

struct mhvtl_ds;
struct scsi_cmd;

/* Mode page 24h (IBM vendor-specific) byte 7: IBM LTO SCSI Reference
 * GA32-0928, MP 24h: Vendor-Specific. Bytes 4 to 6 are reserved. */
#define ENCR_C 0x01 /* Device supports Encryption - Capable */
#define ENCR_E 0x08 /* Device supports Encryption - Enabled */

#define ENCR_IN_SUPPORT_PAGES	  0
#define ENCR_OUT_SUPPORT_PAGES	  1
#define ENCR_CAPABILITIES		  0x10
#define ENCR_KEY_FORMATS		  0x11
#define ENCR_KEY_MGT_CAPABILITIES 0x12
#define ENCR_DATA_ENCR_STATUS	  0x20
#define ENCR_NEXT_BLK_ENCR_STATUS 0x21

#define ENCR_SET_DATA_ENCRYPTION 0x10

#define EARLY_WARNING_SZ	  (1024 * 1024 * 2) /* 2M EW size */
#define PROG_EARLY_WARNING_SZ (1024 * 1024 * 3) /* 3M Prog EW size */

#define MAX_DELAY_LOAD	   20
#define MAX_DELAY_UNLOAD   20
#define MAX_DELAY_THREAD   20
#define MAX_DELAY_POSITION 20
#define MAX_DELAY_REWIND   30

#define LBP_RSCRC  1
#define LBP_CRC32C 2

struct name_to_media_info {
	char *name;
	int	  media_type;
	int	  mode_media_type;
	int	  media_density;
};

struct ssc_personality_template {
	char *name;
	int	  drive_type;

	uint32_t drive_supports_append_only_mode : 1;
	uint32_t drive_supports_early_warning : 1;
	uint32_t drive_supports_prog_early_warning : 1;
	uint32_t drive_supports_WORM : 1; /* Write Once Read Many */
	uint32_t drive_supports_SPR : 1;  /* SCSI Persistent Reservation */
	uint32_t drive_supports_SP : 1;	  /* Security Protocol */
	uint32_t drive_supports_saved_mode_pages : 1; /* MODE SENSE PC=11b */
	/* SPOUT: a key or KAD the encryption and decryption modes do not use is
	 * rejected rather than ignored (IBM LTO-5 and later, GA32-0928-07
	 * Table 418)
	 */
	uint32_t drive_rejects_unused_key : 1;
	uint32_t drive_supports_LBP : 2;  /* 0 - No, 1- Reed-Solomon only, 2 - RSCRC and CRC32C */
	uint32_t drive_ANSI_VERSION : 5;

	struct density_info		  *native_drive_density;
	struct name_to_media_info *media_handling;

	struct lu_phy_attr *lu;

	/* Read check if this block contains valid encryption keys */
	uint8_t (*valid_encryption_blk)(struct scsi_cmd *cmd);

	/* Write check if the media supports encryption */
	uint8_t (*valid_encryption_media)(struct scsi_cmd *cmd);

	/* SPIN page 20 -> Encryption Capabilities */
	int (*encryption_capabilities)(struct scsi_cmd *cmd);

	/* SPOUT -> Validation KAD info is correct */
	int (*kad_validation)(int encrypt_mode, int ukad, int akad);

	/* Update mode page for encryption capabilities */
	uint8_t (*update_encryption_mode)(struct list_head *m, void *p, int mode);

	/* Media access, check if any write restrictions */
	uint8_t (*check_restrictions)(struct scsi_cmd *cmd);
	/* enable/disable compression */
	uint8_t (*clear_compression)(struct list_head *l);
	uint8_t (*set_compression)(struct list_head *l, int level);
	/* enable/disable WORM */
	uint8_t (*clear_WORM)(struct list_head *l);
	uint8_t (*set_WORM)(struct list_head *l);

	/* Cleaning media mount calls into here */
	uint8_t (*cleaning_media)(void *priv);

	/* Called on load/unload - where var load = 0 on unload, 1 on load */
	uint8_t (*media_load)(struct lu_phy_attr *lu, int load);
};

enum delay_list {
	DELAY_UNDEFINED, /* Must be first */
	DELAY_LOAD,
	DELAY_THREAD,
	DELAY_POSITION,
	DELAY_REWIND,
	DELAY_UNLOAD,
	DELAY_LAST_ITEM /* Flag end of list */
};

/* Load capabilities - density_status bits */
#define LOAD_INVALID  1
#define LOAD_RW		  2
#define LOAD_RO		  4
#define LOAD_WORM	  8
#define LOAD_ENCRYPT  0x10
#define LOAD_FAIL	  0x20
#define LOAD_CLEANING 0x40
#define LOAD_NOACCESS 0x80 /* Loads but can not read/write */

#define CLEAN_MOUNT_STAGE1 1
#define CLEAN_MOUNT_STAGE2 2
#define CLEAN_MOUNT_STAGE3 3

struct media_details {
	struct list_head siblings;
	unsigned int	 media_type;	  /* Media Type */
	unsigned int	 load_capability; /* RO, RW, invalid or fail mount */
};

struct priv_lu_ssc {

	int bufsize;
	int load_status; /* Tape load state: Unloaded, loading, loaded */

	uint32_t inLibrary : 1;			  /* This tape drive is 'assigned' as part of a library */
	uint32_t I_am_SPC_2_Reserved : 1; /* Variables for simple, single initiator, SCSI Reservation system */
	uint32_t append_only_mode : 1;
	uint32_t MediaWriteProtect : 1;
	uint32_t LBP_method : 2; /* Logical Block Protection method 0: off, 1: Reed-Solomon CRC, 2: CRC32C */
	uint32_t LBP_W : 1;		 /* Logical Block Protection during writes */
	uint32_t LBP_R : 1;		 /* Logical Block Protection during reads */

	char *barcode; /* Barcode of tape in the drive - NULL if nothing is in mouth of drive */

	uint8_t sam_status;

	/* Unit attention (ASC/ASCQ) a load leaves for the next command, or 0 */
	uint16_t pending_ua;

	/* A host has prevented medium removal (PREVENT ALLOW MEDIUM REMOVAL) */
	uint8_t prevent_removal;

	uint8_t allow_overwrite;

	/* Default value read from config file */
	uint8_t configCompressionFactor;
	uint8_t configCompressionEnabled;

	uint8_t compressionType; /* lzo or zlib compression */

	/* 'Encryption: simulated': keys stored in block headers, not AES-GCM */
	uint8_t simulated_encryption;

	loff_t capacity_unit;
	loff_t early_warning_sz;
	loff_t prog_early_warning_sz;

	loff_t early_warning_position;
	loff_t prog_early_warning_position;

	/* Pointer into Device config mode page */
	uint8_t *compressionFactor;

	int		   *OK_2_write;
	struct MAM *mamp;

	/* Set once the volume change reference has been bumped for this load */
	uint8_t vcr_updated;

	uint64_t allow_overwrite_block; /* Used by 'allow overwrite' op code */
	uint64_t max_capacity;			/* save MAM.max_capacity here for quick access */
	uint64_t bytesRead_M;			/* Bytes read from media */
	uint64_t bytesRead_I;			/* Bytes read and sent to initiator */
	uint64_t bytesWritten_M;		/* Bytes written to media (compressed) */
	uint64_t bytesWritten_I;		/* Bytes recevied from initiator */

	/* Medium errors, by enum medium_error */
	uint32_t load_errors[MEDIUM_ERROR_END];	   /* Since the cartridge was loaded */
	uint32_t counter_errors[MEDIUM_ERROR_END]; /* Since the load, or a reset by LOG SELECT */

	/* Allow to insert delays into op codes */
	int delay_load;
	int delay_unload;
	int delay_thread;
	int delay_position;
	int delay_rewind;

	struct blk_header *c_pos;

	uint32_t		   KEY_INSTANCE_COUNTER;
	uint32_t		   DECRYPT_MODE;
	uint32_t		   ENCRYPT_MODE;
	uint8_t			   encryption_ckod;
	struct encryption *app_encr_info;

	struct list_head supported_media_list;

	unsigned char mediaSerialNo[34];

	/* cleaning_media_state -  Only used for cleaning media status..
		Using signal / alarm which will increment this value thru:
			0/NULL (unmonted)
			1 (mounted) -> sense: "Cleaning cartridge installed"
			2 (mounted) -> sense: "Logical unit not ready"
			3 (mounted) -> sense: "Cause not reportable"
	 */
	volatile sig_atomic_t *cleaning_media_state;

	char		  *state_msg; /* Custom State message */
	struct q_entry r_entry;	  /* IPC message queue */

	struct ssc_personality_template *pm; /* Personality Module */
};

/* cdb[1] bits for verify_6 op code */
struct verify_6_bits {
	uint8_t FIXED : 1;	/* FIXED block */
	uint8_t BYTCMP : 1; /* Byte Compare */
	uint8_t IMMED : 1;	/* Immediate */
	uint8_t VBF : 1;	/* Verify by Filemarks */
	uint8_t VLBPM : 1;	/* Verify Logical Block Protection Method */
	uint8_t VTE : 1;	/* Verify To End-of-data */
};

#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__

struct read_position_information_short {
	uint8_t BPEW : 1;  /* Beyond Early Warning - 0: The LOCU is set to 1, the PEWS field in MP 0x10:01 is set to 0, 1: logical object location is in a PEWZ or on EOP side of EW */
	uint8_t PERR : 1;  /* Position Error - 0: An overflow has not occurred, 1: An overflow has occurred - should use the LONG FORM (06h) instead */
	uint8_t LOLU : 1;  /* Logical object location is unknown - 0: Block position is exact, 1: Block position is estimate */
	uint8_t resvd : 1; /* Reserved */
	uint8_t BYCU : 1;  /* Byte Count Unknown - 0: Byte count is exact, 1: Byte count is an estimate */
	uint8_t LOCU : 1;  /* Logical Object Count Unknown - 0: Block count is exact, 1: Block count is an estimate */
	uint8_t EOP : 1;   /* End of Partition 0: Not between early warning and end of partition, 1: Positioned between early warning and end of partition */
	uint8_t BOP : 1;   /* Beginning of Partition 0: current logical position is not at beginning, 1: At beginning of partition */
} __attribute__((packed));

struct read_position_information_long {
	uint8_t BPEW : 1;	/* Beyond Early Warning - 0: The LOCU is set to 1, the PEWS field in MP 0x10:01 is set to 0, 1: logical object location is in a PEWZ or on EOP side of EW */
	uint8_t rsvd_1 : 1; /* Reserved 1 bit */
	uint8_t LONU : 1;	/* Logical Object Number Unknown - 0: Logical Object Number and Partition number contains exact info, 1: LON is estimate */
	uint8_t MPU : 1;	/* Mark Position Unknown - 0: Filemark count is exact, 1: Filemark count is an estimate */
	uint8_t rsvd_0 : 2; /* Reserved 2 bits */
	uint8_t EOP : 1;	/* End of Partition 0: Not between early warning and end of partition, 1: Positioned between early warning and end of partition */
	uint8_t BOP : 1;	/* Beginning of Partition 0: current logical position is not at beginning, 1: At beginning of partition */
} __attribute__((packed));

struct read_position_information_extended {
	uint8_t BPEW : 1;  /* Beyond Early Warning - 0: The LOCU is set to 1, the PEWS field in MP 0x10:01 is set to 0, 1: logical object location is in a PEWZ or on EOP side of EW */
	uint8_t PERR : 1;  /* Position Error - 0: An overflow has not occurred, 1: An overflow has occurred - should use the LONG FORM (06h) instead */
	uint8_t LOLU : 1;  /* Logical object location is unknown - 0: Block position is exact, 1: Block position is estimate */
	uint8_t resvd : 1; /* Reserved */
	uint8_t BYCU : 1;  /* Byte Count Unknown - 0: Byte count is exact, 1: Byte count is an estimate */
	uint8_t LOCU : 1;  /* Logical Object Count Unknown - 0: Block count is exact, 1: Block count is an estimate */
	uint8_t EOP : 1;   /* End of Partition 0: Not between early warning and end of partition, 1: Positioned between early warning and end of partition */
	uint8_t BOP : 1;   /* Beginning of Partition 0: current logical position is not at beginning, 1: At beginning of partition */
} __attribute__((packed));

#else

struct read_position_information_short {
	uint8_t BOP : 1;   /* Beginning of Partition 0: current logical position is not at beginning, 1: At beginning of partition */
	uint8_t EOP : 1;   /* End of Partition 0: Not between early warning and end of partition, 1: Positioned between early warning and end of partition */
	uint8_t LOCU : 1;  /* Logical Object Count Unknown - 0: Block count is exact, 1: Block count is an estimate */
	uint8_t BYCU : 1;  /* Byte Count Unknown - 0: Byte count is exact, 1: Byte count is an estimate */
	uint8_t resvd : 1; /* Reserved */
	uint8_t LOLU : 1;  /* Logical object location is unknown - 0: Block position is exact, 1: Block position is estimate */
	uint8_t PERR : 1;  /* Position Error - 0: An overflow has not occurred, 1: An overflow has occurred - should use the LONG FORM (06h) instead */
	uint8_t BPEW : 1;  /* Beyond Early Warning - 0: The LOCU is set to 1, the PEWS field in MP 0x10:01 is set to 0, 1: logical object location is in a PEWZ or on EOP side of EW */
} __attribute__((packed));

struct read_position_information_long {
	uint8_t BOP : 1;	/* Beginning of Partition 0: current logical position is not at beginning, 1: At beginning of partition */
	uint8_t EOP : 1;	/* End of Partition 0: Not between early warning and end of partition, 1: Positioned between early warning and end of partition */
	uint8_t rsvd_0 : 2; /* Reserved 2 bits */
	uint8_t MPU : 1;	/* Mark Position Unknown - 0: Filemark count is exact, 1: Filemark count is an estimate */
	uint8_t LONU : 1;	/* Logical Object Number Unknown - 0: Logical Object Number and Partition number contains exact info, 1: LON is estimate */
	uint8_t rsvd_1 : 1; /* Reserved 1 bit */
	uint8_t BPEW : 1;	/* Beyond Early Warning - 0: The LOCU is set to 1, the PEWS field in MP 0x10:01 is set to 0, 1: logical object location is in a PEWZ or on EOP side of EW */
} __attribute__((packed));

struct read_position_information_extended {
	uint8_t BOP : 1;   /* Beginning of Partition 0: current logical position is not at beginning, 1: At beginning of partition */
	uint8_t EOP : 1;   /* End of Partition 0: Not between early warning and end of partition, 1: Positioned between early warning and end of partition */
	uint8_t LOCU : 1;  /* Logical Object Count Unknown - 0: Block count is exact, 1: Block count is an estimate */
	uint8_t BYCU : 1;  /* Byte Count Unknown - 0: Byte count is exact, 1: Byte count is an estimate */
	uint8_t resvd : 1; /* Reserved */
	uint8_t LOLU : 1;  /* Logical object location is unknown - 0: Block position is exact, 1: Block position is estimate */
	uint8_t PERR : 1;  /* Position Error - 0: An overflow has not occurred, 1: An overflow has occurred - should use the LONG FORM (06h) instead */
	uint8_t BPEW : 1;  /* Beyond Early Warning - 0: The LOCU is set to 1, the PEWS field in MP 0x10:01 is set to 0, 1: logical object location is in a PEWZ or on EOP side of EW */
} __attribute__((packed));

#endif /* Byte order */

void ssc_personality_module_register(struct ssc_personality_template *pm);

int readBlock(uint8_t *buf, uint32_t request_sz, int sili, int lbp, uint8_t *sam_stat);
int writeBlock(struct scsi_cmd *cmd, uint32_t request_sz, uint32_t src_offset);

/* Severity of an injected read or write error ("vtlcmd <drive> inject") */
enum inject_severity {
	INJECT_NONE,
	INJECT_HARD, /* MEDIUM ERROR: the block is lost */
	INJECT_SOFT, /* RECOVERED ERROR: the block gets through */
};

void inject_read_error(uint64_t after_bytes, enum inject_severity severity);
void inject_write_error(uint64_t after_bytes, enum inject_severity severity);
void inject_bad_data(uint64_t after_bytes);

void	gcm_init(int encrypt);
void	gcm_forget_keys(void);
int		block_key_matches(const struct encryption *key);
uint8_t check_block_key(const struct encryption *key, uint8_t *sam_stat);

uint8_t ssc_a3_service_action(struct scsi_cmd *cmd);
uint8_t ssc_a4_service_action(struct scsi_cmd *cmd);
uint8_t ssc_allow_overwrite(struct scsi_cmd *cmd);
uint8_t ssc_allow_prevent_removal(struct scsi_cmd *cmd);
uint8_t ssc_erase(struct scsi_cmd *cmd);
uint8_t ssc_format_medium(struct scsi_cmd *cmd);
uint8_t ssc_load_display(struct scsi_cmd *cmd);
uint8_t ssc_log_select(struct scsi_cmd *cmd);
uint8_t ssc_log_sense(struct scsi_cmd *cmd);
uint8_t ssc_mode_select(struct scsi_cmd *cmd);
uint8_t ssc_pr_in(struct scsi_cmd *cmd);
uint8_t ssc_pr_out(struct scsi_cmd *cmd);
uint8_t ssc_read_6(struct scsi_cmd *cmd);
uint8_t ssc_read_attributes(struct scsi_cmd *cmd);
uint8_t ssc_read_block_limits(struct scsi_cmd *cmd);
uint8_t ssc_read_display(struct scsi_cmd *cmd);
uint8_t ssc_read_media_sn(struct scsi_cmd *cmd);
uint8_t ssc_read_position(struct scsi_cmd *cmd);
uint8_t ssc_release(struct scsi_cmd *cmd);
uint8_t ssc_report_density_support(struct scsi_cmd *cmd);
uint8_t ssc_reserve(struct scsi_cmd *cmd);
uint8_t ssc_rewind(struct scsi_cmd *cmd);
uint8_t ssc_locate(struct scsi_cmd *cmd);
uint8_t ssc_send_diagnostics(struct scsi_cmd *cmd);
uint8_t ssc_recv_diagnostics(struct scsi_cmd *cmd);
uint8_t ssc_space_6(struct scsi_cmd *cmd);
uint8_t ssc_space_16(struct scsi_cmd *cmd);
uint8_t ssc_spin(struct scsi_cmd *cmd);
uint8_t ssc_spout(struct scsi_cmd *cmd);
uint8_t ssc_load_unload(struct scsi_cmd *cmd);
uint8_t ssc_tur(struct scsi_cmd *cmd);
uint8_t ssc_verify_6(struct scsi_cmd *cmd);
uint8_t ssc_write_6(struct scsi_cmd *cmd);
uint8_t ssc_write_attributes(struct scsi_cmd *cmd);
uint8_t ssc_write_filemarks(struct scsi_cmd *cmd);
uint8_t ssc_set_capacity(struct scsi_cmd *cmd);

/* Initialisation of personality modules */
void init_ait1_ssc(struct lu_phy_attr *lu);
void init_ait2_ssc(struct lu_phy_attr *lu);
void init_ait3_ssc(struct lu_phy_attr *lu);
void init_ait4_ssc(struct lu_phy_attr *lu);
void init_default_ssc(struct lu_phy_attr *lu);
void init_t10kA_ssc(struct lu_phy_attr *lu);
void init_t10kB_ssc(struct lu_phy_attr *lu);
void init_t10kC_ssc(struct lu_phy_attr *lu);
void init_9840A_ssc(struct lu_phy_attr *lu);
void init_9840B_ssc(struct lu_phy_attr *lu);
void init_9840C_ssc(struct lu_phy_attr *lu);
void init_9840D_ssc(struct lu_phy_attr *lu);
void init_9940A_ssc(struct lu_phy_attr *lu);
void init_9940B_ssc(struct lu_phy_attr *lu);
void init_ult3580_td1(struct lu_phy_attr *lu);
void init_ult3580_td2(struct lu_phy_attr *lu);
void init_ult3580_td3(struct lu_phy_attr *lu);
void init_ult3580_td4(struct lu_phy_attr *lu);
void init_ult3580_td5(struct lu_phy_attr *lu);
void init_ult3580_td6(struct lu_phy_attr *lu);
void init_ult3580_td7(struct lu_phy_attr *lu);
void init_ult3580_td8(struct lu_phy_attr *lu);
void init_ult3580_td9(struct lu_phy_attr *lu);
void init_ult3580_tda(struct lu_phy_attr *lu);
void init_hp_ult_1(struct lu_phy_attr *lu);
void init_hp_ult_2(struct lu_phy_attr *lu);
void init_hp_ult_3(struct lu_phy_attr *lu);
void init_hp_ult_4(struct lu_phy_attr *lu);
void init_hp_ult_5(struct lu_phy_attr *lu);
void init_hp_ult_6(struct lu_phy_attr *lu);
void init_hp_ult_7(struct lu_phy_attr *lu);
void init_hp_ult_8(struct lu_phy_attr *lu);
void init_3592_j1a(struct lu_phy_attr *lu);
void init_3592_E05(struct lu_phy_attr *lu);
void init_3592_E06(struct lu_phy_attr *lu);
void init_3592_E07(struct lu_phy_attr *lu);
void init_dlt7000_ssc(struct lu_phy_attr *lu);
void init_dlt8000_ssc(struct lu_phy_attr *lu);
void init_sdlt320_ssc(struct lu_phy_attr *lu);
void init_sdlt600_ssc(struct lu_phy_attr *lu);

void register_ops(struct lu_phy_attr *lu, int op, void *f, void *g, void *h);
void unregister_ops(struct lu_phy_attr *lu, int op);

uint8_t valid_encryption_blk(struct scsi_cmd *cmd);
uint8_t check_restrictions(struct scsi_cmd *cmd);
void	init_default_ssc_mode_pages(struct list_head *l);
uint8_t resp_spin(struct scsi_cmd *cmd);
uint8_t resp_spout(struct scsi_cmd *cmd);
int		resp_write_attribute(struct scsi_cmd *cmd);
int		resp_read_attribute(struct scsi_cmd *cmd);
int		resp_report_density(struct priv_lu_ssc *lu_ssc, uint8_t media,
							struct mhvtl_ds *dbuf_p);
void	resp_space(int64_t count, int code, uint8_t *sam_stat);
int		loadTape(char *barcode, uint8_t *sam_stat);
void	unloadTape(int update_library, uint8_t *sam_stat);
void	delay_opcode(int what, int value);
void	set_timestamp(uint8_t source, uint64_t ts);

void memset_ssc_buf(struct scsi_cmd *cmd, uint64_t alloc_len);

#endif /* SSC_H */
