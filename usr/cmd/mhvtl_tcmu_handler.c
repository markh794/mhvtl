/*
 * mhvtl_tcmu_handler — TCMU handler daemon for mhvtl.
 *
 * Owns all TCMU/configfs/libtcmu complexity. Tape and library
 * daemons connect via unix socket to register devices and
 * exchange SCSI commands.
 *
 * Architecture:
 *   Main thread:  listen socket + netlink (libtcmu master fd)
 *   Per-device:   worker thread relays CDBs between UIO ring
 *                 and connected daemon socket
 *
 * Lifecycle per device:
 *   1. Daemon connects, sends MSG_REGISTER
 *   2. Handler creates configfs backstore (from worker thread)
 *   3. Main thread enables backstore, receives netlink notification
 *   4. Worker thread maps LUN (handles INQUIRY from UIO)
 *   5. Worker thread relays CDBs: UIO ring ↔ daemon socket
 *
 * When a daemon goes away, its worker fails the commands left in the ring
 * and any new ones until another daemon registers. A daemon that
 * registers again for the same minor reuses the backstore and LUN,
 * which LIO cannot re-enable.
 *
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <stdatomic.h>
#include <ctype.h>
#include <time.h>

#include <sys/uio.h>
#define __LINUX_UIO_H
#include <linux/target_core_user.h>
#include <libtcmu.h>
#include <libtcmu_common.h>

#include "vtl_common.h"
#include "mhvtl_scsi.h"
#include "logging.h"
#include "vtllib.h"
#include "tcmu_proto.h"
#include "tcmu_aptpl.h"
#include "fabrics.h"

char mhvtl_driver_name[] = "mhvtl_tcmu_handler";
extern uint8_t verbose;
extern uint8_t debug;

#define CONFIGFS_TARGET "/sys/kernel/config/target"
#define MAX_DEVICES 64

/* Per-device state */
struct handler_device {
	int                    active;
	int                    daemon_fd;   /* socket to tape daemon */
	unsigned               minor;
	int                    dev_type;    /* 1=tape, 8=changer */
	unsigned               channel;
	unsigned               target;
	unsigned               lun;
	char                   bs_name[32];
	struct tcmu_device    *tcmu_dev;    /* set by added() callback */
	pthread_t              thread;
	pthread_mutex_t        lock;
	int                    ready;       /* UIO connected, LUN mapped */
	int                    daemon_lost; /* socket to daemon failed */
	int                    lun_mapped;  /* LUN mapped, scan answered */
	char                   lb_wwn[80];  /* tcm_loop target of the LUN */
	unsigned               lb_lun;
};

static struct handler_device devices[MAX_DEVICES];
static struct tcmulib_context *tcmu_ctx;
static int master_fd;
static volatile int running = 1;
static char device_conf[512];

/*
 * tcm_loop presentation: one target, so one SCSI host, per library and per
 * standalone drive, with the LUNs mhvtl-fabrics gives them over iSCSI
 * (fab_device_lun()). The target names share lb_prefix, taken from the first
 * NAA in device.conf, so a restart finds the targets an earlier run left.
 */
static int loopback;
/* How long shutdown waits for LUN mappings under way (main()) */
#ifndef LB_DRAIN_SEC
#define LB_DRAIN_SEC 8
#endif
static char lb_prefix[64];
static char lb_legacy[64];	/* the single target before per-library ones */
static pthread_mutex_t lb_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t lb_cond = PTHREAD_COND_INITIALIZER;
static int lb_stopping;		/* shutdown: map no more LUNs */
static int lb_mapping;		/* LUNs being mapped */

/* ---- Helpers ---- */

static int configfs_write(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0) return -1;
	ssize_t r = write(fd, val, strlen(val));
	int e = errno;
	close(fd);
	if (r < 0) { errno = e; return -1; }
	return 0;
}

static int configfs_read(const char *path, char *buf, size_t len)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t r = read(fd, buf, len - 1);
	close(fd);
	if (r < 0) return -1;
	buf[r] = '\0';
	return 0;
}

static int send_msg(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	while (len > 0) {
		ssize_t n = write(fd, p, len);
		if (n <= 0) return -1;
		p += n; len -= n;
	}
	return 0;
}

static int recv_msg(int fd, void *buf, size_t len)
{
	uint8_t *p = buf;
	while (len > 0) {
		ssize_t n = read(fd, p, len);
		if (n <= 0) return -1;
		p += n; len -= n;
	}
	return 0;
}

static int drain_msg(int fd, size_t len)
{
	uint8_t junk[4096];

	while (len > 0) {
		size_t n = len < sizeof(junk) ? len : sizeof(junk);
		if (recv_msg(fd, junk, n) < 0)
			return -1;
		len -= n;
	}
	return 0;
}

/* ---- libtcmu callbacks ---- */

static int dev_added(struct tcmu_device *dev)
{
	const char *cfg = tcmu_dev_get_cfgstring(dev);
	unsigned minor;

	if (!cfg || sscanf(cfg, "mhvtl/%u", &minor) != 1)
		return -1;
	if (minor >= MAX_DEVICES)
		return -1;

	struct handler_device *d = &devices[minor];
	pthread_mutex_lock(&d->lock);
	/* Keep the device even with no daemon registered: it outlives the
	 * daemon, and a daemon that registers again reuses it. */
	if (!d->tcmu_dev) {
		d->tcmu_dev = dev;
		MHVTL_LOG("TCMU device added for minor %u: %s", minor, cfg);
	}
	pthread_mutex_unlock(&d->lock);
	return 0;
}

static void dev_removed(struct tcmu_device *dev)
{
	const char *cfg = tcmu_dev_get_cfgstring(dev);
	unsigned minor;
	if (cfg && sscanf(cfg, "mhvtl/%u", &minor) == 1 &&
	    minor < MAX_DEVICES) {
		pthread_mutex_lock(&devices[minor].lock);
		if (devices[minor].tcmu_dev == dev)
			devices[minor].tcmu_dev = NULL;
		pthread_mutex_unlock(&devices[minor].lock);
	}
}

/*
 * LIO writes <dbroot>/pr/aptpl_<vpd_unit_serial> on every PR OUT
 * REGISTER and fails the command if <dbroot>/pr is missing.
 * targetcli creates it; we configure configfs ourselves.
 * Read dbroot back instead of assuming /var/target: the kernel
 * prefers /etc/target when that directory exists.
 */
static char pr_dir[300];

static void create_pr_dir(void)
{
	char dbroot[256] = "/var/target";
	int fd = open(CONFIGFS_TARGET "/dbroot", O_RDONLY);

	if (fd >= 0) {
		ssize_t n = read(fd, dbroot, sizeof(dbroot) - 1);
		close(fd);
		if (n > 0) {
			dbroot[n] = '\0';
			dbroot[strcspn(dbroot, "\n")] = '\0';
		}
		if (n <= 0 || !dbroot[0])
			strcpy(dbroot, "/var/target");
	}

	if (mkdir(dbroot, 0700) < 0 && errno != EEXIST)
		MHVTL_ERR("mkdir %s: %s", dbroot, strerror(errno));
	snprintf(pr_dir, sizeof(pr_dir), "%s/pr", dbroot);
	if (mkdir(pr_dir, 0700) < 0 && errno != EEXIST)
		MHVTL_ERR("mkdir %s: %s -- SPC-3 PR OUT will fail with NOT READY",
			  pr_dir, strerror(errno));
	else
		MHVTL_LOG("PR state directory %s", pr_dir);
}

struct aptpl_replay_ctx {
	const char *bs_name;
	int tried;
};

static int write_aptpl_record(const char *record, void *arg)
{
	struct aptpl_replay_ctx *ctx = arg;
	char path[512];

	ctx->tried++;
	snprintf(path, sizeof(path),
		 CONFIGFS_TARGET "/core/user_0/%s/pr/res_aptpl_metadata",
		 ctx->bs_name);
	if (configfs_write(path, record) < 0) {
		MHVTL_ERR("[%s] APTPL registration not restored: %s (%s)",
			  ctx->bs_name, strerror(errno), record);
		return -1;
	}
	return 0;
}

/* Read a whole file; LIO grows its buffer past PR_APTPL_BUF_LEN as needed */
static char *read_file(int fd)
{
	size_t len = 0, size = 65536;
	char *buf = malloc(size), *p;
	ssize_t n;

	while (buf) {
		n = read(fd, buf + len, size - len - 1);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0) {
			free(buf);
			return NULL;
		}
		if (n == 0) {
			buf[len] = '\0';
			return buf;
		}
		len += n;
		if (len + 1 == size) {
			p = realloc(buf, size *= 2);
			if (!p)
				free(buf);
			buf = p;
		}
	}
	errno = ENOMEM;
	return NULL;
}

/*
 * Restore the persistent reservations LIO saved for this unit serial
 * (registrations made with APTPL). LIO writes the file but never reads it
 * back, and accepts the state only while no fabric exports the backstore.
 * Each registration comes back when its initiator's LUN is mapped again
 * (core_scsi3_check_aptpl_registration()), so the initiator and target
 * names, the TPG tag and both LUN numbers must be the same as when it was
 * made. Only a new backstore is replayed: unmapping a LUN drops its
 * registrations from memory without rewriting the file, so they stay lost
 * until the backstore is created again (as with targetcli).
 * A registration LIO refuses is logged and the device still comes up,
 * without it, as it did before the replay existed.
 */
