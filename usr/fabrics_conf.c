/*
 * fabrics.conf and device.conf parsing for mhvtl-fabrics. See include/fabrics.h.
 *
 * fabrics.conf follows device.conf: a record starts in column 1, its fields
 * are indented "Name: value" lines, '#' starts a comment.
 *
 *   iSCSI:
 *    Portal: 192.0.2.10:3260
 *
 *   iSCSI target: 10
 *    Initiator name: iqn.2024-01.com.example:pbs1
 *    CHAP name: pbs1
 *    CHAP secret: 0123456789abcdef
 *
 * "Initiator CHAP name:" and the other "Initiator ..." CHAP fields give the
 * Initiator name line before them credentials of their own.
 */
#include <arpa/inet.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fabrics.h"

enum record { REC_NONE, REC_ISCSI, REC_ISCSI_TARGET };

#define IQN_FORMAT	"iqn.YYYY-MM.reversed.domain[:suffix]"
#define NAME_FORMAT	"in lower case: " IQN_FORMAT ", eui. and 16 hex digits, or naa. and 16 or 32 hex digits"

static void set_err(char *errbuf, size_t errlen, int line, const char *fmt, ...)
{
	va_list	ap;
	int	n = 0;

	if (!errbuf || !errlen)
		return;
	if (line > 0)
		n = snprintf(errbuf, errlen, "line %d: ", line);
	if (n < 0 || (size_t)n >= errlen)
		return;
	va_start(ap, fmt);
	vsnprintf(errbuf + n, errlen - n, fmt, ap);
	va_end(ap);
}

static char *rtrim(char *s)
{
	char *end = s + strlen(s);

	while (end > s && isspace((unsigned char)end[-1]))
		end--;
	*end = '\0';
	return s;
}

/*
 * Split "Name: value" into a lower-cased name with single spaces and the
 * trimmed value. A '#' after a blank starts a comment, as in device.conf, so
 * a value cannot contain " #". Returns 0, or -1 when there is no ':'.
 */
static int split_field(char *line, char *name, size_t nlen, char **value)
{
	char	*colon, *c, *v;
	size_t	 n = 0;
	int	 blank = 0;

	for (c = line; c[0] && c[1]; c++)
		if ((c[0] == ' ' || c[0] == '\t') && c[1] == '#') {
			c[0] = '\0';
			break;
		}

	colon = strchr(line, ':');
	if (!colon)
		return -1;

	for (c = line; c < colon && n + 1 < nlen; c++) {
		if (isspace((unsigned char)*c)) {
			blank = n > 0;
			continue;
		}
		if (blank && n + 2 < nlen)
			name[n++] = ' ';
		blank = 0;
		name[n++] = tolower((unsigned char)*c);
	}
	name[n] = '\0';

	v = colon + 1;
	while (isspace((unsigned char)*v))
		v++;
	*value = rtrim(v);
	return 0;
}

static int copy_value(char *dst, size_t len, const char *src, int line,
		      const char *what, char *errbuf, size_t errlen)
{
	if (strlen(src) >= len) {
		set_err(errbuf, errlen, line, "%s is longer than %zu bytes",
			what, len - 1);
		return -1;
	}
	strcpy(dst, src);
	return 0;
}

/* n lower-case hex digits and nothing after them */
static int hex_tail(const char *s, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++)
		if (!isdigit((unsigned char)s[i]) && (s[i] < 'a' || s[i] > 'f'))
			return 0;
	return s[n] == '\0';
}

/*
 * "iqn." yyyy-mm "." reversed domain name [":" anything], RFC 3720 section
 * 3.2.6.3.1: a valid month, then dot-separated labels of letters, digits
 * and '-' that neither start nor end with '-'.
 */
static int valid_iqn(const char *s)
{
	const char	*c = s + 4, *label;
	int		 i;

	for (i = 0; i < 7; i++)
		if (i == 4 ? c[i] != '-' : !isdigit((unsigned char)c[i]))
			return 0;
	i = (c[5] - '0') * 10 + c[6] - '0';
	if (i < 1 || i > 12 || c[7] != '.')
		return 0;
	for (label = c += 8; ; c++) {
		if (*c && *c != '.' && *c != ':')
			continue;
		if (c == label || *label == '-' || c[-1] == '-')
			return 0;
		if (*c != '.')
			return 1;
		label = c + 1;
	}
}

