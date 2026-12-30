/*
 * LIO configfs engine for mhvtl-fabrics: apply, remove and status, shared by
 * every fabric. See include/fabrics.h and docs on the configfs layout in the
 * kernel's drivers/target/target_core_fabric_configfs.c.
 *
 * For each target this builds:
 *
 *   <fabric>/<wwn>/tpgt_1/
 *     lun/lun_<N>/<backstore>        -> core/user_0/<backstore>
 *     acls/<initiator>/lun_<N>/lun   -> tpgt_1/lun/lun_<N>
 *     np/<portal>                       (iSCSI)
 *     enable = 1                        (last)
 *
 * An explicit node ACL gets no mapped LUNs from the kernel (only dynamic,
 * demo mode ACLs do, in core_tpg_check_initiator_node_acl()), so they are
 * created here.
 *
 * apply is idempotent: it creates what is missing and removes LUNs, ACLs and
 * portals the configuration no longer lists, so a running session to an
 * unchanged LUN is not dropped. Targets are tracked in a state file, so a
 * target whose record was deleted from fabrics.conf is still removed.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "fabrics.h"

char cfs_root[512] = "/sys/kernel/config/target";
int cfs_fake;
FILE *cfs_fake_log;
int fab_wait_seconds = -1;
int fab_force;
char fab_state_path[512] = "/run/mhvtl/fabrics.state";

#define TPG	"tpgt_1"
#define PATHLEN	1024

static void set_err(char *errbuf, size_t errlen, const char *fmt, ...)
{
	va_list ap;

	if (!errbuf || !errlen)
		return;
	va_start(ap, fmt);
	vsnprintf(errbuf, errlen, fmt, ap);
	va_end(ap);
}

/* snprintf into a path buffer; a truncated path is never used */
static int mkpath(char *buf, const char *fmt, ...)
{
	va_list	ap;
	int	n;

	va_start(ap, fmt);
	n = vsnprintf(buf, PATHLEN, fmt, ap);
	va_end(ap);
	if (n < 0 || n >= PATHLEN) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

/* ---- configfs primitives ---- */

/* p relative to cfs_root, when it is under it */
static const char *fake_rel(const char *p)
{
	size_t n = strlen(cfs_root);

	return !strncmp(p, cfs_root, n) && p[n] == '/' ? p + n + 1 : p;
}

/* With cfs_fake, append one configfs change to cfs_fake_log, in order */
static void fake_log(const char *op, const char *path, const char *arg)
{
	if (!cfs_fake_log)
		return;
	fprintf(cfs_fake_log, "%s %s%s%s\n", op, fake_rel(path),
		arg ? " " : "", arg ? fake_rel(arg) : "");
}

/*
 * configfs creates a group's default subdirectories itself; a plain test
 * directory does not, so there the parents of path are created as needed.
 */
static int fake_parents(const char *path)
{
	char	tmp[PATHLEN], *p;

	snprintf(tmp, sizeof(tmp), "%s", path);
	for (p = tmp + strlen(cfs_root) + 1; (p = strchr(p, '/')); p++) {
		*p = '\0';
		if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
			return -1;
		*p = '/';
	}
	return 0;
}

static int cfs_write(const char *path, const char *val)
{
	int	fd, e;
	ssize_t	r;

	/* attrib/, param/ and auth/ are default groups in configfs */
	if (cfs_fake) {
		if (fake_parents(path))
			return -1;
		fake_log("write", path, val);
	}
	fd = open(path, cfs_fake ? O_WRONLY | O_CREAT | O_TRUNC : O_WRONLY, 0644);
	if (fd < 0)
		return -1;
	r = write(fd, val, strlen(val));
	e = errno;
	close(fd);
	if (r < 0) {
		errno = e;
		return -1;
	}
	return 0;
}

static int cfs_read(const char *path, char *buf, size_t len)
{
	int	fd;
	ssize_t	r;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	r = read(fd, buf, len - 1);
	close(fd);
	if (r < 0)
		return -1;
	buf[r] = '\0';
	while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == ' '))
		buf[--r] = '\0';
	return 0;
}

static int is_dir(const char *path)
{
	struct stat st;

	return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Fails with EEXIST when path is there: success means this call made it */
static int cfs_mkdir_new(const char *path)
{
	if (cfs_fake) {
		if (fake_parents(path))
			return -1;
		if (!is_dir(path))
			fake_log("mkdir", path, NULL);
	}
	return mkdir(path, 0755);
}

static int cfs_mkdir(const char *path)
{
	return cfs_mkdir_new(path) && errno != EEXIST ? -1 : 0;
}

/*
 * Remove a configfs group. configfs drops attribute files and default groups
 * by itself and refuses while a symlink is still inside; the fake tree does
 * the same, so tests catch teardown done in the wrong order.
 */
static int fake_clear(const char *path)
{
	DIR		*d = opendir(path);
	struct dirent	*e;
	int		 ret = 0;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		char		p[PATHLEN];
		struct stat	st;

		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		if (mkpath(p, "%s/%s", path, e->d_name) || lstat(p, &st)) {
			ret = -1;
			continue;
		}
		if (S_ISLNK(st.st_mode)) {
			errno = EBUSY;
			ret = -1;
		} else if (S_ISDIR(st.st_mode)) {
			if (fake_clear(p) || rmdir(p))
				ret = -1;
		} else {
			unlink(p);
		}
	}
	closedir(d);
	return ret;
}

static int cfs_rmdir(const char *path)
{
	if (!is_dir(path))
		return 0;
	if (cfs_fake) {
		fake_log("rmdir", path, NULL);
		if (fake_clear(path))
			return -1;
	}
	return rmdir(path) < 0 && errno != ENOENT ? -1 : 0;
}

/* Remove every symlink directly inside dir */
static void unlink_links(const char *dir)
{
	DIR		*d = opendir(dir);
	struct dirent	*e;

	if (!d)
		return;
	while ((e = readdir(d))) {
		char		p[PATHLEN];
		struct stat	st;

		if (!mkpath(p, "%s/%s", dir, e->d_name) && !lstat(p, &st) &&
		    S_ISLNK(st.st_mode)) {
			if (cfs_fake)
				fake_log("unlink", p, NULL);
			unlink(p);
		}
	}
	closedir(d);
}

/*
 * Point dir/name at target, replacing any other link in dir. Returns 0 when
 * the link was already right.
 */
static int ensure_link(const char *dir, const char *name, const char *target,
		       const char *want_base)
{
	DIR		*d;
	struct dirent	*e;
	char		 p[PATHLEN], l[PATHLEN];
	int		 ok = 0;

	d = opendir(dir);
	if (!d)
		return -1;
	while ((e = readdir(d))) {
		struct stat	st;
		ssize_t		n;
		const char	*base;

		if (mkpath(p, "%s/%s", dir, e->d_name) || lstat(p, &st) ||
		    !S_ISLNK(st.st_mode))
			continue;
		n = readlink(p, l, sizeof(l) - 1);
		if (n < 0)
			continue;
		l[n] = '\0';
		base = strrchr(l, '/');
		base = base ? base + 1 : l;
		if (!ok && !strcmp(base, want_base)) {
			ok = 1;
		} else {
			if (cfs_fake)
				fake_log("unlink", p, NULL);
			unlink(p);
		}
	}
	closedir(d);
	if (ok)
		return 0;
	if (mkpath(p, "%s/%s", dir, name))
		return -1;
	if (cfs_fake)
		fake_log("symlink", p, target);
	return symlink(target, p);
}