static void replay_aptpl(const char *bs_name, const char *serial)
{
	struct aptpl_replay_ctx ctx = { .bs_name = bs_name };
	char path[600], *buf;
	int fd, ret;

	snprintf(path, sizeof(path), "%s/aptpl_%s", pr_dir, serial);
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		if (errno != ENOENT)
			MHVTL_ERR("[%s] open %s: %s", bs_name, path, strerror(errno));
		return;
	}
	buf = read_file(fd);
	close(fd);
	if (!buf) {
		MHVTL_ERR("[%s] read %s: %s", bs_name, path, strerror(errno));
		return;
	}

	ret = aptpl_replay(buf, write_aptpl_record, &ctx);
	if (ret < 0)
		MHVTL_ERR("[%s] %s is not LIO APTPL state, nothing restored",
			  bs_name, path);
	else if (ret < ctx.tried)
		MHVTL_ERR("[%s] Restored only %d of %d APTPL registration(s) from %s",
			  bs_name, ret, ctx.tried, path);
	else if (ret > 0)
		MHVTL_LOG("[%s] Restored %d APTPL registration(s) from %s",
			  bs_name, ret, path);
	free(buf);
}

/*
 * Find the Unit serial number of the "Library:" (changer) or "Drive:"
 * stanza numbered <minor> in device.conf.
 */
static int conf_unit_serial(unsigned minor, int dev_type, char *out, size_t len)
{
	const char *stanza = dev_type == 8 ? "Library:" : "Drive:";
	char line[256], kw[16], *v;
	unsigned n;
	int in_dev = 0, ret = -1;
	FILE *fp = fopen(device_conf, "r");

	if (!fp)
		return -1;
	while (readline(line, sizeof(line), fp)) {
		if (line[strspn(line, " \t\r\n")] == '\0')
			in_dev = 0;
		else if (sscanf(line, "%15s %u", kw, &n) == 2 &&
			 (!strcmp(kw, "Library:") || !strcmp(kw, "Drive:")))
			in_dev = (!strcmp(kw, stanza) && n == minor);
		else if (in_dev && (v = conf_value(line, "Unit serial number"))) {
			snprintf(out, len, "%s", v);
			ret = 0;
			break;
		}
	}
	fclose(fp);
	return ret;
}

/*
 * Set read_len on the current TCMU ring buffer entry before completion.
 *
 * libtcmu's tcmulib_command_complete() never sets rsp.read_len, so the
 * kernel assumes the full iovec was transferred. For tape short-block
 * reads this is wrong — only a portion of the buffer has valid data.
 *
 * We access the ring buffer directly via dev->map to set read_len
 * BEFORE calling tcmulib_command_complete() (which updates cmd_tail
 * and signals the kernel).
 *
 * The kernel only honours rsp.read_len when TCMU_UFLAG_READ_LEN is set
 * in the entry header, and only gathers DATA-IN for a CHECK CONDITION
 * response when it is: without the flag a short read with ILI reaches
 * the initiator as a full buffer of zeros.
 *
 * struct tcmu_device is opaque from the public libtcmu API, but its
 * first member after fd is the map pointer. We use an ABI-compatible
 * partial struct to access it.
 */
struct tcmu_device_abi {
	int fd;
	struct tcmu_mailbox *map;
	/* remaining fields omitted — we only need map */
};

static void set_read_len_on_current_entry(struct tcmu_device *dev,
					  struct tcmulib_cmd *cmd,
					  uint32_t read_len)
{
	struct tcmu_device_abi *d = (struct tcmu_device_abi *)dev;
	struct tcmu_mailbox *mb = d->map;
	struct tcmu_cmd_entry *ent;
	uint32_t tail = mb->cmd_tail;

	ent = (void *)mb + mb->cmdr_off + tail;

	/* Walk past any PAD entries to find the CMD entry (read-only peek) */
	while (ent != (void *)mb + mb->cmdr_off + mb->cmd_head) {
		if (tcmu_hdr_get_op(ent->hdr.len_op) == TCMU_OP_CMD)
			break;
		tail = (tail + tcmu_hdr_get_len(ent->hdr.len_op)) %
		       mb->cmdr_size;
		ent = (void *)mb + mb->cmdr_off + tail;
	}

	if (!(mb->flags & TCMU_MAILBOX_FLAG_CAP_READ_LEN))
		return;

	ent->rsp.read_len = read_len;
	ent->hdr.uflags |= TCMU_UFLAG_READ_LEN;
}

/*
 * Complete a command with NOT READY, LOGICAL UNIT COMMUNICATION FAILURE
 * (02/08/00), the sense LIO itself returns for a broken TCMU device.
 * Linux does not retry it.
 */
static void fail_cmd(struct handler_device *d, struct tcmulib_cmd *cmd)
{
	/* SPC fixed-format sense: response code, key, length, ASC/ASCQ */
	memset(cmd->sense_buf, 0, sizeof(cmd->sense_buf));
	cmd->sense_buf[0] = 0x70;
	cmd->sense_buf[2] = 0x02;	/* NOT READY */
	cmd->sense_buf[7] = 0x0a;
	cmd->sense_buf[12] = 0x08;	/* LU communication failure */
	tcmulib_command_complete(d->tcmu_dev, cmd, TCMU_STS_PASSTHROUGH_ERR);
}

/* Fail every command in the ring; used once the daemon has gone. */
static void fail_batch(struct handler_device *d)
{
	struct tcmulib_cmd *cmd;

	tcmulib_processing_start(d->tcmu_dev);
	while ((cmd = tcmulib_get_next_command(d->tcmu_dev, 0)))
		fail_cmd(d, cmd);
	tcmulib_processing_complete(d->tcmu_dev);
}

/*
 * Shut the daemon socket down without closing it: a worker blocked in
 * recv() on it returns at once, which close() from another thread does
 * not guarantee. Only the worker closes the fd.
 */
static void stop_daemon_socket(struct handler_device *d)
{
	pthread_mutex_lock(&d->lock);
	if (d->daemon_fd >= 0)
		shutdown(d->daemon_fd, SHUT_RDWR);
	pthread_mutex_unlock(&d->lock);
}

/*
 * Relay one batch of CDBs from the UIO ring to the daemon socket.
 * Handles DATA-OUT (write) and DATA-IN (read) transfers.
 */
static void relay_one_batch(struct handler_device *d)
{
	struct tcmulib_cmd *cmd;

	tcmulib_processing_start(d->tcmu_dev);

	while ((cmd = tcmulib_get_next_command(d->tcmu_dev, 0))) {
		struct tcmu_msg_cdb msg;
		memset(&msg, 0, sizeof(msg));
		msg.hdr.type = MSG_CDB;
		msg.hdr.data_len = sizeof(msg) - sizeof(msg.hdr);
		msg.cmd_id = (uint64_t)(uintptr_t)cmd;
		memcpy(msg.cdb, cmd->cdb, TCMU_MAX_CDB_SIZE);

		if (send_msg(d->daemon_fd, &msg, sizeof(msg)) < 0)
			goto lost;

		struct tcmu_msg_hdr resp_hdr;
		if (recv_msg(d->daemon_fd, &resp_hdr, sizeof(resp_hdr)) < 0)
			goto lost;

		if (resp_hdr.type == MSG_DATA_REQ) {
			struct tcmu_msg_data_req dreq;
			memcpy(&dreq.hdr, &resp_hdr, sizeof(resp_hdr));
			if (recv_msg(d->daemon_fd,
				     ((uint8_t *)&dreq) + sizeof(resp_hdr),
				     sizeof(dreq) - sizeof(resp_hdr)) < 0)
				goto lost;

			uint32_t dlen = dreq.data_len;
			if (dlen > TCMU_MAX_DATA_SIZE) dlen = TCMU_MAX_DATA_SIZE;
			uint8_t *buf = malloc(dlen);
			if (!buf) {
				/* The daemon waits for the data; without it the
				 * stream cannot be kept in step. */
				MHVTL_ERR("[%s] no memory for DATA-OUT", d->bs_name);
				goto lost;
			}
			/* Send only what the initiator's data-out holds: when it
			 * is shorter than the daemon asked for, the daemon must
			 * see a short count (and refuse the command), not the
			 * rest of an uninitialised buffer. */
			dlen = (uint32_t)tcmu_memcpy_from_iovec(buf, dlen,
								 cmd->iovec,
								 cmd->iov_cnt);
			struct tcmu_msg_data_out dout;
			dout.hdr.type = MSG_DATA_OUT;
			dout.hdr.data_len = sizeof(dout) - sizeof(dout.hdr) + dlen;
			dout.cmd_id = dreq.cmd_id;
			dout.data_len = dlen;
			if (send_msg(d->daemon_fd, &dout, sizeof(dout)) < 0 ||
			    send_msg(d->daemon_fd, buf, dlen) < 0) {
				free(buf);
				goto lost;
			}
			free(buf);
			if (recv_msg(d->daemon_fd, &resp_hdr, sizeof(resp_hdr)) < 0)
				goto lost;
		}

		if (resp_hdr.type == MSG_CDB_RESP) {
			struct tcmu_msg_cdb_resp resp;
			memcpy(&resp.hdr, &resp_hdr, sizeof(resp_hdr));
			if (recv_msg(d->daemon_fd,
				     ((uint8_t *)&resp) + sizeof(resp_hdr),
				     sizeof(resp) - sizeof(resp_hdr)) < 0)
				goto lost;

			if (resp.data_len > 0) {
				uint8_t *buf = malloc(resp.data_len);
				if (!buf) {
					/* Read past the data to stay in step
					 * with the daemon, and fail the command. */
					MHVTL_ERR("[%s] no memory for DATA-IN",
						  d->bs_name);
					if (drain_msg(d->daemon_fd, resp.data_len) < 0)
						goto lost;
					fail_cmd(d, cmd);
					continue;
				}
				if (recv_msg(d->daemon_fd, buf, resp.data_len) < 0) {
					free(buf);
					goto lost;
				}
				tcmu_memcpy_into_iovec(cmd->iovec, cmd->iov_cnt,
						       buf, resp.data_len);
				free(buf);
			}

			int tcmu_status;
			if (resp.sam_stat == SAM_STAT_CHECK_CONDITION) {
				/*
				 * Pass the daemon's sense through unchanged:
				 * the VALID bit and INFORMATION field carry the
				 * residual the st driver needs for ILI reads.
				 */
				memcpy(cmd->sense_buf, resp.sense,
				       sizeof(cmd->sense_buf) < sizeof(resp.sense) ?
				       sizeof(cmd->sense_buf) : sizeof(resp.sense));
				tcmu_status = TCMU_STS_PASSTHROUGH_ERR;
			} else if (resp.sam_stat == SAM_STAT_GOOD) {
				tcmu_status = TCMU_STS_OK;
			} else {
				tcmu_status = TCMU_STS_PASSTHROUGH_ERR;
			}

			/*
			 * Set read_len before completion so the kernel
			 * knows actual DATA-IN transfer size (for short
			 * block reads where sz < requested).
			 */
			set_read_len_on_current_entry(d->tcmu_dev, cmd,
						      resp.data_len);
			tcmulib_command_complete(d->tcmu_dev, cmd, tcmu_status);
		} else {
			MHVTL_ERR("[%s] unexpected message type %u", d->bs_name,
				  resp_hdr.type);
			goto lost;
		}
	}

	tcmulib_processing_complete(d->tcmu_dev);
	return;

lost:
	/* The relay is sequential, so this is the only command taken
	 * from the ring. Fail it and the rest of the ring; a command left
	 * uncompleted would stall the ring for good, since closing the
	 * UIO device does not complete it. */
	MHVTL_ERR("[%s] lost the daemon socket", d->bs_name);
	d->daemon_lost = 1;
	stop_daemon_socket(d);
	fail_cmd(d, cmd);
	while ((cmd = tcmulib_get_next_command(d->tcmu_dev, 0)))
		fail_cmd(d, cmd);
	tcmulib_processing_complete(d->tcmu_dev);
}