/*
 * An iSCSI name (RFC 7143 section 4.2.7): iqn. as above, eui. and 16 hex
 * digits (section 4.2.7.5) or naa. and 16 or 32 hex digits (section
 * 4.2.7.6). Section 4.2.7.2 also allows normalized non-ASCII UTF-8 (RFC
 * 3722 stringprep); as before, only the ASCII subset is accepted: lower
 * case letters, digits, '-', '.' and ':' (RFC 3722 section 6.2 prohibits
 * the other ASCII characters, '/' included, so a name is also safe as a
 * configfs directory name). Upper case is refused, not folded: a name
 * differing from the one the initiator sends would never match.
 */
int fab_valid_iscsi_name(const char *s)
{
	const char *c;

	if (strlen(s) > FAB_NAME_MAX - 1)
		return 0;
	for (c = s; *c; c++)
		if (!(islower((unsigned char)*c) || isdigit((unsigned char)*c) ||
		      *c == '.' || *c == '-' || *c == ':'))
			return 0;
	if (!strncmp(s, "iqn.", 4))
		return valid_iqn(s);
	if (!strncmp(s, "eui.", 4))
		return hex_tail(s + 4, 16);
	if (!strncmp(s, "naa.", 4))
		return hex_tail(s + 4, 16) || hex_tail(s + 4, 32);
	return 0;
}

/*
 * A CHAP name or secret is written to configfs as is; whitespace would not
 * survive the file format and a leading "NULL" clears the value in LIO.
 */
static int valid_chap(const char *s)
{
	const char *c;

	if (!*s || !strncmp(s, "NULL", 4))
		return 0;
	for (c = s; *c; c++)
		if (!isgraph((unsigned char)*c))
			return 0;
	return 1;
}

/*
 * "192.0.2.10", "192.0.2.10:3260", "[2001:db8::1]:3260" or "[2001:db8::1]".
 * Returns 0, -1 when malformed, -2 for an IPv4-mapped IPv6 address.
 */
static int parse_portal(const char *s, struct fab_portal *p)
{
	char		 buf[FAB_ADDR_MAX + 8], *port = NULL, *end;
	unsigned char	 a[sizeof(struct in6_addr)];
	long		 n;

	if (strlen(s) >= sizeof(buf))
		return -1;
	strcpy(buf, s);

	if (buf[0] == '[') {
		char *close = strchr(buf, ']');

		if (!close)
			return -1;
		*close = '\0';
		if (close[1] == ':')
			port = close + 2;
		else if (close[1])
			return -1;
		if (inet_pton(AF_INET6, buf + 1, a) != 1)
			return -1;
		if (IN6_IS_ADDR_V4MAPPED((struct in6_addr *)a))
			return -2;
		p->ipv6 = 1;
	} else {
		port = strchr(buf, ':');
		if (port)
			*port++ = '\0';
		if (inet_pton(AF_INET, buf, a) != 1)
			return -1;
		p->ipv6 = 0;
	}
	/* Canonical, so "[::0]" is the wildcard "::" for portal_any() */
	if (!inet_ntop(p->ipv6 ? AF_INET6 : AF_INET, a, p->addr, sizeof(p->addr)))
		return -1;

	p->port = 3260;		/* RFC 7143 section 15: the IANA iSCSI port */
	if (port) {
		n = strtol(port, &end, 10);
		if (!*port || *end || n < 1 || n > 65535)
			return -1;
		p->port = (int)n;
	}
	return 0;
}

/* p->addr is canonical (inet_ntop), so one spelling per wildcard */
static int portal_any(const struct fab_portal *p)
{
	return !strcmp(p->addr, p->ipv6 ? "::" : "0.0.0.0");
}

/*
 * The kernel listens on each portal; a wildcard and a specific address of
 * the same family and port cannot both be bound.
 */
static int portal_conflict(const struct fab_conf *conf, const struct fab_portal *p)
{
	int i;

	for (i = 0; i < conf->n_portals; i++) {
		const struct fab_portal *q = &conf->portals[i];

		if (q->port != p->port || q->ipv6 != p->ipv6)
			continue;
		if (!strcmp(q->addr, p->addr) || portal_any(q) || portal_any(p))
			return 1;
	}
	return 0;
}

/*
 * "192.0.2.0/24", "2001:db8::/32", or a bare address (/32, /128). Host bits
 * set are refused (more likely a typo than an intent), and so is
 * ::ffff:0:0/96: IPv4 traffic is matched as IPv4, never as mapped.
 */