/* Whether dir holds a symlink whose target's last component is not want_base */
static int links_elsewhere(const char *dir, const char *want_base)
{
	DIR		*d = opendir(dir);
	struct dirent	*e;
	int		 other = 0;

	if (!d)
		return 0;
	while ((e = readdir(d))) {
		char		 p[PATHLEN], l[PATHLEN];
		const char	*base;
		ssize_t		 n;

		if (mkpath(p, "%s/%s", dir, e->d_name))
			continue;
		n = readlink(p, l, sizeof(l) - 1);
		if (n < 0)
			continue;
		l[n] = '\0';
		base = strrchr(l, '/');
		base = base ? base + 1 : l;
		if (strcmp(base, want_base))
			other = 1;
	}
	closedir(d);
	return other;
}

static int parse_lun_dir(const char *name, unsigned *lun)
{
	char *end;
	unsigned long n;

	if (strncmp(name, "lun_", 4) || !name[4])
		return -1;
	n = strtoul(name + 4, &end, 10);
	if (*end || n > UINT_MAX)
		return -1;
	*lun = (unsigned)n;
	return 0;
}

static int target_has_lun(const struct fab_target *t, unsigned lun)
{
	int i;

	for (i = 0; i < t->n_luns; i++)
		if (t->luns[i].lun == lun)
			return 1;
	return 0;
}

/* Remove the lun_<N> groups in dir (a TPG lun/ or an ACL) the target lacks */
static void prune_luns(const char *dir, const struct fab_target *t)
{
	DIR		*d = opendir(dir);
	struct dirent	*e;
	unsigned	 lun;

	if (!d)
		return;
	while ((e = readdir(d))) {
		char p[PATHLEN];

		if (parse_lun_dir(e->d_name, &lun) ||
		    (t && target_has_lun(t, lun)))
			continue;
		if (mkpath(p, "%s/%s", dir, e->d_name))
			continue;
		unlink_links(p);
		cfs_rmdir(p);
	}
	closedir(d);
}

static void remove_acl(const char *acl)
{
	prune_luns(acl, NULL);
	cfs_rmdir(acl);
}

/* ---- backstores ---- */

static int backstore_ready(const char *bs)
{
	char p[PATHLEN], v[16];

	if (mkpath(p, "%s/core/user_0/%s/enable", cfs_root, bs) ||
	    cfs_read(p, v, sizeof(v)))
		return 0;
	return !strcmp(v, "1");
}

static time_t now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

/*
 * The handler creates a backstore when its daemon registers, about 2 s per
 * device on the phase 1 VMs. Wait for all of them so a target never goes live
 * with drives missing; by default 3 s per LUN, at least 60 s.
 */
static int wait_backstores(const struct fab_conf *conf, char *errbuf,
			   size_t errlen)
{
	time_t	deadline;
	int	i, j, wait = fab_wait_seconds, n = 0;

	if (wait < 0) {
		for (i = 0; i < conf->n_targets; i++)
			n += conf->targets[i].n_luns;
		wait = 3 * n > 60 ? 3 * n : 60;
	}
	deadline = now() + wait;

	for (;;) {
		const char *missing = NULL;

		for (i = 0; i < conf->n_targets && !missing; i++)
			for (j = 0; j < conf->targets[i].n_luns; j++)
				if (!backstore_ready(conf->targets[i].luns[j].backstore)) {
					missing = conf->targets[i].luns[j].backstore;
					break;
				}
		if (!missing)
			return 0;
		if (now() >= deadline) {
			set_err(errbuf, errlen,
				"backstore core/user_0/%s is not enabled after %d s; is mhvtl_tcmu_handler running and the device's daemon started?",
				missing, wait);
			return -1;
		}
		usleep(500000);
	}
}

/* ---- state file ---- */

/* "<fabric> <wwn>": a fabric name, a blank and a name */
#define STATE_LINE	(32 + FAB_NAME_MAX)
#define STATE_MAX	(FAB_MAX_TARGETS * 2)

struct owned {
	int	n;
	char	wwn[STATE_MAX][FAB_NAME_MAX];
	int	fw;	/* this tool loaded the nftables table */
	/* Lines of other fabrics, written back verbatim and in order */
	int	n_other;
	char	other[STATE_MAX][STATE_LINE];
};

static int conf_has_wwn(const struct fab_conf *conf, const char *wwn)
{
	int i;

	for (i = 0; i < conf->n_targets; i++)
		if (!strcmp(conf->targets[i].wwn, wwn))
			return 1;
	return 0;
}

/* The state and lock files live in /run/mhvtl; never follow a symlink there */
static FILE *open_nofollow(const char *path, int flags, const char *mode)
{
	int	 fd = open(path, flags | O_NOFOLLOW | O_CLOEXEC, 0600);
	FILE	*fp;

	if (fd < 0)
		return NULL;
	fp = fdopen(fd, mode);
	if (!fp)
		close(fd);
	return fp;
}

static int is_owned(const struct owned *o, const char *wwn)
{
	int i;

	for (i = 0; i < o->n; i++)
		if (!strcmp(o->wwn[i], wwn))
			return 1;
	return 0;
}

/*
 * The targets of ops this tool owns. Lines of other fabrics are kept as
 * they are, so applying or removing one fabric never forgets another's
 * targets. The nftables table filters iSCSI portals, so its line belongs
 * to iSCSI. No file is an empty state; -1 with errno set when there is one
 * that can't be read to its end or has more targets of ops, or lines of
 * other fabrics, than fit: rewriting it would lose them.
 */
static int state_read(const struct fabric_ops *ops, struct owned *o)
{
	FILE	*fp = open_nofollow(fab_state_path, O_RDONLY, "r");
	char	*line = NULL, fabric[32], wwn[FAB_NAME_MAX];
	size_t	 size = 0;
	ssize_t	 len;
	int	 e = 0;

	o->n = o->fw = o->n_other = 0;
	if (!fp)
		return errno == ENOENT ? 0 : -1;
	while ((len = getline(&line, &size, fp)) >= 0) {
		if (len && line[len - 1] == '\n')
			line[--len] = '\0';
		/* Longer than "<fabric> <name>" can be: no fabric's line */
		if (len >= STATE_LINE ||
		    sscanf(line, "%31s %223s", fabric, wwn) != 2)
			continue;
		if (!strcmp(fabric, ops->name)) {
			if (!ops->valid_wwn(wwn) || is_owned(o, wwn))
				continue;
			if (o->n < STATE_MAX)
				strcpy(o->wwn[o->n++], wwn);
			else
				e = EOVERFLOW;
		} else if (ops == &fabric_iscsi && !strcmp(fabric, "nft") &&
			   !strcmp(wwn, FAB_NFT_TABLE)) {
			o->fw = 1;
		} else if (o->n_other < STATE_MAX) {
			snprintf(o->other[o->n_other++], STATE_LINE, "%s", line);
		} else {
			e = EOVERFLOW;
		}
	}
	if (!e && !feof(fp))
		e = errno ? errno : EIO;
	free(line);
	fclose(fp);
	errno = e;
	return e ? -1 : 0;
}

static int target_exists(const struct fabric_ops *ops, const char *wwn)
{
	char p[PATHLEN];

	return !mkpath(p, "%s/%s/%s", cfs_root, ops->name, wwn) && is_dir(p);
}

/*
 * Record the configured targets this tool owns (all of them when
 * ops->own_existing), plus any owned target that is still in configfs
 * although it should be gone, so a later remove retries it, whether the
 * nftables table may be loaded, and the other fabrics' lines. conf may be
 * NULL: no target configured. Fails rather than write more targets than
 * state_read() takes.
 */
