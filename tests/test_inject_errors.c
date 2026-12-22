/*
 * test_inject_errors.c — errors injected with "vtlcmd <drive> inject".
 *
 *   - hard read_error: MEDIUM ERROR 11/00, the block is skipped
 *   - soft read_error: RECOVERED ERROR 11/00 with the block's data
 *   - bad_data:        GOOD, the block's data overwritten with 0xdeadbeef
 *   - n of 0 cancels an armed error
 *   - hard write_error: MEDIUM ERROR 0C/00, nothing written; in fixed mode
 *     INFORMATION counts the blocks not written
 *   - soft write_error: RECOVERED ERROR 0C/00, and a fixed-mode transfer
 *     still writes every block
 *
 * And how they are counted in LOG SENSE pages 02h, 03h, 17h and 30h: each once,
 * the volume totals staying with the cartridge.
 *
 * Usage: ./test_inject_errors
 */

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "acutest.h"
#include "helpers/scsi_harness.h"
#include "helpers/device_conf_gen.h"
#include "be_byteshift.h"

#define BLK_SZ 1024
#define TEST_MINOR_TAPE2 51

static struct harness_daemon d;
static struct test_env env;
static const char *barcode;
static uint8_t wbuf[3 * BLK_SZ];
static uint8_t rbuf[BLK_SZ];

/* Load the cartridge into drive minor, and wait until it is ready */
static int load(unsigned minor)
{
	if (harness_load_tape(minor, barcode) < 0)
		return -1;
	for (int i = 0; i < 100; i++) {
		uint8_t tur[6] = { 0x00 };
		struct scsi_result r;

		harness_cdb(&d, tur, 6, &r);
		if (r.sam_stat == SAM_STAT_GOOD)
			return 0;
		usleep(100000);
	}
	return -1;
}

/* Add a second, empty drive like the first to the configuration */
static int add_drive(const struct drive_type *dt)
{
	char path[512];
	FILE *fp;

	snprintf(path, sizeof(path), "%s/device.conf", env.conf_dir);
	fp = fopen(path, "a");
	if (!fp)
		return -1;
	fprintf(fp,
		"Drive: %d CHANNEL: 00 TARGET: 02 LUN: 00\n"
		" Library ID: %d Slot: 2\n"
		" Vendor identification: %-8s\n"
		" Product identification: %-16s\n"
		" Product revision level: %s\n"
		" Unit serial number: XYZZY_%02d\n"
		GEN_DRIVE_ENCRYPTION
		" NAA: 50:11:22:33:44:55:66:02\n"
		"\n",
		TEST_MINOR_TAPE2, TEST_MINOR_LIBRARY,
		dt->vendor, dt->product, dt->revision, TEST_MINOR_TAPE2);
	return fclose(fp);
}

static int setup_drive(const char *name)
{
	const struct drive_type *dt;

	for (dt = ALL_DRIVES; dt->name; dt++)
		if (!strcmp(dt->name, name))
			break;
	if (!dt->name || gen_test_env(&env, dt) < 0 || add_drive(dt))
		return -1;
	barcode = dt->media_barcode;
	if (harness_start_env(&d, TEST_MINOR_TAPE, "tape", &env) < 0)
		return -1;
	harness_clear_ua(&d);
	return load(TEST_MINOR_TAPE);
}

static int setup(void)
{
	return setup_drive("LTO-8");
}

static void teardown(void)
{
	harness_stop(&d);
	gen_cleanup_env(&env);
}

/* Send an inject command, and wait until the drive has taken it off the
 * queue: it handles the message before any SCSI command sent after that.
 */
static int inject(const char *cmd)
{
	struct msqid_ds ds;
	msgqnum_t before;
	int qid = msgget(QKEY, 0);

	if (qid < 0 || msgctl(qid, IPC_STAT, &ds) < 0)
		return -1;
	before = ds.msg_qnum;
	if (harness_vtlcmd_no_response(TEST_MINOR_TAPE, cmd) < 0)
		return -1;
	for (int i = 0; i < 300; i++) {
		if (msgctl(qid, IPC_STAT, &ds) < 0)
			return -1;
		if (ds.msg_qnum <= before)
			return 0;
		usleep(10000);
	}
	return -1;
}

/* Block n is filled with a pattern of its own */
static void fill_block(uint8_t *p, unsigned n)
{
	for (int i = 0; i < BLK_SZ; i++)
		p[i] = (uint8_t)(n * 31 + i);
}