static int add_network(struct fab_conf *conf, const char *value, int line,
		       char *errbuf, size_t errlen)
{
	struct fab_network	*net = &conf->networks[conf->n_networks];
	unsigned char		 a[16] = { 0 };
	char			 buf[FAB_ADDR_MAX + 8], *slash, *end = NULL;
	long			 prefix;
	int			 bits, i;

	if (conf->n_networks == FAB_MAX_NETWORKS) {
		set_err(errbuf, errlen, line, "more than %d allowed networks",
			FAB_MAX_NETWORKS);
		return -1;
	}
	snprintf(buf, sizeof(buf), "%s", value);
	slash = strchr(buf, '/');
	if (slash)
		*slash++ = '\0';
	net->ipv6 = inet_pton(AF_INET, buf, a) != 1;
	bits = net->ipv6 ? 128 : 32;
	prefix = slash && isdigit((unsigned char)*slash) ?
		 strtol(slash, &end, 10) : slash ? -1 : bits;
	net->prefix = prefix >= 0 && prefix <= bits ? (int)prefix : -1;
	if (strlen(value) >= sizeof(buf) || (end && *end) || net->prefix < 0 ||
	    (net->ipv6 && inet_pton(AF_INET6, buf, a) != 1) ||
	    !inet_ntop(net->ipv6 ? AF_INET6 : AF_INET, a, net->addr,
		       sizeof(net->addr))) {
		set_err(errbuf, errlen, line,
			"allowed network '%s' is not ADDRESS[/PREFIX]", value);
		return -1;
	}
	for (i = net->prefix; i < bits; i++)
		if (a[i / 8] & (0x80 >> (i % 8))) {
			set_err(errbuf, errlen, line,
				"allowed network '%s' has host bits set", value);
			return -1;
		}
	if (net->ipv6 && IN6_IS_ADDR_V4MAPPED((struct in6_addr *)a)) {
		set_err(errbuf, errlen, line,
			"allowed network '%s' is IPv4-mapped; write the IPv4 network",
			value);
		return -1;
	}
	for (i = 0; i < conf->n_networks; i++)
		if (conf->networks[i].prefix == net->prefix &&
		    !strcmp(conf->networks[i].addr, net->addr)) {
			set_err(errbuf, errlen, line,
				"allowed network %s/%d is listed twice",
				net->addr, net->prefix);
			return -1;
		}
	conf->n_networks++;
	return 0;
}

static int parse_id(const char *s, long *id)
{
	char *end;

	*id = strtol(s, &end, 10);
	return (!*s || *rtrim(end) || *id < 0) ? -1 : 0;
}

static int iscsi_field(struct fab_conf *conf, const char *name, char *value,
		       int line, char *errbuf, size_t errlen)
{
	if (!strcmp(name, "portal")) {
		struct fab_portal *p;
		int r;

		if (conf->n_portals == FAB_MAX_PORTALS) {
			set_err(errbuf, errlen, line, "more than %d portals",
				FAB_MAX_PORTALS);
			return -1;
		}
		p = &conf->portals[conf->n_portals];
		r = parse_portal(value, p);
		if (r == -2) {
			set_err(errbuf, errlen, line,
				"portal '%s' is IPv4-mapped; write the IPv4 address",
				value);
			return -1;
		}
		if (r < 0) {
			set_err(errbuf, errlen, line,
				"portal '%s' is not ADDRESS[:PORT] or [IPv6]:PORT",
				value);
			return -1;
		}
		if (portal_conflict(conf, p)) {
			set_err(errbuf, errlen, line,
				"portal '%s' repeats or overlaps another portal on port %d",
				value, p->port);
			return -1;
		}
		conf->n_portals++;
		return 0;
	}
	if (!strcmp(name, "allowed network"))
		return add_network(conf, value, line, errbuf, errlen);
	if (!strcmp(name, "base name")) {
		/* .lib<ID> is appended: eui. and naa. names have a fixed
		 * length, only an iqn. name can take a suffix */
		if (strncmp(value, "iqn.", 4) || !fab_valid_iscsi_name(value)) {
			set_err(errbuf, errlen, line,
				"base name '%s' is not a lower case iqn. name (" IQN_FORMAT ")",
				value);
			return -1;
		}
		return copy_value(conf->base_name, sizeof(conf->base_name),
				  value, line, "base name", errbuf, errlen);
	}
	set_err(errbuf, errlen, line, "unknown iSCSI field '%s'", name);
	return -1;
}

