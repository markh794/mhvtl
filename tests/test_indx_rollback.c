/*
 * A failed index write in write_tape_block() or write_filemarks() must roll
 * the cartridge back to exactly the state before that call: the index keeps
 * every earlier entry, the filemark map is unchanged and EOD stays at the
 * last good block.  write_tape_block() used to truncate the index to
 * (blk_number - 1) entries, dropping the last good block's entry as well.
 *
 * The failure is injected by wrapping the file backend's pwrite() so one
 * chosen index write fails; everything else is the real file backend.
 * A failed flush is injected by wrapping sync().  After a failed flush the
 * cartridge takes no more writes until it is unloaded.
 * The data is written out in windows while it arrives; wrapping writeback()
 * records the calls and injects a failed write-out.
 */
#include "acutest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <ftw.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/syscall.h>

#include "mhvtl_scsi.h"
#include "vtllib.h"
#include "vtlcart.h"
#include "cart_backend.h"

/* libvtlscsi expects each executable to supply this symbol. */
char mhvtl_driver_name[] = "test_indx_rollback";

#define BLK	512
#define PCL	"INDX01"
#define WINDOW	(8 * 1024 * 1024)	/* WRITEBACK_WINDOW of vtlcart.c */
#define BIG	(WINDOW / 2)

static struct cart_backend *orig_be;
static struct cart_backend real_be;
static struct cart_backend fault_be;
static int		   fail_indx_skip = -1;	/* index writes to pass first; -1 = off */
static int		   fail_meta_write;	/* fail the next meta pwrite, once */
static int		   fail_sync = -1;	/* stream whose next sync fails; -1 = off */
static int		   fail_writeback = -1;	/* writeback calls to pass first; -1 = off */
static int		   wb_calls;		/* writeback calls seen */
static off_t		   wb_end[2];		/* end of the last call without and with wait */
static char		   dir[PATH_MAX];

/* sync_file_range() of the library: fails with sfr_errno while it is set */
static int sfr_errno;		/* errno of a failing call; 0 = off */
static int sfr_once;		/* clear sfr_errno after one failure */
static int sfr_calls;		/* calls seen */

int sync_file_range(int fd, off64_t offset, off64_t nbytes, unsigned int flags)
{
	sfr_calls++;
	if (sfr_errno) {
		errno = sfr_errno;
		if (sfr_once)
			sfr_errno = 0;
		return -1;
	}
#ifdef SYS_sync_file_range
	return (int)syscall(SYS_sync_file_range, fd, offset, nbytes, flags);
#else
	errno = ENOSYS;
	return -1;
#endif
}

static ssize_t fault_pwrite(enum cart_stream s, int partition, const void *buf,
			    size_t len, off_t off)
{
	if (s == CART_STREAM_INDX && fail_indx_skip >= 0 && fail_indx_skip-- == 0) {
		errno = ENOSPC;
		return -1;
	}
	if (s == CART_STREAM_META && fail_meta_write) {
		fail_meta_write = 0;
		errno = ENOSPC;
		return -1;
	}
	return real_be.pwrite(s, partition, buf, len, off);
}

static int fault_sync(enum cart_stream s, int partition)
{
	if ((int)s == fail_sync) {
		fail_sync = -1;
		errno = EIO;
		return -1;
	}
	return real_be.sync(s, partition);
}

static int fault_writeback(enum cart_stream s, int partition, off_t end,
			   int wait)
{
	wb_calls++;
	wb_end[!!wait] = end;
	if (fail_writeback >= 0 && fail_writeback-- == 0) {
		errno = EIO;
		return -1;
	}
	return real_be.writeback(s, partition, end, wait);
}

/* Fail the index write that comes after skip successful ones, once. */
static void inject_indx_fault(int skip)
{
	real_be		= *cart_be;
	fault_be	= real_be;
	fault_be.pwrite = fault_pwrite;
	fault_be.sync	= fault_sync;
	fault_be.writeback = fault_writeback;
	orig_be		= cart_be;
	cart_be		= &fault_be;
	fail_indx_skip	= skip;
	wb_calls	= 0;
	wb_end[0] = wb_end[1] = -1;
}

