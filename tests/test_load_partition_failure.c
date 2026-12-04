/*
 * load_tape() must fail the load when the cartridge's partitions cannot be
 * loaded, instead of reporting the tape loaded with no partition open.
 *
 * Each case damages a freshly created one-partition cartridge on disk and
 * loads it through the real file backend:
 *  - no data.0: the cartridge has no partitions (format corrupt, 2);
 *  - no indx.0: partition 0 cannot be opened (3);
 *  - an indx.0 that is not a whole number of headers: partition 0 fails its
 *    sanity checks (format corrupt, 2).
 *
 * Links libvtlscsi.so, like tests/test_change_partition.c.
 */
#include "acutest.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <fcntl.h>
#include <ftw.h>
#include <unistd.h>
#include <sys/stat.h>

#include "mhvtl_scsi.h"
#include "vtllib.h"
#include "vtlcart.h"

/* libvtlscsi expects each executable to supply this symbol. */
char mhvtl_driver_name[] = "test_load_partition_failure";

#define PCL "LDPART01"

static char dir[PATH_MAX];

static int rm_entry(const char *path, const struct stat *sb, int type, struct FTW *ftw)
{
	(void)sb;
	(void)type;
	(void)ftw;
	return remove(path);
}

static void new_tape(void)
{
	const char *tmp = getenv("TMPDIR");
	uint8_t		ss	= SAM_STAT_GOOD;

	snprintf(dir, sizeof(dir), "%s/mhvtl-ldpart-XXXXXX", tmp && *tmp ? tmp : "/tmp");
	TEST_ASSERT(mkdtemp(dir) != NULL);
	strncpy(home_directory, dir, HOME_DIR_PATH_SZ);
	home_directory[HOME_DIR_PATH_SZ] = '\0';

	memset(&mam, 0, sizeof(mam));
	mam.tape_fmt_version = TAPE_FMT_VERSION;
	mam.mam_fmt_version	 = MAM_VERSION;
	mam.num_partitions	 = 1;
	TEST_ASSERT(create_tape(PCL, &ss) == 0);
}

static void tape_file(char *path, size_t len, const char *name)
{
	int n = snprintf(path, len, "%s/%s/%s", dir, PCL, name);

	TEST_ASSERT(n > 0 && (size_t)n < len);
}

static void remove_tape_file(const char *name)
{
	char path[PATH_MAX];

	tape_file(path, sizeof(path), name);
	TEST_ASSERT(unlink(path) == 0);
}

static void drop_tape(void)
{
	nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
}

static void expect_load(int want)
{
	uint8_t ss = SAM_STAT_GOOD;
	int		rc = load_tape(PCL, &ss);

	TEST_CHECK_(rc == want, "load_tape() = %d (want %d)", rc, want);
	if (rc == 0) {
		unload_tape(&ss);
	}
}

void test_good_tape_loads(void)
{
	new_tape();
	expect_load(0);
	drop_tape();
}

void test_no_partitions(void)
{
	new_tape();
	remove_tape_file("data.0");
	expect_load(2);
	drop_tape();
}

void test_partition_will_not_open(void)
{
	new_tape();
	remove_tape_file("indx.0");
	expect_load(3);
	drop_tape();
}

void test_partition_fails_sanity_check(void)
{
	char path[PATH_MAX];
	int	 fd;

	new_tape();
	tape_file(path, sizeof(path), "indx.0");
	fd = open(path, O_WRONLY | O_APPEND);
	TEST_ASSERT(fd >= 0);
	TEST_ASSERT(write(fd, "x", 1) == 1);
	close(fd);
	expect_load(2);
	drop_tape();
}

TEST_LIST = {
	{ "good_tape_loads", test_good_tape_loads },
	{ "no_partitions", test_no_partitions },
	{ "partition_will_not_open", test_partition_will_not_open },
	{ "partition_fails_sanity_check", test_partition_fails_sanity_check },
	{ NULL, NULL }
};