static int target_field(struct fab_conf *conf, struct fab_target *t,
			const char *name, char *value, int line,
			char *errbuf, size_t errlen)
{
	static const char *chap[] = {
		"chap name", "chap secret", "mutual chap name", "mutual chap secret",
	};
	struct fab_auth	*a = &t->auth;
	const char	*field = name;
	size_t		 i;

	if (!strcmp(name, "demo mode")) {
		if (!strcasecmp(value, "yes")) {
            if (t->demo_seen && !t->demo_mode) {
                set_err(errbuf, errlen, line, "Multiple conflicting demo modes in this target");
                return -1;
            }
			t->demo_mode = 1;
            t->demo_seen = 1;
            return 0;
        }
		if (!strcasecmp(value, "no")) {
            if (t->demo_seen && t->demo_mode) {
                set_err(errbuf, errlen, line, "Multiple conflicting demo modes in this target");
                return -1;
            }
            t->demo_seen = 1;
            return 0;
        }
        set_err(errbuf, errlen, line, "Demo mode must be 'yes' or 'no'");
        return -1;
    }

	if (!strcmp(name, "initiator name")) {
		if (!fab_valid_iscsi_name(value)) {
			set_err(errbuf, errlen, line,
				"initiator name '%s' is not an iSCSI name (" NAME_FORMAT ")",
				value);
			return -1;
		}
		for (i = 0; i < (size_t)t->n_initiators; i++)
			if (!strcmp(t->initiators[i], value)) {
				set_err(errbuf, errlen, line,
					"initiator %s is listed twice", value);
				return -1;
			}
		if (t->n_initiators == FAB_MAX_INITIATORS) {
			set_err(errbuf, errlen, line, "more than %d initiators",
				FAB_MAX_INITIATORS);
			return -1;
		}
		strcpy(t->initiators[t->n_initiators++], value);
		return 0;
	}
	if (!strcmp(name, "target name")) {
		if (!fab_valid_iscsi_name(value)) {
			set_err(errbuf, errlen, line,
				"target name '%s' is not an iSCSI name (" NAME_FORMAT ")",
				value);
			return -1;
		}
		return copy_value(t->wwn, sizeof(t->wwn), value, line,
				  "target name", errbuf, errlen);
	}
	/* "Initiator CHAP name:" etc. belong to the Initiator name above */
	if (!strncmp(name, "initiator ", 10))
		field = name + 10;
	for (i = 0; i < sizeof(chap) / sizeof(chap[0]); i++) {
		char *dst[4];

		if (strcmp(field, chap[i]))
			continue;
		if (field != name) {
			if (!t->n_initiators) {
				set_err(errbuf, errlen, line,
					"%s needs an Initiator name line before it",
					name);
				return -1;
			}
			a = &t->initiator_auth[t->n_initiators - 1];
		}
		dst[0] = a->name;
		dst[1] = a->secret;
		dst[2] = a->mutual_name;
		dst[3] = a->mutual_secret;
		if (!valid_chap(value)) {
			set_err(errbuf, errlen, line,
				"%s must be printable, without blanks, and not start with NULL",
				name);
			return -1;
		}
		if (strstr(field, "secret")) {
			/* RFC 7143 section 9.2.1: 96 bits or more */
			if (strlen(value) < FAB_SECRET_MIN) {
				set_err(errbuf, errlen, line,
					"%s is shorter than %d octets (96 bits); generate one with: openssl rand -base64 12",
					name, FAB_SECRET_MIN);
				return -1;
			}
			conf->has_secret = 1;
		}
		return copy_value(dst[i], FAB_SECRET_MAX, value, line, name,
				  errbuf, errlen);
	}
	set_err(errbuf, errlen, line, "unknown iSCSI target field '%s'", name);
	return -1;
}

static int auth_set(const struct fab_auth *a)
{
	return a->name[0] || a->secret[0] || a->mutual_name[0] ||
	       a->mutual_secret[0];
}

/* The record's CHAP lines (k < 0) or those of initiator k */
static const struct fab_auth *auth_at(const struct fab_target *t, int k)
{
	return k < 0 ? &t->auth : &t->initiator_auth[k];
}

const struct fab_auth *fab_initiator_auth(const struct fab_target *t, int i)
{
	return auth_set(&t->initiator_auth[i]) ? &t->initiator_auth[i] : &t->auth;
}

int fab_target_chap(const struct fab_target *t)
{
	/* Every initiator has CHAP or none has (check_target()) */
	return (t->n_initiators ? fab_initiator_auth(t, 0) : &t->auth)->name[0] != '\0';
}

/*
 * Whether the record's CHAP lines are in use: some initiator falls back to
 * them, or demo mode authenticates unlisted initiators with them
 */