/*
 * With no daemon, fail commands as they arrive until main() stops this
 * worker: when a daemon registers again, or at shutdown once the LUNs
 * are gone. A blocked device would answer BUSY instead, which the
 * initiator retries for as long as the command timeout allows.
 */
static void serve_without_daemon(struct handler_device *d, int dev_fd)
{
	if (running)
		MHVTL_LOG("[%s] No daemon, failing commands until one registers",
			  d->bs_name);
	fail_batch(d);
	while (d->active) {
		struct pollfd pfd = { .fd = dev_fd, .events = POLLIN };
		if (poll(&pfd, 1, 500) <= 0)
			continue;
		if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
			break;
		fail_batch(d);
	}
	/* Anything that arrived during the last poll */
	fail_batch(d);
}

/* ---- tcm_loop targets ---- */

/*
 * Target (or, with nexus, its I_T nexus) name for the library or standalone
 * drive <id>: lb_prefix, then 00 (ff for the nexus) and the ID. IDs are
 * below MAX_DEVICES, so two digits keep the name as long as the NAA.
 */
static void lb_name(unsigned id, int nexus, char *out, size_t len)
{
	snprintf(out, len, "%s%s%02u", lb_prefix, nexus ? "ff" : "00", id);
}

/*
 * A name this handler gives a target: lb_name() for an ID below
 * MAX_DEVICES, or the single naa.<first NAA> target of the layout before
 * per-library targets.
 */
static int lb_name_ours(const char *name)
{
	size_t n = strlen(lb_prefix);
	unsigned id;
	char c;

	if (!lb_prefix[0])
		return 0;
	if (lb_legacy[0] && !strcmp(name, lb_legacy))
		return 1;
	if (strncmp(name, lb_prefix, n) || strncmp(name + n, "00", 2) ||
	    strlen(name + n) != 4 || !isdigit((unsigned char)name[n + 2]) ||
	    !isdigit((unsigned char)name[n + 3]))
		return 0;
	return sscanf(name + n + 2, "%2u%c", &id, &c) == 1 && id < MAX_DEVICES;
}

/*
 * The backstore a LUN link points to, if it is one of ours
 * (core/user_0/lib<N> or tape<N>, N below MAX_DEVICES): its name in bs and
 * its minor. Returns the minor, or -1.
 */
static int lb_link_minor(const char *link, char *bs, size_t len)
{
	char buf[512], c;
	const char *p;
	unsigned id;
	ssize_t n = readlink(link, buf, sizeof(buf) - 1);

	if (n < 0)
		return -1;
	buf[n] = '\0';
	p = strstr(buf, "/core/user_0/");
	if (!p)
		return -1;
	p += strlen("/core/user_0/");
	if ((sscanf(p, "lib%u%c", &id, &c) != 1 &&
	     sscanf(p, "tape%u%c", &id, &c) != 1) || id >= MAX_DEVICES)
		return -1;
	if (bs)
		snprintf(bs, len, "%s", p);
	return (int)id;
}

/* Count the LUN links of target <wwn> to our backstores and to others */
static void lb_count_links(const char *wwn, int *ours, int *others)
{
	char tdir[512], ldir[1024], lun[1536], link[2048];
	DIR *td, *ld, *ud;
	struct dirent *te, *le, *ue;
	struct stat st;

	*ours = *others = 0;
	snprintf(tdir, sizeof(tdir), CONFIGFS_TARGET "/loopback/%s", wwn);
	td = opendir(tdir);
	while (td && (te = readdir(td))) {
		if (strncmp(te->d_name, "tpgt_", 5))
			continue;
		snprintf(ldir, sizeof(ldir), "%s/%s/lun", tdir, te->d_name);
		ld = opendir(ldir);
		while (ld && (le = readdir(ld))) {
			if (strncmp(le->d_name, "lun_", 4))
				continue;
			snprintf(lun, sizeof(lun), "%s/%s", ldir, le->d_name);
			ud = opendir(lun);
			while (ud && (ue = readdir(ud))) {
				snprintf(link, sizeof(link), "%s/%s", lun,
					 ue->d_name);
				if (lstat(link, &st) < 0 || !S_ISLNK(st.st_mode))
					continue;
				if (lb_link_minor(link, NULL, 0) >= 0)
					(*ours)++;
				else
					(*others)++;
			}
			if (ud)
				closedir(ud);
		}
		if (ld)
			closedir(ld);
	}
	if (td)
		closedir(td);
}

/*
 * The target (its Library or Drive ID) and LUN device.conf gives device
 * <minor> (fab_device_lun()), and the backstore expected there. Call with lb_lock held.
 */
/*
 * Read device.conf into topo, and refuse what would make a plan from it
 * unreliable: a read error part way through (devices would look absent),
 * no device at all, or two records with one ID (fab_device_lun() would
 * pick the first). fab_topology_parse() is left as mhvtl-fabrics uses it.
 */
static int lb_read_topology(struct fab_topology *topo, char *err, size_t elen)
{
	FILE *fp = fopen(device_conf, "r");
	int i, j, ret;

	err[0] = '\0';
	if (!fp) {
		snprintf(err, elen, "open: %s", strerror(errno));
		return -1;
	}
	ret = fab_topology_parse(fp, topo, err, elen);
	if (ret == 0 && ferror(fp)) {
		snprintf(err, elen, "read error");
		ret = -1;
	}
	fclose(fp);
	if (ret < 0)
		return -1;
	if (!topo->n) {
		snprintf(err, elen, "no Library or Drive");
		return -1;
	}
	for (i = 0; i < topo->n; i++)
		for (j = i + 1; j < topo->n; j++)
			if (topo->devs[i].id == topo->devs[j].id) {
				snprintf(err, elen, "ID %ld used twice",
					 topo->devs[i].id);
				return -1;
			}
	return 0;
}

static int lb_lookup(unsigned minor, unsigned *tid, unsigned *lun,
		     char *bs, size_t blen, char *err, size_t elen)
{
	static struct fab_topology topo;
	static struct fab_target t;
	int l, i;

	if (lb_read_topology(&topo, err, elen) < 0)
		return -1;
	l = fab_device_lun(&topo, minor, &t, err, elen);
	if (l < 0)
		return -1;
	if (t.id >= MAX_DEVICES) {
		snprintf(err, elen, "library %ld: ID not below %d", t.id,
			 MAX_DEVICES);
		return -1;
	}
	*tid = (unsigned)t.id;
	*lun = (unsigned)l;
	for (i = 0; i < t.n_luns; i++)
		if (t.luns[i].lun == (unsigned)l)
			snprintf(bs, blen, "%s", t.luns[i].backstore);
	return 0;
}