static int state_write(const struct fabric_ops *ops, const struct fab_conf *conf,
		       const struct owned *old, int fw)
{
	char	 tmp[PATHLEN];
	FILE	*fp;
	int	 i, n = 0;

	if (mkpath(tmp, "%s.tmp", fab_state_path))
		return -1;
	unlink(tmp);
	fp = open_nofollow(tmp, O_WRONLY | O_CREAT | O_EXCL, "w");
	if (!fp)
		return -1;
	/* First, so state_read() sees it whatever the number of targets */
	if (fw)
		fprintf(fp, "nft %s\n", FAB_NFT_TABLE);
	for (i = 0; old && i < old->n_other; i++)
		fprintf(fp, "%s\n", old->other[i]);
	for (i = 0; conf && i < conf->n_targets; i++)
		if (ops->own_existing ||
		    (old && is_owned(old, conf->targets[i].wwn))) {
			fprintf(fp, "%s %s\n", ops->name, conf->targets[i].wwn);
			n++;
		}
	for (i = 0; old && i < old->n; i++)
		if ((!conf || !conf_has_wwn(conf, old->wwn[i])) &&
		    target_exists(ops, old->wwn[i])) {
			fprintf(fp, "%s %s\n", ops->name, old->wwn[i]);
			n++;
		}
	if (fclose(fp))
		return -1;
	if (n > STATE_MAX) {
		unlink(tmp);
		errno = EOVERFLOW;
		return -1;
	}
	return rename(tmp, fab_state_path);
}

/* ---- remove ---- */

static void remove_target(const struct fabric_ops *ops, const char *wwn)
{
	char		 tgt[PATHLEN], tpg[PATHLEN], p[PATHLEN];
	DIR		*d;
	struct dirent	*e;

	if (mkpath(tgt, "%s/%s/%s", cfs_root, ops->name, wwn) ||
	    mkpath(tpg, "%s/" TPG, tgt) || !is_dir(tgt))
		return;

	/* Disable first so initiators see the target go away, not I/O errors */
	if (!mkpath(p, "%s/enable", tpg) && is_dir(tpg))
		cfs_write(p, "0");

	if (!mkpath(p, "%s/acls", tpg) && (d = opendir(p))) {
		while ((e = readdir(d))) {
			char acl[PATHLEN];

			if (e->d_name[0] == '.' ||
			    mkpath(acl, "%s/acls/%s", tpg, e->d_name) ||
			    !is_dir(acl))
				continue;
			remove_acl(acl);
		}
		closedir(d);
	}
	if (!mkpath(p, "%s/lun", tpg))
		prune_luns(p, NULL);
	if (!mkpath(p, "%s/np", tpg) && (d = opendir(p))) {
		while ((e = readdir(d))) {
			char np[PATHLEN];

			if (e->d_name[0] == '.' ||
			    mkpath(np, "%s/np/%s", tpg, e->d_name))
				continue;
			cfs_rmdir(np);
		}
		closedir(d);
	}
	cfs_rmdir(tpg);
	cfs_rmdir(tgt);
}

int fab_remove(const struct fabric_ops *ops, const struct fab_conf *conf,
	       char *errbuf, size_t errlen)
{
	struct owned	o;
	int		i, ret = 0;

	if (state_read(ops, &o)) {
		set_err(errbuf, errlen, "cannot read %s: %s", fab_state_path,
			strerror(errno));
		return -1;
	}
	for (i = 0; i < o.n; i++)
		remove_target(ops, o.wwn[i]);
	/* A configured target not in the state is this tool's only when
	 * the fabric's names are (ops->own_existing) */
	for (i = 0; ops->own_existing && i < conf->n_targets; i++)
		remove_target(ops, conf->targets[i].wwn);

	for (i = 0; i < o.n; i++)
		if (target_exists(ops, o.wwn[i]))
			ret = -1;
	for (i = 0; ops->own_existing && i < conf->n_targets; i++)
		if (target_exists(ops, conf->targets[i].wwn))
			ret = -1;
	/* A target left behind keeps its line and the nftables table */
	if (ret) {
		set_err(errbuf, errlen, "targets left behind");
		return -1;
	}
	if (o.fw && fab_firewall_remove(errbuf, errlen))
		return -1;
	/* Every owned target is gone: keep only other fabrics' lines */
	if (o.n_other) {
		if (state_write(ops, NULL, &o, 0)) {
			set_err(errbuf, errlen, "cannot write %s: %s",
				fab_state_path, strerror(errno));
			return -1;
		}
		return 0;
	}
	unlink(fab_state_path);
	return 0;
}

/* ---- persistent reservations ---- */

/*
 * A problem check_pr() found: with fab_force a warning, else added to
 * errbuf ("; "-separated) and *bad set
 */
static void pr_fail(char *errbuf, size_t errlen, int *bad, const char *fmt, ...)
{
	va_list	ap;
	size_t	n = strlen(errbuf);

	va_start(ap, fmt);
	if (fab_force) {
		fputs("warning: ", stderr);
		vfprintf(stderr, fmt, ap);
		fputc('\n', stderr);
	} else {
		if (n && n + 2 < errlen) {
			strcpy(errbuf + n, "; ");
			n += 2;
		}
		if (n + 1 < errlen)
			vsnprintf(errbuf + n, errlen - n, fmt, ap);
		*bad = 1;
	}
	va_end(ap);
}

/*
 * The backstore the TPG LUN group lundir links to: its configfs path and
 * name. 0 when found, 1 when lundir links nowhere, -1 with errno.
 */
static int lun_backstore(const char *lundir, char *path, char *name,
			 size_t namelen)
{
	DIR		*d = opendir(lundir);
	struct dirent	*e;
	int		 r = 1, err = 0;

	if (!d)
		return -1;
	while (r == 1 && (errno = 0, (e = readdir(d)))) {
		char	 p[PATHLEN], l[PATHLEN];
		char	*base;
		ssize_t	 n;

		if (mkpath(p, "%s/%s", lundir, e->d_name)) {
			err = errno;
			continue;
		}
		n = readlink(p, l, sizeof(l) - 1);
		if (n < 0) {
			if (errno != EINVAL)	/* EINVAL: not a link */
				err = errno;
			continue;
		}
		l[n] = '\0';
		/* configfs links are relative to the group holding them */
		if (l[0] == '/' ? mkpath(path, "%s", l) :
				  mkpath(path, "%s/%s", lundir, l)) {
			err = errno;
			continue;
		}
		base = strrchr(l, '/');
		snprintf(name, namelen, "%s", base ? base + 1 : l);
		r = 0;
	}
	if (r == 1 && errno)	/* readdir() failed */
		err = errno;
	closedir(d);
	if (r && err) {
		errno = err;
		return -1;
	}
	return r;
}

static int has_initiator(const struct fab_target *t, const char *iqn)
{
	int i;

	for (i = 0; i < t->n_initiators; i++)
		if (!strcmp(t->initiators[i], iqn))
			return 1;
	return 0;
}