static int record_auth_used(const struct fab_target *t)
{
	int k;

	if (t->demo_mode)
		return 1;
	for (k = 0; k < t->n_initiators; k++)
		if (!auth_set(&t->initiator_auth[k]))
			return 1;
	return !t->n_initiators;
}

static int check_auth(const struct fab_target *t, int k,
		      char *errbuf, size_t errlen)
{
	const struct fab_auth	*a = auth_at(t, k);
	const char		*what = NULL;

	if (!!a->name[0] != !!a->secret[0])
		what = "CHAP name and CHAP secret go together";
	else if (!!a->mutual_name[0] != !!a->mutual_secret[0])
		what = "mutual CHAP name and secret go together";
	else if (a->mutual_name[0] && !a->name[0])
		what = k < 0 ? "mutual CHAP needs CHAP" :
			"an initiator's own credentials replace the record's; add Initiator CHAP name/secret";
	if (!what)
		return 0;
	if (k < 0)
		set_err(errbuf, errlen, t->line, "target %ld: %s", t->id, what);
	else
		set_err(errbuf, errlen, t->line, "target %ld, initiator %s: %s",
			t->id, t->initiators[k], what);
	return -1;
}

static int check_target(const struct fab_target *t, char *errbuf, size_t errlen)
{
	int k;

	for (k = -1; k < t->n_initiators; k++)
		if (check_auth(t, k, errbuf, errlen))
			return -1;
	/*
	 * LIO turns authentication on per target portal group: an initiator
	 * without CHAP would be locked out, or could skip CHAP for all
	 */
	for (k = 1; k < t->n_initiators; k++) {
		int with = fab_initiator_auth(t, k)->name[0] ? k : 0;

		if (!fab_initiator_auth(t, k)->name[0] ==
		    !fab_initiator_auth(t, 0)->name[0])
			continue;
		set_err(errbuf, errlen, t->line,
			"target %ld: initiator %s has CHAP and %s has none; give every initiator CHAP or none",
			t->id, t->initiators[with],
			t->initiators[with == k ? 0 : k]);
		return -1;
	}
	/* Demo mode logs unlisted initiators in with the record's CHAP */
	if (t->demo_mode && fab_target_chap(t) && !t->auth.name[0]) {
		set_err(errbuf, errlen, t->line,
			"target %ld: demo mode with CHAP needs the record's CHAP name and secret for initiators that are not listed",
			t->id);
		return -1;
	}
	return 0;
}

/*
 * RFC 7143 section 9.2.1: a secret that authenticates initiators (CHAP
 * secret) must not be configured to authenticate a target (mutual CHAP
 * secret), in any record or for any initiator.
 */
static int check_directions(const struct fab_conf *conf,
			    char *errbuf, size_t errlen)
{
	int i, j, k, l;

	for (i = 0; i < conf->n_targets; i++)
	for (k = -1; k < conf->targets[i].n_initiators; k++)
		for (j = 0; j < conf->n_targets; j++)
		for (l = -1; l < conf->targets[j].n_initiators; l++) {
			const struct fab_target *a = &conf->targets[i];
			const struct fab_target *b = &conf->targets[j];

			/* Record lines no initiator falls back to */
			if ((k < 0 && !record_auth_used(a)) ||
			    (l < 0 && !record_auth_used(b)))
				continue;
			if (!auth_at(a, k)->secret[0] ||
			    strcmp(auth_at(a, k)->secret,
				   auth_at(b, l)->mutual_secret))
				continue;
			set_err(errbuf, errlen, a->line,
				"target %ld: a CHAP secret is a mutual CHAP secret of target %ld; one secret must not authenticate both initiators and targets",
				a->id, b->id);
			return -1;
		}
	return 0;
}

/* Initiator k's CHAP secret, or with mutual its mutual CHAP secret */
static const char *secret_of(const struct fab_target *t, int k, int mutual)
{
	const struct fab_auth *a = fab_initiator_auth(t, k);

	return mutual ? a->mutual_secret : a->secret;
}

/*
 * RFC 7143 section 9.2.1 recommends warning when one secret authenticates
 * several initiators, or the target to several initiators. One initiator
 * may use its secret with several targets. Each secret is reported once,
 * at its first use.
 */