/*
 * A configfs change that can wait for SCSI commands: linking a LUN scans
 * it (INQUIRY), and unlinking one removes the host's SCSI device, which
 * waits for every command the device has outstanding
 * (scsi_remove_device() -> blk_mq_destroy_queue()). It runs on a helper
 * thread while the caller keeps serving the backstore's ring.
 */
enum lb_op_kind { LB_SYMLINK, LB_UNLINK, LB_RMLUN };

struct lb_op {
	enum lb_op_kind kind;
	char path[1536];	/* the link, or with LB_RMLUN the LUN directory */
	char target[512];	/* LB_SYMLINK: the backstore */
	int result;		/* 0, or -1 with err */
	int err;
	atomic_int done;
};

static void *lb_op_thread(void *arg)
{
	struct lb_op *op = arg;
	char link[2048];
	struct dirent *e;
	struct stat st;
	DIR *d;
	int stopping;

	op->result = 0;
	switch (op->kind) {
	case LB_SYMLINK:
		/* No LUN appears once shutdown has begun */
		pthread_mutex_lock(&lb_lock);
		stopping = lb_stopping;
		pthread_mutex_unlock(&lb_lock);
		if (stopping) {
			op->result = -1;
			op->err = ECANCELED;
		} else if (symlink(op->target, op->path) < 0) {
			op->result = -1;
			op->err = errno;
		}
		break;
	case LB_UNLINK:
		if (unlink(op->path) < 0) {
			op->result = -1;
			op->err = errno;
		}
		break;
	case LB_RMLUN:
		d = opendir(op->path);
		while (d && (e = readdir(d))) {
			snprintf(link, sizeof(link), "%s/%s", op->path, e->d_name);
			if (lstat(link, &st) == 0 && S_ISLNK(st.st_mode))
				unlink(link);
		}
		if (d)
			closedir(d);
		if (rmdir(op->path) < 0) {
			op->result = -1;
			op->err = errno;
			MHVTL_ERR("rmdir %s: %s", op->path, strerror(errno));
		}
		break;
	}
	atomic_store_explicit(&op->done, 1, memory_order_release);
	return NULL;
}

/*
 * Run op while serving the ring of device d: relaying its commands to the
 * daemon when relay is set and the daemon is there, failing them
 * otherwise. Each ring has one consumer: a device's worker calls this with
 * relay for its own device; the main thread calls it without, and only for
 * a device with no running worker. With no ring (d NULL) op runs on the
 * calling thread. With a ring it never does: the op may wait for commands
 * only this thread can complete, so if no helper thread can be started op
 * is not done, and op->result is -1. Returns op->result.
 */
static int lb_op_serving(struct handler_device *d, int dev_fd,
			 struct lb_op *op, int relay)
{
	pthread_t th;
	int err;

	atomic_init(&op->done, 0);
	if (!d || dev_fd < 0) {
		lb_op_thread(op);
		return op->result;
	}
	err = pthread_create(&th, NULL, lb_op_thread, op);
	if (err) {
		MHVTL_ERR("[%s] no helper thread for %s: %s, not done",
			  d->bs_name, op->path, strerror(err));
		op->result = -1;
		op->err = err;
		return -1;
	}
	while (!atomic_load_explicit(&op->done, memory_order_acquire)) {
		struct pollfd pfd = { .fd = dev_fd, .events = POLLIN };
		int ret = poll(&pfd, 1, 20);

		if (!relay || d->daemon_lost)
			fail_batch(d);
		else if (ret > 0)
			relay_one_batch(d);
	}
	pthread_join(th, NULL);
	if (!relay || d->daemon_lost)
		fail_batch(d);
	return op->result;
}

/*
 * Remove a LUN of ours from the main thread. A command left in the ring of
 * a handler that was killed is only failed by TCMU after cmd_time_out
 * (30 s by default, never if 0), so with no worker on the backstore fail
 * the ring's commands here while the LUN goes. With a worker, the worker
 * serves the ring.
 */
static void lb_rm_lun(const char *dir, int minor)
{
	struct handler_device *d = minor >= 0 ? &devices[minor] : NULL;
	struct lb_op op = { .kind = LB_RMLUN };

	snprintf(op.path, sizeof(op.path), "%s", dir);
	if (!d || d->active || !d->tcmu_dev) {
		lb_op_serving(NULL, -1, &op, 0);
		return;
	}
	MHVTL_LOG("Failing commands left in the ring of minor %d while its LUN goes",
		  minor);
	if (lb_op_serving(d, tcmu_dev_get_fd(d->tcmu_dev), &op, 0) < 0 &&
	    !atomic_load_explicit(&op.done, memory_order_acquire))
		MHVTL_ERR("Keeping %s", dir);
}

/*
 * The nexus a target of ours has: lb_name() with ff, or for the single
 * target of the old layout its name with the last byte ff.
 */
static void lb_expected_nexus(const char *wwn, char *out, size_t len)
{
	size_t n = strlen(wwn);

	if (n >= len)
		n = len - 1;
	memcpy(out, wwn, n);
	out[n] = '\0';
	if (lb_legacy[0] && !strcmp(wwn, lb_legacy)) {
		if (n >= 2)
			out[n - 2] = out[n - 1] = 'f';
	} else if (strlen(lb_prefix) + 2 <= n) {
		out[strlen(lb_prefix)] = out[strlen(lb_prefix) + 1] = 'f';
	}
}

/*
 * The I_T nexus of a TPG directory: "" if it has none, which tcm_loop
 * reports as ENODEV (tcm_loop_tpg_nexus_show()). Returns -1 if it cannot
 * be read for any other reason.
 */
static int lb_read_nexus(const char *tpg, char *out, size_t len)
{
	char path[1100];

	out[0] = '\0';
	snprintf(path, sizeof(path), "%s/nexus", tpg);
	if (configfs_read(path, out, len) < 0) {
		int err = errno;

		out[0] = '\0';
		return err == ENODEV ? 0 : -1;
	}
	out[strcspn(out, "\n")] = '\0';
	return 0;
}

/*
 * Whether the handler may remove target <wwn>, whose name lb_name_ours()
 * accepts and whose LUNs link to no backstore but ours (lb_count_links()).
 * It must look like one the handler builds: no TPG but tpgt_1, and on it
 * the nexus we generate, or no nexus at all. A target is left with no
 * nexus only by a handler stopped between creating the TPG and writing
 * the nexus; a mhVTL backstore linked from it, or nothing at all, is no
 * sign of anyone else. A nexus that cannot be read counts as foreign.
 * Returns NULL if ours, otherwise why not.
 */
static const char *lb_target_foreign(const char *wwn)
{
	char tdir[512], tpg[1024], cur[128], want[80];
	const char *why = NULL;
	struct dirent *e;
	DIR *d;

	lb_expected_nexus(wwn, want, sizeof(want));
	snprintf(tdir, sizeof(tdir), CONFIGFS_TARGET "/loopback/%s", wwn);
	d = opendir(tdir);
	if (!d)
		return "cannot be read";
	while (!why && (e = readdir(d))) {
		if (strncmp(e->d_name, "tpgt_", 5))
			continue;
		if (strcmp(e->d_name, "tpgt_1")) {
			why = "has a TPG mhVTL does not create";
			break;
		}
		snprintf(tpg, sizeof(tpg), "%s/%s", tdir, e->d_name);
		if (lb_read_nexus(tpg, cur, sizeof(cur)) < 0)
			why = "has a nexus that cannot be read";
		else if (cur[0] && strcmp(cur, want))
			why = "has a nexus that is not mhVTL's";
	}
	closedir(d);
	return why;
}

/* device.conf as read once by lb_prune() */
static struct fab_topology lb_plan_topo;
static int lb_plan_ok;

static void lb_plan_load(void)
{
	char err[256] = "";

	lb_plan_ok = lb_read_topology(&lb_plan_topo, err, sizeof(err)) == 0;
	if (!lb_plan_ok)
		MHVTL_ERR("%s: %s: keeping the loopback LUNs left by an earlier run as they are",
			  device_conf, err);
}

enum lb_verdict { LB_KEEP, LB_STALE, LB_UNKNOWN };

/*
 * Is backstore <bs> (minor) on LUN <lun> of target <wwn> where the plan
 * puts it? Stale only if the plan was read and clearly puts it elsewhere
 * or not at all; unknown if the plan, or this device's part of it, could
 * not be worked out.
 */
static enum lb_verdict lb_plan_verdict(int minor, const char *bs,
				       const char *wwn, unsigned lun,
				       char *err, size_t elen)
{
	static struct fab_target t;
	char pwwn[80];
	int i, l, listed = 0;

	if (!lb_plan_ok) {
		snprintf(err, elen, "no plan from device.conf (see above)");
		return LB_UNKNOWN;
	}
	for (i = 0; i < lb_plan_topo.n; i++)
		if (lb_plan_topo.devs[i].id == minor)
			listed = 1;
	if (!listed)
		return LB_STALE;
	l = fab_device_lun(&lb_plan_topo, minor, &t, err, elen);
	if (l < 0)
		return LB_UNKNOWN;
	if (t.id >= MAX_DEVICES) {
		snprintf(err, elen, "library %ld: ID not below %d", t.id,
			 MAX_DEVICES);
		return LB_UNKNOWN;
	}
	lb_name((unsigned)t.id, 0, pwwn, sizeof(pwwn));
	if (strcmp(pwwn, wwn) || (unsigned)l != lun)
		return LB_STALE;
	for (i = 0; i < t.n_luns; i++)
		if (t.luns[i].lun == (unsigned)l)
			return strcmp(t.luns[i].backstore, bs) ? LB_STALE : LB_KEEP;
	return LB_STALE;
}