/*
 * Check TPG LUN <lun> of tpg (target wwn), which apply removes or relinks.
 * Removing a mapped LUN, directly or by unlinking the TPG LUN, frees every
 * registration of that node ACL on the device, and the reservation if it
 * holds one:
 * https://github.com/torvalds/linux/blob/v6.12/drivers/target/target_core_device.c#L448
 * https://github.com/torvalds/linux/blob/v6.12/drivers/target/target_core_pr.c#L1343-L1380
 * They can't be written back while the backstore is exported
 * (https://github.com/torvalds/linux/blob/v6.12/drivers/target/target_core_configfs.c#L2080-L2083),
 * and after a LUN change a handler restart doesn't restore them either: the
 * APTPL records name the old mapped and TPG LUNs, which must both match
 * (https://github.com/torvalds/linux/blob/v6.12/drivers/target/target_core_pr.c#L950-L954).
 *
 * Counted: lines of this fabric naming an initiator whose ACL maps the LUN
 * and that keep, the same target ID in the new configuration, still lists.
 * Assumes ACL lun_<N> maps TPG lun_<N>, as in every target apply builds.
 * Linux v6.12 prints one line per registration, up to 383 characters,
 * "<fabric> Node: <initiator>[,i,0x<ISID>] Key: ...", and silently stops
 * when the page (4096 bytes) is full:
 * https://github.com/torvalds/linux/blob/v6.12/drivers/target/target_core_configfs.c#L1935-L1974
 */
static void check_lun(const struct fabric_ops *ops, const char *wwn,
		      const char *tpg, unsigned lun,
		      const struct fab_target *keep, char *errbuf,
		      size_t errlen, int *bad)
{
	char		 p[PATHLEN], path[PATHLEN], bs[PATHLEN], buf[4096];
	char		 regs[4096] = "", *line, *save;
	size_t		 flen = strlen(ops->name);
	struct stat	 st;
	int		 r;

	if (mkpath(p, "%s/lun/lun_%u", tpg, lun) ||
	    (r = lun_backstore(p, path, bs, sizeof(bs))) < 0) {
		pr_fail(errbuf, errlen, bad,
			"%s LUN %u: cannot find its backstore: %s", wwn, lun,
			strerror(errno));
		return;
	}
	if (r)
		return;
	if (mkpath(p, "%s/pr/res_pr_registered_i_pts", path) ||
	    cfs_read(p, buf, sizeof(buf))) {
		/* ENOENT: a kernel without the file */
		if (errno != ENOENT)
			pr_fail(errbuf, errlen, bad,
				"%s LUN %u: cannot read the persistent reservation registrations of backstore %s: %s",
				wwn, lun, bs, strerror(errno));
		return;
	}
	if (strlen(buf) + 384 >= 4096) {
		pr_fail(errbuf, errlen, bad,
			"%s LUN %u: the persistent reservation registrations of backstore %s may be incomplete (the kernel lists at most a page)",
			wwn, lun, bs);
		return;
	}

	for (line = strtok_r(buf, "\n", &save); line;
	     line = strtok_r(NULL, "\n", &save)) {
		char	 iqn[FAB_NAME_MAX];
		char	*node = strstr(line, " Node: ");
		size_t	 n;

		if (!node || (size_t)(node - line) != flen ||
		    strncasecmp(line, ops->name, flen))
			continue;
		node += strlen(" Node: ");
		n = strcspn(node, ", ");
		if (!n || n >= sizeof(iqn))
			continue;
		memcpy(iqn, node, n);
		iqn[n] = '\0';
		if (!has_initiator(keep, iqn))
			continue;
		if (mkpath(p, "%s/acls/%s/lun_%u", tpg, iqn, lun) ||
		    lstat(p, &st)) {
			if (errno != ENOENT)	/* ENOENT: not mapped */
				pr_fail(errbuf, errlen, bad,
					"%s LUN %u: cannot check the ACL of %s: %s",
					wwn, lun, iqn, strerror(errno));
			continue;
		}
		if (S_ISDIR(st.st_mode) &&
		    strlen(regs) + strlen(line) + 2 < sizeof(regs)) {
			strcat(regs, " ");
			strcat(regs, line);
		}
	}
	if (regs[0])
		pr_fail(errbuf, errlen, bad, fab_force ?
			"%s LUN %u: dropping these persistent reservation registrations on backstore %s:%s" :
			"%s LUN %u would drop the persistent reservation registrations on backstore %s of:%s",
			wwn, lun, bs, regs);
}

/*
 * Check every lun_<N> of the TPG of wwn that apply removes or relinks.
 * planned: the target's new configuration (NULL: the target goes); keep: the
 * configured target with the same ID (NULL: none, nothing to protect).
 */
static void check_tpg(const struct fabric_ops *ops, const char *wwn,
		      const struct fab_target *planned,
		      const struct fab_target *keep, char *errbuf,
		      size_t errlen, int *bad)
{
	char		 tpg[PATHLEN], p[PATHLEN];
	DIR		*d;
	struct dirent	*e;
	unsigned	 lun;

	if (mkpath(tpg, "%s/%s/%s/" TPG, cfs_root, ops->name, wwn) ||
	    mkpath(p, "%s/lun", tpg) || !(d = opendir(p))) {
		/* ENOENT: no such target yet */
		if (errno != ENOENT)
			pr_fail(errbuf, errlen, bad, "%s: cannot list LUNs: %s",
				wwn, strerror(errno));
		return;
	}
	while (keep && (errno = 0, (e = readdir(d)))) {
		char	bs[PATHLEN], ld[PATHLEN], path[PATHLEN];
		int	i, moves = 1;

		if (parse_lun_dir(e->d_name, &lun))
			continue;
		for (i = 0; planned && i < planned->n_luns; i++)
			if (planned->luns[i].lun == lun &&
			    !mkpath(ld, "%s/%s", p, e->d_name) &&
			    !lun_backstore(ld, path, bs, sizeof(bs)) &&
			    !strcmp(bs, planned->luns[i].backstore))
				moves = 0;
		if (moves)
			check_lun(ops, wwn, tpg, lun, keep, errbuf, errlen, bad);
	}
	if (keep && errno)	/* readdir() failed */
		pr_fail(errbuf, errlen, bad, "%s: cannot list LUNs: %s", wwn,
			strerror(errno));
	closedir(d);
}

/*
 * The configured target that maps a backstore the TPG tpg links to, so a
 * renamed target keeps its ID. *err: errno when a LUN can't be read.
 */
static const struct fab_target *match_target(const struct fab_conf *conf,
					     const char *tpg, int *err)
{
	char		 p[PATHLEN];
	DIR		*d;
	struct dirent	*e;
	const struct fab_target *t = NULL;

	*err = 0;
	if (mkpath(p, "%s/lun", tpg) || !(d = opendir(p))) {
		if (errno != ENOENT)
			*err = errno;
		return NULL;
	}
	while (!t && (errno = 0, (e = readdir(d)))) {
		char	ld[PATHLEN], path[PATHLEN], bs[PATHLEN] = "";
		int	i, j, r;

		if (e->d_name[0] == '.')
			continue;
		if (mkpath(ld, "%s/%s", p, e->d_name) ||
		    (r = lun_backstore(ld, path, bs, sizeof(bs))) < 0) {
			*err = errno;
			continue;
		}
		if (r)		/* links nowhere */
			continue;
		for (i = 0; !t && i < conf->n_targets; i++)
			for (j = 0; j < conf->targets[i].n_luns; j++)
				if (!strcmp(conf->targets[i].luns[j].backstore, bs))
					t = &conf->targets[i];
	}
	if (!t && errno)	/* readdir() failed */
		*err = errno;
	closedir(d);
	return t;
}