static void inject_meta_fault(void)
{
	inject_indx_fault(-1);
	fail_meta_write = 1;
}

static void inject_sync_fault(enum cart_stream s)
{
	inject_indx_fault(-1);
	fail_sync = s;
}

/* Fail the writeback call that comes after skip successful ones, once. */
static void inject_writeback_fault(int skip)
{
	inject_indx_fault(-1);
	fail_writeback = skip;
}

static void clear_indx_fault(void)
{
	cart_be		= orig_be;
	fail_indx_skip	= -1;
	fail_meta_write	= 0;
	fail_sync	= -1;
	fail_writeback	= -1;
}

static int rm_entry(const char *path, const struct stat *sb, int type, struct FTW *ftw)
{
	(void)sb;
	(void)type;
	(void)ftw;
	return remove(path);
}

static void new_tape(uint8_t *ss)
{
	const char *tmp = getenv("TMPDIR");

	snprintf(dir, sizeof(dir), "%s/mhvtl-indx-XXXXXX", tmp && *tmp ? tmp : "/tmp");
	TEST_ASSERT(mkdtemp(dir) != NULL);
	strncpy(home_directory, dir, HOME_DIR_PATH_SZ);
	home_directory[HOME_DIR_PATH_SZ] = '\0';

	memset(&mam, 0, sizeof(mam));
	mam.tape_fmt_version = TAPE_FMT_VERSION;
	mam.mam_fmt_version  = MAM_VERSION;
	mam.num_partitions   = 1;
	*ss = SAM_STAT_GOOD;
	TEST_ASSERT(create_tape(PCL, ss) == 0);
	TEST_ASSERT(load_tape(PCL, ss) == 0);
}

static void drop_tape(uint8_t *ss)
{
	unload_tape(ss);
	nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
}

static off_t indx_size(void)
{
	char	    path[PATH_MAX + 32];
	struct stat st;

	snprintf(path, sizeof(path), "%s/" PCL "/indx.0", dir);
	TEST_ASSERT(stat(path, &st) == 0);
	return st.st_size;
}

static int write_blk(uint8_t fill, uint8_t *ss)
{
	uint8_t buf[BLK];

	memset(buf, fill, sizeof(buf));
	return write_tape_block(buf, BLK, 0, NULL, 0, 0, 0, ss);
}

static int write_big(uint8_t fill, uint8_t *ss)
{
	static uint8_t buf[BIG];

	memset(buf, fill, sizeof(buf));
	return write_tape_block(buf, BIG, 0, NULL, 0, 0, 0, ss);
}

static void expect_read(uint8_t fill, uint8_t *ss)
{
	uint8_t buf[BLK], want[BLK];

	memset(want, fill, sizeof(want));
	*ss = SAM_STAT_GOOD;
	TEST_CHECK(read_tape_block(buf, BLK, ss) == BLK);
	TEST_CHECK(memcmp(buf, want, BLK) == 0);
}

static void expect_medium_error_write(const uint8_t *ss)
{
	TEST_CHECK(*ss == SAM_STAT_CHECK_CONDITION);
	TEST_CHECK((sense[2] & 0x0f) == MEDIUM_ERROR);
	TEST_CHECK(sense[12] == 0x0c && sense[13] == 0x00);	/* E_WRITE_ERROR */
}

/* Rewind, read blocks 0..n-1, then expect EOD (no further block). */
static void expect_blocks(int n, uint8_t *ss)
{
	uint8_t buf[BLK];
	int	i;

	*ss = SAM_STAT_GOOD;
	TEST_CHECK(rewind_tape(ss) == 1);
	for (i = 0; i < n; i++)
		expect_read('a' + i, ss);
	*ss = SAM_STAT_GOOD;
	TEST_CHECK(read_tape_block(buf, BLK, ss) != BLK);
}