static int is_block(const uint8_t *p, unsigned n)
{
	uint8_t expect[BLK_SZ];

	fill_block(expect, n);
	return memcmp(p, expect, BLK_SZ) == 0;
}

static int is_bad_data(const uint8_t *p)
{
	static const uint8_t pattern[] = { 0xde, 0xad, 0xbe, 0xef };

	for (int i = 0; i < BLK_SZ; i++)
		if (p[i] != pattern[i % 4])
			return 0;
	return 1;
}

static void write_block(unsigned n, struct scsi_result *r)
{
	fill_block(wbuf, n);
	harness_tape_write(&d, wbuf, BLK_SZ, r);
}

/* Fixed-mode WRITE(6) of blocks n, n+1 and n+2 */
static void write_fixed3(unsigned n, struct scsi_result *r)
{
	uint8_t cdb[6] = { 0x0a, 0x01, 0x00, 0x00, 3, 0x00 };

	for (unsigned i = 0; i < 3; i++)
		fill_block(&wbuf[i * BLK_SZ], n + i);
	harness_send_cdb_with_data_out(&d, cdb, 6, wbuf, sizeof(wbuf), r);
}

static void read_block(struct scsi_result *r)
{
	memset(rbuf, 0, sizeof(rbuf));
	harness_tape_read(&d, rbuf, BLK_SZ, r);
}

static void rewind_tape(void)
{
	struct scsi_result r;

	harness_tape_rewind(&d, &r);
}

static int sense_is(const struct scsi_result *r, uint8_t key, uint16_t asc_ascq)
{
	return r->sam_stat == SAM_STAT_CHECK_CONDITION &&
	       (r->sense[2] & 0x0f) == key &&
	       get_unaligned_be16(&r->sense[12]) == asc_ascq;
}

static int is_filemark(const struct scsi_result *r)
{
	return r->sam_stat == SAM_STAT_CHECK_CONDITION && (r->sense[2] & 0x80);
}

/* MODE SELECT(6): block descriptor only, fixed block length */
static int set_block_length(uint32_t len)
{
	uint8_t cdb[6] = { 0x15, 0x10, 0x00, 0x00, 12, 0x00 };
	uint8_t param[12] = { 0 };
	struct scsi_result r;

	param[2] = 0x10;	/* buffered mode */
	param[3] = 8;		/* block descriptor length */
	put_unaligned_be24(len, &param[9]);
	harness_send_cdb_with_data_out(&d, cdb, 6, param, sizeof(param), &r);
	return r.sam_stat == SAM_STAT_GOOD ? 0 : -1;
}

#define SENSE_FMT "sam_stat=%d key=%x asc/ascq=%04x info=%u"
#define SENSE_ARGS(r) (r).sam_stat, (r).sense[2] & 0x0f, \
	get_unaligned_be16(&(r).sense[12]), get_unaligned_be32(&(r).sense[3])