/*
 * Before changing anything: refuse when a LUN apply removes or relinks
 * would drop registrations of an initiator the configuration still lists
 * for that target ID, or when that can't be ruled out, unless fab_force.
 * Initiators and target records deleted from the configuration lose theirs
 * without a check. Nothing locks out a PERSISTENT RESERVE OUT while apply
 * runs, so one made after this check can still be lost.
 */
static int check_pr(const struct fabric_ops *ops, const struct fab_conf *conf,
		    const struct owned *o, char *errbuf, size_t errlen)
{
	const struct fab_target *keep = NULL;
	char			 tpg[PATHLEN];
	int			 i, err, bad = 0;

	errbuf[0] = '\0';
	for (i = 0; i < o->n; i++) {
		if (conf_has_wwn(conf, o->wwn[i]))
			continue;
		if (mkpath(tpg, "%s/%s/%s/" TPG, cfs_root, ops->name, o->wwn[i]))
			err = errno;
		else
			keep = match_target(conf, tpg, &err);
		if (err)
			pr_fail(errbuf, errlen, &bad,
				"%s: cannot tell which target it was: %s",
				o->wwn[i], strerror(err));
		else
			check_tpg(ops, o->wwn[i], NULL, keep, errbuf, errlen,
				  &bad);
	}
	for (i = 0; i < conf->n_targets; i++)
		check_tpg(ops, conf->targets[i].wwn, &conf->targets[i],
			  &conf->targets[i], errbuf, errlen, &bad);
	if (!bad)
		return 0;
	pr_fail(errbuf, errlen, &bad,
		"a handler restart does not bring them back; nothing was changed. Have the initiators release and unregister, or run mhvtl-fabrics -f apply");
	return -1;
}

/* ---- apply ---- */

/*
 * Add the ports of the portals live under the targets this tool manages to
 * ports[0..n), so a reload that moves a portal keeps the old port filtered
 * until apply has removed it. Fails rather than leave a live port out.
 */
static int live_ports(const struct fabric_ops *ops, const struct fab_conf *conf,
		      const struct owned *o, int *ports, int n,
		      char *errbuf, size_t errlen)
{
	int i, k;

	for (i = 0; i < o->n + conf->n_targets; i++) {
		const char	*wwn = i < o->n ? o->wwn[i] :
					   conf->targets[i - o->n].wwn;
		char		 p[PATHLEN];
		DIR		*d;
		struct dirent	*e;

		if (mkpath(p, "%s/%s/%s/" TPG "/np", cfs_root, ops->name, wwn) ||
		    (!(d = opendir(p)) && errno != ENOENT)) {
			set_err(errbuf, errlen, "cannot list the portals of %s: %s",
				wwn, strerror(errno));
			return -1;
		}
		if (!d)
			continue;
		while ((errno = 0, e = readdir(d))) {
			const char	*c = strrchr(e->d_name, ':');
			long		 port;

			if (e->d_name[0] == '.' || !c)
				continue;
			port = strtol(c + 1, NULL, 10);
			for (k = 0; k < n && ports[k] != port; k++)
				;
			if (k < n)
				continue;
			if (n == FAB_MAX_PORTS) {
				closedir(d);
				set_err(errbuf, errlen,
					"more than %d portal ports live", FAB_MAX_PORTS);
				return -1;
			}
			ports[n++] = (int)port;
		}
		if (errno) {
			set_err(errbuf, errlen, "cannot list the portals of %s: %s",
				wwn, strerror(errno));
			closedir(d);
			return -1;
		}
		closedir(d);
	}
	return n;
}

/* Remove mapped LUN <lun> from every ACL of tpg */
static void drop_mapped_lun(const char *tpg, unsigned lun)
{
	char		 p[PATHLEN];
	DIR		*d;
	struct dirent	*e;

	if (mkpath(p, "%s/acls", tpg) || !(d = opendir(p)))
		return;
	while ((e = readdir(d))) {
		char m[PATHLEN];

		if (e->d_name[0] == '.' ||
		    mkpath(m, "%s/acls/%s/lun_%u", tpg, e->d_name, lun) ||
		    !is_dir(m))
			continue;
		unlink_links(m);
		cfs_rmdir(m);
	}
	closedir(d);
}

static int iscsi_apply_demomode(const char *tpg, const struct fab_target *t)
{
	const struct {
		const char *attr, *val;
	} attrs[] = {
		/* "NULL" clears a value in LIO */
		{ "auth/userid", t->auth.name[0] ? t->auth.name : "NULL" },
		{ "auth/password", t->auth.secret[0] ? t->auth.secret : "NULL" },
		{ "auth/userid_mutual",
		  t->auth.mutual_name[0] ? t->auth.mutual_name : "NULL" },
		{ "auth/password_mutual",
		  t->auth.mutual_secret[0] ? t->auth.mutual_secret : "NULL" },
	};
	char	p[PATHLEN];
	size_t	i;

	for (i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++)
		if (mkpath(p, "%s/%s", tpg, attrs[i].attr) ||
		    cfs_write(p, attrs[i].val))
			return -1;
	return 0;
}

static int current_demo_mode(const char *tpg)
{
	char p[PATHLEN], v[16];

	if (mkpath(p, "%s/%s", tpg, "attrib/generate_node_acls") ||
	    cfs_read(p, v, sizeof(v)))
		return 0;
	return !strcmp(v, "1");
}

static void set_not_owned(const struct fabric_ops *ops, const char *wwn,
			  char *errbuf, size_t errlen)
{
	set_err(errbuf, errlen, "%s: not owned: %s/%s/%s exists and this tool didn't create it",
		wwn, cfs_root, ops->name, wwn);
}