static void check_failed_block_write(int good_blocks)
{
	uint8_t ss = SAM_STAT_GOOD;
	off_t	unit = 0;
	int	i;

	new_tape(&ss);
	for (i = 0; i < good_blocks; i++) {
		TEST_ASSERT(write_blk('a' + i, &ss) == 0);
		if (i == 0)
			unit = indx_size();
	}
	TEST_CHECK(current_tape_block() == (uint64_t)good_blocks);

	inject_indx_fault(0);
	ss = SAM_STAT_GOOD;
	TEST_CHECK(write_blk('z', &ss) != 0);
	clear_indx_fault();
	expect_medium_error_write(&ss);

	TEST_CHECK(current_tape_block() == (uint64_t)good_blocks);
	if (good_blocks)
		TEST_CHECK(indx_size() == good_blocks * unit);
	else
		TEST_CHECK(indx_size() == 0);

	/* Same session: every earlier block still reads back. */
	expect_blocks(good_blocks, &ss);

	/* After a reload too, and the tape still takes a write at EOD. */
	unload_tape(&ss);
	ss = SAM_STAT_GOOD;
	TEST_ASSERT(load_tape(PCL, &ss) == 0);
	expect_blocks(good_blocks, &ss);
	TEST_CHECK(write_blk('a' + good_blocks, &ss) == 0);
	expect_blocks(good_blocks + 1, &ss);

	drop_tape(&ss);
}

static void test_failed_index_write_keeps_prior_entries(void)
{
	check_failed_block_write(3);
}

static void test_failed_index_write_on_first_block(void)
{
	check_failed_block_write(0);
}

static void test_failed_filemark_write_rolls_back_all(void)
{
	uint8_t ss = SAM_STAT_GOOD;
	uint8_t buf[BLK];
	off_t	unit;

	new_tape(&ss);
	TEST_ASSERT(write_blk('a', &ss) == 0);
	unit = indx_size();
	TEST_ASSERT(write_filemarks(1, &ss) == 0);	/* an earlier filemark survives */
	TEST_CHECK(count_filemarks(-1) == 1);
	TEST_CHECK(indx_size() == 2 * unit);

	/* Three filemarks; the second index write fails. */
	inject_indx_fault(1);
	ss = SAM_STAT_GOOD;
	TEST_CHECK(write_filemarks(3, &ss) != 0);
	clear_indx_fault();
	expect_medium_error_write(&ss);

	TEST_CHECK(indx_size() == 2 * unit);
	TEST_CHECK(count_filemarks(-1) == 1);
	TEST_CHECK(current_tape_block() == 2);

	unload_tape(&ss);
	ss = SAM_STAT_GOOD;
	TEST_ASSERT(load_tape(PCL, &ss) == 0);
	TEST_CHECK(count_filemarks(-1) == 1);
	TEST_CHECK(position_to_eod(&ss) == 0);
	TEST_CHECK(current_tape_block() == 2);

	/* The tape is still writable at EOD. */
	TEST_CHECK(write_filemarks(2, &ss) == 0);
	TEST_CHECK(count_filemarks(-1) == 3);
	TEST_CHECK(indx_size() == 4 * unit);
	TEST_CHECK(rewind_tape(&ss) == 1);
	expect_read('a', &ss);
	ss = SAM_STAT_GOOD;
	TEST_CHECK(read_tape_block(buf, BLK, &ss) != BLK);	/* filemark */

	drop_tape(&ss);
}

