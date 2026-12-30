/*
 * test_fabrics_golden — golden-file tests for the mhvtl-fabrics configfs
 * engine (usr/fabrics_cfs.c) on a fake tree.
 *
 * Each fixture runs apply / remove / status steps and records, per step:
 * the return code and error, the configfs changes in the order they were
 * made (cfs_fake_log), the resulting tree sorted by path, the state file,
 * the nft calls, and the status JSON. The record is compared with
 * golden/fabrics/<fixture>.golden, so any change to what the engine writes,
 * or to its order, shows up as a diff.
 *
 * Only environment values are normalised: the temporary root becomes $ROOT,
 * the nft ruleset's temporary file name $RULESET, and backstores are never
 * waited for (fab_wait_seconds = 0).
 *
 *   make golden    regenerate golden/fabrics/ (MHVTL_GOLDEN_UPDATE=1)
 *   make test      compare against it
 *
 * Without a golden/fabrics/ directory there is nothing to compare against;
 * the comparison then reports that and passes, so the harness can exist
 * before the expected files are committed.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "acutest.h"
#include "fabrics.h"

#define GOLDEN_DIR	"golden/fabrics"

static const char DEVICE_CONF[] =
	"VERSION: 5\n"
	"\n"
	"Library: 10 CHANNEL: 00 TARGET: 00 LUN: 00\n"
	"\n"
	"Drive: 11 CHANNEL: 00 TARGET: 01 LUN: 00\n"
	" Library ID: 10 Slot: 01\n"
	"\n"
	"Drive: 12 CHANNEL: 00 TARGET: 02 LUN: 00\n"
	" Library ID: 10 Slot: 02\n"
	"\n"
	"Library: 30 CHANNEL: 00 TARGET: 08 LUN: 00\n"
	"\n"
	"Drive: 31 CHANNEL: 00 TARGET: 09 LUN: 00\n"
	" Library ID: 30 Slot: 04\n";

/* Drives 11 and 12 swap Slot values */
static const char DEVICE_CONF_SWAPPED[] =
	"VERSION: 5\n"
	"\n"
	"Library: 10 CHANNEL: 00 TARGET: 00 LUN: 00\n"
	"\n"
	"Drive: 11 CHANNEL: 00 TARGET: 01 LUN: 00\n"
	" Library ID: 10 Slot: 02\n"
	"\n"
	"Drive: 12 CHANNEL: 00 TARGET: 02 LUN: 00\n"
	" Library ID: 10 Slot: 01\n"
	"\n"
	"Library: 30 CHANNEL: 00 TARGET: 08 LUN: 00\n"
	"\n"
	"Drive: 31 CHANNEL: 00 TARGET: 09 LUN: 00\n"
	" Library ID: 30 Slot: 04\n";

#define BASE "iqn.2003-01.org.linux-iscsi.host-a:mhvtl"
#define W10 BASE ".lib10"
#define I1  "iqn.2024-01.com.example:pbs1"
#define I2  "iqn.2024-01.com.example:pbs2"

static const char CONF_TWO[] =
	"iSCSI:\n"
	" Portal: 192.0.2.10:3260\n"
	" Base name: " BASE "\n"
	"iSCSI target: 10\n"
	" Initiator name: " I1 "\n"
	" Initiator name: " I2 "\n"
	" CHAP name: pbs\n"
	" CHAP secret: abcdefghijklmnop\n"
	"iSCSI target: 30\n"
	" Initiator name: " I1 "\n";

static const char CONF_ONE[] =
	"iSCSI:\n"
	" Portal: 192.0.2.11:3260\n"
	" Base name: " BASE "\n"
	"iSCSI target: 10\n"
	" Initiator name: " I1 "\n";

static const char CONF_EMPTY[] =
	"iSCSI:\n"
	" Base name: " BASE "\n";

