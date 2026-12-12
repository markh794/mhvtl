/*
 * test_raw_load_tape — end-to-end integration of the raw backend with the
 * tape stack. Driven by tests/test_raw_loopback.sh, which formats a loopback
 * block device with mhvtl-raw-format and passes <device> <barcode>.
 *
 * Unlike test_raw_backend (which pokes cart_backend_raw directly), this drives
 * the real load_tape()/write_tape_block()/read_tape_block()/unload_tape() entry
 * points the vtltape daemon uses, proving the whole increment-4 integration on
 * a real block device:
 *   - a home_directory/<barcode> symlink to the device resolves to S_ISBLK and
 *     cart_select_backend() picks the raw backend,
 *   - load_tape() opens the device, validates the superblock, serves the MAM
 *     from the superblock region, derives the partition count from it, and
 *     reconstructs position from the partition table's *_used (no data.N / fstat),
 *   - a data block round-trips, a larger read returns the record length (the
 *     short-read semantic), and the data survives an unload + reload.
 *   - a WRITE FILEMARKS whose flush fails leaves the cartridge consistent
 *     after a reload.
 *
 * Must run as root (the harness formats the device; this opens it O_RDWR).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <sys/syscall.h>

#include "mhvtl_scsi.h"		/* SAM_STAT_GOOD */
#include "vtllib.h"		/* home_directory, mam, struct MAM */
#include "be_byteshift.h"
#include "vtlcart.h"		/* load_tape/unload_tape/write/read/rewind */
#include "cart_backend.h"
#include "cart_backend_raw.h"

char mhvtl_driver_name[] = "test_raw_load_tape";

static int fails;
#define CHECK(cond, msg) do { \
	if (cond) { printf("  ok   : %s\n", msg); } \
	else { printf("  FAIL : %s\n", msg); fails++; } \
} while (0)

/* CHECK with a printf-style description */
#define CHECKF(cond, ...) do { \
	char checkf_msg_[96]; \
	snprintf(checkf_msg_, sizeof(checkf_msg_), __VA_ARGS__); \
	CHECK(cond, checkf_msg_); \
} while (0)

#define BLK 4096

/* fdatasync() of the library: fails the n-th call after it is armed */
static int fdatasync_fail_at;	/* call to fail, counted from 1; 0 = off */

int fdatasync(int fd)
{
	if (fdatasync_fail_at && --fdatasync_fail_at == 0) {
		errno = EIO;
		return -1;
	}
	return (int)syscall(SYS_fdatasync, fd);
}