void test_inject_errors(void)
{
	struct scsi_result r;

	if (!TEST_CHECK_(setup() == 0, "vtltape LTO-8 ready")) {
		teardown();
		return;
	}

	for (unsigned n = 0; n < 3; n++) {
		write_block(n, &r);
		TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD, "WRITE block %u", n);
	}
	harness_tape_write_fm(&d, 1, &r);

	TEST_CASE("hard read_error");
	rewind_tape();
	TEST_ASSERT(inject("inject read_error 1025") == 0);
	read_block(&r);
	TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD && is_block(rbuf, 0),
		    "block 0 reads: " SENSE_FMT, SENSE_ARGS(r));
	read_block(&r);
	TEST_CHECK_(sense_is(&r, MEDIUM_ERROR, E_UNRECOVERED_READ),
		    "block 1 fails: " SENSE_FMT, SENSE_ARGS(r));
	read_block(&r);
	TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD && is_block(rbuf, 2),
		    "block 1 is skipped: " SENSE_FMT, SENSE_ARGS(r));

	TEST_CASE("soft read_error");
	rewind_tape();
	TEST_ASSERT(inject("inject soft read_error 1") == 0);
	read_block(&r);
	TEST_CHECK_(sense_is(&r, RECOVERED_ERROR, E_READ_ERROR),
		    "block 0 recovered: " SENSE_FMT, SENSE_ARGS(r));
	TEST_CHECK_(r.data_len == BLK_SZ && is_block(rbuf, 0),
		    "block 0 data returned, data_len=%u", r.data_len);
	read_block(&r);
	TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD && is_block(rbuf, 1),
		    "block 1 reads: " SENSE_FMT, SENSE_ARGS(r));

	TEST_CASE("bad_data");
	rewind_tape();
	TEST_ASSERT(inject("inject bad_data 1") == 0);
	read_block(&r);
	TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD && is_bad_data(rbuf),
		    "block 0 corrupted: " SENSE_FMT, SENSE_ARGS(r));
	read_block(&r);
	TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD && is_block(rbuf, 1),
		    "block 1 intact: " SENSE_FMT, SENSE_ARGS(r));

	TEST_CASE("n of 0 cancels");
	rewind_tape();
	TEST_ASSERT(inject("inject hard read_error 1") == 0);
	TEST_ASSERT(inject("inject hard read_error 0") == 0);
	read_block(&r);
	TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD && is_block(rbuf, 0),
		    "block 0 reads: " SENSE_FMT, SENSE_ARGS(r));

	TEST_CASE("hard write_error");
	rewind_tape();
	TEST_ASSERT(inject("inject hard write_error 1") == 0);
	write_block(10, &r);
	TEST_CHECK_(sense_is(&r, MEDIUM_ERROR, E_WRITE_ERROR),
		    "block 10 fails: " SENSE_FMT, SENSE_ARGS(r));
	TEST_CHECK_(get_unaligned_be32(&r.sense[3]) == BLK_SZ,
		    "INFORMATION is the transfer length: " SENSE_FMT, SENSE_ARGS(r));
	write_block(11, &r);
	TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD, "block 11 writes: " SENSE_FMT, SENSE_ARGS(r));
	harness_tape_write_fm(&d, 1, &r);
	rewind_tape();
	read_block(&r);
	TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD && is_block(rbuf, 11),
		    "block 11 is the first on tape: " SENSE_FMT, SENSE_ARGS(r));
	read_block(&r);
	TEST_CHECK_(is_filemark(&r), "then the filemark: " SENSE_FMT, SENSE_ARGS(r));

	TEST_ASSERT_(set_block_length(BLK_SZ) == 0, "MODE SELECT block length");

	TEST_CASE("soft write_error, fixed mode");
	rewind_tape();
	TEST_ASSERT(inject("inject soft write_error 1025") == 0);
	write_fixed3(20, &r);
	TEST_CHECK_(sense_is(&r, RECOVERED_ERROR, E_WRITE_ERROR),
		    "recovered: " SENSE_FMT, SENSE_ARGS(r));
	harness_tape_write_fm(&d, 1, &r);
	rewind_tape();
	for (unsigned n = 20; n < 23; n++) {
		read_block(&r);
		TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD && is_block(rbuf, n),
			    "block %u written: " SENSE_FMT, n, SENSE_ARGS(r));
	}
	read_block(&r);
	TEST_CHECK_(is_filemark(&r), "then the filemark: " SENSE_FMT, SENSE_ARGS(r));

	TEST_CASE("hard write_error, fixed mode");
	rewind_tape();
	TEST_ASSERT(inject("inject write_error 1025") == 0);
	write_fixed3(30, &r);
	TEST_CHECK_(sense_is(&r, MEDIUM_ERROR, E_WRITE_ERROR),
		    "fails: " SENSE_FMT, SENSE_ARGS(r));
	TEST_CHECK_(get_unaligned_be32(&r.sense[3]) == 2,
		    "INFORMATION counts 2 blocks not written: " SENSE_FMT, SENSE_ARGS(r));
	harness_tape_write_fm(&d, 1, &r);
	rewind_tape();
	read_block(&r);
	TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD && is_block(rbuf, 30),
		    "block 30 written: " SENSE_FMT, SENSE_ARGS(r));
	read_block(&r);
	TEST_CHECK_(is_filemark(&r), "then the filemark: " SENSE_FMT, SENSE_ARGS(r));

	teardown();
}

/* The error counters of all pages */
struct counters {
	uint32_t w02_corrected, w02_uncorrected;
	uint32_t r03_corrected, r03_uncorrected;
	uint32_t v17_w_recovered, v17_w_unrecovered;
	uint32_t v17_r_recovered, v17_r_unrecovered;
	uint32_t v17_last_w, v17_last_r;
	uint32_t u30_w_retries, u30_w_perms;
	uint32_t u30_r_retries, u30_r_perms;
};