/*
 * Remove our loopback targets, or with keep set only what device.conf no
 * longer places there. A target is ours if lb_name_ours() and none of its
 * LUNs links to a backstore that is not ours: a target someone else
 * manages under such a name, or with another nexus, is left alone. With
 * keep, a LUN stays if it is where device.conf puts its backstore, so a
 * restarted handler reuses it, as it reuses the backstore, and the host
 * keeps its device nodes; it also stays when device.conf cannot be read
 * or does not place that device (lb_plan_verdict()). Call with lb_lock
 * held, and with no LUN being mapped.
 */
static void lb_prune(int keep, const char *why)
{
	char tdir[512], ldir[1024], lun[1536], link[2048], bs[FAB_BS_MAX];
	char err[256];
	DIR *top, *td, *ld, *ud;
	struct dirent *e, *te, *le, *ue;
	struct stat st;

	if (keep)
		lb_plan_load();
	top = opendir(CONFIGFS_TARGET "/loopback");
	while (top && (e = readdir(top))) {
		int ours, others, left = 0;
		const char *foreign;

		if (!lb_name_ours(e->d_name))
			continue;
		lb_count_links(e->d_name, &ours, &others);
		if (others) {
			MHVTL_ERR("Loopback target %s has LUNs that are not mhVTL's, leaving it alone",
				  e->d_name);
			continue;
		}
		foreign = lb_target_foreign(e->d_name);
		if (foreign) {
			MHVTL_ERR("Loopback target %s %s, leaving it alone",
				  e->d_name, foreign);
			continue;
		}
		snprintf(tdir, sizeof(tdir), CONFIGFS_TARGET "/loopback/%s",
			 e->d_name);
		td = opendir(tdir);
		while (td && (te = readdir(td))) {
			int tleft = 0;

			if (strncmp(te->d_name, "tpgt_", 5))
				continue;
			snprintf(ldir, sizeof(ldir), "%s/%s/lun", tdir, te->d_name);
			ld = opendir(ldir);
			while (ld && (le = readdir(ld))) {
				int minor = -1, links = 0;
				unsigned n;

				if (strncmp(le->d_name, "lun_", 4))
					continue;
				snprintf(lun, sizeof(lun), "%s/%s", ldir, le->d_name);
				ud = opendir(lun);
				while (ud && (ue = readdir(ud))) {
					snprintf(link, sizeof(link), "%s/%s", lun,
						 ue->d_name);
					if (lstat(link, &st) == 0 &&
					    S_ISLNK(st.st_mode)) {
						links++;
						minor = lb_link_minor(link, bs,
								      sizeof(bs));
					}
				}
				if (ud)
					closedir(ud);
				if (keep && links == 1 && minor >= 0 &&
				    !strcmp(te->d_name, "tpgt_1") &&
				    sscanf(le->d_name, "lun_%u", &n) == 1) {
					enum lb_verdict v;

					err[0] = '\0';
					v = lb_plan_verdict(minor, bs, e->d_name,
							    n, err, sizeof(err));
					if (v == LB_UNKNOWN)
						MHVTL_ERR("Keeping %s/%s/%s (%s) as it is: %s",
							  e->d_name, te->d_name,
							  le->d_name, bs, err);
					if (v != LB_STALE) {
						tleft++;
						continue;
					}
				}
				MHVTL_LOG("Removing %s/%s/%s (%s)", e->d_name,
					  te->d_name, le->d_name, why);
				lb_rm_lun(lun, minor);
			}
			if (ld)
				closedir(ld);
			left += tleft;
			if (tleft)
				continue;
			/* The nexus goes with the TPG */
			snprintf(ldir, sizeof(ldir), "%s/%s", tdir, te->d_name);
			if (rmdir(ldir) < 0)
				MHVTL_ERR("rmdir %s: %s", ldir, strerror(errno));
		}
		if (td)
			closedir(td);
		if (left) {
			MHVTL_LOG("Keeping loopback target %s with %d LUN(s)",
				  e->d_name, left);
			continue;
		}
		MHVTL_LOG("Removing loopback target %s (%s)", e->d_name, why);
		if (rmdir(tdir) < 0)
			MHVTL_ERR("rmdir %s: %s", tdir, strerror(errno));
	}
	if (top)
		closedir(top);
}

/*
 * Take lb_lock from a worker. Whoever holds it may be waiting on configfs
 * while a LUN scan runs, and the scan, or the host's error handling after
 * a command times out, waits for commands on any LUN of the host. So keep
 * relaying this device's commands (its LUN may already be mapped) until
 * the lock is ours.
 */
static void lb_lock_relaying(struct handler_device *d, int dev_fd)
{
	while (pthread_mutex_trylock(&lb_lock)) {
		struct pollfd pfd = { .fd = dev_fd, .events = POLLIN };
		int ret = poll(&pfd, 1, 10);

		if (d->daemon_lost)
			fail_batch(d);
		else if (ret > 0)
			relay_one_batch(d);
	}
}

/*
 * A LUN is about to be mapped: refuse once shutdown has begun, otherwise
 * count it so shutdown waits for it before removing the targets.
 */
static int lb_map_begin(struct handler_device *d, int dev_fd)
{
	int ret = -1;

	lb_lock_relaying(d, dev_fd);
	if (!lb_stopping) {
		lb_mapping++;
		ret = 0;
	}
	pthread_mutex_unlock(&lb_lock);
	return ret;
}

static void lb_map_end(struct handler_device *d, int dev_fd)
{
	lb_lock_relaying(d, dev_fd);
	lb_mapping--;
	pthread_cond_broadcast(&lb_cond);
	pthread_mutex_unlock(&lb_lock);
}

/* Is the host's SCSI device for LUN <lun> of target <wwn> there? */
static int lb_sdev_present(const char *wwn, unsigned lun)
{
	char path[512], addr[64];
	unsigned host, tpgt;

	snprintf(path, sizeof(path),
		 CONFIGFS_TARGET "/loopback/%s/tpgt_1/address", wwn);
	if (configfs_read(path, addr, sizeof(addr)) < 0 ||
	    sscanf(addr, "%u:0:%u", &host, &tpgt) != 2)
		return 0;
	snprintf(path, sizeof(path), "/sys/bus/scsi/devices/%u:0:%u:%u",
		 host, tpgt, lun);
	return access(path, F_OK) == 0;
}

/*
 * Find the target and LUN of device d in device.conf and create the target
 * if it is not there yet; a failed attempt removes what it created.
 * Called between lb_map_begin() and lb_map_end().
 */
static int lb_place(struct handler_device *d, int dev_fd)
{
	char err[256], path[512], tpg[600], npath[640], nexus[80], cur[128];
	char bs[FAB_BS_MAX];
	int made_target = 0, made_tpg = 0, ours, others, rc;
	unsigned tid, lun;

	lb_lock_relaying(d, dev_fd);
	if (lb_lookup(d->minor, &tid, &lun, bs, sizeof(bs), err,
		      sizeof(err)) < 0) {
		MHVTL_ERR("[%s] not presented on this host: %s: %s", d->bs_name,
			  device_conf, err);
		goto fail;
	}
	lb_name(tid, 0, d->lb_wwn, sizeof(d->lb_wwn));
	lb_name(tid, 1, nexus, sizeof(nexus));
	d->lb_lun = lun;

	snprintf(path, sizeof(path), CONFIGFS_TARGET "/loopback/%s", d->lb_wwn);
	snprintf(tpg, sizeof(tpg), "%s/tpgt_1", path);
	snprintf(npath, sizeof(npath), "%s/nexus", tpg);
	if (mkdir(path, 0755) == 0) {
		made_target = 1;
	} else if (errno != EEXIST) {
		MHVTL_ERR("[%s] mkdir %s: %s", d->bs_name, path, strerror(errno));
		goto fail;
	} else {
		/*
		 * Ours only if another worker of this handler, or an earlier
		 * run that lb_prune() kept, built it: our nexus on tpgt_1 and
		 * no LUN linking anything else. An empty one is not ours
		 * either: lb_prune() removed those at startup, and ours get
		 * their nexus before lb_lock is released.
		 */
		rc = lb_read_nexus(tpg, cur, sizeof(cur));
		lb_count_links(d->lb_wwn, &ours, &others);
		if (rc < 0 || others || strcmp(cur, nexus)) {
			MHVTL_ERR("[%s] not presented on this host: loopback target %s is not mhVTL's (%s)",
				  d->bs_name, d->lb_wwn,
				  others ? "LUNs linking other backstores" :
				  rc < 0 ? "nexus cannot be read" :
				  cur[0] ? "another nexus" : "no nexus");
			goto fail;
		}
		pthread_mutex_unlock(&lb_lock);
		return 0;
	}
	if (mkdir(tpg, 0755) < 0) {
		MHVTL_ERR("[%s] mkdir %s: %s", d->bs_name, tpg, strerror(errno));
		goto undo;
	}
	made_tpg = 1;
	if (configfs_write(npath, nexus) < 0) {
		MHVTL_ERR("[%s] nexus %s for %s: %s", d->bs_name, nexus,
			  d->lb_wwn, strerror(errno));
		goto undo;
	}
	pthread_mutex_unlock(&lb_lock);
	return 0;

undo:
	if (made_tpg && rmdir(tpg) < 0)
		MHVTL_ERR("rmdir %s: %s", tpg, strerror(errno));
	if (made_target && rmdir(path) < 0)
		MHVTL_ERR("rmdir %s: %s", path, strerror(errno));
fail:
	d->lb_wwn[0] = '\0';
	pthread_mutex_unlock(&lb_lock);
	return -1;
}