static char		 root[256];
static struct fab_conf	 conf;
static struct fab_topology topo;
static char		 err[4096];
static FILE		*out;
static char		*out_buf;
static size_t		 out_len;

/*
 * readdir() order depends on the filesystem the fake tree is on (tmpfs,
 * ext4 and btrfs differ), and it decides the order of the changes apply
 * and remove make. The test is linked with -Wl,--wrap for opendir,
 * readdir and closedir, so every directory lists in name order and the
 * golden files do not depend on the build host.
 */
DIR *__real_opendir(const char *path);
struct dirent *__real_readdir(DIR *d);
int __real_closedir(DIR *d);

struct sorted_dir {
	DIR			*d;
	int			 n, next;
	struct dirent		*e;
	struct sorted_dir	*link;
};

static struct sorted_dir *sorted_dirs;

static int cmp_dirent(const void *a, const void *b)
{
	return strcmp(((const struct dirent *)a)->d_name,
		      ((const struct dirent *)b)->d_name);
}

DIR *__wrap_opendir(const char *path)
{
	DIR			*d = __real_opendir(path);
	struct sorted_dir	*s;
	struct dirent		*e;
	int			 max = 0;

	if (!d)
		return NULL;
	s = calloc(1, sizeof(*s));
	if (!s)
		abort();
	s->d = d;
	while ((e = __real_readdir(d))) {
		if (s->n == max) {
			max = max ? 2 * max : 16;
			s->e = realloc(s->e, max * sizeof(*s->e));
			if (!s->e)
				abort();
		}
		s->e[s->n++] = *e;
	}
	qsort(s->e, s->n, sizeof(*s->e), cmp_dirent);
	s->link = sorted_dirs;
	sorted_dirs = s;
	return d;
}

struct dirent *__wrap_readdir(DIR *d)
{
	struct sorted_dir *s;

	for (s = sorted_dirs; s && s->d != d; s = s->link)
		;
	if (!s)
		abort();
	return s->next < s->n ? &s->e[s->next++] : NULL;
}

int __wrap_closedir(DIR *d)
{
	struct sorted_dir **p, *s;

	for (p = &sorted_dirs; *p && (*p)->d != d; p = &(*p)->link)
		;
	s = *p;
	if (s) {
		*p = s->link;
		free(s->e);
		free(s);
	}
	return __real_closedir(d);
}

/* ---- fake tree ---- */

static void put_file(const char *path, const char *val)
{
	FILE *fp = fopen(path, "w");

	TEST_ASSERT_(fp != NULL, "%s: %s", path, strerror(errno));
	fputs(val, fp);
	fclose(fp);
}

static void fake_setup(void)
{
	const char *bs[] = { "lib10", "tape11", "tape12", "lib30", "tape31" };
	const char *tmp = getenv("TMPDIR");
	char	p[512];
	size_t	i;

	snprintf(root, sizeof(root), "%s/mhvtl-fabrics-golden-XXXXXX",
		 tmp && *tmp ? tmp : "/tmp");
	TEST_ASSERT(mkdtemp(root) != NULL);
	snprintf(cfs_root, sizeof(cfs_root), "%s/target", root);
	snprintf(fab_state_path, sizeof(fab_state_path), "%s/state", root);
	cfs_fake = 1;
	fab_wait_seconds = 0;
	fab_force = 0;

	/* Stands in for nft: logs its arguments and the -f ruleset, whose
	 * temporary file name is shown as $RULESET */
	snprintf(p, sizeof(p), "%s/nft", root);
	{
		FILE *fp = fopen(p, "w");

		TEST_ASSERT(fp != NULL);
		fprintf(fp, "#!/bin/sh\n"
			"if [ \"$1\" = -f ]; then\n"
			"\techo 'ARGS -f $RULESET' >> %s/nft.log\n"
			"\tcat \"$2\" >> %s/nft.log\n"
			"else\n"
			"\techo \"ARGS $*\" >> %s/nft.log\n"
			"fi\n"
			"exit 0\n", root, root, root);
		fclose(fp);
		chmod(p, 0755);
	}
	snprintf(fab_nft_path, sizeof(fab_nft_path), "%s", p);

	snprintf(p, sizeof(p), "%s/target", root);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/target/core", root);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/target/core/user_0", root);
	mkdir(p, 0755);
	for (i = 0; i < sizeof(bs) / sizeof(bs[0]); i++) {
		snprintf(p, sizeof(p), "%s/target/core/user_0/%s", root, bs[i]);
		mkdir(p, 0755);
		snprintf(p, sizeof(p), "%s/target/core/user_0/%s/enable", root,
			 bs[i]);
		put_file(p, "1\n");
	}
}