/* Fetch a log page; returns its length, 0 on failure */
static int log_page(uint8_t page, uint8_t *buf, uint16_t sz)
{
	uint8_t cdb[10] = { 0x4d, 0, 0x40 | page };
	struct scsi_result r;

	put_unaligned_be16(sz, &cdb[7]);
	memset(buf, 0, sz);
	if (harness_send_cdb(&d, cdb, 10, &r, buf, sz) < 0 || r.sam_stat != SAM_STAT_GOOD)
		return 0;
	return get_unaligned_be16(&buf[2]) + 4;
}

/* The value of a parameter, or UINT32_MAX without one */
static uint32_t log_param(const uint8_t *buf, int len, uint16_t code)
{
	for (int i = 4; i + 4 <= len; i += 4 + buf[i + 3]) {
		if (get_unaligned_be16(&buf[i]) != code)
			continue;
		if (buf[i + 3] == 2)
			return get_unaligned_be16(&buf[i + 4]);
		if (buf[i + 3] == 4)
			return get_unaligned_be32(&buf[i + 4]);
		break;
	}
	return UINT32_MAX;
}

static struct counters get_counters(void)
{
	static uint8_t buf[2048];
	struct counters c;
	int len;

	len = log_page(0x02, buf, sizeof(buf));
	c.w02_corrected	  = log_param(buf, len, 0x0003);
	c.w02_uncorrected = log_param(buf, len, 0x0006);
	len = log_page(0x03, buf, sizeof(buf));
	c.r03_corrected	  = log_param(buf, len, 0x0003);
	c.r03_uncorrected = log_param(buf, len, 0x0006);
	len = log_page(0x17, buf, sizeof(buf));
	c.v17_w_recovered	= log_param(buf, len, 0x0003);
	c.v17_w_unrecovered = log_param(buf, len, 0x0004);
	c.v17_r_recovered	= log_param(buf, len, 0x0008);
	c.v17_r_unrecovered = log_param(buf, len, 0x0009);
	c.v17_last_w		= log_param(buf, len, 0x000c);
	c.v17_last_r		= log_param(buf, len, 0x000d);
	len = log_page(0x30, buf, sizeof(buf));
	c.u30_w_retries = log_param(buf, len, 0x0003);
	c.u30_w_perms	= log_param(buf, len, 0x0004);
	c.u30_r_retries = log_param(buf, len, 0x0008);
	c.u30_r_perms	= log_param(buf, len, 0x0009);
	return c;
}

/* What the pages report for volume totals t, errors l since the load and p
 * in pages 02h and 03h; each hard write, soft write, hard read, soft read
 */
static void check_counters(const char *when, const uint32_t t[4],
						   const uint32_t l[4], const uint32_t p[4])
{
	const struct counters expected = {
		.w02_corrected = p[1], .w02_uncorrected = p[0],
		.r03_corrected = p[3], .r03_uncorrected = p[2],
		.v17_w_recovered = t[1], .v17_w_unrecovered = t[0],
		.v17_r_recovered = t[3], .v17_r_unrecovered = t[2],
		.v17_last_w = l[0], .v17_last_r = l[2],
		.u30_w_retries = t[1], .u30_w_perms = t[0],
		.u30_r_retries = t[3], .u30_r_perms = t[2],
	};
	const struct counters c = get_counters();

	TEST_CHECK_(memcmp(&c, &expected, sizeof(c)) == 0, "counters %s", when);
	TEST_DUMP("expected:", &expected, sizeof(expected));
	TEST_DUMP("reported:", &c, sizeof(c));
}

#define COUNTS(...) ((const uint32_t[4]){ __VA_ARGS__ })

/* The TapeAlert flags the last error set; reading them clears them */
static int tape_alert(int flag)
{
	static uint8_t buf[512];
	int len = log_page(0x2e, buf, sizeof(buf));

	for (int i = 4; i + 5 <= len; i += 4 + buf[i + 3])
		if (get_unaligned_be16(&buf[i]) == flag)
			return buf[i + 4] & 1;
	return -1;
}

static int unload(unsigned minor)
{
	return harness_unload_tape(minor);
}