/* ---- Per-device worker thread ---- */

/*
 * LIO fails a command not completed within cmd_time_out (30 s by default).
 * Use the longest command timeout the daemons report. LIO refuses a write
 * to the attribute while the backstore is exported.
 */
static void set_cmd_time_out(const struct handler_device *d)
{
	char path[512], want[16], have[16] = "unknown";

	snprintf(path, sizeof(path),
		 CONFIGFS_TARGET "/core/user_0/%s/attrib/cmd_time_out", d->bs_name);
	snprintf(want, sizeof(want), "%d", MHVTL_LONG_CMD_TIMEOUT);

	/* A reused backstore may already have the value */
	if (configfs_read(path, have, sizeof(have)) == 0 &&
	    atoi(have) == MHVTL_LONG_CMD_TIMEOUT)
		return;
	have[strcspn(have, "\n")] = '\0';
	if (configfs_write(path, want) == 0)
		return;

	MHVTL_ERR("[%s] cmd_time_out is %s, cannot set it to %s seconds: %s. "
		  "LIO fails a command that takes longer than cmd_time_out. "
		  "An exported backstore takes a new value only after mhvtl "
		  "is stopped and started again",
		  d->bs_name, have, want, strerror(errno));
}

static void *device_worker(void *arg)
{
	struct handler_device *d = arg;
	char path[512], value[128];
	int dev_fd;
	int reused = 0, existed;

	MHVTL_LOG("[%s] Worker started", d->bs_name);

	/*
	 * Step 1: Create and configure backstore.
	 */
	snprintf(path, sizeof(path),
		 CONFIGFS_TARGET "/core/user_0/%s", d->bs_name);
	existed = mkdir(path, 0755) < 0;
	if (existed && errno != EEXIST) {
		MHVTL_ERR("[%s] mkdir backstore: %s", d->bs_name, strerror(errno));
		goto err;
	}

	/*
	 * A backstore left by an earlier daemon for this minor is still
	 * enabled. LIO accepts only "1" for enable and refuses it on a
	 * configured device (target_dev_enable_store() and
	 * target_configure_device()), so reuse the backstore as it is.
	 */
	snprintf(path, sizeof(path),
		 CONFIGFS_TARGET "/core/user_0/%s/enable", d->bs_name);
	if (configfs_read(path, value, sizeof(value)) < 0)
		value[0] = '\0';
	if (value[0] == '1') {
		reused = 1;
		MHVTL_LOG("[%s] Backstore already enabled, reusing it",
			  d->bs_name);
		set_cmd_time_out(d);
		goto wait_uio;
	}

	/*
	 * One that was never enabled (a worker that failed or was killed
	 * before step 2) may already hold the APTPL registrations: replaying
	 * them again would register every initiator twice. Start afresh, but
	 * only when it reads back as disabled.
	 */
	if (existed && value[0] != '0') {
		MHVTL_ERR("[%s] backstore exists but is neither enabled nor disabled",
			  d->bs_name);
		goto err;
	}
	if (existed) {
		snprintf(path, sizeof(path),
			 CONFIGFS_TARGET "/core/user_0/%s", d->bs_name);
		if (rmdir(path) < 0 || mkdir(path, 0755) < 0) {
			MHVTL_ERR("[%s] recreate backstore: %s",
				  d->bs_name, strerror(errno));
			goto err;
		}
	}

	snprintf(path, sizeof(path),
		 CONFIGFS_TARGET "/core/user_0/%s/control", d->bs_name);
	snprintf(value, sizeof(value), "dev_config=mhvtl/%u",
		 d->minor);
	configfs_write(path, value);
	configfs_write(path, "dev_size=1048576");
	configfs_write(path, "hw_block_size=512");
	snprintf(value, sizeof(value), "dev_type=%d", d->dev_type);
	configfs_write(path, value);

	set_cmd_time_out(d);

	/*
	 * LIO names its PR state file aptpl_<vpd_unit_serial>. Set it
	 * before the LUN is linked: LIO refuses changes once exported.
	 * INQUIRY VPD pages still come from the daemon.
	 */
	snprintf(path, sizeof(path),
		 CONFIGFS_TARGET "/core/user_0/%s/wwn/vpd_unit_serial",
		 d->bs_name);
	if (conf_unit_serial(d->minor, d->dev_type, value, sizeof(value)) < 0)
		MHVTL_ERR("[%s] no unit serial for minor %u in %s",
			  d->bs_name, d->minor, device_conf);
	else if (strchr(value, '/'))
		/* LIO builds "%s/pr/aptpl_%s" without sanitising the serial */
		MHVTL_ERR("[%s] unit serial '%s' contains '/', not set",
			  d->bs_name, value);
	else if (configfs_write(path, value) < 0)
		MHVTL_ERR("[%s] vpd_unit_serial '%s': %s",
			  d->bs_name, value, strerror(errno));
	else
		replay_aptpl(d->bs_name, value);

	MHVTL_LOG("[%s] Backstore configured", d->bs_name);

	/*
	 * Step 2: Enable backstore.
	 * The main thread holds the netlink socket. The enable write
	 * sends a netlink notification which the main thread receives.
	 * We're in a worker thread, so we don't hold the socket —
	 * no deadlock. Same pattern as tcmu-runner.
	 */
	snprintf(path, sizeof(path),
		 CONFIGFS_TARGET "/core/user_0/%s/enable", d->bs_name);
	if (configfs_write(path, "1") < 0) {
		MHVTL_ERR("[%s] enable failed: %s", d->bs_name, strerror(errno));
		goto err;
	}

wait_uio:
	/* Wait for main thread to process netlink and set tcmu_dev */
	{
		int waited = 0;
		while (!d->tcmu_dev && waited < 15 && running && d->active) {
			usleep(200000);
			waited++;
		}
	}

	if (!d->tcmu_dev) {
		MHVTL_ERR("[%s] UIO device not discovered", d->bs_name);
		goto err;
	}

	dev_fd = tcmu_dev_get_fd(d->tcmu_dev);
	MHVTL_LOG("[%s] Connected to UIO (dev_fd=%d)", d->bs_name, dev_fd);

	/*
	 * Step 3: Send REGISTER_OK so daemon enters its poll loop.
	 * This must happen BEFORE LUN mapping because LUN mapping
	 * triggers a SCSI bus rescan which sends INQUIRYs that
	 * need to be relayed to the daemon.
	 */
	{
		struct tcmu_msg_hdr ok = { .type = MSG_REGISTER_OK, .data_len = 0 };
		send_msg(d->daemon_fd, &ok, sizeof(ok));
	}

	/* Give daemon a moment to enter its poll loop */
	usleep(500000);

	/*
	 * Step 4: Map LUN.
	 * We handle INQUIRY on the UIO ring while the symlink blocks.
	 * The symlink is done inline because we're in a worker thread —
	 * the main thread continues processing netlink events.
	 */
	if (loopback && lb_map_begin(d, dev_fd) < 0) {
		MHVTL_LOG("[%s] Shutting down, LUN not mapped", d->bs_name);
	} else if (loopback && !(reused && d->lun_mapped) && lb_place(d, dev_fd) < 0) {
		d->lun_mapped = 0;
		lb_map_end(d, dev_fd);
	} else if (loopback) {
		char lun_dir[512], link_path[512], bs_path[512];
		unsigned lun_idx = d->lb_lun;

		snprintf(lun_dir, sizeof(lun_dir),
			 CONFIGFS_TARGET "/loopback/%s/tpgt_1/lun/lun_%u",
			 d->lb_wwn, lun_idx);
		if (mkdir(lun_dir, 0755) < 0 && errno != EEXIST) {
			MHVTL_ERR("[%s] mkdir %s: %s", d->bs_name, lun_dir,
				  strerror(errno));
			d->lun_mapped = 0;
			lb_map_end(d, dev_fd);
			goto mapped;
		}

		snprintf(link_path, sizeof(link_path), "%s/%s", lun_dir, d->bs_name);
		snprintf(bs_path, sizeof(bs_path),
			 CONFIGFS_TARGET "/core/user_0/%s", d->bs_name);

		/* A reused backstore is still mapped. Keep the LUN, so the
		 * host keeps its st and sg nodes for the drive; also one that
		 * an earlier handler mapped where device.conf puts it
		 * (lb_prune()). If the daemon died during the scan, the host
		 * has no device for the LUN: map it again so the host scans
		 * it again. */
		struct stat lst;
		if (reused && lstat(link_path, &lst) == 0 && S_ISLNK(lst.st_mode) &&
		    (d->lun_mapped || lb_sdev_present(d->lb_wwn, lun_idx))) {
			MHVTL_LOG("[%s] LUN %u of %s already mapped", d->bs_name,
				  lun_idx, d->lb_wwn);
			d->lun_mapped = 1;
			lb_map_end(d, dev_fd);
			goto mapped;
		}

		/*
		 * A link of ours left on this LUN (the scan did not finish) is
		 * removed, while this worker serves the ring the removal waits
		 * on. Another backstore on this LUN is left alone: its device
		 * may be in use, so this one is not mapped.
		 */
		char held[256] = "";
		DIR *ld = opendir(lun_dir);
		if (ld) {
			struct dirent *le;
			while ((le = readdir(ld)) != NULL) {
				struct lb_op op = { .kind = LB_UNLINK };
				struct stat st;
				char obs[FAB_BS_MAX] = "";

				snprintf(op.path, sizeof(op.path), "%s/%s",
					 lun_dir, le->d_name);
				if (lstat(op.path, &st) < 0 || !S_ISLNK(st.st_mode))
					continue;
				if (lb_link_minor(op.path, obs, sizeof(obs)) !=
				    (int)d->minor || strcmp(obs, d->bs_name)) {
					snprintf(held, sizeof(held), "%s",
						 obs[0] ? obs : le->d_name);
					continue;
				}
				if (lb_op_serving(d, dev_fd, &op, 1) < 0)
					snprintf(held, sizeof(held),
						 "a link it cannot remove (%s)",
						 strerror(op.err));
			}
			closedir(ld);
		}
		if (held[0]) {
			MHVTL_ERR("[%s] LUN %u of %s already holds %s, not mapped",
				  d->bs_name, lun_idx, d->lb_wwn, held);
			d->lun_mapped = 0;
			lb_map_end(d, dev_fd);
			goto mapped;
		}

		/*
		 * The symlink triggers INQUIRY, which the helper thread waits
		 * for while this worker relays it to the daemon (REGISTER_OK
		 * was sent above + 500 ms wait).
		 */
		struct lb_op lma = { .kind = LB_SYMLINK };
		snprintf(lma.path, sizeof(lma.path), "%s", link_path);
		snprintf(lma.target, sizeof(lma.target), "%s", bs_path);
		lb_op_serving(d, dev_fd, &lma, 1);

		/*
		 * Shutdown began while linking: take the link back, so
		 * nothing appears after the handler removed the targets.
		 */
		if (lma.result == 0) {
			int stopping;

			lb_lock_relaying(d, dev_fd);
			stopping = lb_stopping;
			pthread_mutex_unlock(&lb_lock);
			if (stopping) {
				struct lb_op undo = { .kind = LB_UNLINK };

				snprintf(undo.path, sizeof(undo.path), "%s",
					 link_path);
				if (lb_op_serving(d, dev_fd, &undo, 1) < 0)
					MHVTL_ERR("[%s] LUN %u of %s stays linked: %s",
						  d->bs_name, lun_idx, d->lb_wwn,
						  strerror(undo.err));
				lma.result = -1;
				lma.err = ECANCELED;
			}
		}

		if (lma.result == 0)
			MHVTL_LOG("[%s] Mapped LUN %u of %s",
				   d->bs_name, lun_idx, d->lb_wwn);
		else if (lma.err == ECANCELED)
			MHVTL_LOG("[%s] Shutting down, LUN %u of %s not mapped",
				  d->bs_name, lun_idx, d->lb_wwn);
		else
			MHVTL_ERR("[%s] LUN mapping failed: %s", d->bs_name,
				  strerror(lma.err));
		d->lun_mapped = lma.result == 0 && !d->daemon_lost;
		lb_map_end(d, dev_fd);
	}

mapped:
	d->ready = 1;
	MHVTL_LOG("[%s] Device ready — relaying CDBs", d->bs_name);

	/*
	 * Step 4: CDB relay loop.
	 * Read CDB from UIO ring, send to daemon, get response, complete.
	 */
	while (running && d->active && !d->daemon_lost) {
		struct pollfd pfd[2] = {
			{ .fd = dev_fd, .events = POLLIN },
			{ .fd = d->daemon_fd, .events = POLLIN },
		};
		int ret = poll(pfd, 2, 1000);
		if (ret <= 0)
			continue;
		/* The daemon only writes in reply to a CDB, so anything on
		 * its socket between commands means it has gone. */
		if (pfd[1].revents) {
			MHVTL_LOG("[%s] Daemon closed its socket", d->bs_name);
			d->daemon_lost = 1;
			stop_daemon_socket(d);
			break;
		}
		if (pfd[0].revents)
			relay_one_batch(d);
	}

	/* The daemon is gone, or the handler is stopping. Keep the ring
	 * serviced until main() stops this worker: before it starts the
	 * next one, or at shutdown after it has removed the LUNs. */
	if (d->ready && (d->daemon_lost || !running))
		serve_without_daemon(d, dev_fd);

err:
	MHVTL_LOG("[%s] Worker exiting", d->bs_name);
	pthread_mutex_lock(&d->lock);
	if (d->daemon_fd >= 0) {
		close(d->daemon_fd);
		d->daemon_fd = -1;
	}
	pthread_mutex_unlock(&d->lock);
	d->active = 0;
	return NULL;
}