/* WRITE FILEMARKS whose flush fails at fdatasync() call 'call', then a reload */
static void failed_flush(const char *barcode, int call, uint32_t eod,
			 const uint8_t *a, const uint8_t *b, const uint8_t *c)
{
	uint8_t ss = SAM_STAT_GOOD;
	uint8_t rbuf[BLK];
	int rc;

	rc = load_tape(barcode, &ss);
	CHECKF(rc == 0, "load: call %d", call);

	rewind_tape(&ss);
	rc = write_tape_block(a, BLK, 0, NULL, 0, 0, 0, &ss);
	CHECKF(rc == 0, "first block written: call %d", call);
	rc = write_filemarks(1, &ss);
	CHECKF(rc == 0, "first filemark written: call %d", call);
	rc = write_tape_block(b, BLK, 0, NULL, 0, 0, 0, &ss);
	CHECKF(rc == 0, "block, filemark, block written: call %d", call);

	fdatasync_fail_at = call;
	ss = SAM_STAT_GOOD;
	rc = write_filemarks(1, &ss);
	fdatasync_fail_at = 0;
	CHECKF(rc != 0 && ss == SAM_STAT_CHECK_CONDITION &&
	       (sense[2] & 0x0f) == MEDIUM_ERROR &&
	       sense[12] == 0x0c && sense[13] == 0x00,
	       "WRITE FILEMARKS fails with WRITE ERROR: call %d", call);

	ss = SAM_STAT_GOOD;
	rc = write_tape_block(b, BLK, 0, NULL, 0, 0, 0, &ss);
	CHECKF(rc != 0 && (sense[2] & 0x0f) == MEDIUM_ERROR,
	       "no write after the failed flush: call %d", call);

	unload_tape(&ss);
	ss = SAM_STAT_GOOD;
	rc = load_tape(barcode, &ss);
	CHECKF(rc == 0 && ss == SAM_STAT_GOOD,
	       "reload after the failed flush: call %d", call);

	position_to_eod(&ss);
	CHECKF(current_tape_block() == eod,
	       "EOD after the reload: call %d", call);

	rewind_tape(&ss);
	rc = position_filemarks_forw(1, &ss);
	CHECKF(rc == 0 && current_tape_block() == 2,
	       "the map lists the filemark at block 1: call %d", call);
	rewind_tape(&ss);
	rc = position_filemarks_forw(2, &ss);
	CHECKF(rc != 0, "the map lists no second filemark: call %d", call);

	position_to_eod(&ss);
	ss = SAM_STAT_GOOD;
	rc = write_tape_block(c, BLK, 0, NULL, 0, 0, 0, &ss);
	CHECKF(rc == 0, "block written at EOD: call %d", call);

	rewind_tape(&ss);
	memset(rbuf, 0, sizeof(rbuf));
	rc = (int)read_tape_block(rbuf, BLK, &ss);
	CHECKF(rc == BLK && memcmp(rbuf, a, BLK) == 0,
	       "block 0 unchanged: call %d", call);

	if (eod == 3) {
		position_to_block(2, &ss);
		memset(rbuf, 0, sizeof(rbuf));
		rc = (int)read_tape_block(rbuf, BLK, &ss);
		CHECKF(rc == BLK && memcmp(rbuf, b, BLK) == 0,
		       "the block before the filemark is kept: call %d", call);
	}

	position_to_block(eod, &ss);
	memset(rbuf, 0, sizeof(rbuf));
	rc = (int)read_tape_block(rbuf, BLK, &ss);
	CHECKF(rc == BLK && memcmp(rbuf, c, BLK) == 0,
	       "the block written at EOD reads back: call %d", call);

	unload_tape(&ss);
}