/* Open a file of the cartridge */
static int open_media(const char *file)
{
	char path[1024];

	snprintf(path, sizeof(path), "%s/%s/%s", env.home_dir, barcode, file);
	return open(path, O_RDWR);
}

/* Drop the error totals (mhvtl attributes 13h-16h) from the cartridge, as if
 * it was last used by a release that did not count. Returns how many it had.
 */
static int drop_totals(void)
{
	uint8_t buf[8192];
	size_t	keep = 0;
	int		dropped = 0;
	int		fd = open_media("mhvtl_data");
	ssize_t sz;

	if (fd < 0)
		return -1;
	sz = read(fd, buf, sizeof(buf));
	for (ssize_t i = 0; i + 4 <= sz;) {
		uint16_t hdr[2]; /* id and length, in host order */
		size_t	 rec;

		memcpy(hdr, &buf[i], sizeof(hdr));
		rec = sizeof(hdr) + hdr[1];
		if (hdr[0] >= 0x13 && hdr[0] <= 0x16) {
			dropped++;
		} else {
			memmove(&buf[keep], &buf[i], rec);
			keep += rec;
		}
		i += rec;
	}
	if (pwrite(fd, buf, keep, 0) != (ssize_t)keep || ftruncate(fd, keep))
		dropped = -1;
	close(fd);
	return dropped;
}

/* Overwrite the start of the first block on the medium */
static int damage_first_block(void)
{
	uint8_t junk[16];
	int		fd = open_media("data.0");
	int		rc;

	memset(junk, 0x5a, sizeof(junk));
	if (fd < 0)
		fd = open_media("data");
	if (fd < 0)
		return -1;
	rc = pwrite(fd, junk, sizeof(junk), 0) == sizeof(junk) ? 0 : -1;
	close(fd);
	return rc;
}