/* ---- Signal handler ---- */

static void sighandler(int sig) { running = 0; }

/* ---- Create shared infrastructure ---- */

static int create_infrastructure(const char *conf_path)
{
	char path[512];
	FILE *fp;
	char line[256];
	const char *env = getenv("MHVTL_TCMU_LOOPBACK");
	int have_conf;

	snprintf(device_conf, sizeof(device_conf), "%s", conf_path);

	/* Create HBA */
	snprintf(path, sizeof(path), CONFIGFS_TARGET "/core/user_0");
	mkdir(path, 0755);

	/*
	 * Target names start with the first NAA in device.conf, its last two
	 * bytes left out: lb_name() puts the library ID there.
	 */
	lb_prefix[0] = '\0';
	lb_legacy[0] = '\0';
	fp = fopen(conf_path, "r");
	have_conf = fp != NULL;
	while (fp && fgets(line, sizeof(line), fp)) {
		char naa[64], *dst = lb_prefix;

		if (sscanf(line, " NAA: %63s", naa) != 1)
			continue;
		dst += sprintf(dst, "naa.");
		for (char *p = naa; *p && dst < lb_prefix + sizeof(lb_prefix) - 1; p++)
			if (*p != ':')
				*dst++ = *p;
		*dst = '\0';
		snprintf(lb_legacy, sizeof(lb_legacy), "%s", lb_prefix);
		if (strlen(lb_prefix) > 8)
			lb_prefix[strlen(lb_prefix) - 4] = '\0';
		else
			lb_prefix[0] = '\0';
		break;
	}
	if (fp)
		fclose(fp);

	/*
	 * The loopback targets present the devices on this host. A host that
	 * only exports them to remote initiators (mhvtl-fabrics) can turn it
	 * off; then no LUN is mapped.
	 */
	loopback = 0;
	if (env && (!strcasecmp(env, "no") || !strcmp(env, "0") ||
		    !strcasecmp(env, "false") || !strcasecmp(env, "off"))) {
		MHVTL_LOG("Loopback disabled (MHVTL_TCMU_LOOPBACK=%s)", env);
		return 0;
	}
	if (env && strcasecmp(env, "yes") && strcmp(env, "1") &&
	    strcasecmp(env, "true") && strcasecmp(env, "on"))
		MHVTL_ERR("MHVTL_TCMU_LOOPBACK=%s not understood; loopback stays on",
			  env);

	if (!lb_prefix[0]) {
		MHVTL_ERR("No NAA found in %s%s", conf_path,
			  have_conf ? "" : " (cannot open it)");
		return -1;
	}

	/* Targets are created as their devices register (lb_place()) */
	snprintf(path, sizeof(path), CONFIGFS_TARGET "/loopback");
	mkdir(path, 0755);
	loopback = 1;

	MHVTL_LOG("Infrastructure created: loopback targets %s00<ID>", lb_prefix);
	return 0;
}

/* ---- Main ---- */

static void usage(const char *prog)
{
	fprintf(stderr, "Usage: %s [-d] [-v level] [-F] [-c config_path]\n", prog);
}