static void fake_teardown(void)
{
	char cmd[300];

	snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
	(void)!system(cmd);
}

/* ---- recording ---- */

/* A file's content, with newlines shown as \n */
static void put_value(FILE *fp, const char *path)
{
	FILE	*in = fopen(path, "r");
	int	 c;

	if (!in) {
		fprintf(fp, "<unreadable: %s>", strerror(errno));
		return;
	}
	while ((c = fgetc(in)) != EOF)
		if (c == '\n')
			fputs("\\n", fp);
		else
			fputc(c, fp);
	fclose(in);
}

struct lines {
	int	 n, max;
	char	**v;
};

static void walk(struct lines *l, const char *dir, const char *rel)
{
	DIR		*d = opendir(dir);
	struct dirent	*e;

	if (!d)
		return;
	while ((e = readdir(d))) {
		char		 p[1024], r[1024], *buf = NULL;
		size_t		 len = 0;
		struct stat	 st;
		FILE		*fp;

		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
		snprintf(r, sizeof(r), "%s%s%s", rel, *rel ? "/" : "",
			 e->d_name);
		if (lstat(p, &st))
			continue;
		fp = open_memstream(&buf, &len);
		if (S_ISLNK(st.st_mode)) {
			char	t[1024];
			ssize_t	n = readlink(p, t, sizeof(t) - 1);

			t[n < 0 ? 0 : n] = '\0';
			fprintf(fp, "%s -> %s", r, t);
		} else if (S_ISDIR(st.st_mode)) {
			fprintf(fp, "%s/", r);
		} else {
			fprintf(fp, "%s = ", r);
			put_value(fp, p);
		}
		fclose(fp);
		if (l->n == l->max) {
			l->max = l->max ? 2 * l->max : 256;
			l->v = realloc(l->v, l->max * sizeof(*l->v));
			TEST_ASSERT(l->v != NULL);
		}
		l->v[l->n++] = buf;
		if (S_ISDIR(st.st_mode))
			walk(l, p, r);
	}
	closedir(d);
}

static int cmp_line(const void *a, const void *b)
{
	return strcmp(*(char * const *)a, *(char * const *)b);
}

/* The configfs tree, one line per entry, sorted by path */
static void put_tree(void)
{
	struct lines	l = { 0, 0, NULL };
	int		i;

	walk(&l, cfs_root, "");
	qsort(l.v, l.n, sizeof(*l.v), cmp_line);
	fputs("-- tree\n", out);
	for (i = 0; i < l.n; i++) {
		fprintf(out, "%s\n", l.v[i]);
		free(l.v[i]);
	}
	free(l.v);
}

/* A file under root, if present, then removed (nft.log) or kept */
static void put_text(const char *title, const char *name, int consume)
{
	char	 p[512], buf[4096];
	FILE	*fp;
	size_t	 n;

	snprintf(p, sizeof(p), "%s/%s", root, name);
	fp = fopen(p, "r");
	if (!fp)
		return;
	fprintf(out, "-- %s\n", title);
	while ((n = fread(buf, 1, sizeof(buf), fp)))
		fwrite(buf, 1, n, out);
	fclose(fp);
	if (consume)
		unlink(p);
}