void test_error_counters(void)
{
	uint8_t pcr[10] = { 0x4c, 0x02, 0xc0 };
	struct scsi_result r;

	/* sg_logs knows page 30h as specific to LTO-5 and LTO-6 */
	if (!TEST_CHECK_(setup_drive("LTO-6") == 0, "vtltape LTO-6 ready")) {
		teardown();
		return;
	}
	check_counters("of a new cartridge", COUNTS(0), COUNTS(0), COUNTS(0));

	TEST_CASE("each error counted once");
	TEST_ASSERT(inject("inject write_error 1") == 0);
	write_block(0, &r);
	TEST_CHECK_(sense_is(&r, MEDIUM_ERROR, E_WRITE_ERROR), "WRITE: " SENSE_FMT, SENSE_ARGS(r));
	check_counters("after a hard write error", COUNTS(1), COUNTS(1), COUNTS(1));

	TEST_ASSERT(inject("inject soft write_error 1") == 0);
	write_block(0, &r);
	TEST_CHECK_(sense_is(&r, RECOVERED_ERROR, E_WRITE_ERROR), "WRITE: " SENSE_FMT, SENSE_ARGS(r));
	check_counters("after a soft write error", COUNTS(1, 1), COUNTS(1, 1), COUNTS(1, 1));
	for (unsigned n = 1; n < 4; n++)
		write_block(n, &r);
	harness_tape_write_fm(&d, 1, &r);
	rewind_tape();
	tape_alert(1);

	TEST_ASSERT(inject("inject read_error 1") == 0);
	read_block(&r);
	TEST_CHECK_(sense_is(&r, MEDIUM_ERROR, E_UNRECOVERED_READ), "READ: " SENSE_FMT, SENSE_ARGS(r));
	check_counters("after a hard read error", COUNTS(1, 1, 1), COUNTS(1, 1, 1), COUNTS(1, 1, 1));
	TEST_CHECK_(tape_alert(1) == 1, "a hard read error sets TapeAlert flag 1");

	TEST_ASSERT(inject("inject soft read_error 1") == 0);
	read_block(&r);
	TEST_CHECK_(sense_is(&r, RECOVERED_ERROR, E_READ_ERROR), "READ: " SENSE_FMT, SENSE_ARGS(r));
	check_counters("after a soft read error", COUNTS(1, 1, 1, 1), COUNTS(1, 1, 1, 1), COUNTS(1, 1, 1, 1));

	TEST_CASE("nothing to count");
	rewind_tape();
	TEST_ASSERT(inject("inject read_error 1") == 0);
	TEST_ASSERT(inject("inject read_error 0") == 0);
	TEST_ASSERT(inject("inject bad_data 1") == 0);
	for (unsigned n = 0; n < 4; n++)
		read_block(&r);
	read_block(&r);
	TEST_CHECK_(is_filemark(&r), "filemark: " SENSE_FMT, SENSE_ARGS(r));
	read_block(&r);
	TEST_CHECK_((r.sense[2] & 0x0f) == BLANK_CHECK, "end of data: " SENSE_FMT, SENSE_ARGS(r));
	check_counters("after a cancelled error, bad data, a filemark and end of data",
				   COUNTS(1, 1, 1, 1), COUNTS(1, 1, 1, 1), COUNTS(1, 1, 1, 1));

	TEST_CASE("fixed mode");
	TEST_ASSERT_(set_block_length(BLK_SZ) == 0, "MODE SELECT block length");
	rewind_tape();
	TEST_ASSERT(inject("inject soft write_error 1") == 0);
	write_fixed3(20, &r);
	check_counters("after a soft error in the first of 3 blocks written",
				   COUNTS(1, 2, 1, 1), COUNTS(1, 2, 1, 1), COUNTS(1, 2, 1, 1));
	harness_tape_write_fm(&d, 1, &r);
	rewind_tape();
	TEST_ASSERT(inject("inject soft read_error 1") == 0);
	{
		uint8_t cdb[6] = { 0x08, 0x01, 0x00, 0x00, 3, 0x00 };
		uint8_t data[3 * BLK_SZ];

		harness_send_cdb(&d, cdb, 6, &r, data, sizeof(data));
	}
	check_counters("after a soft error in the first of 3 blocks read",
				   COUNTS(1, 2, 1, 2), COUNTS(1, 2, 1, 2), COUNTS(1, 2, 1, 2));

	TEST_CASE("LOG SELECT resets pages 02h and 03h");
	harness_send_cdb(&d, pcr, 10, &r, NULL, 0);
	TEST_CHECK_(r.sam_stat == SAM_STAT_GOOD, "LOG SELECT: " SENSE_FMT, SENSE_ARGS(r));
	check_counters("after LOG SELECT", COUNTS(1, 2, 1, 2), COUNTS(1, 2, 1, 2), COUNTS(0));

	TEST_CASE("the totals stay with the cartridge");
	TEST_ASSERT(unload(TEST_MINOR_TAPE) == 0);
	TEST_ASSERT(load(TEST_MINOR_TAPE) == 0);
	check_counters("after a reload", COUNTS(1, 2, 1, 2), COUNTS(0), COUNTS(0));
	TEST_ASSERT(unload(TEST_MINOR_TAPE) == 0);
	harness_stop(&d);
	TEST_ASSERT(harness_start_env(&d, TEST_MINOR_TAPE2, "tape", &env) == 0);
	harness_clear_ua(&d);
	TEST_ASSERT(load(TEST_MINOR_TAPE2) == 0);
	check_counters("in another drive", COUNTS(1, 2, 1, 2), COUNTS(0), COUNTS(0));

	TEST_CASE("mhvtl's own read error");
	TEST_ASSERT(unload(TEST_MINOR_TAPE2) == 0);
	TEST_ASSERT(damage_first_block() == 0);
	TEST_ASSERT(load(TEST_MINOR_TAPE2) == 0);
	read_block(&r);
	TEST_CHECK_(r.sam_stat == SAM_STAT_CHECK_CONDITION && (r.sense[2] & 0x0f) == MEDIUM_ERROR,
				"READ: " SENSE_FMT, SENSE_ARGS(r));
	check_counters("after reading a damaged block", COUNTS(1, 2, 2, 2), COUNTS(0, 0, 1), COUNTS(0, 0, 1));

	TEST_CASE("a cartridge without totals");
	TEST_ASSERT(unload(TEST_MINOR_TAPE2) == 0);
	TEST_CHECK_(drop_totals() == 4, "the cartridge holds 4 totals");
	TEST_ASSERT(load(TEST_MINOR_TAPE2) == 0);
	check_counters("do not come from the last cartridge", COUNTS(0), COUNTS(0), COUNTS(0));

	teardown();
}

TEST_LIST = {
	{ "inject_errors", test_inject_errors },
	{ "error_counters", test_error_counters },
	{ NULL, NULL }
};