int main(int argc, char *argv[])
{
	int opt, foreground = 0, listen_fd, i;
	char conf_path[512] = MHVTL_CONFIG_PATH "/device.conf";
	struct sockaddr_un addr;
	struct sigaction sa;

	setbuf(stdout, NULL);

	while ((opt = getopt(argc, argv, "dv:Fc:")) != -1) {
		switch (opt) {
		case 'd': debug = 1; verbose = 9; foreground = 1; break;
		case 'v': verbose = atoi(optarg); break;
		case 'F': foreground = 1; break;
		case 'c': strncpy(conf_path, optarg, sizeof(conf_path) - 1); break;
		default: usage(argv[0]); exit(1);
		}
	}

	openlog("mhvtl_tcmu_handler", LOG_PID, LOG_DAEMON);

	/* Only run when TCMU backend is configured */
	{
		const char *backend = getenv("MHVTL_BACKEND");
		if (!backend || strcmp(backend, "tcmu") != 0) {
			MHVTL_LOG("Backend is '%s', not 'tcmu' — exiting",
				   backend ? backend : "unset");
			return 0;
		}
	}

	/* Initialize device array */
	for (i = 0; i < MAX_DEVICES; i++) {
		devices[i].daemon_fd = -1;
		pthread_mutex_init(&devices[i].lock, NULL);
	}

	/* Create shared infrastructure */
	if (create_infrastructure(conf_path) < 0)
		exit(1);

	create_pr_dir();

	/* Initialize libtcmu — ALL subtypes use name "mhvtl" */
	struct tcmulib_handler handler = {
		.name     = "mhvtl",
		.subtype  = "mhvtl",  /* prefix match: matches mhvtl10, mhvtl11, etc. */
		.cfg_desc = "mhvtl TCMU handler",
		.added    = dev_added,
		.removed  = dev_removed,
	};

	tcmu_ctx = tcmulib_initialize(&handler, 1);
	if (!tcmu_ctx) {
		MHVTL_ERR("tcmulib_initialize failed");
		exit(1);
	}
	master_fd = tcmulib_get_master_fd(tcmu_ctx);
	MHVTL_LOG("libtcmu initialized (master_fd=%d)", master_fd);

	/*
	 * What an earlier handler left: keep the LUNs that are where
	 * device.conf puts them, remove the rest (all of them if loopback is
	 * off). Done now that libtcmu holds the existing backstores, so
	 * lb_rm_lun() can fail the commands their rings still hold, and
	 * before any daemon registers.
	 */
	pthread_mutex_lock(&lb_lock);
	lb_prune(loopback, "left by an earlier run");
	pthread_mutex_unlock(&lb_lock);

	/* Set up signal handlers */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sighandler;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	/* Create listen socket */
	unlink(TCMU_SOCK_PATH);
	mkdir("/run/mhvtl", 0755);
	listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (listen_fd < 0) {
		MHVTL_ERR("socket: %s", strerror(errno));
		exit(1);
	}
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	strncpy(addr.sun_path, TCMU_SOCK_PATH, sizeof(addr.sun_path) - 1);
	if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		MHVTL_ERR("bind: %s", strerror(errno));
		exit(1);
	}
	listen(listen_fd, 16);
	MHVTL_LOG("Listening on %s", TCMU_SOCK_PATH);

	if (!foreground && daemon(0, 0) < 0) {
		perror("daemon");
		exit(1);
	}

	/* Main loop: accept connections + process netlink */
	while (running) {
		struct pollfd pfds[2];
		pfds[0].fd = listen_fd;
		pfds[0].events = POLLIN;
		pfds[1].fd = master_fd;
		pfds[1].events = POLLIN;

		int ret = poll(pfds, 2, 1000);
		if (ret < 0) {
			if (errno == EINTR) continue;
			break;
		}

		/* Process netlink events (device add/remove) */
		if (pfds[1].revents & POLLIN)
			tcmulib_master_fd_ready(tcmu_ctx);

		/* Accept new daemon connection */
		if (pfds[0].revents & POLLIN) {
			int client_fd = accept(listen_fd, NULL, NULL);
			if (client_fd < 0) continue;

			/* Read registration message */
			struct tcmu_msg_register reg;
			if (recv_msg(client_fd, &reg, sizeof(reg)) < 0) {
				close(client_fd);
				continue;
			}

			if (reg.hdr.type != MSG_REGISTER ||
			    reg.minor >= MAX_DEVICES) {
				struct tcmu_msg_hdr err = {
					.type = MSG_REGISTER_ERR, .data_len = 0 };
				send_msg(client_fd, &err, sizeof(err));
				close(client_fd);
				continue;
			}

			struct handler_device *d = &devices[reg.minor];

			/* A new daemon for this minor means the old one has
			 * exited. Stop the old worker, which is failing
			 * commands in its place. */
			if (d->thread) {
				d->active = 0;
				stop_daemon_socket(d);
				pthread_join(d->thread, NULL);
				d->thread = 0;
			}

			pthread_mutex_lock(&d->lock);
			d->active = 1;
			d->daemon_fd = client_fd;
			d->minor = reg.minor;
			d->dev_type = reg.dev_type;
			d->channel = reg.channel;
			d->target = reg.target;
			d->lun = reg.lun;
			strncpy(d->bs_name, reg.bs_name, sizeof(d->bs_name) - 1);
			d->ready = 0;
			d->daemon_lost = 0;
			pthread_mutex_unlock(&d->lock);

			MHVTL_LOG("Daemon registered: %s (minor=%u, type=%d, %u:%u:%u)",
				   d->bs_name, d->minor, d->dev_type,
				   d->channel, d->target, d->lun);

			/* Start worker thread */
			int rc = pthread_create(&d->thread, NULL, device_worker, d);
			if (rc != 0) {
				MHVTL_ERR("[%s] cannot start worker: %s",
					  d->bs_name, strerror(rc));
				struct tcmu_msg_hdr err = {
					.type = MSG_REGISTER_ERR, .data_len = 0 };
				send_msg(client_fd, &err, sizeof(err));
				pthread_mutex_lock(&d->lock);
				close(client_fd);
				d->daemon_fd = -1;
				d->active = 0;
				pthread_mutex_unlock(&d->lock);
				d->thread = 0;
			}
		}
	}

	MHVTL_LOG("Shutting down — waiting for workers ...");

	/* Stop taking registrations: a daemon restarting now must wait for
	 * the next handler, not register with this one while it tears the
	 * backstores down. */
	close(listen_fd);
	unlink(TCMU_SOCK_PATH);

	/* Shut the daemon sockets down so worker threads leave their relay
	 * loops. They keep failing commands until the LUNs are removed
	 * below. */
	for (i = 0; i < MAX_DEVICES; i++)
		stop_daemon_socket(&devices[i]);

	/*
	 * Remove the LUNs while the workers still service the rings.
	 * Removing a LUN removes the host's SCSI device, which waits for
	 * every command it has outstanding. A command left in a ring
	 * nobody reads would hold that up until cmd_time_out.
	 */
	pthread_mutex_lock(&lb_lock);
	lb_stopping = 1;
	{
		/*
		 * No LUN is linked from now on (LB_SYMLINK checks lb_stopping,
		 * and a mapper that linked meanwhile takes its link back).
		 * Wait for the mappings under way, which the workers keep
		 * relaying, before removing the targets. This wait, not the
		 * whole shutdown, gives up after LB_DRAIN_SEC, which leaves
		 * room in the unit's TimeoutStopSec (10 s) for the rest; the
		 * targets are then left to the next start, whose lb_prune()
		 * removes or keeps them.
		 */
		struct timespec ts;

		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += LB_DRAIN_SEC;
		while (lb_mapping > 0 &&
		       pthread_cond_timedwait(&lb_cond, &lb_lock, &ts) != ETIMEDOUT)
			;
		if (lb_mapping > 0)
			MHVTL_ERR("%d LUN mapping(s) still under way after %d s, leaving the loopback targets to the next start",
				  lb_mapping, LB_DRAIN_SEC);
		else
			lb_prune(0, "shutdown");
	}
	pthread_mutex_unlock(&lb_lock);

	/*
	 * Block the backstores before stopping the workers. A command that
	 * still reaches a ring, say for a LUN mapped after the removal
	 * above, gets BUSY instead of waiting in a ring nobody reads:
	 * tcmulib_close() waits for every ring to be empty.
	 */
	for (i = 0; i < MAX_DEVICES; i++) {
		char path[512];
		if (!devices[i].bs_name[0])
			continue;
		snprintf(path, sizeof(path),
			 CONFIGFS_TARGET "/core/user_0/%s/action/block_dev",
			 devices[i].bs_name);
		configfs_write(path, "1");
	}

	/* Join all worker threads — ensures no thread is using
	 * tcmu_dev or configfs when we tear them down */
	for (i = 0; i < MAX_DEVICES; i++)
		devices[i].active = 0;
	for (i = 0; i < MAX_DEVICES; i++) {
		if (devices[i].thread) {
			pthread_join(devices[i].thread, NULL);
			devices[i].thread = 0;
		}
	}

	MHVTL_LOG("All workers stopped, cleaning configfs ...");

	/* Close libtcmu BEFORE configfs teardown — releases UIO fds
	 * which release target_core_user references */
	tcmulib_close(tcmu_ctx);
	tcmu_ctx = NULL;

	/* Disable and remove backstores */
	{
		char path[512];
		for (i = 0; i < MAX_DEVICES; i++) {
			if (!devices[i].bs_name[0])
				continue;

			snprintf(path, sizeof(path),
				 CONFIGFS_TARGET "/core/user_0/%s/enable",
				 devices[i].bs_name);
			configfs_write(path, "0");

			snprintf(path, sizeof(path),
				 CONFIGFS_TARGET "/core/user_0/%s",
				 devices[i].bs_name);
			rmdir(path);
		}

		/* Remove HBA */
		rmdir(CONFIGFS_TARGET "/core/user_0");
	}

	/* Remove the loopback fabric directory — this releases the
	 * tcm_loop module reference so rmmod can succeed. */
	rmdir(CONFIGFS_TARGET "/loopback");

	unlink(TCMU_SOCK_PATH);

	MHVTL_LOG("Shutdown complete — configfs cleaned");
	return 0;
}