static void test_failed_meta_write_rolls_back_filemarks(void)
{
	uint8_t ss = SAM_STAT_GOOD;
	off_t	unit;

	new_tape(&ss);
	TEST_ASSERT(write_blk('a', &ss) == 0);
	unit = indx_size();
	TEST_ASSERT(write_filemarks(1, &ss) == 0);

	/* All index writes succeed; the meta file rewrite fails. */
	inject_meta_fault();
	ss = SAM_STAT_GOOD;
	TEST_CHECK(write_filemarks(2, &ss) != 0);
	clear_indx_fault();
	expect_medium_error_write(&ss);

	TEST_CHECK(indx_size() == 2 * unit);
	TEST_CHECK(count_filemarks(-1) == 1);
	TEST_CHECK(current_tape_block() == 2);

	unload_tape(&ss);
	ss = SAM_STAT_GOOD;
	TEST_ASSERT(load_tape(PCL, &ss) == 0);
	TEST_CHECK(count_filemarks(-1) == 1);
	TEST_CHECK(position_to_eod(&ss) == 0);
	TEST_CHECK(current_tape_block() == 2);

	drop_tape(&ss);
}

static void test_failed_sync_rolls_back_filemarks(void)
{
	static const enum cart_stream streams[] = {
		CART_STREAM_DATA, CART_STREAM_INDX, CART_STREAM_META
	};
	uint8_t ss = SAM_STAT_GOOD;
	off_t	unit;
	size_t	i;

	/* A tape per stream: a failed flush stops writes until unload. */
	for (i = 0; i < sizeof(streams) / sizeof(streams[0]); i++) {
		TEST_CASE_("stream %d", (int)streams[i]);
		new_tape(&ss);
		TEST_ASSERT(write_blk('a', &ss) == 0);
		unit = indx_size();
		TEST_ASSERT(write_filemarks(1, &ss) == 0);

		/* All writes succeed; the flush of one stream fails. */
		inject_sync_fault(streams[i]);
		ss = SAM_STAT_GOOD;
		TEST_CHECK(write_filemarks(2, &ss) != 0);
		TEST_CHECK(fail_sync == -1);
		clear_indx_fault();
		expect_medium_error_write(&ss);

		TEST_CHECK(indx_size() == 2 * unit);
		TEST_CHECK(count_filemarks(-1) == 1);
		TEST_CHECK(current_tape_block() == 2);

		unload_tape(&ss);
		ss = SAM_STAT_GOOD;
		TEST_ASSERT(load_tape(PCL, &ss) == 0);
		TEST_CHECK(count_filemarks(-1) == 1);
		TEST_CHECK(position_to_eod(&ss) == 0);
		TEST_CHECK(current_tape_block() == 2);

		TEST_CHECK(write_filemarks(1, &ss) == 0);
		TEST_CHECK(count_filemarks(-1) == 2);

		drop_tape(&ss);
	}
}

static void test_failed_flush_stops_writes(void)
{
	uint8_t ss = SAM_STAT_GOOD;
	off_t	sz;

	new_tape(&ss);
	TEST_ASSERT(write_blk('a', &ss) == 0);

	inject_sync_fault(CART_STREAM_DATA);
	ss = SAM_STAT_GOOD;
	TEST_CHECK(write_filemarks(0, &ss) != 0);
	clear_indx_fault();
	expect_medium_error_write(&ss);
	TEST_CHECK(current_tape_block() == 1);

	/* No fault injected any more: still no writes. */
	ss = SAM_STAT_GOOD;
	TEST_CHECK(write_filemarks(0, &ss) != 0);
	expect_medium_error_write(&ss);
	ss = SAM_STAT_GOOD;
	TEST_CHECK(write_blk('b', &ss) != 0);
	expect_medium_error_write(&ss);
	TEST_CHECK(current_tape_block() == 1);
	ss = SAM_STAT_GOOD;
	TEST_CHECK(rewriteMAM(&ss) != 0);	/* nor the MAM */
	expect_medium_error_write(&ss);
	sz = indx_size();
	ss = SAM_STAT_GOOD;
	TEST_CHECK(format_partition(&ss) != 0);	/* nor ERASE */
	expect_medium_error_write(&ss);
	ss = SAM_STAT_GOOD;
	TEST_CHECK(format_tape(2, &ss) != 0);	/* nor FORMAT MEDIUM */
	expect_medium_error_write(&ss);
	TEST_CHECK(mam.num_partitions == 1);
	TEST_CHECK(current_tape_block() == 1 && indx_size() == sz);

	/* Unload ends it, without writing the filemark map. */
	inject_meta_fault();
	unload_tape(&ss);
	TEST_CHECK(fail_meta_write == 1);
	clear_indx_fault();
	ss = SAM_STAT_GOOD;
	TEST_ASSERT(load_tape(PCL, &ss) == 0);
	TEST_CHECK(position_to_eod(&ss) == 0);
	TEST_CHECK(current_tape_block() == 1);
	TEST_CHECK(write_blk('b', &ss) == 0);
	TEST_CHECK(write_filemarks(1, &ss) == 0);

	drop_tape(&ss);
}

