/*
 * Fabric provisioner (mhvtl-fabrics): exports the TCMU backstores that
 * mhvtl_tcmu_handler creates to remote initiators through a LIO fabric.
 *
 * Three parts, each usable on its own so they can be unit tested:
 *   - fabrics.conf and device.conf parsing (usr/fabrics_conf.c)
 *   - the LIO configfs apply / remove / status engine (usr/fabrics_cfs.c)
 *   - one struct fabric_ops per LIO fabric; iSCSI is the first
 *
 * Every fabric links its LUNs to the handler's TCMU user backstores by name
 * (core/user_0/lib<ID>, core/user_0/tape<ID>), never to a pscsi backstore.
 */
#ifndef _FABRICS_H_
#define _FABRICS_H_

#include <stdio.h>
#include <stddef.h>

/* RFC 7143 section 4.2.7.1: an iSCSI name is at most 223 bytes */
#define FAB_NAME_MAX		224
/* MAX_USER_LEN and MAX_PASS_LEN in LIO's iscsi_target_core.h: 256 with NUL */
#define FAB_SECRET_MAX		256
/*
 * RFC 7143 section 9.2.1: below 96 random bits (12 octets) a CHAP secret
 * needs IPsec; 128-bit (16 octet) secrets must be supported
 */
#define FAB_SECRET_MIN		12
#define FAB_SECRET_WARN		16
#define FAB_ADDR_MAX		64
#define FAB_BS_MAX		32

#define FAB_MAX_PORTALS		16
#define FAB_MAX_INITIATORS	32
#define FAB_MAX_TARGETS		32
#define FAB_MAX_LUNS		64	/* MAX_DEVICES in the handler */
#define FAB_MAX_DEVS		256
#define FAB_MAX_NETWORKS	32

/* ---- fabrics.conf ---- */

struct fab_portal {
	char	addr[FAB_ADDR_MAX];	/* numeric address, no brackets */
	int	port;
	int	ipv6;
};

/* An "Allowed network": address with the host bits clear, and prefix length */
struct fab_network {
	char	addr[FAB_ADDR_MAX];	/* canonical, from inet_ntop() */
	int	prefix;
	int	ipv6;
};

struct fab_auth {
	char	name[FAB_SECRET_MAX];
	char	secret[FAB_SECRET_MAX];
	char	mutual_name[FAB_SECRET_MAX];
	char	mutual_secret[FAB_SECRET_MAX];
};

struct fab_lun {
	unsigned	lun;
	char		backstore[FAB_BS_MAX];	/* lib<ID> or tape<ID> */
};

struct fab_target {
	long		id;		/* device.conf Library or Drive ID */
	int		line;		/* record line in fabrics.conf */
	char		wwn[FAB_NAME_MAX];	/* empty until fab_plan() */
	int		n_initiators;
	char		initiators[FAB_MAX_INITIATORS][FAB_NAME_MAX];
	/* "Initiator CHAP ..." lines; when all empty the record's apply */
	struct fab_auth	initiator_auth[FAB_MAX_INITIATORS];
	struct fab_auth	auth;
	/* Filled by fab_plan() from device.conf */
	int		n_luns;
	struct fab_lun	luns[FAB_MAX_LUNS];
	unsigned char demo_mode;
	unsigned char demo_seen; /* Flag: have seen demo mode in config */
};

struct fab_conf {
	int			iscsi;		/* an "iSCSI:" record was seen */
	char			base_name[FAB_NAME_MAX];	/* "" if not set */
	int			n_portals;
	struct fab_portal	portals[FAB_MAX_PORTALS];
	int			n_networks;	/* 0: no source address filter */
	struct fab_network	networks[FAB_MAX_NETWORKS];
	int			n_targets;
	struct fab_target	targets[FAB_MAX_TARGETS];
	int			has_secret;	/* any CHAP secret present */
};

/*
 * Parse fabrics.conf. Returns 0 on success, -1 with a message naming the line
 * in errbuf. Unknown records and fields are errors: a mistyped "Initiator
 * name" must not silently leave a library closed or, worse, open.
 */
int fab_conf_parse(FILE *fp, struct fab_conf *conf, char *errbuf, size_t errlen);

/* The CHAP credentials of initiator i of t: its own, else the record's */
const struct fab_auth *fab_initiator_auth(const struct fab_target *t, int i);

/* Whether t's target portal group requires CHAP: LIO sets it per TPG */
int fab_target_chap(const struct fab_target *t);

/* Write warnings about a parsed configuration to out, prefixed by path */
void fab_conf_warn(const struct fab_conf *conf, FILE *out, const char *path);

/*
 * An iSCSI name in the RFC 7143 section 4.2.7 iqn., eui. or naa. format, in
 * lower case; such a name is safe as a directory name
 */
int fab_valid_iscsi_name(const char *s);

/* ---- device.conf ---- */

struct fab_dev {
	long	id;
	int	is_library;
	long	lib_id;		/* drives only; -1 when standalone */
	int	slot;		/* drives only; drive slot in that library */
};

struct fab_topology {
	int		n;
	struct fab_dev	devs[FAB_MAX_DEVS];
};

int fab_topology_parse(FILE *fp, struct fab_topology *topo,
		       char *errbuf, size_t errlen);

/*
 * Resolve every target: its WWN (from "Target name:" or base name + id) and
 * its LUNs. A library gets the changer on LUN 0 and each drive on the LUN of
 * its drive slot, so LUN numbers depend on device.conf content, not on the
 * order daemons register or records appear. A standalone drive gets LUN 0.
 * There is no default base name: an IQN's naming authority must be a domain
 * its user owns (RFC 7143 section 4.2.7.4), which only the administrator
 * knows, so a target without "Target name:" needs "Base name:".
 */