static void step_begin(const char *what)
{
	fprintf(out, "== %s\n", what);
}

/* Parse and plan; records the warnings, or the error */
static int plan(const char *text, const char *devconf)
{
	FILE	*fp = fmemopen((void *)text, strlen(text), "r");
	int	 r;

	r = fab_conf_parse(fp, &conf, err, sizeof(err));
	fclose(fp);
	if (!r) {
		fp = fmemopen((void *)devconf, strlen(devconf), "r");
		r = fab_topology_parse(fp, &topo, err, sizeof(err));
		fclose(fp);
	}
	if (!r)
		r = fab_plan(&conf, &topo, err, sizeof(err));
	if (r) {
		fprintf(out, "plan rc %d: %s\n", r, err);
		return r;
	}
	fputs("-- warnings\n", out);
	fab_conf_warn(&conf, out, "fabrics.conf");
	return 0;
}

/* Run apply or remove with the configfs change log on, then record */
static void run(const char *what, const char *text, const char *devconf,
		int remove)
{
	char	*ops = NULL, p[512];
	size_t	 len = 0;
	int	 r, saved, fd;

	step_begin(what);
	TEST_ASSERT_(plan(text, devconf) == 0, "%s: %s", what, err);
	err[0] = '\0';
	snprintf(p, sizeof(p), "%s/stderr", root);
	fflush(stderr);
	saved = dup(2);
	fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	TEST_ASSERT(saved >= 0 && fd >= 0);
	dup2(fd, 2);
	close(fd);
	cfs_fake_log = open_memstream(&ops, &len);
	r = remove ? fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) :
		     fab_apply(&fabric_iscsi, &conf, err, sizeof(err));
	fclose(cfs_fake_log);
	cfs_fake_log = NULL;
	fflush(stderr);
	dup2(saved, 2);
	close(saved);
	fprintf(out, "rc %d\n", r);
	if (r)
		fprintf(out, "err %s\n", err);
	fprintf(out, "-- ops\n%s", ops);
	free(ops);
	put_tree();
	put_text("state", "state", 0);
	put_text("nft", "nft.log", 1);
	put_text("stderr", "stderr", 1);
}

static void apply(const char *what, const char *text, const char *devconf)
{
	run(what, text, devconf, 0);
}

static void remove_(const char *what, const char *text)
{
	run(what, text, DEVICE_CONF, 1);
}

static void status(const char *what)
{
	step_begin(what);
	fputs("-- status\n", out);
	fab_status(out, &fabric_iscsi, &conf);
}

static void fixture_begin(void)
{
	fake_setup();
	out = open_memstream(&out_buf, &out_len);
}

/* Replace every occurrence of root with $ROOT */
static char *normalise(const char *s)
{
	size_t	 rl = strlen(root), n = 0;
	char	*buf = NULL;
	FILE	*fp = open_memstream(&buf, &n);
	const char *m;

	while ((m = strstr(s, root))) {
		fwrite(s, 1, m - s, fp);
		fputs("$ROOT", fp);
		s = m + rl;
	}
	fputs(s, fp);
	fclose(fp);
	return buf;
}

static char *slurp(const char *path)
{
	FILE	*fp = fopen(path, "r");
	char	*buf = NULL;
	size_t	 n = 0;
	FILE	*m;
	char	 chunk[4096];
	size_t	 r;

	if (!fp)
		return NULL;
	m = open_memstream(&buf, &n);
	while ((r = fread(chunk, 1, sizeof(chunk), fp)))
		fwrite(chunk, 1, r, m);
	fclose(m);
	fclose(fp);
	return buf;
}