static void test_data_is_written_out_in_windows(void)
{
	uint8_t ss = SAM_STAT_GOOD;

	new_tape(&ss);
	inject_indx_fault(-1);	/* records the writeback calls */
	TEST_CHECK(write_big('a', &ss) == 0);
	TEST_CHECK(wb_calls == 0);
	TEST_CHECK(write_big('b', &ss) == 0);	/* completes window 0 */
	TEST_CHECK(wb_calls == 2);
	TEST_CHECK(wb_end[0] == BIG);
	TEST_CHECK(wb_end[1] == 0);
	TEST_CHECK(write_big('c', &ss) == 0);
	TEST_CHECK(wb_calls == 2);
	TEST_CHECK(write_big('d', &ss) == 0);	/* completes window 1 */
	TEST_CHECK(wb_calls == 4);
	TEST_CHECK(wb_end[0] == 3 * BIG);
	TEST_CHECK(wb_end[1] == WINDOW);
	clear_indx_fault();
	TEST_CHECK(write_filemarks(1, &ss) == 0);

	drop_tape(&ss);
}

static void test_failed_writeback_stops_writes(void)
{
	uint8_t ss = SAM_STAT_GOOD;
	int	skip;

	/* The call that starts the write-out fails, then the one that waits. */
	for (skip = 0; skip < 2; skip++) {
		TEST_CASE_("skip %d", skip);
		new_tape(&ss);
		TEST_ASSERT(write_big('a', &ss) == 0);

		inject_writeback_fault(skip);
		ss = SAM_STAT_GOOD;
		TEST_CHECK(write_big('b', &ss) != 0);
		TEST_CHECK(fail_writeback == -1);
		clear_indx_fault();
		expect_medium_error_write(&ss);
		TEST_CHECK(current_tape_block() == 1);
		TEST_CHECK(c_pos->blk_type == B_EOD);

		/* No fault injected any more: still no writes. */
		ss = SAM_STAT_GOOD;
		TEST_CHECK(write_blk('c', &ss) != 0);
		expect_medium_error_write(&ss);
		ss = SAM_STAT_GOOD;
		TEST_CHECK(write_filemarks(0, &ss) != 0);
		expect_medium_error_write(&ss);

		/* Unload ends it; the write-out of the real backend succeeds. */
		unload_tape(&ss);
		ss = SAM_STAT_GOOD;
		TEST_ASSERT(load_tape(PCL, &ss) == 0);
		TEST_CHECK(position_to_eod(&ss) == 0);
		TEST_CHECK(current_tape_block() == 1);
		TEST_CHECK(write_big('b', &ss) == 0);	/* completes a window */
		TEST_CHECK(write_filemarks(1, &ss) == 0);

		drop_tape(&ss);
	}
}

static void test_backend_without_writeback(void)
{
	uint8_t ss = SAM_STAT_GOOD;

	new_tape(&ss);
	inject_indx_fault(-1);
	fault_be.writeback = NULL;
	TEST_CHECK(write_big('a', &ss) == 0);
	TEST_CHECK(write_big('b', &ss) == 0);
	clear_indx_fault();
	TEST_CHECK(write_filemarks(1, &ss) == 0);

	drop_tape(&ss);
}

