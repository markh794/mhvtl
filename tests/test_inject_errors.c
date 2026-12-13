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
 * Usage: ./test_inject_errors
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "acutest.h"
#include "helpers/scsi_harness.h"
#include "helpers/device_conf_gen.h"
#include "be_byteshift.h"

#define BLK_SZ 1024

static struct harness_daemon d;
static struct test_env env;
static uint8_t wbuf[3 * BLK_SZ];
static uint8_t rbuf[BLK_SZ];

static int setup(void)
{
	const struct drive_type *dt;

	for (dt = ALL_DRIVES; dt->name; dt++)
		if (!strcmp(dt->name, "LTO-8"))
			break;
	if (!dt->name || gen_test_env(&env, dt) < 0)
		return -1;
	if (harness_start_env(&d, TEST_MINOR_TAPE, "tape", &env) < 0)
		return -1;
	harness_clear_ua(&d);
	if (harness_load_tape(TEST_MINOR_TAPE, dt->media_barcode) < 0)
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

TEST_LIST = {
	{ "inject_errors", test_inject_errors },
	{ NULL, NULL }
};