static void warn_shared(const struct fab_conf *conf, FILE *out,
			const char *path, int mutual)
{
	int i, j, k, l;

	for (i = 0; i < conf->n_targets; i++)
	for (k = 0; k < conf->targets[i].n_initiators; k++) {
		const struct fab_target	*t = &conf->targets[i];
		const char		*s = secret_of(t, k, mutual);
		int			 seen = 0;

		if (!*s)
			continue;
		for (j = 0; j <= i && !seen; j++)
			for (l = 0; l < (j < i ? conf->targets[j].n_initiators : k); l++)
				seen |= !strcmp(s, secret_of(&conf->targets[j], l, mutual));
		for (j = i; j < conf->n_targets && !seen; j++)
			for (l = j == i ? k + 1 : 0;
			     l < conf->targets[j].n_initiators && !seen; l++) {
				const struct fab_target *u = &conf->targets[j];

				if (strcmp(s, secret_of(u, l, mutual)) ||
				    !strcmp(t->initiators[k], u->initiators[l]))
					continue;
				fprintf(out, "%s: iSCSI target %ld: %s and %s (target %ld) share a %sCHAP secret, so either can pose as %s; give each initiator its own (RFC 7143 section 9.2.1)\n",
					path, t->id, t->initiators[k],
					u->initiators[l], u->id,
					mutual ? "mutual " : "",
					mutual ? "the target to the other" : "the other");
				seen = 1;
			}
	}
}

void fab_conf_warn(const struct fab_conf *conf, FILE *out, const char *path)
{
	int i, k;

	for (i = 0; i < conf->n_targets; i++) {
		const struct fab_target *t = &conf->targets[i];

		/* RFC 7143 section 9: "SHOULD NOT be configured without
		 * security"; a listed name alone is no credential */
		if (t->n_initiators && !fab_initiator_auth(t, 0)->name[0])
			fprintf(out, "%s: iSCSI target %ld has no CHAP: any host claiming a listed Initiator name gets the tapes\n",
				path, t->id);

		for (k = -1; k < t->n_initiators; k++) {
			const struct fab_auth *a = auth_at(t, k);

			if (k < 0 && !record_auth_used(t))
				continue;
			/*
			 * Octets are counted: 12 are 96 bits only when every
			 * bit is random, which a printable secret is not
			 */
			if ((!a->secret[0] || strlen(a->secret) >= FAB_SECRET_WARN) &&
			    (!a->mutual_secret[0] ||
			     strlen(a->mutual_secret) >= FAB_SECRET_WARN))
				continue;
			fprintf(out, "%s: iSCSI target %ld%s%s: CHAP secret shorter than %d octets; RFC 7143 section 9.2.1 requires IPsec unless it holds 96 random bits\n",
				path, t->id, k < 0 ? "" : ", initiator ",
				k < 0 ? "" : t->initiators[k], FAB_SECRET_WARN);
		}
	}
	warn_shared(conf, out, path, 0);
	warn_shared(conf, out, path, 1);

	/* A family without an allowed network gets only local connections;
	 * a [::] portal takes IPv4 too, unless net.ipv6.bindv6only is set */
	if (conf->n_networks) {
		int v4 = !conf->n_portals, v6 = 0, has4 = 0, has6 = 0;

		for (i = 0; i < conf->n_portals; i++) {
			v6 |= conf->portals[i].ipv6;
			v4 |= !conf->portals[i].ipv6 ||
			      !strcmp(conf->portals[i].addr, "::");
		}
		for (i = 0; i < conf->n_networks; i++) {
			has6 |= conf->networks[i].ipv6;
			has4 |= !conf->networks[i].ipv6;
		}
		if ((v4 && !has4) || (v6 && !has6))
			fprintf(out,
				"%s: no %s Allowed network; such connections to the portals are dropped unless local\n",
				path, v4 && !has4 ? "IPv4" : "IPv6");
	}
}