/* A failed sync_file_range() stops writes like a failed flush */
static void test_failed_sync_file_range_stops_writes(void)
{
	uint8_t ss = SAM_STAT_GOOD;
	int	i;

	new_tape(&ss);
	sfr_calls = 0;
	sfr_once = 1;
	sfr_errno = EIO;
	for (i = 0; i < 4; i++) {
		ss = SAM_STAT_GOOD;
		if (write_big('a' + i, &ss) != 0)
			break;
	}
	TEST_CHECK(i < 4);
	expect_medium_error_write(&ss);
	TEST_CHECK(sfr_calls == 1);

	ss = SAM_STAT_GOOD;
	TEST_CHECK(write_blk('z', &ss) != 0);
	expect_medium_error_write(&ss);

	sfr_errno = 0;
	drop_tape(&ss);
}

/* Without sync_file_range() (ENOSYS) nothing is written out early: no error */
static void test_writeback_without_sync_file_range(void)
{
	static uint8_t buf[BIG];
	uint8_t	       ss = SAM_STAT_GOOD;
	int	       i;

	new_tape(&ss);
	sfr_calls = 0;
	sfr_once = 0;
	sfr_errno = ENOSYS;
	for (i = 0; i < 4; i++)		/* two windows: calls with and without wait */
		TEST_CHECK(write_big('a' + i, &ss) == 0);
	TEST_CHECK(write_filemarks(1, &ss) == 0);
	TEST_CHECK(sfr_calls == 3);
	sfr_errno = 0;

	rewind_tape(&ss);
	for (i = 0; i < 4; i++) {
		ss = SAM_STAT_GOOD;
		TEST_CHECK(read_tape_block(buf, BIG, &ss) == BIG);
		TEST_CHECK(buf[0] == 'a' + i && !memcmp(buf, buf + 1, BIG - 1));
	}

	drop_tape(&ss);
}

/* A new tape with block 1, filemark, block 2, filemark, block 3 */
static void new_tape_with_two_files(uint8_t *ss)
{
	new_tape(ss);
	TEST_CHECK(write_blk(1, ss) == 0);
	TEST_CHECK(write_filemarks(1, ss) == 0);
	TEST_CHECK(write_blk(2, ss) == 0);
	TEST_CHECK(write_filemarks(1, ss) == 0);
	TEST_CHECK(write_blk(3, ss) == 0);
}

/* An overwrite that cannot update the filemark map fails with WRITE ERROR */
static void test_failed_meta_write_of_an_overwrite(void)
{
	uint8_t ss = SAM_STAT_GOOD;
	int	rc;

	new_tape_with_two_files(&ss);

	rewind_tape(&ss);
	TEST_CHECK(position_to_block(2, &ss) == 0);
	inject_meta_fault();
	ss = SAM_STAT_GOOD;
	rc = write_blk(4, &ss);
	clear_indx_fault();
	TEST_CHECK(rc != 0);
	expect_medium_error_write(&ss);

	drop_tape(&ss);
}

/* Path of a stream file of partition 0 */
static void cart_file(const char *name, char *path, size_t len)
{
	snprintf(path, len, "%s/" PCL "/%s.0", dir, name);
}

/* The tape of new_tape_with_two_files(), loaded again: both filemarks, EOD
 * after block 3, and a write at EOD leaves block 1 intact */
static void expect_two_files_and_eod(uint8_t *ss)
{
	rewind_tape(ss);
	TEST_CHECK(position_filemarks_forw(2, ss) == 0 && current_tape_block() == 4);
	position_to_eod(ss);
	TEST_CHECK(current_tape_block() == 5);
	TEST_CHECK(write_blk(4, ss) == 0);
	rewind_tape(ss);
	expect_read(1, ss);
}