static int apply_target(const struct fabric_ops *ops, const struct fab_target *t,
			const struct fab_conf *conf, struct owned *o, int fw,
			char *errbuf, size_t errlen)
{
	char		 tpg[PATHLEN], p[PATHLEN], q[PATHLEN];
	DIR		*d;
	struct dirent	*e;
	int		 i, j;
	/* Only this run's mkdir makes it this tool's */
	int		 claim = !ops->own_existing && !is_owned(o, t->wwn);

	if (mkpath(tpg, "%s/%s/%s/" TPG, cfs_root, ops->name, t->wwn) ||
	    mkpath(p, "%s/%s/%s", cfs_root, ops->name, t->wwn) ||
	    (claim ? cfs_mkdir_new(p) : cfs_mkdir(p))) {
		if (claim && errno == EEXIST)
			set_not_owned(ops, t->wwn, errbuf, errlen);
		else
			set_err(errbuf, errlen, "%s: cannot create target: %s",
				t->wwn, strerror(errno));
		return -1;
	}
	/*
	 * A target directory this run created is this tool's, also when
	 * apply fails later on, so remove finds it. If it can't be
	 * recorded it goes again: the next apply would take it for another
	 * tool's.
	 */
	if (claim) {
		if (o->n == STATE_MAX) {
			cfs_rmdir(p);
			set_err(errbuf, errlen, "%s: more than %d targets to record in %s",
				t->wwn, STATE_MAX, fab_state_path);
			return -1;
		}
		strcpy(o->wwn[o->n++], t->wwn);
		if (state_write(ops, conf, o, fw)) {
			int err = errno, left = cfs_rmdir(p);

			o->n--;
			set_err(errbuf, errlen, "cannot write %s: %s%s%s",
				fab_state_path, strerror(err),
				left ? "; remove by hand: " : "",
				left ? p : "");
			return -1;
		}
	}
	if (cfs_mkdir(tpg)) {
		set_err(errbuf, errlen, "%s: cannot create target: %s",
			t->wwn, strerror(errno));
		return -1;
	}

	/* Blunt rejection of disabling a previously enabled demo_mode,
	 * because dynamic ACLs cannot be removed in the current target without
	 * destroying/recreating the target.
	 * This will change slightly, when PR #375 is merged, providing a -f to
	 * force the apply operation.
	 * The proper fix would be clearing the target's dynamic ACLs in the kernel
	 * when attrib/generate_node_acls transitions from 1 to 0.
	 */
	if (current_demo_mode(tpg) == 1 && t->demo_mode == 0) {
		set_err(errbuf, errlen, "%s: cannot set TPG attributes: %s",
			t->wwn, "Disabling a previously enabled demo mode requires recreation of the target");
		return -1;
	}

	if (ops->apply_tpg && ops->apply_tpg(tpg, t)) {
		set_err(errbuf, errlen, "%s: cannot set TPG attributes: %s",
			t->wwn, strerror(errno));
		return -1;
	}

	for (i = 0; i < t->n_luns; i++) {
		const struct fab_lun *l = &t->luns[i];

		/*
		 * A LUN moving to another backstore (drive Slot values changed
		 * in device.conf): unlinking the TPG LUN removes it from every
		 * ACL in the kernel (core_clear_lun_from_tpg()), and relinking
		 * does not restore explicit ACLs. Drop their mapped LUNs so the
		 * ACL loop below creates them again.
		 */
		if (!mkpath(p, "%s/lun/lun_%u", tpg, l->lun) &&
		    links_elsewhere(p, l->backstore))
			drop_mapped_lun(tpg, l->lun);

		if (mkpath(p, "%s/lun/lun_%u", tpg, l->lun) || cfs_mkdir(p) ||
		    mkpath(q, "%s/core/user_0/%s", cfs_root, l->backstore) ||
		    ensure_link(p, l->backstore, q, l->backstore)) {
			set_err(errbuf, errlen, "%s: cannot map LUN %u to %s: %s",
				t->wwn, l->lun, l->backstore, strerror(errno));
			return -1;
		}
	}

	for (i = 0; i < t->n_initiators; i++) {
		char acl[PATHLEN];

		if (mkpath(acl, "%s/acls/%s", tpg, t->initiators[i]) ||
		    cfs_mkdir(acl)) {
			set_err(errbuf, errlen, "%s: cannot add ACL %s: %s",
				t->wwn, t->initiators[i], strerror(errno));
			return -1;
		}
		for (j = 0; j < t->n_luns; j++) {
			unsigned lun = t->luns[j].lun;
			char name[32];

			snprintf(name, sizeof(name), "lun_%u", lun);
			if (mkpath(p, "%s/lun_%u", acl, lun) || cfs_mkdir(p) ||
			    mkpath(q, "%s/lun/lun_%u", tpg, lun) ||
			    ensure_link(p, "lun", q, name)) {
				set_err(errbuf, errlen,
					"%s: cannot map LUN %u for %s: %s",
					t->wwn, lun, t->initiators[i],
					strerror(errno));
				return -1;
			}
		}
		prune_luns(acl, t);
		if (ops->apply_acl &&
		    ops->apply_acl(acl, fab_initiator_auth(t, i))) {
			set_err(errbuf, errlen,
				"%s: cannot configure the ACL of %s: %s",
				t->wwn, t->initiators[i], strerror(errno));
			return -1;
		}
	}
	if (t->demo_mode) {
		if (iscsi_apply_demomode(tpg, t)) {
			set_err(errbuf, errlen,
				"%s: cannot configure demo mode: %s",
				t->wwn, strerror(errno));
			return -1;
		}
	}

	/* ACLs the configuration no longer lists */
	if (!mkpath(p, "%s/acls", tpg) && (d = opendir(p))) {
		while ((e = readdir(d))) {
			char acl[PATHLEN];
			int keep = 0;

			if (e->d_name[0] == '.')
				continue;
			for (i = 0; i < t->n_initiators; i++)
				keep |= !strcmp(e->d_name, t->initiators[i]);
			if (!keep && !mkpath(acl, "%s/acls/%s", tpg, e->d_name) &&
			    is_dir(acl))
				remove_acl(acl);
		}
		closedir(d);
	}
	if (!mkpath(p, "%s/lun", tpg))
		prune_luns(p, t);

	if (ops->apply_endpoints && ops->apply_endpoints(tpg, conf)) {
		set_err(errbuf, errlen, "%s: cannot add portal: %s",
			t->wwn, strerror(errno));
		return -1;
	}

	/* Kernels before 5.16 reject enabling an enabled iSCSI TPG */
	if (mkpath(p, "%s/enable", tpg) ||
	    ((cfs_read(p, q, sizeof(q)) || strcmp(q, "1")) &&
	     cfs_write(p, "1"))) {
		set_err(errbuf, errlen, "%s: cannot enable: %s",
			t->wwn, strerror(errno));
		return -1;
	}
	return 0;
}

/* Directory of the state file, where the nftables ruleset is written */
static void state_dir(char *dir)
{
	char *slash;

	snprintf(dir, PATHLEN, "%s", fab_state_path);
	slash = strrchr(dir, '/');
	if (slash)
		*slash = '\0';
	else
		strcpy(dir, ".");
}

int fab_apply(const struct fabric_ops *ops, const struct fab_conf *conf,
	      char *errbuf, size_t errlen)
{
	struct owned	o;
	char		p[PATHLEN], dir[PATHLEN];
	int		ports[FAB_MAX_PORTS], left[FAB_MAX_PORTS];
	/* Allowed network filters iSCSI portals only */
	int		nets = ops == &fabric_iscsi ? conf->n_networks : 0;
	int		n_new = 0, n_all = 0, i, r;

	if (wait_backstores(conf, errbuf, errlen))
		return -1;
	if (state_read(ops, &o)) {
		set_err(errbuf, errlen, "cannot read %s: %s", fab_state_path,
			strerror(errno));
		return -1;
	}
	/* Another tool's target: refuse before anything changes. One that
	 * turns up later is refused by apply_target() */
	for (i = 0; !ops->own_existing && i < conf->n_targets; i++) {
		const char *wwn = conf->targets[i].wwn;

		if (!is_owned(&o, wwn) && target_exists(ops, wwn)) {
			set_not_owned(ops, wwn, errbuf, errlen);
			return -1;
		}
	}
	if (check_pr(ops, conf, &o, errbuf, errlen))
		return -2;

	if (mkpath(p, "%s/%s", cfs_root, ops->name) || cfs_mkdir(p)) {
		set_err(errbuf, errlen, "cannot create %s (is the %s fabric module available?): %s",
			p, ops->name, strerror(errno));
		return -1;
	}

	/* Targets created by an earlier apply whose record is gone */
	for (i = 0; i < o.n; i++)
		if (!conf_has_wwn(conf, o.wwn[i]))
			remove_target(ops, o.wwn[i]);

	/* Record ownership before creating anything, so remove finds a target
	 * even when apply fails half way, and the table before it is loaded */
	if (state_write(ops, conf, &o, nets || o.fw)) {
		set_err(errbuf, errlen, "cannot write %s: %s", fab_state_path,
			strerror(errno));
		return -1;
	}

	/*
	 * Load the filter before any target is created or enabled. Until
	 * apply has moved them, the ports of the portals live now stay
	 * filtered too. Without networks, nft runs only to delete a table an
	 * earlier apply loaded.
	 */
	state_dir(dir);
	if (nets) {
		n_new = fab_ports(conf, ports, FAB_MAX_PORTS);
		memcpy(left, ports, sizeof(left));
		n_all = live_ports(ops, conf, &o, ports, n_new, errbuf, errlen);
		if (n_all < 0)
			return -1;
		r = fab_firewall_load(dir, conf, ports, n_all, errbuf, errlen);
		/* Without nft nothing was loaded: don't record a table that
		 * never was, or remove would need nft forever */
		if (r == -2 && !o.fw && state_write(ops, conf, &o, 0)) {
			size_t len = strlen(errbuf);

			snprintf(errbuf + len, errlen - len,
				 "; cannot clear the table record in %s, so remove will need nft",
				 fab_state_path);
		}
		if (r)
			return -1;
	} else if (o.fw) {
		if (fab_firewall_remove(errbuf, errlen))
			return -1;
		if (state_write(ops, conf, &o, 0)) {
			set_err(errbuf, errlen, "cannot write %s: %s",
				fab_state_path, strerror(errno));
			return -1;
		}
	}

	for (i = 0; i < conf->n_targets; i++)
		if (apply_target(ops, &conf->targets[i], conf, &o, nets != 0,
				 errbuf, errlen))
			return -1;

	/* Narrow the filter to the ports still in use */
	if (nets) {
		int n_left = live_ports(ops, conf, &o, left, n_new, errbuf, errlen);

		if (n_left < 0 || (n_left != n_all &&
		    fab_firewall_load(dir, conf, left, n_left, errbuf, errlen)))
			return -1;
	}
	return 0;
}