int fab_conf_parse(FILE *fp, struct fab_conf *conf, char *errbuf, size_t errlen)
{
	char		 buf[1024], name[64], *value;
	enum record	 rec = REC_NONE;
	struct fab_target *t = NULL;
	int		 line = 0, i, j;

	memset(conf, 0, sizeof(*conf));

	while (fgets(buf, sizeof(buf), fp)) {
		char *p = buf;

		line++;
		if (!strchr(buf, '\n') && !feof(fp)) {
			set_err(errbuf, errlen, line, "line too long");
			return -1;
		}
		while (*p == ' ' || *p == '\t')
			p++;
		if (*rtrim(p) == '\0' || *p == '#')
			continue;

		if (split_field(p, name, sizeof(name), &value) < 0) {
			set_err(errbuf, errlen, line, "expected 'Name: value'");
			return -1;
		}

		if (p == buf) {		/* column 1: a new record */
			t = NULL;
			if (!strcmp(name, "version")) {
				if (strcmp(value, "1")) {
					set_err(errbuf, errlen, line,
						"unsupported VERSION %s", value);
					return -1;
				}
				rec = REC_NONE;
			} else if (!strcmp(name, "iscsi") && !*value) {
				if (conf->iscsi) {
					set_err(errbuf, errlen, line,
						"second iSCSI record");
					return -1;
				}
				conf->iscsi = 1;
				rec = REC_ISCSI;
			} else if (!strcmp(name, "iscsi target")) {
				long id;

				if (parse_id(value, &id) < 0) {
					set_err(errbuf, errlen, line,
						"iSCSI target needs a device.conf Library or Drive ID");
					return -1;
				}
				for (i = 0; i < conf->n_targets; i++)
					if (conf->targets[i].id == id) {
						set_err(errbuf, errlen, line,
							"second iSCSI target record for %ld", id);
						return -1;
					}
				if (conf->n_targets == FAB_MAX_TARGETS) {
					set_err(errbuf, errlen, line,
						"more than %d targets", FAB_MAX_TARGETS);
					return -1;
				}
				t = &conf->targets[conf->n_targets++];
				t->id = id;
				t->line = line;
				rec = REC_ISCSI_TARGET;
			} else {
				set_err(errbuf, errlen, line,
					"unknown record '%s'", name);
				return -1;
			}
			continue;
		}

		switch (rec) {
		case REC_ISCSI:
			if (iscsi_field(conf, name, value, line, errbuf, errlen))
				return -1;
			break;
		case REC_ISCSI_TARGET:
			if (!*value) {
				set_err(errbuf, errlen, line, "%s has no value", name);
				return -1;
			}
			if (target_field(conf, t, name, value, line, errbuf, errlen))
				return -1;
			break;
		default:
			set_err(errbuf, errlen, line,
				"field '%s' outside a record", name);
			return -1;
		}
	}

	for (i = 0; i < conf->n_targets; i++) {
		if (check_target(&conf->targets[i], errbuf, errlen))
			return -1;
		for (j = 0; j < i; j++)
			if (conf->targets[i].wwn[0] &&
			    !strcmp(conf->targets[i].wwn, conf->targets[j].wwn)) {
				set_err(errbuf, errlen, conf->targets[i].line,
					"target name %s is used twice",
					conf->targets[i].wwn);
				return -1;
			}
	}
	if (check_directions(conf, errbuf, errlen))
		return -1;
	if (conf->n_targets && !conf->iscsi) {
		set_err(errbuf, errlen, 0, "iSCSI target records need an iSCSI record");
		return -1;
	}
	return 0;
}

/* ---- device.conf ---- */

int fab_topology_parse(FILE *fp, struct fab_topology *topo,
		       char *errbuf, size_t errlen)
{
	char		 buf[1024];
	struct fab_dev	*cur = NULL;
	int		 line = 0;

	memset(topo, 0, sizeof(*topo));

	while (fgets(buf, sizeof(buf), fp)) {
		long	id, lib;
		int	slot;

		line++;
		if (sscanf(buf, "Library: %ld", &id) == 1 ||
		    sscanf(buf, "Drive: %ld", &id) == 1) {
			if (topo->n == FAB_MAX_DEVS) {
				set_err(errbuf, errlen, line,
					"device.conf has more than %d devices",
					FAB_MAX_DEVS);
				return -1;
			}
			cur = &topo->devs[topo->n++];
			cur->id = id;
			cur->is_library = buf[0] == 'L';
			cur->lib_id = -1;
			cur->slot = 0;
		} else if (buf[0] != ' ' && buf[0] != '\t') {
			cur = NULL;
		} else if (cur && !cur->is_library &&
			   sscanf(buf, " Library ID: %ld Slot: %d", &lib, &slot) == 2) {
			cur->lib_id = lib;
			cur->slot = slot;
		}
	}
	return 0;
}

static const struct fab_dev *find_dev(const struct fab_topology *topo, long id)
{
	int i;

	for (i = 0; i < topo->n; i++)
		if (topo->devs[i].id == id)
			return &topo->devs[i];
	return NULL;
}