int fab_plan(struct fab_conf *conf, const struct fab_topology *topo,
	     char *errbuf, size_t errlen);

/*
 * The target that presents device <id> with the same layout: its library,
 * or the drive itself when it is standalone. Sets t->id to that Library or
 * Drive ID and t->luns as fab_plan() does (t->wwn stays empty). Returns the
 * LUN initiators see for <id> (changer 0, a drive its Slot), or -1 with a
 * message in errbuf. iSCSI and tcm_loop also use it as the TPG lun_N index;
 * a fabric whose TPG LUN differs from the mapped LUN needs its own
 * function for the TPG side. mhvtl_tcmu_handler uses it
 * for its tcm_loop targets, so a library has the same LUNs on this host as
 * over iSCSI.
 */
int fab_device_lun(const struct fab_topology *topo, long id,
		   struct fab_target *t, char *errbuf, size_t errlen);

/* ---- LIO configfs engine ---- */

/*
 * What differs between LIO fabrics (docs/design/iscsi-transport.md 3.1).
 * Everything else - LUNs, ACLs, mapped LUNs, waiting for backstores,
 * ownership and status - is shared.
 */
struct fabric_ops {
	const char	*name;		/* directory under target/, e.g. "iscsi" */
	/*
	 * Whether a configured target whose directory already exists is
	 * this tool's. iSCSI: yes, fabrics.conf chooses its names. FC: no,
	 * the WWN directory is a port and may hold another tool's target;
	 * there only a directory apply created, or one the state file lists,
	 * is this tool's to change and remove.
	 */
	int		own_existing;
	/*
	 * Whether wwn may name a target of this fabric in the state file;
	 * other lines of the fabric are dropped. Never true for "", names
	 * starting with '.' or names holding '/'.
	 */
	int		(*valid_wwn)(const char *wwn);
	/* Create configured endpoints under tpg and remove others */
	int		(*apply_endpoints)(const char *tpg,
					   const struct fab_conf *conf);
	/* TPG attributes and parameters; on a re-run the TPG is enabled */
	int		(*apply_tpg)(const char *tpg, const struct fab_target *t);
	/* Per-ACL attributes and authentication */
	int		(*apply_acl)(const char *acl,
				     const struct fab_auth *auth);
	/* Write the endpoints of tpg as a JSON array value */
	void		(*status_endpoints)(FILE *out, const char *tpg);
};

extern const struct fabric_ops fabric_iscsi;

/*
 * configfs root, normally /sys/kernel/config/target. Tests point it at a
 * plain directory; cfs_fake then makes writes create files and rmdir remove
 * the attribute files configfs would remove by itself.
 */
extern char cfs_root[512];
extern int cfs_fake;
/*
 * With cfs_fake, each configfs change (mkdir, write, symlink, unlink, rmdir)
 * is appended here, path relative to cfs_root, in the order it is made
 */
extern FILE *cfs_fake_log;

/*
 * Seconds fab_apply() waits for the handler to create the backstores; -1
 * (the default) means 3 s per LUN, at least 60 s.
 */
extern int fab_wait_seconds;

/*
 * fab_apply() refuses to remove or relink a LUN when that drops persistent
 * reservation registrations of an initiator still configured for the target;
 * set, it goes ahead and lists them on stderr.
 */
extern int fab_force;

/* State file listing the targets this tool created, for remove */
extern char fab_state_path[512];

/* 0, -1 on failure, -2 when refused (see fab_force) */
int fab_apply(const struct fabric_ops *ops, const struct fab_conf *conf,
	      char *errbuf, size_t errlen);
int fab_remove(const struct fabric_ops *ops, const struct fab_conf *conf,
	       char *errbuf, size_t errlen);
void fab_status(FILE *out, const struct fabric_ops *ops,
		const struct fab_conf *conf);

/* ---- nftables source address filter (usr/fabrics_nft.c) ---- */

/*
 * LIO has no per-initiator address ACL, so "Allowed network" is enforced
 * with an nftables table of its own. Its input chain accepts TCP to the
 * portal ports only from the allowed networks and drops the rest. nft is
 * run only when networks are configured, or to delete a table the state
 * file says an earlier apply loaded.
 */
#define FAB_NFT_TABLE		"mhvtl_fabrics"
/* Distinct ports the table may filter: configured plus still-live ones */
#define FAB_MAX_PORTS		(2 * FAB_MAX_PORTALS)

/* nft executable, looked up in PATH; tests point it at a fake */
extern char fab_nft_path[512];

/* The distinct ports of the portals (3260 without any Portal) */
int fab_ports(const struct fab_conf *conf, int *ports, int max);
/* Write the "nft -f" input that atomically replaces the table */
void fab_nft_ruleset(FILE *fp, const struct fab_conf *conf, const int *ports,
		     int n_ports);
/*
 * Load the table, writing the ruleset to a temporary file in dir. Returns
 * 0, -1, or -2 when nft cannot be executed (so nothing was loaded).
 */
int fab_firewall_load(const char *dir, const struct fab_conf *conf,
		      const int *ports, int n_ports, char *errbuf, size_t errlen);
/* Delete the table; 0 also when it does not exist */
int fab_firewall_remove(char *errbuf, size_t errlen);
/* 1 loaded, 0 absent, -1 nft could not tell */
int fab_firewall_loaded(void);

#endif /* _FABRICS_H_ */