/* ---- status ---- */

static void json_str(FILE *out, const char *s)
{
	fputc('"', out);
	for (; *s; s++) {
		unsigned char c = *s;

		if (c == '"' || c == '\\')
			fprintf(out, "\\%c", c);
		else if (c < 0x20)
			fprintf(out, "\\u%04x", c);
		else
			fputc(c, out);
	}
	fputc('"', out);
}

static const char *json_bool(int b)
{
	return b ? "true" : "false";
}

static int acl_logged_in(const char *acl)
{
	char p[PATHLEN], info[4096];

	if (mkpath(p, "%s/info", acl) || cfs_read(p, info, sizeof(info)))
		return 0;
	return strstr(info, "SessionType: Normal") != NULL;
}

static void status_target(FILE *out, const struct fabric_ops *ops,
			  const struct fab_target *t)
{
	char	tpg[PATHLEN], p[PATHLEN], v[16];
	int	i, present, enabled = 0;

	if (mkpath(tpg, "%s/%s/%s/" TPG, cfs_root, ops->name, t->wwn))
		return;
	present = is_dir(tpg);
	if (present && !mkpath(p, "%s/enable", tpg) && !cfs_read(p, v, sizeof(v)))
		enabled = !strcmp(v, "1");

	fprintf(out, "{\"id\":%ld,\"wwn\":", t->id);
	json_str(out, t->wwn);
	fprintf(out, ",\"present\":%s,\"enabled\":%s,\"endpoints\":",
		json_bool(present), json_bool(enabled));
	if (present && ops->status_endpoints)
		ops->status_endpoints(out, tpg);
	else
		fputs("[]", out);

	fputs(",\"luns\":[", out);
	for (i = 0; i < t->n_luns; i++) {
		const struct fab_lun *l = &t->luns[i];
		char link[PATHLEN];
		struct stat st;

		fprintf(out, "%s{\"lun\":%u,\"backstore\":", i ? "," : "", l->lun);
		json_str(out, l->backstore);
		fprintf(out, ",\"backstore_ready\":%s,\"mapped\":%s}",
			json_bool(backstore_ready(l->backstore)),
			json_bool(!mkpath(link, "%s/lun/lun_%u/%s", tpg, l->lun,
					  l->backstore) &&
				  !lstat(link, &st) && S_ISLNK(st.st_mode)));
	}

	fputs("],\"initiators\":[", out);
	for (i = 0; i < t->n_initiators; i++) {
		char acl[PATHLEN];
		int acl_present = !mkpath(acl, "%s/acls/%s", tpg,
					  t->initiators[i]) && is_dir(acl);

		fprintf(out, "%s{\"name\":", i ? "," : "");
		json_str(out, t->initiators[i]);
		/* Report whether CHAP is configured, never the secret */
		fprintf(out, ",\"present\":%s,\"chap\":%s,\"mutual_chap\":%s,\"logged_in\":%s}",
			json_bool(acl_present),
			json_bool(fab_initiator_auth(t, i)->name[0]),
			json_bool(fab_initiator_auth(t, i)->mutual_name[0]),
			json_bool(acl_present && acl_logged_in(acl)));
	}
	fputs("]}", out);
}

void fab_status(FILE *out, const struct fabric_ops *ops,
		const struct fab_conf *conf)
{
	struct owned	o;
	int		i, n = 0, fw;

	fprintf(out, "{\"fabric\":");
	json_str(out, ops->name);
	fputs(",\"targets\":[", out);
	for (i = 0; i < conf->n_targets; i++) {
		fputs(i ? "," : "", out);
		status_target(out, ops, &conf->targets[i]);
	}
	/* Owned targets no longer configured: the next apply removes them */
	fputs("],\"stale\":[", out);
	(void)state_read(ops, &o);	/* list what could be read */
	for (i = 0; i < o.n; i++) {
		if (conf_has_wwn(conf, o.wwn[i]))
			continue;
		fputs(n++ ? "," : "", out);
		json_str(out, o.wwn[i]);
	}
	fputc(']', out);
	/* nft only for those who use it: networks set, or a table to delete */
	if (conf->n_networks || o.fw) {
		fputs(",\"allowed_networks\":[", out);
		for (i = 0; i < conf->n_networks; i++) {
			char net[FAB_ADDR_MAX + 8];

			snprintf(net, sizeof(net), "%s/%d",
				 conf->networks[i].addr,
				 conf->networks[i].prefix);
			fputs(i ? "," : "", out);
			json_str(out, net);
		}
		fw = fab_firewall_loaded();
		fprintf(out, "],\"firewall_loaded\":%s",
			fw > 0 ? "true" : fw ? "null" : "false");
	}
	fputs("}\n", out);
}

/* ---- iSCSI ---- */

static int portal_name(const struct fab_portal *pt, char *buf, size_t len)
{
	int n = snprintf(buf, len, pt->ipv6 ? "[%s]:%d" : "%s:%d",
			 pt->addr, pt->port);

	return n < 0 || (size_t)n >= len ? -1 : 0;
}

static int iscsi_apply_endpoints(const char *tpg, const struct fab_conf *conf)
{
	struct fab_portal	 any = { "0.0.0.0", 3260, 0 };
	const struct fab_portal	*pts = conf->n_portals ? conf->portals : &any;
	int			 n = conf->n_portals ? conf->n_portals : 1;
	char			 np[PATHLEN], name[FAB_ADDR_MAX + 16];
	DIR			*d;
	struct dirent		*e;
	int			 i;

	for (i = 0; i < n; i++)
		if (portal_name(&pts[i], name, sizeof(name)) ||
		    mkpath(np, "%s/np/%s", tpg, name) || cfs_mkdir(np))
			return -1;

	if (mkpath(np, "%s/np", tpg) || !(d = opendir(np)))
		return 0;
	while ((e = readdir(d))) {
		int keep = 0;

		if (e->d_name[0] == '.')
			continue;
		for (i = 0; i < n; i++)
			keep |= !portal_name(&pts[i], name, sizeof(name)) &&
				!strcmp(name, e->d_name);
		if (!keep && !mkpath(np, "%s/np/%s", tpg, e->d_name))
			cfs_rmdir(np);
	}
	closedir(d);
	return 0;
}