static int add_lun(struct fab_target *t, unsigned lun, const char *prefix,
		   long id, char *errbuf, size_t errlen)
{
	int i;

	for (i = 0; i < t->n_luns; i++)
		if (t->luns[i].lun == lun) {
			set_err(errbuf, errlen, 0,
				"target %ld: two devices on LUN %u (check the drive Slot values in device.conf)",
				t->id, lun);
			return -1;
		}
	if (t->n_luns == FAB_MAX_LUNS) {
		set_err(errbuf, errlen, 0, "target %ld: more than %d LUNs",
			t->id, FAB_MAX_LUNS);
		return -1;
	}
	t->luns[t->n_luns].lun = lun;
	snprintf(t->luns[t->n_luns].backstore, FAB_BS_MAX, "%s%ld", prefix, id);
	t->n_luns++;
	return 0;
}

/* The LUNs of target t, which presents device d: a library or a standalone drive */
static int plan_luns(struct fab_target *t, const struct fab_dev *d,
		     const struct fab_topology *topo, char *errbuf, size_t errlen)
{
	int j;

	if (!d->is_library)
		return add_lun(t, 0, "tape", d->id, errbuf, errlen);
	if (add_lun(t, 0, "lib", d->id, errbuf, errlen))
		return -1;
	for (j = 0; j < topo->n; j++) {
		const struct fab_dev *drv = &topo->devs[j];

		if (drv->is_library || drv->lib_id != d->id)
			continue;
		if (drv->slot < 1) {
			set_err(errbuf, errlen, 0,
				"drive %ld in library %ld has no Slot",
				drv->id, d->id);
			return -1;
		}
		if (add_lun(t, (unsigned)drv->slot, "tape", drv->id,
			    errbuf, errlen))
			return -1;
	}
	return 0;
}

int fab_plan(struct fab_conf *conf, const struct fab_topology *topo,
	     char *errbuf, size_t errlen)
{
	int	i, k;

	for (i = 0; i < conf->n_targets; i++) {
		struct fab_target	*t = &conf->targets[i];
		const struct fab_dev	*d = find_dev(topo, t->id);

		t->n_luns = 0;
		if (!d) {
			set_err(errbuf, errlen, t->line,
				"iSCSI target %ld: no Library or Drive %ld in device.conf",
				t->id, t->id);
			return -1;
		}
		if (!d->is_library && d->lib_id >= 0) {
			set_err(errbuf, errlen, t->line,
				"iSCSI target %ld: drive belongs to library %ld; export the library",
				t->id, d->lib_id);
			return -1;
		}
		if (!t->wwn[0] && !conf->base_name[0]) {
			set_err(errbuf, errlen, t->line,
				"iSCSI target %ld has no Target name and the iSCSI record no Base name",
				t->id);
			return -1;
		}
		if (!t->wwn[0]) {
			int n = snprintf(t->wwn, sizeof(t->wwn), "%s.%s%ld",
					 conf->base_name,
					 d->is_library ? "lib" : "tape", t->id);

			if (n < 0 || (size_t)n >= sizeof(t->wwn) ||
			    !fab_valid_iscsi_name(t->wwn)) {
				set_err(errbuf, errlen, t->line,
					"iSCSI target %ld: derived name is too long or invalid",
					t->id);
				return -1;
			}
		}

		for (k = 0; k < i; k++)
			if (!strcmp(conf->targets[k].wwn, t->wwn)) {
				set_err(errbuf, errlen, t->line,
					"target name %s is used twice", t->wwn);
				return -1;
			}

		if (plan_luns(t, d, topo, errbuf, errlen))
			return -1;
	}
	return 0;
}

int fab_device_lun(const struct fab_topology *topo, long id,
		   struct fab_target *t, char *errbuf, size_t errlen)
{
	const struct fab_dev	*d = find_dev(topo, id), *owner = d;
	char			 bs[FAB_BS_MAX];
	int			 i;

	memset(t, 0, sizeof(*t));
	if (!d) {
		set_err(errbuf, errlen, 0, "no Library or Drive %ld in device.conf",
			id);
		return -1;
	}
	if (!d->is_library && d->lib_id >= 0) {
		owner = find_dev(topo, d->lib_id);
		if (!owner || !owner->is_library) {
			set_err(errbuf, errlen, 0,
				"drive %ld: no Library %ld in device.conf",
				id, d->lib_id);
			return -1;
		}
	}
	t->id = owner->id;
	if (plan_luns(t, owner, topo, errbuf, errlen))
		return -1;
	snprintf(bs, sizeof(bs), "%s%ld", d->is_library ? "lib" : "tape", id);
	for (i = 0; i < t->n_luns; i++)
		if (!strcmp(t->luns[i].backstore, bs))
			return (int)t->luns[i].lun;
	set_err(errbuf, errlen, 0, "device %ld has no LUN", id);
	return -1;
}