int main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: %s <block-device> <barcode>\n", argv[0]);
		return 2;
	}
	const char *dev = argv[1];
	const char *barcode = argv[2];

	char home[] = "/tmp/mhvtl-rawhome-XXXXXX";
	char link[512];
	uint8_t ss = SAM_STAT_GOOD;
	uint8_t wbuf[BLK], bbuf[BLK], cbuf[BLK], rbuf[65536];
	int rc;

	printf("test_raw_load_tape on %s (barcode %s)\n", dev, barcode);

	if (!mkdtemp(home)) {
		perror("mkdtemp");
		return 2;
	}
	strncpy(home_directory, home, HOME_DIR_PATH_SZ);
	home_directory[HOME_DIR_PATH_SZ] = '\0';

	snprintf(link, sizeof(link), "%s/%s", home, barcode);
	if (symlink(dev, link) < 0) {
		perror("symlink");
		return 2;
	}

	for (int i = 0; i < BLK; i++) {
		wbuf[i] = (uint8_t)(i * 31 + 7);
		bbuf[i] = (uint8_t)(i * 17 + 3);
		cbuf[i] = (uint8_t)(i * 13 + 5);
	}

	/* 1. Load the raw cartridge through the real tape entry point. */
	rc = load_tape(barcode, &ss);
	CHECK(rc == 0 && ss == SAM_STAT_GOOD, "load_tape() loads the raw cartridge");
	CHECK(cart_be == &cart_backend_raw, "raw backend selected via S_ISBLK");
	CHECK(mam.num_partitions >= 1, "partition count came from the superblock");

	/* The format wrote a MAM: without a media type and a capacity the drive
	 * reports end of medium on the first write. The harness formats an L8
	 * and an M8 barcode with a 92,8 split. */
	uint64_t cap_sum = 0;
	for (int p = 0; p < mam.num_partitions; p++)
		cap_sum += get_unaligned_be64(&mam.partition_capacity[p]);
	if (strlen(barcode) == 8 && !strcmp(barcode + 6, "M8")) {
		/* LTO-7 media in the LTO-8 Type M format: density 5Dh, "U-832M",
		 * 9 TB native (IBM LTO SCSI Reference GA32-0928-07 table 113,
		 * p.142), up to four partitions (table 10, p.32). The MAM capacity
		 * is the disk's, so 9 TB is the media type's native size. */
		CHECK(mam.MediumType == MEDIA_TYPE_DATA &&
		      mam.MediaType == Media_LTO8_M8,
		      "MAM media type taken from the M8 barcode suffix");
		CHECK(mam.MediumDensityCode == medium_density_code_lto8_m8,
		      "M8 density code 5Dh");
		CHECK(!strncmp(mam.media_info.density_name, "U-832M", 6),
		      "M8 density name U-832M");
		CHECK(mam.max_partitions == 4, "M8 holds up to four partitions");
		CHECK(media_native_capacity(mam.MediaType) == 9000000000000ULL,
		      "M8 media type is 9 TB native");
	} else {
		CHECK(mam.MediumType == MEDIA_TYPE_DATA &&
		      mam.MediaType == Media_LTO8,
		      "MAM media type taken from the L8 barcode suffix");
	}
	CHECK(get_unaligned_be64(&mam.max_capacity) > 0 &&
	      get_unaligned_be64(&mam.partition_capacity[1]) > 0 &&
	      get_unaligned_be64(&mam.max_capacity) == cap_sum,
	      "MAM capacity is the sum of the recorded partition capacities");

	/* 2. Write a data block at BOT through the tape layer. */
	rewind_tape(&ss);
	rc = write_tape_block(wbuf, BLK, 0, NULL, 0, 0, 0, &ss);
	CHECK(rc == 0 && ss == SAM_STAT_GOOD, "write_tape_block() to raw cartridge");

	/* 3. Read it back; a 64k read of a 4k record returns the record length. */
	rewind_tape(&ss);
	memset(rbuf, 0xde, sizeof(rbuf));
	rc = (int)read_tape_block(rbuf, sizeof(rbuf), &ss);
	CHECK(rc == BLK, "short read returns the record length, not the buffer size");
	CHECK(memcmp(wbuf, rbuf, BLK) == 0, "data read back byte-identical");

	/* 4. The data survives an unload + reload (durable on the device). */
	unload_tape(&ss);
	rc = load_tape(barcode, &ss);
	CHECK(rc == 0 && ss == SAM_STAT_GOOD, "reload after unload");
	rewind_tape(&ss);
	memset(rbuf, 0, sizeof(rbuf));
	rc = (int)read_tape_block(rbuf, BLK, &ss);
	CHECK(rc == BLK && memcmp(wbuf, rbuf, BLK) == 0,
	      "data persists across unload/reload");
	unload_tape(&ss);

	/* 5. A WRITE FILEMARKS whose flush fails keeps none of its filemarks,
	 *    and the cartridge reloads at a state its index and filemark map
	 *    agree on. Call 1 fails before the commit: the block before the
	 *    filemark is lost too. Calls 2 and 3 fail after a superblock copy
	 *    is written: the block was flushed and is kept. */
	failed_flush(barcode, 1, 2, wbuf, bbuf, cbuf);
	failed_flush(barcode, 2, 3, wbuf, bbuf, cbuf);
	failed_flush(barcode, 3, 3, wbuf, bbuf, cbuf);

	unlink(link);
	rmdir(home);

	printf("%s: %d check(s) failed\n", fails ? "FAILED" : "SUCCESS", fails);
	return fails ? 1 : 0;
}