/* A filemark map shorter than its header says is rebuilt from the index */
static void test_short_filemark_map_is_rebuilt(void)
{
	uint8_t ss = SAM_STAT_GOOD;
	char	path[PATH_MAX + 32];
	int	fd, rc;

	new_tape_with_two_files(&ss);
	unload_tape(&ss);

	cart_file("meta", path, sizeof(path));
	fd = open(path, O_RDWR);
	TEST_CHECK(fd >= 0);
	TEST_CHECK(ftruncate(fd, 512 + 4) == 0);
	close(fd);

	ss = SAM_STAT_GOOD;
	rc = load_tape(PCL, &ss);
	TEST_CHECK(rc == 0);
	expect_two_files_and_eod(&ss);

	drop_tape(&ss);
}

/* A filemark map that points past EOD is rebuilt from the index */
static void test_filemark_map_past_eod_is_rebuilt(void)
{
	uint8_t ss = SAM_STAT_GOOD;
	uint32_t count = 3, entry = 99;
	char	path[PATH_MAX + 32];
	int	fd, rc;

	new_tape_with_two_files(&ss);
	unload_tape(&ss);

	cart_file("meta", path, sizeof(path));
	fd = open(path, O_RDWR);
	TEST_CHECK(fd >= 0);
	/* three filemarks, the third at block 99 */
	TEST_CHECK(pwrite(fd, &count, 4, 0) == 4);
	TEST_CHECK(pwrite(fd, &entry, 4, 512 + 8) == 4);
	TEST_CHECK(ftruncate(fd, 524) == 0);
	close(fd);

	ss = SAM_STAT_GOOD;
	rc = load_tape(PCL, &ss);
	TEST_CHECK(rc == 0);
	rewind_tape(&ss);
	TEST_CHECK(position_filemarks_forw(3, &ss) != 0);
	expect_two_files_and_eod(&ss);

	drop_tape(&ss);
}

/* An index that ends in a filemark the map does not list is rebuilt */
static void test_trailing_filemark_missing_from_the_map(void)
{
	uint8_t	 ss = SAM_STAT_GOOD;
	uint32_t count = 1;
	char	 path[PATH_MAX + 32];
	int	 fd;

	new_tape(&ss);
	TEST_CHECK(write_blk(1, &ss) == 0);
	TEST_CHECK(write_filemarks(1, &ss) == 0);
	TEST_CHECK(write_blk(2, &ss) == 0);
	TEST_CHECK(write_filemarks(1, &ss) == 0);
	unload_tape(&ss);

	/* the map as before the second WRITE FILEMARKS */
	cart_file("meta", path, sizeof(path));
	fd = open(path, O_RDWR);
	TEST_CHECK(fd >= 0);
	TEST_CHECK(pwrite(fd, &count, 4, 0) == 4);
	TEST_CHECK(ftruncate(fd, 512 + 4) == 0);
	close(fd);

	ss = SAM_STAT_GOOD;
	TEST_ASSERT(load_tape(PCL, &ss) == 0);
	rewind_tape(&ss);
	TEST_CHECK(position_filemarks_forw(2, &ss) == 0 && current_tape_block() == 4);
	position_to_eod(&ss);
	TEST_CHECK(current_tape_block() == 4);

	drop_tape(&ss);
}

/* The rebuild reads the index in batches: a filemark after the first one */
static void test_rebuild_across_index_batches(void)
{
	uint8_t ss = SAM_STAT_GOOD;
	char	path[PATH_MAX + 32];
	int	fd, i;

	new_tape(&ss);
	for (i = 0; i < 130; i++)
		TEST_CHECK(write_blk(i, &ss) == 0);
	TEST_CHECK(write_filemarks(1, &ss) == 0);
	TEST_CHECK(write_blk(1, &ss) == 0);
	unload_tape(&ss);

	/* a map shorter than its header says */
	cart_file("meta", path, sizeof(path));
	fd = open(path, O_RDWR);
	TEST_CHECK(fd >= 0);
	TEST_CHECK(ftruncate(fd, 512) == 0);
	close(fd);

	ss = SAM_STAT_GOOD;
	TEST_ASSERT(load_tape(PCL, &ss) == 0);
	rewind_tape(&ss);
	TEST_CHECK(position_filemarks_forw(1, &ss) == 0 && current_tape_block() == 131);

	drop_tape(&ss);
}