static void fixture_end(const char *name)
{
	char		 golden[512], actual[512], cmd[1200];
	char		*got, *want;
	struct stat	 st;

	fclose(out);
	got = normalise(out_buf);
	free(out_buf);
	snprintf(golden, sizeof(golden), GOLDEN_DIR "/%s.golden", name);

	if (getenv("MHVTL_GOLDEN_UPDATE")) {
		mkdir("golden", 0755);
		mkdir(GOLDEN_DIR, 0755);
		put_file(golden, got);
	} else if (stat(GOLDEN_DIR, &st)) {
		printf("%s: no " GOLDEN_DIR "/ to compare with; \"make golden\" creates it\n",
		       name);
	} else {
		want = slurp(golden);
		TEST_CHECK_(want != NULL, "%s missing; run \"make golden\"",
			    golden);
		if (want && strcmp(want, got)) {
			snprintf(actual, sizeof(actual), "%s/%s.actual", root,
				 name);
			put_file(actual, got);
			snprintf(cmd, sizeof(cmd), "diff -u %s %s", golden,
				 actual);
			(void)!system(cmd);
			TEST_CHECK_(0, "%s differs; run \"make golden\" if the change is intended",
				    golden);
		}
		free(want);
	}
	free(got);
	fake_teardown();
}

/* LIO's pr/res_pr_registered_i_pts of backstore bs */
static void write_pr(const char *bs, const char *regs)
{
	char p[1024];

	snprintf(p, sizeof(p), "%s/core/user_0/%s/pr", cfs_root, bs);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/core/user_0/%s/pr/res_pr_registered_i_pts",
		 cfs_root, bs);
	put_file(p, regs);
}

/* ---- fixtures ---- */

/* Two targets: create, re-apply unchanged, status, remove */
void test_golden_apply_basic(void)
{
	fixture_begin();
	apply("apply", CONF_TWO, DEVICE_CONF);
	apply("apply again", CONF_TWO, DEVICE_CONF);
	status("status");
	remove_("remove", CONF_TWO);
	fixture_end("apply_basic");
}

/* An initiator, a record and a portal dropped; remove from the state */
void test_golden_apply_reconcile(void)
{
	fixture_begin();
	apply("apply", CONF_TWO, DEVICE_CONF);
	apply("apply with I2, target 30 and the portal changed", CONF_ONE,
	      DEVICE_CONF);
	status("status");
	remove_("remove with an empty configuration", CONF_EMPTY);
	fixture_end("apply_reconcile");
}

/* Drives 11 and 12 swap slots: LUNs relinked, mapped LUNs rebuilt */
void test_golden_apply_lun_move(void)
{
	fixture_begin();
	apply("apply", CONF_TWO, DEVICE_CONF);
	apply("apply with slots swapped", CONF_TWO, DEVICE_CONF_SWAPPED);
	remove_("remove", CONF_TWO);
	fixture_end("apply_lun_move");
}

/* Per-initiator and mutual CHAP */
void test_golden_apply_chap(void)
{
	static const char s[] =
		"iSCSI:\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n"
		"  Initiator CHAP name: pbs1\n"
		"  Initiator CHAP secret: 1111111111111111\n"
		"  Initiator mutual CHAP name: vtl\n"
		"  Initiator mutual CHAP secret: mmmmmmmmmmmmmmmm\n"
		" Initiator name: " I2 "\n"
		"  Initiator CHAP name: pbs2\n"
		"  Initiator CHAP secret: 2222222222222222\n"
		"iSCSI target: 30\n"
		" Initiator name: " I1 "\n"
		" CHAP name: rec\n"
		" CHAP secret: rrrrrrrrrrrrrrrr\n"
		" Mutual CHAP name: vtl30\n"
		" Mutual CHAP secret: tttttttttttttttt\n";

	fixture_begin();
	apply("apply", s, DEVICE_CONF);
	status("status");
	remove_("remove", s);
	fixture_end("apply_chap");
}