static int iscsi_apply_tpg(const char *tpg, const struct fab_target *t)
{
	const struct {
		const char *attr, *val;
	} attrs[] = {
		/* Explicit ACLs only: no demo mode, no dynamic ACLs unless demo_mode
		 * (then these four attributes are inverted) */
		{ "attrib/generate_node_acls", t->demo_mode ? "1" : "0" },
		{ "attrib/cache_dynamic_acls", t->demo_mode ? "1" : "0" },
		{ "attrib/demo_mode_write_protect", t->demo_mode ? "0" : "1" },
		/* Unlisted initiators don't see the target in SendTargets */
		{ "attrib/demo_mode_discovery", t->demo_mode ? "1" : "0" },
		/*
		 * Tape runs one command at a time, so each round trip costs
		 * throughput. With InitialR2T=No and a 256 KiB first burst, a
		 * write of up to 256 KiB goes without waiting for an R2T; 1 MiB
		 * writes gained most in the phase 4 measurements
		 * (docs/design/iscsi-transport.md). Initiators that offer less
		 * negotiate down. Copied into each session at login, so they
		 * apply to new sessions; LIO checks FirstBurstLength against
		 * MaxBurstLength then (iscsi_enforce_integrity_rules()).
		 */
		{ "param/MaxBurstLength", "1048576" },
		{ "param/FirstBurstLength", "262144" },
		{ "param/MaxRecvDataSegmentLength", "262144" },
		{ "param/ImmediateData", "Yes" },
		{ "param/InitialR2T", "No" },
	};
	char	p[PATHLEN];
	size_t	i;
	int	chap = fab_target_chap(t);

	for (i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++)
		if (mkpath(p, "%s/%s", tpg, attrs[i].attr) ||
		    cfs_write(p, attrs[i].val))
			return -1;
	/*
	 * What LIO declares to the initiator as its MaxRecvDataSegmentLength
	 * (RFC 7143 section 13.12) and checks received PDUs against is this
	 * parameter, not the one above (iscsi_check_acceptor_state()). LIO
	 * has had it since 3.7 (e004cb25927a); skipped where it is missing.
	 */
	if (mkpath(p, "%s/param/MaxXmitDataSegmentLength", tpg) ||
	    (cfs_write(p, "262144") && errno != ENOENT))
		return -1;
	if (mkpath(p, "%s/attrib/authentication", tpg) ||
	    cfs_write(p, chap ? "1" : "0"))
		return -1;
	/* AuthMethod, RFC 7143 section 12.1: offer only what the TPG enforces */
	if (mkpath(p, "%s/param/AuthMethod", tpg) ||
	    cfs_write(p, chap ? "CHAP" : "None"))
		return -1;
	return 0;
}

static int iscsi_apply_acl(const char *acl, const struct fab_auth *a)
{
	const struct {
		const char *attr, *val;
	} attrs[] = {
		/*
		 * LIO waits 3 s for write data (Data-Out PDUs), then at error
		 * recovery level 0 closes the connection, which fails the tape
		 * command in flight: a 4 s network stall ended a PBS backup.
		 * 30 s (LIO allows 2-60, NA_DATAOUT_TIMEOUT_MAX in
		 * iscsi_target_core.h) rides out short stalls; NOP-In and the
		 * initiator's timers still detect a dead connection. Read each
		 * time the timer starts, so it applies to live sessions too.
		 */
		{ "attrib/dataout_timeout", "30" },
		/* "NULL" clears a value in LIO */
		{ "auth/userid", a->name[0] ? a->name : "NULL" },
		{ "auth/password", a->secret[0] ? a->secret : "NULL" },
		{ "auth/userid_mutual",
		  a->mutual_name[0] ? a->mutual_name : "NULL" },
		{ "auth/password_mutual",
		  a->mutual_secret[0] ? a->mutual_secret : "NULL" },
	};
	char	p[PATHLEN];
	size_t	i;

	for (i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++)
		if (mkpath(p, "%s/%s", acl, attrs[i].attr) ||
		    cfs_write(p, attrs[i].val))
			return -1;
	return 0;
}

/* MTU of the interface that holds addr, or -1 (wildcard or not local) */
static int portal_mtu(const char *addr)
{
	struct ifaddrs	*ifa, *i;
	unsigned char	 want[sizeof(struct in6_addr)];
	int		 fam, mtu = -1;

	if (inet_pton(AF_INET, addr, want) == 1)
		fam = AF_INET;
	else if (inet_pton(AF_INET6, addr, want) == 1)
		fam = AF_INET6;
	else
		return -1;
	if (getifaddrs(&ifa))
		return -1;
	for (i = ifa; i; i = i->ifa_next) {
		const void	*a;
		char		 p[PATHLEN], v[16];

		if (!i->ifa_addr || i->ifa_addr->sa_family != fam)
			continue;
		a = fam == AF_INET ?
			(const void *)&((struct sockaddr_in *)i->ifa_addr)->sin_addr :
			(const void *)&((struct sockaddr_in6 *)i->ifa_addr)->sin6_addr;
		if (memcmp(a, want, fam == AF_INET ? 4 : 16))
			continue;
		if (!mkpath(p, "/sys/class/net/%s/mtu", i->ifa_name) &&
		    !cfs_read(p, v, sizeof(v)))
			mtu = atoi(v);
		break;
	}
	freeifaddrs(ifa);
	return mtu;
}

static void iscsi_status_endpoints(FILE *out, const char *tpg)
{
	char		 np[PATHLEN];
	DIR		*d;
	struct dirent	*e;
	int		 n = 0;

	fputc('[', out);
	if (!mkpath(np, "%s/np", tpg) && (d = opendir(np))) {
		while ((e = readdir(d))) {
			char addr[FAB_ADDR_MAX + 16], *c;
			int mtu;

			if (e->d_name[0] == '.' || strlen(e->d_name) >= sizeof(addr))
				continue;
			/* "a.b.c.d:port" or "[v6]:port" */
			strcpy(addr, e->d_name[0] == '[' ? e->d_name + 1 : e->d_name);
			c = strrchr(addr, e->d_name[0] == '[' ? ']' : ':');
			if (c)
				*c = '\0';
			mtu = portal_mtu(addr);

			fprintf(out, "%s{\"portal\":", n++ ? "," : "");
			json_str(out, e->d_name);
			/* MTU is reported, never set: docs/design 3.6 */
			if (mtu > 0)
				fprintf(out, ",\"mtu\":%d}", mtu);
			else
				fputs(",\"mtu\":null}", out);
		}
		closedir(d);
	}
	fputc(']', out);
}

/*
 * Not fab_valid_iscsi_name(): a target created under looser name rules
 * must still be found and removed. A name empty up to a NUL would name the
 * fabric directory itself.
 */
static int iscsi_valid_wwn(const char *wwn)
{
	return wwn[0] && wwn[0] != '.' && !strchr(wwn, '/');
}

const struct fabric_ops fabric_iscsi = {
	.name			= "iscsi",
	.own_existing		= 1,
	.valid_wwn		= iscsi_valid_wwn,
	.apply_endpoints	= iscsi_apply_endpoints,
	.apply_tpg		= iscsi_apply_tpg,
	.apply_acl		= iscsi_apply_acl,
	.status_endpoints	= iscsi_status_endpoints,
};