/* A partition that does not load fails the load: a damaged index, a file
 * that cannot be opened */
static void test_load_fails_on_a_bad_partition(void)
{
	uint8_t ss = SAM_STAT_GOOD;
	char	path[PATH_MAX + 32], saved[PATH_MAX + 40];
	struct stat st;
	int	fd, rc;
	off_t	sz;

	new_tape(&ss);
	unload_tape(&ss);

	cart_file("indx", path, sizeof(path));
	TEST_CHECK(stat(path, &st) == 0);
	sz = st.st_size;

	fd = open(path, O_WRONLY);
	TEST_CHECK(fd >= 0);
	TEST_CHECK(ftruncate(fd, sz + 100) == 0);
	close(fd);

	ss = SAM_STAT_GOOD;
	rc = load_tape(PCL, &ss);
	TEST_CHECK(rc == 2);

	fd = open(path, O_RDWR);
	TEST_CHECK(fd >= 0);
	TEST_CHECK(ftruncate(fd, sz) == 0);
	close(fd);

	ss = SAM_STAT_GOOD;
	rc = load_tape(PCL, &ss);
	TEST_CHECK(rc == 0);
	unload_tape(&ss);

	/* A partition file that cannot be opened, also by root: a directory */
	cart_file("data", path, sizeof(path));
	snprintf(saved, sizeof(saved), "%s.saved", path);
	TEST_CHECK(rename(path, saved) == 0);
	TEST_CHECK(mkdir(path, 0700) == 0);
	ss = SAM_STAT_GOOD;
	rc = load_tape(PCL, &ss);
	TEST_CHECK(rmdir(path) == 0);
	TEST_CHECK(rename(saved, path) == 0);
	TEST_CHECK(rc == 3);
	if (rc == 0)
		unload_tape(&ss);

	ss = SAM_STAT_GOOD;
	TEST_ASSERT(load_tape(PCL, &ss) == 0);
	drop_tape(&ss);
}

TEST_LIST = {
	{"failed_index_write_keeps_prior_entries", test_failed_index_write_keeps_prior_entries},
	{"failed_index_write_on_first_block", test_failed_index_write_on_first_block},
	{"failed_filemark_write_rolls_back_all", test_failed_filemark_write_rolls_back_all},
	{"failed_meta_write_rolls_back_filemarks", test_failed_meta_write_rolls_back_filemarks},
	{"failed_sync_rolls_back_filemarks", test_failed_sync_rolls_back_filemarks},
	{"failed_flush_stops_writes", test_failed_flush_stops_writes},
	{"data_is_written_out_in_windows", test_data_is_written_out_in_windows},
	{"failed_writeback_stops_writes", test_failed_writeback_stops_writes},
	{"backend_without_writeback", test_backend_without_writeback},
	{"failed_sync_file_range_stops_writes", test_failed_sync_file_range_stops_writes},
	{"writeback_without_sync_file_range", test_writeback_without_sync_file_range},
	{"failed_meta_write_of_an_overwrite", test_failed_meta_write_of_an_overwrite},
	{"short_filemark_map_is_rebuilt", test_short_filemark_map_is_rebuilt},
	{"filemark_map_past_eod_is_rebuilt", test_filemark_map_past_eod_is_rebuilt},
	{"trailing_filemark_missing_from_the_map", test_trailing_filemark_missing_from_the_map},
	{"rebuild_across_index_batches", test_rebuild_across_index_batches},
	{"load_fails_on_a_bad_partition", test_load_fails_on_a_bad_partition},
	{NULL, NULL}};