/* Demo mode on one target; turning it off is refused */
void test_golden_apply_demo(void)
{
	static const char demo[] =
		"iSCSI:\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Demo mode: yes\n"
		" CHAP name: pbs\n"
		" CHAP secret: abcdefghijklmnop\n"
		"iSCSI target: 30\n"
		" Demo mode: no\n"
		" Initiator name: " I1 "\n";
	static const char off[] =
		"iSCSI:\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n"
		"iSCSI target: 30\n"
		" Initiator name: " I1 "\n";

	fixture_begin();
	apply("apply", demo, DEVICE_CONF);
	status("status");
	apply("apply with demo mode off (refused)", off, DEVICE_CONF);
	remove_("remove", demo);
	fixture_end("apply_demo");
}

/* Allowed network: nft table loaded, portal moved, table deleted */
void test_golden_apply_allowed_network(void)
{
	static const char net[] =
		"iSCSI:\n"
		" Portal: 192.0.2.10:3260\n"
		" Allowed network: 192.0.2.0/24\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n";
	static const char moved[] =
		"iSCSI:\n"
		" Portal: 192.0.2.10:3261\n"
		" Allowed network: 198.51.100.0/24\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n";

	fixture_begin();
	apply("apply", net, DEVICE_CONF);
	status("status");
	apply("apply with the portal moved", moved, DEVICE_CONF);
	remove_("remove", moved);
	fixture_end("apply_allowed_network");
}

/* Failure: a backstore is not enabled, nothing is created */
void test_golden_fail_missing_backstore(void)
{
	char p[1024];

	fixture_begin();
	snprintf(p, sizeof(p), "%s/core/user_0/tape31/enable", cfs_root);
	unlink(p);
	apply("apply without tape31", CONF_TWO, DEVICE_CONF);
	fixture_end("fail_missing_backstore");
}

/* Failure: a TPG attribute cannot be written; apply stops, remove cleans */
void test_golden_fail_unwritable_attribute(void)
{
	char p[1024];

	fixture_begin();
	snprintf(p, sizeof(p), "mkdir -p %s/iscsi/" W10 "/tpgt_1/param/MaxBurstLength",
		 cfs_root);
	TEST_ASSERT(system(p) == 0);
	apply("apply with param/MaxBurstLength unwritable", CONF_TWO,
	      DEVICE_CONF);
	remove_("remove", CONF_TWO);
	fixture_end("fail_unwritable_attribute");
}

/* Failure: a slot swap would drop a PR registration (exit 3 in the tool) */
void test_golden_fail_pr_guard(void)
{
	fixture_begin();
	apply("apply", CONF_TWO, DEVICE_CONF);
	write_pr("tape11", "SPC-3 PR Registrations:\n"
		 "iSCSI Node: " I1 ",i,0x00023d000001 Key: 0x0000000000000001 PRgen: 0x00000001\n");
	write_pr("tape12", "SPC-3 PR Registrations:\nNone\n");
	apply("apply with slots swapped (refused)", CONF_TWO,
	      DEVICE_CONF_SWAPPED);
	fab_force = 1;
	apply("apply -f with slots swapped", CONF_TWO, DEVICE_CONF_SWAPPED);
	fab_force = 0;
	remove_("remove", CONF_TWO);
	fixture_end("fail_pr_guard");
}

TEST_LIST = {
	{ "golden_apply_basic", test_golden_apply_basic },
	{ "golden_apply_reconcile", test_golden_apply_reconcile },
	{ "golden_apply_lun_move", test_golden_apply_lun_move },
	{ "golden_apply_chap", test_golden_apply_chap },
	{ "golden_apply_demo", test_golden_apply_demo },
	{ "golden_apply_allowed_network", test_golden_apply_allowed_network },
	{ "golden_fail_missing_backstore", test_golden_fail_missing_backstore },
	{ "golden_fail_unwritable_attribute", test_golden_fail_unwritable_attribute },
	{ "golden_fail_pr_guard", test_golden_fail_pr_guard },
	{ NULL, NULL }
};
