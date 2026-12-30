/*
 * test_fabrics — unit tests for mhvtl-fabrics (usr/fabrics_conf.c and
 * usr/fabrics_cfs.c): fabrics.conf parsing, the LUN plan from device.conf,
 * and apply / remove / status against a plain directory standing in for
 * /sys/kernel/config/target.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "acutest.h"
#include "fabrics.h"

static const char DEVICE_CONF[] =
	"VERSION: 5\n"
	"\n"
	"Library: 10 CHANNEL: 00 TARGET: 00 LUN: 00\n"
	" Vendor identification: STK\n"
	" NAA: 10:22:33:44:ab:00:00:00\n"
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
	" Library ID: 30 Slot: 04\n"
	"\n"
	"Drive: 50 CHANNEL: 00 TARGET: 10 LUN: 00\n"
	" Vendor identification: IBM\n";

static FILE *mem(const char *s)
{
	return fmemopen((void *)s, strlen(s), "r");
}

static int parse(const char *s, struct fab_conf *c, char *err, size_t len)
{
	FILE	*fp = mem(s);
	int	 r = fab_conf_parse(fp, c, err, len);

	fclose(fp);
	return r;
}

/* Parse fabrics.conf text and plan it against DEVICE_CONF */
static int plan(const char *s, struct fab_conf *c, char *err, size_t len)
{
	static struct fab_topology topo;
	FILE *fp;

	if (parse(s, c, err, len))
		return -1;
	fp = mem(DEVICE_CONF);
	TEST_ASSERT(fab_topology_parse(fp, &topo, err, len) == 0);
	fclose(fp);
	return fab_plan(c, &topo, err, len);
}

/* The prefix the shipped fabrics.conf.sample uses: LIO's targetcli default */
#define BASE "iqn.2003-01.org.linux-iscsi.host-a:mhvtl"
#define W10 BASE ".lib10"
#define W30 BASE ".lib30"

static struct fab_conf conf;
static char err[4096];

void test_parse_full(void)
{
	const char *s =
		"VERSION: 1\n"
		"# comment\n"
		"iSCSI:\n"
		" Portal: 192.0.2.10:3261\n"
		" Portal: [2001:db8::1]\n"
		" Base name: iqn.2024-01.com.example:vtl\n"
		"\n"
		"iSCSI target: 10\n"
		" Initiator name: iqn.2024-01.com.example:pbs1   # PBS\n"
		" Initiator name: iqn.2024-01.com.example:pbs2\n"
		" CHAP name: pbs\n"
		" CHAP secret: abcdefghijkl#x\n"
		" Mutual CHAP name: vtl\n"
		" Mutual CHAP secret: mnopqrstuvwx\n";

	TEST_ASSERT_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(conf.iscsi);
	TEST_CHECK(conf.n_portals == 2);
	TEST_CHECK(!strcmp(conf.portals[0].addr, "192.0.2.10") &&
		   conf.portals[0].port == 3261 && !conf.portals[0].ipv6);
	TEST_CHECK(!strcmp(conf.portals[1].addr, "2001:db8::1") &&
		   conf.portals[1].port == 3260 && conf.portals[1].ipv6);
	TEST_CHECK(!strcmp(conf.base_name, "iqn.2024-01.com.example:vtl"));
	TEST_CHECK(conf.n_targets == 1 && conf.targets[0].id == 10);
	TEST_CHECK(conf.targets[0].n_initiators == 2);
	TEST_CHECK(!strcmp(conf.targets[0].initiators[0],
			   "iqn.2024-01.com.example:pbs1"));
	/* '#' without a blank before it is part of the value */
	TEST_CHECK(!strcmp(conf.targets[0].auth.secret, "abcdefghijkl#x"));
	TEST_CHECK(!strcmp(conf.targets[0].auth.mutual_name, "vtl"));
	TEST_CHECK(conf.has_secret);
}

void test_parse_field_names_are_loose(void)
{
	/* Field names ignore case and runs of blanks, values keep case */
	const char *s =
		"iscsi:\n"
		"\tportal:\t192.0.2.1\n"
		"ISCSI   TARGET: 10\n"
		"  initiator   NAME: iqn.2024-01.com.example:a\n"
		"  chap name: PBS\n"
		"  chap secret: Secret123456\n";

	TEST_ASSERT_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(conf.targets[0].n_initiators == 1);
	TEST_CHECK(!strcmp(conf.targets[0].auth.name, "PBS"));
	TEST_CHECK(!strcmp(conf.targets[0].auth.secret, "Secret123456"));
}

static void expect_error(const char *s, const char *what)
{
	TEST_CHECK_(parse(s, &conf, err, sizeof(err)) != 0,
		    "should fail: %s", what);
	TEST_MSG("error was: %s", err);
}

void test_parse_errors(void)
{
	expect_error("iSCSI:\n Portl: 1.2.3.4\n", "typo in field");
	expect_error("iSCSI:\niSCSI target: 10\n Initator name: iqn.2024-01.x:y\n",
		     "typo in initiator field");
	expect_error("FC:\n", "unknown record");
	expect_error("iSCSI:\n Portal: 1.2.3.4:0\n", "port 0");
	expect_error("iSCSI:\n Portal: 1.2.3.4:70000\n", "port too large");
	expect_error("iSCSI:\n Portal: host.example:3260\n", "host name portal");
	expect_error("iSCSI:\n Portal: 2001:db8::1\n", "IPv6 without brackets");
	expect_error("iSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n",
		     "target without iSCSI record");
	expect_error("iSCSI:\niSCSI target: x\n", "non numeric id");
	expect_error("iSCSI:\niSCSI target: 10\niSCSI target: 10\n",
		     "duplicate target");
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: IQN.2024-01.x:y\n",
		     "upper case iSCSI name");
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x/../y\n",
		     "slash in iSCSI name");
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     " Initiator name: iqn.2024-01.x:y\n", "duplicate initiator");
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: a\n",
		     "CHAP name without secret");
	expect_error("iSCSI:\niSCSI target: 10\n CHAP secret: a b\n",
		     "blank in secret");
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: NULLuser\n CHAP secret: abcdefghijkl\n",
		     "NULL prefix clears the value in LIO");
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijkl\n"
		     " Mutual CHAP name: b\n Mutual CHAP secret: abcdefghijkl\n",
		     "same secret both directions");
	expect_error("iSCSI:\niSCSI target: 10\n Mutual CHAP name: b\n"
		     " Mutual CHAP secret: abcdefghijkl\n", "mutual without CHAP");
	expect_error("VERSION: 2\n", "future version");
	expect_error(" Portal: 1.2.3.4\n", "field outside a record");
	expect_error("iSCSI:\n Portal 1.2.3.4\n", "no colon");
	expect_error("iSCSI:\n Portal: 1.2.3.4\n Portal: 1.2.3.4:3260\n",
		     "same portal twice");
	expect_error("iSCSI:\n Portal: 0.0.0.0\n Portal: 192.0.2.1\n",
		     "wildcard and specific address on one port");
	expect_error("iSCSI:\n Portal: [2001:db8::1]\n Portal: [::]:3260\n",
		     "IPv6 wildcard and specific address on one port");
	expect_error("iSCSI:\niSCSI target: 10\n Demo mode: yes\n"
		     " Demo mode: no\n", "Multiple conflicting demo modes");
	expect_error("iSCSI:\niSCSI target: 10\n Demo mode: no\n"
		     " Demo mode: yes\n", "Multiple conflicting demo modes (reversed)");
	/* Portal addresses are canonical: other spellings of the same one */
	expect_error("iSCSI:\n Portal: [2001:db8::1]\n Portal: [0:0:0:0:0:0:0:0]\n",
		     "[0:0:0:0:0:0:0:0] is the IPv6 wildcard");
	expect_error("iSCSI:\n Portal: [2001:DB8::1]\n Portal: [2001:db8:0::1]\n",
		     "same IPv6 portal spelled twice");
	expect_error("iSCSI:\n Portal: [::ffff:192.0.2.1]\n", "IPv4-mapped portal");
}

void test_iscsi_names(void)
{
	static const char *good[] = {
		"iqn.2024-01.com.example",
		"iqn.2024-01.com.example:pbs1",
		"iqn.1994-05.com.redhat:5c6e2e6c8ba6",
		"iqn.2004-10.com.ubuntu:01:abcdef:x.y-z",
		"iqn.1991-05.com.microsoft:host.domain",
		"iqn.2024-12.x",
		"eui.02004567a425678d",
		"naa.52004567ba64678d",
		"naa.62004567ba64678d0123456789abcdef",
	};
	static const char *bad[] = {
		"iqn.x",
		"iqn.2024.com.example",			/* no month */
		"iqn.2024-1.com.example",
		"iqn.2024-00.com.example",
		"iqn.2024-13.com.example",
		"iqn.2024-01",				/* no naming authority */
		"iqn.2024-01.",
		"iqn.2024-01:x",
		"iqn.2024-01.com..example",
		"iqn.2024-01.com.example.:x",
		"iqn.2024-01.-com.example",
		"iqn.2024-01.com-.example",
		"iqn.2024-01.com.example:a/b",
		"iqn.2024-01.com.Example",		/* upper case is not folded */
		"IQN.2024-01.com.example",
		"eui.02004567A425678D",
		"eui.02004567a425678",			/* 15 digits */
		"eui.02004567a425678d0",
		"eui.02004567a425678g",
		"eui.02004567a425678d.lib10",
		"naa.52004567ba64678d01",		/* neither 16 nor 32 */
		"naa.",
		"iqm.2024-01.com.example",
		"",
	};
	char	long_name[FAB_NAME_MAX + 1];
	size_t	i;

	for (i = 0; i < sizeof(good) / sizeof(good[0]); i++)
		TEST_CHECK_(fab_valid_iscsi_name(good[i]), "valid: %s", good[i]);
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		TEST_CHECK_(!fab_valid_iscsi_name(bad[i]), "invalid: %s", bad[i]);

	/* RFC 7143 section 4.2.7.1: up to 223 bytes */
	memset(long_name, 'a', sizeof(long_name));
	memcpy(long_name, "iqn.2024-01.com.example:", 24);
	long_name[223] = '\0';
	TEST_CHECK(fab_valid_iscsi_name(long_name));
	long_name[223] = 'a';
	long_name[224] = '\0';
	TEST_CHECK(!fab_valid_iscsi_name(long_name));
}

void test_base_name_must_be_iqn(void)
{
	/* .lib<ID> cannot be appended to a fixed-length eui. or naa. name */
	expect_error("iSCSI:\n Base name: eui.02004567a425678d\n", "eui. base name");
	TEST_CHECK_(strstr(err, "iqn.") != NULL, "error: %s", err);
	expect_error("iSCSI:\n Base name: naa.52004567ba64678d\n", "naa. base name");
	expect_error("iSCSI:\n Base name: iqn.2024.example\n", "malformed iqn.");
	/* eui. and naa. stay valid as explicit names */
	TEST_CHECK_(parse("iSCSI:\niSCSI target: 10\n"
			  " Target name: naa.52004567ba64678d\n"
			  " Initiator name: eui.02004567a425678d\n",
			  &conf, err, sizeof(err)) == 0, "%s", err);
	expect_error("iSCSI:\niSCSI target: 10\n Target name: eui.xyz\n",
		     "malformed eui. target name");
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-13.x:y\n",
		     "invalid month in initiator name");
}

void test_parse_portals_that_coexist(void)
{
	const char *s =
		"iSCSI:\n"
		" Portal: 0.0.0.0:3260\n"
		" Portal: 192.0.2.1:3261\n"
		" Portal: [2001:db8::1]:3260\n";

	TEST_CHECK_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(conf.n_portals == 3);
}

void test_parse_allowed_networks(void)
{
	const char *s =
		"iSCSI:\n"
		" Portal: [::0]\n"
		" Allowed network: 192.0.2.0/24\n"
		" allowed   NETWORK: 2001:DB8::/32\n"
		" Allowed network: 192.0.2.7\n";
	char	big[2048];
	int	i, n;

	TEST_ASSERT_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!strcmp(conf.portals[0].addr, "::"));
	TEST_CHECK(conf.n_networks == 3);
	TEST_CHECK(!strcmp(conf.networks[0].addr, "192.0.2.0") &&
		   conf.networks[0].prefix == 24 && !conf.networks[0].ipv6);
	TEST_CHECK(!strcmp(conf.networks[1].addr, "2001:db8::") &&
		   conf.networks[1].prefix == 32 && conf.networks[1].ipv6);
	/* A bare address is one host */
	TEST_CHECK(!strcmp(conf.networks[2].addr, "192.0.2.7") &&
		   conf.networks[2].prefix == 32);

	expect_error("iSCSI:\n Allowed network: 192.0.2.0/33\n", "prefix too long");
	expect_error("iSCSI:\n Allowed network: 192.0.2.0/4294967320\n",
		     "prefix wrapping to 24 as int");
	expect_error("iSCSI:\n Allowed network: 192.0.2.0/\n", "empty prefix");
	expect_error("iSCSI:\n Allowed network: 192.0.2.0/2x\n", "junk in prefix");
	expect_error("iSCSI:\n Allowed network: 2001:db8::/-1\n", "negative prefix");
	expect_error("iSCSI:\n Allowed network: storage.example\n", "host name");
	expect_error("iSCSI:\n Allowed network: 192.0.2.1/24\n", "host bits");
	expect_error("iSCSI:\n Allowed network: ::ffff:192.0.2.0/120\n",
		     "IPv4-mapped network");
	expect_error("iSCSI:\n Allowed network: 2001:db8::/32\n"
		     " Allowed network: 2001:DB8:0::/32\n", "duplicate");
	n = snprintf(big, sizeof(big), "iSCSI:\n");
	for (i = 0; i <= FAB_MAX_NETWORKS; i++)
		n += snprintf(big + n, sizeof(big) - n,
			      " Allowed network: 10.0.%d.0/24\n", i);
	expect_error(big, "too many networks");
}

void test_nft_ruleset(void)
{
	char	*buf = NULL;
	size_t	 len = 0;
	int	 ports[FAB_MAX_PORTS], n;
	FILE	*fp;

	TEST_ASSERT(parse("iSCSI:\n Portal: 192.0.2.10\n Portal: [::]:3261\n"
			  " Portal: 198.51.100.1:3261\n"
			  " Allowed network: 192.0.2.0/24\n"
			  " Allowed network: 198.51.100.7\n",
			  &conf, err, sizeof(err)) == 0);
	n = fab_ports(&conf, ports, FAB_MAX_PORTS);
	fp = open_memstream(&buf, &len);
	fab_nft_ruleset(fp, &conf, ports, n);
	fclose(fp);
	TEST_CHECK_(!strcmp(buf,
		"add table inet mhvtl_fabrics\n"
		"delete table inet mhvtl_fabrics\n"
		"table inet mhvtl_fabrics {\n"
		"\tset ports {\n\t\ttype inet_service\n\t\telements = { 3260, 3261 }\n\t}\n"
		"\tset allowed4 {\n\t\ttype ipv4_addr\n\t\tflags interval\n"
		"\t\telements = { 192.0.2.0/24, 198.51.100.7/32 }\n\t}\n"
		"\tset allowed6 {\n\t\ttype ipv6_addr\n\t\tflags interval\n\t}\n"
		"\tchain input {\n"
		"\t\ttype filter hook input priority 0; policy accept;\n"
		"\t\tiifname \"lo\" accept\n"
		"\t\ttcp dport @ports ip saddr @allowed4 accept\n"
		"\t\ttcp dport @ports ip6 saddr @allowed6 accept\n"
		"\t\ttcp dport @ports drop\n"
		"\t}\n}\n"), "%s", buf);
	free(buf);
}

void test_secret_never_in_error(void)
{
	TEST_CHECK(parse("iSCSI:\niSCSI target: 10\n CHAP secret: hunter2 x\n",
			 &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "hunter2") == NULL, "error leaks secret: %s", err);
}

void test_chap_secret_length(void)
{
	char	buf[1024], secret[FAB_SECRET_MAX + 1];

	/* RFC 7143 section 9.2.1: 96 bits, 12 octets, or more */
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijk\n",
		     "11-octet CHAP secret");
	TEST_CHECK_(strstr(err, "abcdefghijk") == NULL, "error leaks secret: %s", err);
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijkl\n"
		     " Mutual CHAP name: b\n Mutual CHAP secret: mnopqrstuvw\n",
		     "11-octet mutual CHAP secret");

	/* LIO stores at most 255 bytes (MAX_PASS_LEN 256 with the NUL) */
	memset(secret, 'x', sizeof(secret));
	secret[FAB_SECRET_MAX - 1] = '\0';
	snprintf(buf, sizeof(buf),
		 "iSCSI:\niSCSI target: 10\n CHAP name: a\n CHAP secret: %s\n", secret);
	TEST_CHECK_(parse(buf, &conf, err, sizeof(err)) == 0, "%s", err);
	secret[FAB_SECRET_MAX - 1] = 'x';
	secret[FAB_SECRET_MAX] = '\0';
	snprintf(buf, sizeof(buf),
		 "iSCSI:\niSCSI target: 10\n CHAP name: a\n CHAP secret: %s\n", secret);
	expect_error(buf, "256-octet CHAP secret");
}

void test_chap_secret_one_direction(void)
{
	/* RFC 7143 section 9.2.1: never one secret for both directions,
	 * also across records */
	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijklmnop\n"
		     "iSCSI target: 30\n CHAP name: b\n CHAP secret: 0123456789abcdef\n"
		     " Mutual CHAP name: t\n Mutual CHAP secret: abcdefghijklmnop\n",
		     "CHAP secret of one record is the mutual secret of another");
	TEST_CHECK_(strstr(err, "abcdefghijklmnop") == NULL, "error leaks secret: %s", err);
	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijklmnop\n"
		     " Mutual CHAP name: t\n Mutual CHAP secret: 0123456789abcdef\n"
		     "iSCSI target: 30\n CHAP name: b\n CHAP secret: 0123456789abcdef\n",
		     "mutual secret of one record is the CHAP secret of a later one");
	/* The same secret in the same direction is allowed (with a warning) */
	TEST_CHECK_(parse("iSCSI:\n"
			  "iSCSI target: 10\n CHAP name: a\n CHAP secret: abcdefghijklmnop\n"
			  "iSCSI target: 30\n CHAP name: a\n CHAP secret: abcdefghijklmnop\n",
			  &conf, err, sizeof(err)) == 0, "%s", err);
}

/* fab_conf_warn() output for a configuration that parses */
static char *warnings(const char *s)
{
	static char	 out[4096];
	char		*buf = NULL;
	size_t		 len = 0;
	FILE		*fp;

	TEST_ASSERT_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	fp = open_memstream(&buf, &len);
	fab_conf_warn(&conf, fp, "f.conf");
	fclose(fp);
	snprintf(out, sizeof(out), "%s", buf);
	free(buf);
	return out;
}

void test_warn_short_secret(void)
{
	char *w;

	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     " CHAP name: a\n CHAP secret: abcdefghijklmno\n");
	TEST_CHECK_(strstr(w, "target 10: CHAP secret shorter than 16 octets") != NULL,
		    "warnings: %s", w);
	TEST_CHECK_(strstr(w, "IPsec") != NULL, "warnings: %s", w);
	TEST_CHECK_(strstr(w, "abcdefghijklmno") == NULL, "warning leaks secret");
	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     " CHAP name: a\n CHAP secret: abcdefghijklmnop\n"
		     " Mutual CHAP name: b\n Mutual CHAP secret: 0123456789abcde\n");
	TEST_CHECK_(strstr(w, "shorter than 16") != NULL, "mutual: %s", w);
	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     " CHAP name: a\n CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "shorter") == NULL, "16 octets: %s", w);
	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmno\n");
	TEST_CHECK_(strstr(w, "target 10, initiator iqn.2024-01.x:y: CHAP secret shorter") != NULL,
		    "initiator: %s", w);
	/* No initiator falls back to the record's short secret */
	w = warnings("iSCSI:\niSCSI target: 10\n CHAP name: r\n CHAP secret: abcdefghijklm\n"
		     " Initiator name: iqn.2024-01.x:y\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "shorter") == NULL, "unused record secret: %s", w);
	/* Demo mode authenticates unlisted initiators with it */
	w = warnings("iSCSI:\niSCSI target: 10\n Demo mode: yes\n"
		     " CHAP name: r\n CHAP secret: abcdefghijklm\n"
		     " Initiator name: iqn.2024-01.x:y\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "target 10: CHAP secret shorter") != NULL,
		    "demo mode record secret: %s", w);
}

/* A family with portals but no Allowed network gets only local connections */
void test_warn_allowed_network(void)
{
	char *w;

	w = warnings("iSCSI:\n Portal: 192.0.2.10\n Allowed network: 2001:db8::/32\n");
	TEST_CHECK_(strstr(w, "f.conf: no IPv4 Allowed network") != NULL, "v4 portal: %s", w);
	w = warnings("iSCSI:\n Portal: [2001:db8::1]\n Allowed network: 192.0.2.0/24\n");
	TEST_CHECK_(strstr(w, "no IPv6 Allowed network") != NULL, "v6 portal: %s", w);
	/* [::] takes IPv4 too */
	w = warnings("iSCSI:\n Portal: [::]\n Allowed network: 2001:db8::/32\n");
	TEST_CHECK_(strstr(w, "no IPv4 Allowed network") != NULL, "[::] portal: %s", w);
	/* No Portal line: the default portal is IPv4 */
	w = warnings("iSCSI:\n Allowed network: 2001:db8::/32\n");
	TEST_CHECK_(strstr(w, "no IPv4 Allowed network") != NULL, "default portal: %s", w);
	w = warnings("iSCSI:\n Portal: 192.0.2.10\n Portal: [2001:db8::1]\n"
		     " Allowed network: 192.0.2.0/24\n Allowed network: 2001:db8::/32\n");
	TEST_CHECK_(strstr(w, "Allowed network") == NULL, "both families: %s", w);
	/* Without any Allowed network nothing is filtered */
	w = warnings("iSCSI:\n Portal: 192.0.2.10\n");
	TEST_CHECK_(strstr(w, "Allowed network") == NULL, "no filter: %s", w);
}

void test_per_initiator_chap(void)
{
	const char *s =
		"iSCSI:\n"
		"iSCSI target: 10\n"
		" CHAP name: shared\n"
		" CHAP secret: abcdefghijklmnop\n"
		" Initiator name: iqn.2024-01.com.example:a\n"
		"  Initiator CHAP name: a\n"
		"  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
		"  Initiator mutual CHAP name: vtl\n"
		"  Initiator mutual CHAP secret: tttttttttttttttt\n"
		" Initiator name: iqn.2024-01.com.example:b\n"
		" Initiator name: iqn.2024-01.com.example:c\n"
		"  initiator chap NAME: c\n"
		"  Initiator CHAP secret: cccccccccccccccc\n";
	const struct fab_target *t;

	TEST_ASSERT_(parse(s, &conf, err, sizeof(err)) == 0, "%s", err);
	t = &conf.targets[0];
	TEST_CHECK(!strcmp(fab_initiator_auth(t, 0)->name, "a"));
	TEST_CHECK(!strcmp(fab_initiator_auth(t, 0)->mutual_secret, "tttttttttttttttt"));
	/* No lines of its own: the record's */
	TEST_CHECK(fab_initiator_auth(t, 1) == &t->auth);
	TEST_CHECK(!strcmp(fab_initiator_auth(t, 1)->name, "shared"));
	/* Own lines replace the record's completely, mutual CHAP included */
	TEST_CHECK(!strcmp(fab_initiator_auth(t, 2)->secret, "cccccccccccccccc"));
	TEST_CHECK(!fab_initiator_auth(t, 2)->mutual_name[0]);

	/* Only per-initiator CHAP: still a secret, still CHAP */
	TEST_CHECK_(parse("iSCSI:\niSCSI target: 10\n"
			  " Initiator name: iqn.2024-01.com.example:a\n"
			  "  Initiator CHAP name: a\n"
			  "  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n",
			  &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(conf.has_secret);
}

void test_per_initiator_chap_errors(void)
{
	expect_error("iSCSI:\niSCSI target: 10\n Initiator CHAP name: a\n"
		     " Initiator CHAP secret: aaaaaaaaaaaaaaaa\n",
		     "initiator CHAP before any Initiator name");
	TEST_CHECK_(strstr(err, "Initiator name line") != NULL, "error: %s", err);
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     " Initiator CHAP name: a\n", "initiator CHAP name without secret");
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     " Initiator CHAP secret: aaaaaaaaaaa\n", "short initiator secret");
	expect_error("iSCSI:\niSCSI target: 10\n CHAP name: r\n CHAP secret: rrrrrrrrrrrrrrrr\n"
		     " Initiator name: iqn.2024-01.x:a\n"
		     " Initiator mutual CHAP name: t\n"
		     " Initiator mutual CHAP secret: tttttttttttttttt\n",
		     "initiator mutual CHAP without CHAP");
	TEST_CHECK_(strstr(err, "replace the record's") != NULL, "error: %s", err);
	expect_error("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     " Initiator CHAP nme: a\n", "typo in initiator CHAP field");
	TEST_CHECK_(strstr(err, "unknown") != NULL, "error: %s", err);
	/* LIO enables authentication per TPG: all initiators or none */
	expect_error("iSCSI:\niSCSI target: 10\n"
		     " Initiator name: iqn.2024-01.x:a\n"
		     " Initiator name: iqn.2024-01.x:b\n"
		     "  Initiator CHAP name: b\n"
		     "  Initiator CHAP secret: bbbbbbbbbbbbbbbb\n",
		     "one initiator with CHAP, one without");
	TEST_CHECK_(strstr(err, "iqn.2024-01.x:b has CHAP and iqn.2024-01.x:a has none") != NULL,
		    "error: %s", err);
	/* RFC 7143 section 9.2.1 across initiators and records */
	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
		     "iSCSI target: 30\n Initiator name: iqn.2024-01.x:b\n"
		     "  Initiator CHAP name: b\n  Initiator CHAP secret: bbbbbbbbbbbbbbbb\n"
		     "  Initiator mutual CHAP name: t\n"
		     "  Initiator mutual CHAP secret: aaaaaaaaaaaaaaaa\n",
		     "initiator CHAP secret is another initiator's mutual secret");
	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n CHAP name: r\n CHAP secret: rrrrrrrrrrrrrrrr\n"
		     " Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
		     "  Initiator mutual CHAP name: t\n"
		     "  Initiator mutual CHAP secret: rrrrrrrrrrrrrrrr\n"
		     " Initiator name: iqn.2024-01.x:b\n",
		     "initiator mutual secret is the record's CHAP secret");
	/* Record lines every initiator overrides are not checked against */
	TEST_CHECK_(parse("iSCSI:\n"
			  "iSCSI target: 10\n CHAP name: r\n CHAP secret: rrrrrrrrrrrrrrrr\n"
			  " Initiator name: iqn.2024-01.x:a\n"
			  "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
			  "  Initiator mutual CHAP name: t\n"
			  "  Initiator mutual CHAP secret: rrrrrrrrrrrrrrrr\n",
			  &conf, err, sizeof(err)) == 0, "%s", err);
}

/* LIO authenticates demo mode (dynamic) sessions with the TPG's auth/ */
void test_demo_mode_chap(void)
{
	char *w;

	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n Demo mode: yes\n"
		     " CHAP name: r\n CHAP secret: rrrrrrrrrrrr\n"
		     " Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
		     "  Initiator mutual CHAP name: t\n"
		     "  Initiator mutual CHAP secret: rrrrrrrrrrrr\n",
		     "demo mode record secret is an initiator's mutual secret");
	TEST_CHECK_(strstr(err, "one secret must not authenticate both") != NULL,
		    "error: %s", err);
	expect_error("iSCSI:\n"
		     "iSCSI target: 10\n Demo mode: yes\n"
		     " Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n",
		     "demo mode, initiator CHAP, no record CHAP");
	TEST_CHECK_(strstr(err, "line 2: target 10: demo mode with CHAP needs the record's CHAP") != NULL,
		    "error: %s", err);
	TEST_CHECK_(parse("iSCSI:\n"
			  "iSCSI target: 10\n Demo mode: yes\n"
			  " CHAP name: r\n CHAP secret: rrrrrrrrrrrrrrrr\n"
			  " Initiator name: iqn.2024-01.x:a\n"
			  "  Initiator CHAP name: a\n  Initiator CHAP secret: aaaaaaaaaaaaaaaa\n"
			  " Initiator name: iqn.2024-01.x:b\n",
			  &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(fab_target_chap(&conf.targets[0]));
	w = warnings("iSCSI:\niSCSI target: 10\n Demo mode: yes\n"
		     " Initiator name: iqn.2024-01.x:y\n");
	TEST_CHECK(!fab_target_chap(&conf.targets[0]));
	TEST_CHECK_(strstr(w, "target 10 has no CHAP") != NULL, "warnings: %s", w);
	w = warnings("iSCSI:\niSCSI target: 10\n Demo mode: yes\n");
	TEST_CHECK_(strstr(w, "CHAP") == NULL, "warnings: %s", w);
}

void test_warn_no_chap(void)
{
	char *w;

	/* RFC 7143 section 9: no security is a SHOULD NOT */
	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     "iSCSI target: 30\n");
	TEST_CHECK_(strstr(w, "target 10 has no CHAP") != NULL, "warnings: %s", w);
	/* A record without initiators exports nothing: no warning */
	TEST_CHECK_(strstr(w, "target 30") == NULL, "warnings: %s", w);
	w = warnings("iSCSI:\niSCSI target: 10\n Initiator name: iqn.2024-01.x:y\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "no CHAP") == NULL, "warnings: %s", w);
}

void test_warn_shared_secret(void)
{
	char *w;

	/* A record's CHAP applies to all its initiators */
	w = warnings("iSCSI:\niSCSI target: 10\n"
		     " Initiator name: iqn.2024-01.x:a\n Initiator name: iqn.2024-01.x:b\n"
		     " CHAP name: s\n CHAP secret: abcdefghijklmnop\n"
		     " Mutual CHAP name: t\n Mutual CHAP secret: 0123456789abcdef\n");
	TEST_CHECK_(strstr(w, "iqn.2024-01.x:a and iqn.2024-01.x:b (target 10) share a CHAP secret") != NULL,
		    "warnings: %s", w);
	TEST_CHECK_(strstr(w, "share a mutual CHAP secret") != NULL, "warnings: %s", w);
	TEST_CHECK_(strstr(w, "abcdefghijklmnop") == NULL, "warning leaks secret");

	/* Across records, between per-initiator secrets, reported once */
	w = warnings("iSCSI:\n"
		     "iSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n"
		     "iSCSI target: 30\n Initiator name: iqn.2024-01.x:b\n"
		     "  Initiator CHAP name: b\n  Initiator CHAP secret: abcdefghijklmnop\n"
		     " Initiator name: iqn.2024-01.x:c\n"
		     "  Initiator CHAP name: c\n  Initiator CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "iqn.2024-01.x:a and iqn.2024-01.x:b (target 30) share") != NULL,
		    "warnings: %s", w);
	TEST_CHECK_(strstr(w, "x:b and") == NULL, "reported twice: %s", w);

	/* One initiator, one secret, several targets: allowed by 9.2.1 */
	w = warnings("iSCSI:\n"
		     "iSCSI target: 10\n Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n"
		     "iSCSI target: 30\n Initiator name: iqn.2024-01.x:a\n"
		     "  Initiator CHAP name: a\n  Initiator CHAP secret: abcdefghijklmnop\n");
	TEST_CHECK_(strstr(w, "share") == NULL, "warnings: %s", w);
}

void test_plan_library(void)
{
	const char *s =
		"iSCSI:\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: iqn.2024-01.com.example:pbs1\n"
		"iSCSI target: 30\n"
		" Target name: iqn.2024-01.com.example:custom\n"
		" Initiator name: iqn.2024-01.com.example:pbs1\n"
		"iSCSI target: 50\n"
		" Initiator name: iqn.2024-01.com.example:pbs1\n";
	struct fab_target *t;

	TEST_ASSERT_(plan(s, &conf, err, sizeof(err)) == 0, "%s", err);

	t = &conf.targets[0];
	TEST_CHECK_(!strcmp(t->wwn, W10), "wwn %s", t->wwn);
	TEST_CHECK(t->n_luns == 3);
	TEST_CHECK(t->luns[0].lun == 0 && !strcmp(t->luns[0].backstore, "lib10"));
	TEST_CHECK(t->luns[1].lun == 1 && !strcmp(t->luns[1].backstore, "tape11"));
	TEST_CHECK(t->luns[2].lun == 2 && !strcmp(t->luns[2].backstore, "tape12"));

	/* LUN follows the drive slot, not the record order */
	t = &conf.targets[1];
	TEST_CHECK(!strcmp(t->wwn, "iqn.2024-01.com.example:custom"));
	TEST_CHECK(t->n_luns == 2 && t->luns[1].lun == 4 &&
		   !strcmp(t->luns[1].backstore, "tape31"));

	/* Standalone drive: LUN 0 */
	t = &conf.targets[2];
	TEST_CHECK(!strcmp(t->wwn, BASE ".tape50"));
	TEST_CHECK(t->n_luns == 1 && t->luns[0].lun == 0 &&
		   !strcmp(t->luns[0].backstore, "tape50"));
}

void test_plan_errors(void)
{
	TEST_CHECK(plan("iSCSI:\niSCSI target: 99\n", &conf, err, sizeof(err)));
	TEST_MSG("%s", err);
	/* A drive inside a library is exported with its library */
	TEST_CHECK(plan("iSCSI:\niSCSI target: 11\n", &conf, err, sizeof(err)));
	TEST_MSG("%s", err);
	/* Two targets ending up with the same name */
	TEST_CHECK(plan("iSCSI:\n Base name: " BASE "\niSCSI target: 10\n"
			"iSCSI target: 30\n Target name: " W10 "\n",
			&conf, err, sizeof(err)));
	TEST_MSG("%s", err);
	/* ... also when the later one is a standalone drive */
	TEST_CHECK(plan("iSCSI:\n Base name: " BASE "\n"
			"iSCSI target: 10\n Target name: " BASE ".tape50\n"
			"iSCSI target: 50\n", &conf, err, sizeof(err)));
	TEST_MSG("%s", err);
}

void test_plan_base_name_required(void)
{
	/* No default: the naming authority is the administrator's domain */
	TEST_CHECK(plan("iSCSI:\niSCSI target: 10\n", &conf, err, sizeof(err)));
	TEST_CHECK_(strstr(err, "Base name") != NULL, "error: %s", err);
	/* Not needed when every target is named */
	TEST_CHECK_(plan("iSCSI:\niSCSI target: 10\n Target name: " W10 "\n",
			 &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_CHECK(!strcmp(conf.targets[0].wwn, W10));
}

/* mhvtl_tcmu_handler's tcm_loop layout: the same LUNs, found per device */
void test_device_lun(void)
{
	static const char dup[] =
		"Library: 10 CHANNEL: 00 TARGET: 00 LUN: 00\n"
		"Drive: 11 CHANNEL: 00 TARGET: 01 LUN: 00\n"
		" Library ID: 10 Slot: 01\n"
		"Drive: 12 CHANNEL: 00 TARGET: 02 LUN: 00\n"
		" Library ID: 10 Slot: 01\n"
		"Drive: 13 CHANNEL: 00 TARGET: 03 LUN: 00\n"
		" Library ID: 20 Slot: 01\n"
		"Library: 30 CHANNEL: 00 TARGET: 08 LUN: 00\n"
		"Drive: 31 CHANNEL: 00 TARGET: 09 LUN: 00\n"
		" Library ID: 30 Slot: 04\n";
	static struct fab_topology topo;
	static struct fab_target t;
	struct {
		long	id, target;
		int	lun;
	} ok[] = {
		{ 10, 10, 0 }, { 11, 10, 1 }, { 12, 10, 2 },
		{ 30, 30, 0 }, { 31, 30, 4 },	/* LUN = Slot */
		{ 50, 50, 0 },			/* standalone drive */
	};
	FILE	*fp = mem(DEVICE_CONF);
	size_t	 i;

	TEST_ASSERT(fab_topology_parse(fp, &topo, err, sizeof(err)) == 0);
	fclose(fp);
	for (i = 0; i < sizeof(ok) / sizeof(ok[0]); i++) {
		int lun = fab_device_lun(&topo, ok[i].id, &t, err, sizeof(err));

		TEST_CHECK_(lun == ok[i].lun && t.id == ok[i].target,
			    "device %ld: LUN %d of target %ld (%s)", ok[i].id,
			    lun, t.id, lun < 0 ? err : "");
	}
	TEST_CHECK(fab_device_lun(&topo, 30, &t, err, sizeof(err)) == 0 &&
		   t.n_luns == 2 && t.luns[1].lun == 4 &&
		   !strcmp(t.luns[1].backstore, "tape31"));
	TEST_CHECK(fab_device_lun(&topo, 99, &t, err, sizeof(err)) < 0);
	TEST_MSG("%s", err);

	fp = mem(dup);
	TEST_ASSERT(fab_topology_parse(fp, &topo, err, sizeof(err)) == 0);
	fclose(fp);
	/* Two drives in one slot: that library fails, others do not */
	TEST_CHECK(fab_device_lun(&topo, 11, &t, err, sizeof(err)) < 0);
	TEST_CHECK_(strstr(err, "LUN 1") != NULL, "error: %s", err);
	TEST_CHECK(fab_device_lun(&topo, 31, &t, err, sizeof(err)) == 4);
	/* A drive whose library is not in device.conf */
	TEST_CHECK(fab_device_lun(&topo, 13, &t, err, sizeof(err)) < 0);
	TEST_MSG("%s", err);
}

/* ---- configfs engine against a fake tree ---- */

static char root[256], state[300];

/*
 * Stands in for nft: logs its arguments, and the ruleset of -f, to nft.log.
 * Exits with the number in nft.rc (default 0); when that is not 0 it prints
 * the kernel's "does not exist" error, as nft does for a missing table.
 */
static void fake_nft(void)
{
	char	p[512];
	FILE	*fp;

	snprintf(p, sizeof(p), "%s/nft", root);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fprintf(fp,
		"#!/bin/sh\n"
		"d=%s\n"
		"echo \"ARGS $*\" >> $d/nft.log\n"
		"[ \"$1\" = -f ] && cat \"$2\" >> $d/nft.log\n"
		"rc=$(cat $d/nft.rc 2>/dev/null || echo 0)\n"
		"[ $rc = 0 ] || echo 'Error: No such file or directory' >&2\n"
		"exit $rc\n", root);
	fclose(fp);
	chmod(p, 0755);
	snprintf(fab_nft_path, sizeof(fab_nft_path), "%s", p);
}

static void set_nft_rc(const char *rc)
{
	char	p[512];
	FILE	*fp;

	snprintf(p, sizeof(p), "%s/nft.rc", root);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fputs(rc, fp);
	fclose(fp);
}

/* nft.log, emptied after reading */
static char *nft_log(void)
{
	static char	log[16384];
	char		p[512];
	FILE		*fp;
	size_t		n = 0;

	snprintf(p, sizeof(p), "%s/nft.log", root);
	fp = fopen(p, "r");
	if (fp) {
		n = fread(log, 1, sizeof(log) - 1, fp);
		fclose(fp);
		unlink(p);
	}
	log[n] = '\0';
	return log;
}

static void fake_setup(void)
{
	const char *bs[] = { "lib10", "tape11", "tape12", "lib30", "tape31" };
	char p[512];
	size_t i;

	snprintf(root, sizeof(root), "/tmp/mhvtl-fabrics-XXXXXX");
	TEST_ASSERT(mkdtemp(root) != NULL);
	snprintf(state, sizeof(state), "%s/state", root);
	snprintf(cfs_root, sizeof(cfs_root), "%s/target", root);
	snprintf(fab_state_path, sizeof(fab_state_path), "%s", state);
	cfs_fake = 1;
	fab_wait_seconds = 0;
	fake_nft();

	/* The handler's backstores, enabled */
	for (i = 0; i < sizeof(bs) / sizeof(bs[0]); i++) {
		FILE *fp;

		snprintf(p, sizeof(p), "%s/target", root);
		mkdir(p, 0755);
		snprintf(p, sizeof(p), "%s/target/core", root);
		mkdir(p, 0755);
		snprintf(p, sizeof(p), "%s/target/core/user_0", root);
		mkdir(p, 0755);
		snprintf(p, sizeof(p), "%s/target/core/user_0/%s", root, bs[i]);
		mkdir(p, 0755);
		snprintf(p, sizeof(p), "%s/target/core/user_0/%s/enable", root, bs[i]);
		fp = fopen(p, "w");
		fputs("1\n", fp);
		fclose(fp);
	}
}

static void fake_teardown(void)
{
	char cmd[300];

	snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
	(void)!system(cmd);
}

static int exists(const char *fmt, const char *a, const char *b)
{
	char		p[1024], q[512];
	struct stat	st;

	snprintf(q, sizeof(q), fmt, a, b);
	snprintf(p, sizeof(p), "%s/%s", cfs_root, q);
	return lstat(p, &st) == 0;
}

static char *read_file(const char *fmt, const char *a, const char *b)
{
	static char	v[256];
	char		p[1024], q[512];
	FILE		*fp;

	snprintf(q, sizeof(q), fmt, a, b);
	snprintf(p, sizeof(p), "%s/%s", cfs_root, q);
	v[0] = '\0';
	fp = fopen(p, "r");
	if (fp) {
		if (!fgets(v, sizeof(v), fp))
			v[0] = '\0';
		fclose(fp);
	}
	return v;
}

#define DATAOUT	"iscsi/%s/tpgt_1/acls/%s/attrib/dataout_timeout"

/* Session parameters apply_tpg sets for tape on every target */
static void check_tape_params(const char *wwn)
{
	static const struct {
		const char *param, *val;
	} want[] = {
		{ "InitialR2T", "No" },
		{ "ImmediateData", "Yes" },
		{ "FirstBurstLength", "262144" },
		{ "MaxBurstLength", "1048576" },
		{ "MaxRecvDataSegmentLength", "262144" },
		{ "MaxXmitDataSegmentLength", "262144" },
	};
	size_t	i;

	for (i = 0; i < sizeof(want) / sizeof(want[0]); i++)
		TEST_CHECK_(!strcmp(read_file("iscsi/%s/tpgt_1/param/%s", wwn,
					      want[i].param), want[i].val),
			    "%s %s", wwn, want[i].param);
}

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
	" CHAP secret: abcdefghijkl\n"
	"iSCSI target: 30\n"
	" Initiator name: " I1 "\n";

void test_apply_builds_tree(void)
{
	fake_setup();
	TEST_ASSERT_(plan(CONF_TWO, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);

	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_0/lib10%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_2/tape12%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I2));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/np/192.0.2.10:3260%s", W10, ""));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/enable%s", W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/generate_node_acls%s",
				     W10, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_discovery%s",
				     W10, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_write_protect%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/cache_dynamic_acls%s",
				     W10, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/password",
				     W10, I1), "abcdefghijkl"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/userid_mutual",
				     W10, I1), "NULL"));
	check_tape_params(W10);
	check_tape_params(W30);
	TEST_CHECK(!strcmp(read_file(DATAOUT, W10, I1), "30"));
	TEST_CHECK(!strcmp(read_file(DATAOUT, W10, I2), "30"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W30, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/param/AuthMethod%s",
				     W30, ""), "None"));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_4/tape31%s", W30, ""));

	/* Second apply changes nothing and succeeds */
	TEST_CHECK_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I2));

	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s%s", W30, ""));
	/* Backstores belong to the handler and stay */
	TEST_CHECK(exists("core/user_0/lib10%s%s", "", ""));
	TEST_CHECK(access(state, F_OK) != 0);
	fake_teardown();
}

static const char CONF_TWO_DEMO[] =
	"iSCSI:\n"
	" Portal: 192.0.2.10:3260\n"
	" Base name: " BASE "\n"
	"iSCSI target: 10\n"
    " Demo mode: yes\n"
	" Initiator name: " I1 "\n"
	" Initiator name: " I2 "\n"
	" CHAP name: pbs\n"
	" CHAP secret: abcdefghijkl\n"
	"iSCSI target: 30\n"
    " Demo mode: no\n"
	" Initiator name: " I1 "\n";

void test_apply_builds_tree_demo(void)
{
	fake_setup();
	TEST_ASSERT_(plan(CONF_TWO_DEMO, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);

	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_0/lib10%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_2/tape12%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I2));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/np/192.0.2.10:3260%s", W10, ""));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/enable%s", W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/generate_node_acls%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_discovery%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_write_protect%s",
				     W10, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/cache_dynamic_acls%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/userid%s",
				     W10, ""), "pbs"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/password%s",
				     W10, ""), "abcdefghijkl"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/userid_mutual%s",
				     W10, ""), "NULL"));
	check_tape_params(W10);
	check_tape_params(W30);
	TEST_CHECK(!strcmp(read_file(DATAOUT, W10, I1), "30"));
	TEST_CHECK(!strcmp(read_file(DATAOUT, W10, I2), "30"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/generate_node_acls%s",
				     W30, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_discovery%s",
				     W30, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/demo_mode_write_protect%s",
				     W30, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/cache_dynamic_acls%s",
				     W30, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W30, ""), "0"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/param/AuthMethod%s",
				     W30, ""), "None"));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_4/tape31%s", W30, ""));

	/* Second apply changes nothing and succeeds */
	TEST_CHECK_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I2));

	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s%s", W30, ""));
	/* Backstores belong to the handler and stay */
	TEST_CHECK(exists("core/user_0/lib10%s%s", "", ""));
	TEST_CHECK(access(state, F_OK) != 0);
	fake_teardown();
}

/* Demo mode with the record's CHAP and an initiator's own: unlisted
 * initiators authenticate with the record's lines in the TPG auth/ group,
 * the listed one with its own in its ACL. */
void test_apply_demo_initiator_chap(void)
{
	const char *s =
		"iSCSI:\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Demo mode: yes\n"
		" CHAP name: demo\n"
		" CHAP secret: dddddddddddddddd\n"
		" Initiator name: " I1 "\n"
		"  Initiator CHAP name: pbs1\n"
		"  Initiator CHAP secret: 1111111111111111\n"
		"  Initiator mutual CHAP name: vtl\n"
		"  Initiator mutual CHAP secret: mmmmmmmmmmmmmmmm\n";

	fake_setup();
	TEST_ASSERT_(plan(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/generate_node_acls%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/param/AuthMethod%s",
				     W10, ""), "CHAP"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/userid%s",
				     W10, ""), "demo"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/password%s",
				     W10, ""), "dddddddddddddddd"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/auth/userid_mutual%s",
				     W10, ""), "NULL"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/userid",
				     W10, I1), "pbs1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/password",
				     W10, I1), "1111111111111111"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/password_mutual",
				     W10, I1), "mmmmmmmmmmmmmmmm"));
	fake_teardown();
}

void test_apply_per_initiator_chap(void)
{
	const char *s =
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
		"  Initiator CHAP secret: 2222222222222222\n";
	char	*buf = NULL;
	size_t	 len = 0;
	FILE	*out;

	fake_setup();
	TEST_ASSERT_(plan(s, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W10, ""), "1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/param/AuthMethod%s",
				     W10, ""), "CHAP"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/userid",
				     W10, I1), "pbs1"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/password_mutual",
				     W10, I1), "mmmmmmmmmmmmmmmm"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/password",
				     W10, I2), "2222222222222222"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/userid_mutual",
				     W10, I2), "NULL"));

	out = open_memstream(&buf, &len);
	fab_status(out, &fabric_iscsi, &conf);
	fclose(out);
	TEST_CHECK(strstr(buf, "\"name\":\"" I1 "\",\"present\":true,\"chap\":true,\"mutual_chap\":true") != NULL);
	TEST_CHECK(strstr(buf, "\"name\":\"" I2 "\",\"present\":true,\"chap\":true,\"mutual_chap\":false") != NULL);
	TEST_CHECK_(strstr(buf, "1111111111111111") == NULL, "status leaks secret");
	TEST_MSG("%s", buf);
	free(buf);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

void test_apply_reconciles(void)
{
	const char *smaller =
		"iSCSI:\n"
		" Portal: 192.0.2.11\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n";

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);

	/* Drop initiator 2, library 30, CHAP, and move the portal */
	TEST_ASSERT_(plan(smaller, &conf, err, sizeof(err)) == 0, "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s", W10, I1));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/acls/%s", W10, I2));
	TEST_CHECK_(!exists("iscsi/%s%s", W30, ""),
		    "target removed from the config is torn down");
	TEST_CHECK(exists("iscsi/%s/tpgt_1/np/192.0.2.11:3260%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/np/192.0.2.10:3260%s", W10, ""));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/acls/%s/auth/userid",
				     W10, I1), "NULL"));
	TEST_CHECK(!strcmp(read_file("iscsi/%s/tpgt_1/attrib/authentication%s",
				     W10, ""), "0"));
	/* A re-apply keeps the tape parameters and the Data-Out timeout */
	check_tape_params(W10);
	TEST_CHECK(!strcmp(read_file(DATAOUT, W10, I1), "30"));

	/* remove with an empty configuration still uses the state file */
	memset(&conf, 0, sizeof(conf));
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	fake_teardown();
}

void test_apply_prunes_lun(void)
{
	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);

	/* A drive removed from device.conf: its LUN and mapped LUNs go */
	conf.targets[0].n_luns = 2;
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/lun/lun_2%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/acls/%s/lun_2", W10, I1));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I1));
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

static void touch(const char *fmt, const char *a, const char *b)
{
	char	p[1024], q[512];
	FILE	*fp;

	snprintf(q, sizeof(q), fmt, a, b);
	snprintf(p, sizeof(p), "%s/%s", cfs_root, q);
	fp = fopen(p, "w");
	if (fp)
		fclose(fp);
}

static int links_to(const char *fmt, const char *a, const char *b,
		    const char *base)
{
	char	p[1024], q[512], l[1024], *c;
	ssize_t	n;

	snprintf(q, sizeof(q), fmt, a, b);
	snprintf(p, sizeof(p), "%s/%s", cfs_root, q);
	n = readlink(p, l, sizeof(l) - 1);
	if (n < 0)
		return 0;
	l[n] = '\0';
	c = strrchr(l, '/');
	return !strcmp(c ? c + 1 : l, base);
}

void test_apply_lun_moves_backstore(void)
{
	char tmp[FAB_BS_MAX];

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	/* Marks the mapped LUN group, so its rebuild can be seen */
	touch("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1);

	/* Drives 11 and 12 swap Slot values in device.conf. The fake
	 * backstores have no pr/ directory, as with a kernel without one:
	 * no registrations, so the move goes ahead */
	strcpy(tmp, conf.targets[0].luns[1].backstore);
	strcpy(conf.targets[0].luns[1].backstore, conf.targets[0].luns[2].backstore);
	strcpy(conf.targets[0].luns[2].backstore, tmp);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);

	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape12%s", W10, "", "tape12"));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/lun/lun_1/tape11%s", W10, ""));
	/* The kernel drops mapped LUNs when the TPG LUN is unlinked, so the
	 * ACL's group must have been rebuilt, in every ACL */
	TEST_CHECK_(!exists("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1),
		    "mapped LUN 1 was not rebuilt");
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I1, "lun_1"));
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/acls/%s/lun_2/lun", W10, I2, "lun_2"));
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

/* One line of LIO's pr/res_pr_registered_i_pts */
#define REG(node) node ",i,0x00023d000001 Key: 0x0000000000000001 PRgen: 0x00000001"
#define REG_I1	REG("iSCSI Node: " I1)
#define REG_I2	REG("iSCSI Node: " I2)

/* LIO's pr/res_pr_registered_i_pts of backstore bs */
static void write_pr(const char *bs, const char *regs)
{
	char	p[1024];
	FILE	*fp;

	snprintf(p, sizeof(p), "%s/core/user_0/%s/pr", cfs_root, bs);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/core/user_0/%s/pr/res_pr_registered_i_pts",
		 cfs_root, bs);
	fp = fopen(p, "w");
	TEST_ASSERT(fp != NULL);
	fprintf(fp, "SPC-3 PR Registrations:\n%s\n", regs);
	fclose(fp);
}

/* Drives 11 and 12 swap Slot values in device.conf */
static void swap_slots(void)
{
	char tmp[FAB_BS_MAX];

	strcpy(tmp, conf.targets[0].luns[1].backstore);
	strcpy(conf.targets[0].luns[1].backstore, conf.targets[0].luns[2].backstore);
	strcpy(conf.targets[0].luns[2].backstore, tmp);
}

/* fab_apply() with its stderr in out */
static int apply_stderr(char *out, size_t len)
{
	char	p[512];
	FILE	*fp;
	int	saved, fd, r;
	size_t	n;

	snprintf(p, sizeof(p), "%s/stderr", root);
	fflush(stderr);
	saved = dup(2);
	fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	TEST_ASSERT(saved >= 0 && fd >= 0);
	dup2(fd, 2);
	close(fd);
	r = fab_apply(&fabric_iscsi, &conf, err, sizeof(err));
	fflush(stderr);
	dup2(saved, 2);
	close(saved);
	fp = fopen(p, "r");
	TEST_ASSERT(fp != NULL);
	n = fread(out, 1, len - 1, fp);
	out[n] = '\0';
	fclose(fp);
	return r;
}

/* Apply CONF_TWO, and mark the mapped LUN groups to see them rebuilt */
static void pr_setup(void)
{
	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	touch("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1);
	touch("iscsi/%s/tpgt_1/acls/%s/lun_2/marker", W10, I1);
}

void test_apply_pr_slot_swap(void)
{
	char out[4096];

	pr_setup();
	/* No registrations: the move goes ahead */
	write_pr("tape11", "None");
	write_pr("tape12", "None");
	swap_slots();
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape12%s", W10, "", "tape12"));

	/* Moving back drops registrations on both: refused, every LUN
	 * named, nothing changed */
	write_pr("tape12", REG("loopback Node: naa.500140512345678") "\n" REG_I1);
	write_pr("tape11", REG_I2);
	touch("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1);
	swap_slots();
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 1 would drop the persistent reservation registrations on backstore tape12 of: " REG_I1) &&
		    strstr(err, W10 " LUN 2 would drop the persistent reservation registrations on backstore tape11 of: " REG_I2) &&
		    !strstr(err, "loopback") && strstr(err, "handler restart") &&
		    strstr(err, "-f apply"), "error: %s", err);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape12%s", W10, "", "tape12"));
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_2/tape11%s", W10, "", "tape11"));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1));

	/* Forced, it moves and lists what it drops, not the loopback line */
	fab_force = 1;
	TEST_CHECK_(apply_stderr(out, sizeof(out)) == 0, "%s", err);
	fab_force = 0;
	TEST_CHECK_(strstr(out, "LUN 1: dropping these persistent reservation registrations on backstore tape12: " REG_I1) &&
		    strstr(out, "LUN 2: dropping") && !strstr(out, "loopback"),
		    "stderr: %s", out);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape11%s", W10, "", "tape11"));
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_2/tape12%s", W10, "", "tape12"));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1));
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/acls/%s/lun_1/lun", W10, I1, "lun_1"));
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

void test_apply_pr_move_to_free_lun(void)
{
	pr_setup();
	write_pr("tape11", REG_I1);
	/* Drive 11 moves from Slot 1 to the free Slot 5 */
	conf.targets[0].luns[1].lun = 5;
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 1 would drop") != NULL, "error: %s", err);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape11%s", W10, "", "tape11"));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_1/marker", W10, I1));
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/lun/lun_5%s", W10, ""));
	fake_teardown();
}

void test_apply_pr_removed_lun(void)
{
	pr_setup();
	write_pr("tape12", REG_I1);
	/* Drive 12 removed from the library */
	conf.targets[0].n_luns = 2;
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 2 would drop") != NULL, "error: %s", err);
	TEST_CHECK(exists("iscsi/%s/tpgt_1/lun/lun_2/tape12%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_2/marker", W10, I1));
	fake_teardown();
}

void test_apply_pr_others_not_protected(void)
{
	const char *only10 =
		"iSCSI:\n"
		" Portal: 192.0.2.10:3260\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n";

	pr_setup();
	/* Loopback and initiators without an ACL on the target: theirs
	 * aren't freed, the move goes ahead */
	write_pr("tape12", REG("loopback Node: naa.500140512345678") "\n"
		 REG("iSCSI Node: iqn.2024-01.com.example:other"));
	swap_slots();
	TEST_CHECK_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_1/tape12%s", W10, "", "tape12"));

	/* An initiator removed from the record, and a record deleted: their
	 * registrations go without a check */
	write_pr("tape11", REG_I2);
	write_pr("tape31", REG_I1);
	TEST_ASSERT(plan(only10, &conf, err, sizeof(err)) == 0);
	TEST_CHECK_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("iscsi/%s/tpgt_1/acls/%s", W10, I2));
	TEST_CHECK(!exists("iscsi/%s%s", W30, ""));
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

void test_apply_pr_target_renamed(void)
{
	const char *renamed =
		"iSCSI:\n"
		" Portal: 192.0.2.10:3260\n"
		" Base name: iqn.2003-01.org.linux-iscsi.host-b:mhvtl\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n"
		" Initiator name: " I2 "\n"
		"iSCSI target: 30\n"
		" Initiator name: " I1 "\n";

	pr_setup();
	write_pr("lib10", REG_I2);
	TEST_ASSERT(plan(renamed, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 0 would drop the persistent reservation registrations on backstore lib10 of: " REG_I2) != NULL,
		    "error: %s", err);
	TEST_CHECK(exists("iscsi/%s/tpgt_1/acls/%s/lun_0/lun", W10, I2));
	TEST_CHECK(!exists("iscsi/iqn.2003-01.org.linux-iscsi.host-b:mhvtl.lib10%s%s", "", ""));
	fake_teardown();
}

void test_apply_pr_unreadable(void)
{
	char p[1024];

	pr_setup();
	/* Not ENOENT: can't tell, so refused */
	snprintf(p, sizeof(p), "%s/core/user_0/tape12/pr", cfs_root);
	mkdir(p, 0755);
	snprintf(p, sizeof(p), "%s/core/user_0/tape12/pr/res_pr_registered_i_pts",
		 cfs_root);
	mkdir(p, 0755);
	swap_slots();
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 2: cannot read the persistent reservation registrations of backstore tape12: Is a directory") != NULL,
		    "error: %s", err);
	TEST_CHECK(links_to("iscsi/%s/tpgt_1/lun/lun_2/tape12%s", W10, "", "tape12"));
	fake_teardown();
}

void test_apply_pr_listing_full(void)
{
	char	regs[4096] = "";
	int	i;

	pr_setup();
	/* A full page may hide registrations: refused */
	for (i = 0; i < 40; i++)
		strcat(regs, REG("loopback Node: naa.500140512345678") "\n");
	write_pr("tape12", regs);
	swap_slots();
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == -2);
	TEST_CHECK_(strstr(err, W10 " LUN 2: the persistent reservation registrations of backstore tape12 may be incomplete") != NULL,
		    "error: %s", err);
	fake_teardown();
}

void test_apply_keeps_unremovable_stale_target(void)
{
	const char *only10 =
		"iSCSI:\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n";
	char			blocker[1024];
	static struct fab_conf	empty;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);

	/* A symlink left in the TPG makes its removal fail, as a busy
	 * configfs group would */
	snprintf(blocker, sizeof(blocker), "%s/iscsi/%s/tpgt_1/blocker",
		 cfs_root, W30);
	TEST_ASSERT(symlink("/", blocker) == 0);

	TEST_ASSERT(plan(only10, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK(exists("iscsi/%s%s", W30, ""));

	/* Still owned: once it can go, remove with no configuration takes it */
	unlink(blocker);
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK(fab_remove(&fabric_iscsi, &empty, err, sizeof(err)) == 0);
	TEST_CHECK_(!exists("iscsi/%s%s", W30, ""),
		    "stale target dropped from the state file");
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	fake_teardown();
}

void test_remove_finds_target_with_old_name(void)
{
	static struct fab_conf	empty;
	char		p[1024];
	FILE		*fp;

	/* Created before names were fully validated: still owned */
	fake_setup();
	fp = fopen(state, "w");
	TEST_ASSERT(fp != NULL);
	fputs("iscsi iqn.x\n", fp);
	fclose(fp);
	snprintf(p, sizeof(p), "mkdir -p %s/iscsi/iqn.x/tpgt_1", cfs_root);
	TEST_ASSERT(system(p) == 0);
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK(fab_remove(&fabric_iscsi, &empty, err, sizeof(err)) == 0);
	TEST_CHECK(!exists("iscsi/iqn.x%s%s", "", ""));
	fake_teardown();
}

void test_remove_skips_empty_state_name(void)
{
	static struct fab_conf	empty;
	char		p[1024];
	FILE		*fp;

	/* fscanf reads "\0x" as a word whose string is empty: it must not
	 * be owned, or remove would rmdir the fabric directory */
	fake_setup();
	fp = fopen(state, "w");
	TEST_ASSERT(fp != NULL);
	fwrite("iscsi \0x\n", 1, 9, fp);
	fclose(fp);
	snprintf(p, sizeof(p), "%s/iscsi", cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK(fab_remove(&fabric_iscsi, &empty, err, sizeof(err)) == 0);
	TEST_CHECK(exists("iscsi%s%s", "", ""));
	fake_teardown();
}

void test_apply_waits_for_backstore(void)
{
	char p[1024];

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	snprintf(p, sizeof(p), "%s/core/user_0/tape31/enable", cfs_root);
	unlink(p);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "tape31") != NULL, "error: %s", err);
	/* Nothing is created while a backstore is missing */
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	fake_teardown();
}

void test_status_json(void)
{
	char	*buf = NULL;
	size_t	 len = 0;
	FILE	*out;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);

	out = open_memstream(&buf, &len);
	fab_status(out, &fabric_iscsi, &conf);
	fclose(out);
	TEST_CHECK(strstr(buf, "\"wwn\":\"" W10 "\",\"present\":true,\"enabled\":true") != NULL);
	TEST_CHECK(strstr(buf, "{\"portal\":\"192.0.2.10:3260\",\"mtu\":null}") != NULL);
	TEST_CHECK(strstr(buf, "{\"lun\":2,\"backstore\":\"tape12\",\"backstore_ready\":true,\"mapped\":true}") != NULL);
	TEST_CHECK(strstr(buf, "\"chap\":true") != NULL);
	TEST_CHECK_(strstr(buf, "abcdefghijkl") == NULL, "status leaks secret");
	TEST_CHECK(strstr(buf, "\"stale\":[]") != NULL);
	TEST_MSG("%s", buf);
	free(buf);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

static const char CONF_NET[] =
	"iSCSI:\n"
	" Portal: 192.0.2.10:3260\n"
	" Allowed network: 192.0.2.0/24\n"
	" Base name: " BASE "\n"
	"iSCSI target: 10\n"
	" Initiator name: " I1 "\n";

#define NFT_DELETE	"ARGS delete table inet mhvtl_fabrics\n"

void test_apply_firewall(void)
{
	const char *moved =
		"iSCSI:\n"
		" Portal: 192.0.2.10:3261\n"
		" Allowed network: 198.51.100.0/24\n"
		" Base name: " BASE "\n"
		"iSCSI target: 10\n"
		" Initiator name: " I1 "\n";
	char	*log, *second, *buf = NULL;
	size_t	 len = 0;
	FILE	*out;

	fake_setup();
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	log = nft_log();
	TEST_CHECK_(!strncmp(log, "ARGS -f ", 8) &&
		    strstr(log, "elements = { 3260 }") &&
		    strstr(log, "elements = { 192.0.2.0/24 }") &&
		    !strstr(strstr(log, "ARGS") + 1, "ARGS"), "%s", log);

	out = open_memstream(&buf, &len);
	fab_status(out, &fabric_iscsi, &conf);
	fclose(out);
	TEST_CHECK_(strstr(buf, "\"stale\":[],\"allowed_networks\":[\"192.0.2.0/24\"],"
			   "\"firewall_loaded\":true}\n") != NULL, "%s", buf);
	free(buf);
	nft_log();

	/* A moved portal: both ports while apply runs, then only the new one */
	TEST_ASSERT(plan(moved, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	log = nft_log();
	second = strstr(log + 1, "ARGS -f ");
	TEST_ASSERT_(second != NULL, "%s", log);
	*second++ = '\0';
	TEST_CHECK_(strstr(log, "elements = { 3261, 3260 }") &&
		    strstr(log, "elements = { 198.51.100.0/24 }"), "%s", log);
	TEST_CHECK_(strstr(second, "elements = { 3261 }") != NULL, "%s", second);

	/* remove deletes the table once the targets are gone */
	TEST_CHECK_(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK_(!strcmp(nft_log(), NFT_DELETE), "remove");
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	fake_teardown();
}

void test_remove_keeps_firewall_for_stuck_target(void)
{
	char blocker[1024];

	fake_setup();
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	nft_log();

	snprintf(blocker, sizeof(blocker), "%s/iscsi/%s/tpgt_1/blocker",
		 cfs_root, W10);
	TEST_ASSERT(symlink("/", blocker) == 0);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(!strcmp(nft_log(), ""), "table deleted with a target left");

	unlink(blocker);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(!strcmp(nft_log(), NFT_DELETE));
	fake_teardown();
}

void test_apply_fails_without_firewall(void)
{
	fake_setup();
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);

	/* nft not installed: nothing created, and nothing recorded, so
	 * remove does not need nft */
	unlink(fab_nft_path);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "install nftables") != NULL, "error: %s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK_(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);

	/* nft refuses the table */
	fake_nft();
	set_nft_rc("1");
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "nft") != NULL, "error: %s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));

	/* Once a table was loaded, a vanished nft does not untrack it */
	set_nft_rc("0");
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	unlink(fab_nft_path);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	fake_nft();
	nft_log();
	TEST_CHECK_(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(strstr(nft_log(), NFT_DELETE) != NULL);
	fake_teardown();
}

void test_no_networks_no_nft(void)
{
	char	*buf = NULL;
	size_t	 len = 0;
	FILE	*out;

	/* Without Allowed network, apply, status and remove never run nft */
	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	out = open_memstream(&buf, &len);
	fab_status(out, &fabric_iscsi, &conf);
	fclose(out);
	TEST_CHECK_(strstr(buf, "firewall") == NULL, "%s", buf);
	free(buf);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK_(!strcmp(nft_log(), ""), "nft ran");

	/* ... except once, to delete the table an earlier apply loaded */
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	nft_log();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK(!strcmp(nft_log(), NFT_DELETE));
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	TEST_CHECK_(!strcmp(nft_log(), ""), "nft ran again");
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

void test_state_records_firewall_first(void)
{
	char	p[1024], line[128] = "";
	FILE	*fp;

	fake_setup();
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);

	/* The state cannot be written: nothing is loaded without the record */
	snprintf(p, sizeof(p), "%s.tmp", state);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(!strcmp(nft_log(), ""), "nft ran without the state record");
	rmdir(p);

	/* The record comes first, ahead of any number of targets */
	TEST_ASSERT(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fp = fopen(state, "r");
	TEST_ASSERT(fp != NULL);
	TEST_CHECK(fgets(line, sizeof(line), fp) != NULL);
	fclose(fp);
	TEST_CHECK_(!strcmp(line, "nft mhvtl_fabrics\n"), "first line: %s", line);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0);
	fake_teardown();
}

/*
 * A test-only FC-like fabric: WWPN-named targets whose directories may
 * exist before apply (own_existing = 0), no endpoints. apply_tpg fails
 * while fakefc_fail_tpg is set; with fakefc_block_state it makes the
 * next write of the state file fail; with fakefc_race another tool
 * creates that target meanwhile.
 */
static const char *fakefc_race;
static int fakefc_fail_tpg;
static int fakefc_block_state;

static int fakefc_valid_wwn(const char *wwn)
{
	int i;

	/* xx:xx:xx:xx:xx:xx:xx:xx, lower case */
	for (i = 0; i < 23; i++)
		if (i % 3 == 2 ? wwn[i] != ':' :
		    !strchr("0123456789abcdef", wwn[i]) || !wwn[i])
			return 0;
	return wwn[23] == '\0';
}

static int fakefc_apply_tpg(const char *tpg, const struct fab_target *t)
{
	char p[600];

	(void)tpg;
	(void)t;
	if (fakefc_block_state) {
		/* A directory where state_write() creates its file */
		snprintf(p, sizeof(p), "%s.tmp", state);
		mkdir(p, 0755);
	}
	if (fakefc_race) {
		snprintf(p, sizeof(p), "%s/fakefc/%s", cfs_root, fakefc_race);
		mkdir(p, 0755);
	}
	if (!fakefc_fail_tpg)
		return 0;
	errno = EIO;
	return -1;
}

static const struct fabric_ops fabric_fakefc = {
	.name		= "fakefc",
	.valid_wwn	= fakefc_valid_wwn,
	.apply_tpg	= fakefc_apply_tpg,
};

#define FC_A	"20:01:34:80:0d:20:51:a8"
#define FC_B	"20:01:34:80:0d:20:51:a9"

/* The whole state file, "" when there is none */
static char *state_text(void)
{
	static char	buf[4096];
	FILE		*fp = fopen(state, "r");
	size_t		 n = 0;

	if (fp) {
		n = fread(buf, 1, sizeof(buf) - 1, fp);
		fclose(fp);
	}
	buf[n] = '\0';
	return buf;
}

static void put_state(const char *text)
{
	FILE *fp = fopen(state, "w");

	TEST_ASSERT(fp != NULL);
	fputs(text, fp);
	fclose(fp);
}

/* CONF_TWO with its two targets renamed to FC WWPNs */
static void plan_fc(void)
{
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	strcpy(conf.targets[0].wwn, FC_A);
	strcpy(conf.targets[1].wwn, FC_B);
}

void test_state_keeps_other_fabrics(void)
{
	static struct fab_conf	empty;

	fake_setup();
	put_state("fakefc " FC_A "\n");
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);

	/* iSCSI apply and remove leave the other fabric's line as it is */
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"
			    "iscsi " W10 "\niscsi " W30 "\n"),
		    "state: %s", state_text());
	TEST_CHECK_(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());

	/* The other fabric keeps iSCSI's lines and the table record, and
	 * drops a line of its own that is no WWN of it */
	put_state("nft mhvtl_fabrics\nfakefc ../x\nfakefc " FC_A "\n"
		  "iscsi " W10 "\n");
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK_(fab_remove(&fabric_fakefc, &empty, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "nft mhvtl_fabrics\niscsi " W10 "\n"),
		    "state: %s", state_text());

	/* The file goes only once no fabric has a line left */
	put_state("fakefc " FC_A "\n");
	TEST_CHECK(fab_remove(&fabric_iscsi, &empty, err, sizeof(err)) == 0);
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());
	TEST_CHECK(fab_remove(&fabric_fakefc, &empty, err, sizeof(err)) == 0);
	TEST_CHECK(access(state, F_OK) != 0);
	fake_teardown();
}

void test_state_owns_only_created_targets(void)
{
	static struct fab_conf	empty;

	fake_setup();
	plan_fc();

	/* An apply that fails after creating A keeps A in the state */
	fakefc_fail_tpg = 1;
	TEST_CHECK(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) != 0);
	fakefc_fail_tpg = 0;
	TEST_CHECK_(strstr(err, FC_A ": cannot set TPG attributes") != NULL,
		    "error: %s", err);
	TEST_CHECK(exists("fakefc/%s/tpgt_1%s", FC_A, ""));
	TEST_CHECK(!exists("fakefc/%s%s", FC_B, ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());

	/* A retry keeps it and records B, which it creates */
	TEST_ASSERT_(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\nfakefc " FC_B "\n"),
		    "state: %s", state_text());

	/* remove deletes both, from the state alone */
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK_(fab_remove(&fabric_fakefc, &empty, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(!exists("fakefc/%s%s", FC_B, ""));
	TEST_CHECK(access(state, F_OK) != 0);

	fake_teardown();
}

/* A target another tool made: apply refuses before changing anything */
void test_apply_refuses_foreign_target(void)
{
	char	p[1024];

	fake_setup();
	plan_fc();
	snprintf(p, sizeof(p), "%s/fakefc", cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/fakefc/" FC_B, cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/fakefc/" FC_B "/tpgt_1", cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/fakefc/" FC_B "/tpgt_1/lun", cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);
	snprintf(p, sizeof(p), "%s/fakefc/" FC_B "/tpgt_1/lun/lun_9", cfs_root);
	TEST_ASSERT(mkdir(p, 0755) == 0);

	TEST_CHECK(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, FC_B ": not owned") != NULL, "error: %s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(exists("fakefc/%s/tpgt_1/lun/lun_9%s", FC_B, ""));
	TEST_CHECK(!exists("fakefc/%s/tpgt_1/acls%s", FC_B, ""));
	TEST_CHECK(access(state, F_OK) != 0);

	/* remove leaves it too, although it is configured */
	TEST_CHECK_(fab_remove(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(exists("fakefc/%s/tpgt_1/lun/lun_9%s", FC_B, ""));
	fake_teardown();
}

/* A target another tool makes while apply runs is not taken over */
void test_apply_refuses_late_foreign_target(void)
{
	fake_setup();
	plan_fc();
	fakefc_race = FC_B;
	TEST_CHECK(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) != 0);
	fakefc_race = NULL;
	TEST_CHECK_(strstr(err, FC_B ": not owned") != NULL, "error: %s", err);
	TEST_CHECK(!exists("fakefc/%s/tpgt_1%s", FC_B, ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());
	TEST_CHECK_(fab_remove(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_A, ""));
	TEST_CHECK(exists("fakefc/%s%s", FC_B, ""));
	fake_teardown();
}

/* A malformed line doesn't hide the targets after it */
void test_state_skips_malformed_line(void)
{
	static struct fab_conf	empty;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	put_state("iscsi " W10 "\ngarbage\n\niscsi " W30 "\n");
	memset(&empty, 0, sizeof(empty));
	TEST_CHECK_(fab_remove(&fabric_iscsi, &empty, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s%s", W30, ""));
	TEST_CHECK(access(state, F_OK) != 0);
	fake_teardown();
}

/* A state file that can't be read stops apply and remove, unchanged */
void test_unreadable_state_is_kept(void)
{
	struct stat	st;
	int		i;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	for (i = 0; i < 2; i++) {
		/* A directory opens but read() fails; a symlink isn't opened */
		unlink(state);
		TEST_ASSERT((i ? symlink("/dev/null", state) :
			     mkdir(state, 0755)) == 0);
		TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
		TEST_CHECK_(strstr(err, "cannot read ") != NULL, "error: %s", err);
		TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
		TEST_CHECK_(strstr(err, "cannot read ") != NULL, "error: %s", err);
		TEST_CHECK(exists("iscsi/%s%s", W10, ""));
		TEST_CHECK(lstat(state, &st) == 0 &&
			   (i ? S_ISLNK(st.st_mode) : S_ISDIR(st.st_mode)));
		TEST_ASSERT(remove(state) == 0);
	}
	fake_teardown();
}

/* More lines that format fmt makes than fit: refused before any change */
static void state_overflow(const char *fmt)
{
	static char	text[8192];
	size_t		n;
	int		i;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	n = snprintf(text, sizeof(text), "iscsi " W10 "\n");
	for (i = 0; i < FAB_MAX_TARGETS * 2 + 1; i++)
		n += snprintf(text + n, sizeof(text) - n, fmt, i);
	put_state(text);
	conf.n_targets = 1;
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "cannot read ") != NULL, "error: %s", err);
	TEST_CHECK(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK(exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(exists("iscsi/%s%s", W30, ""));
	TEST_CHECK(!strcmp(state_text(), text));
	fake_teardown();
}

void test_state_overflow_changes_nothing(void)
{
	state_overflow("other t%d\n");
	state_overflow("iscsi " BASE ".t%d\n");
}

/* A repeated line is one target, not one more towards the limit */
void test_state_duplicate_lines(void)
{
	static char	text[8192];
	size_t		n = 0;
	int		i;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	TEST_ASSERT_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	for (i = 0; i < FAB_MAX_TARGETS * 2; i++)
		n += snprintf(text + n, sizeof(text) - n, "iscsi " W10 "\n");
	snprintf(text + n, sizeof(text) - n, "iscsi " W30 "\n");
	put_state(text);
	conf.n_targets = 0;
	TEST_CHECK_(fab_remove(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(!exists("iscsi/%s%s", W30, ""));
	fake_teardown();
}

/*
 * Old targets that can't be removed plus the configured ones are more than
 * fit: refused, as the next run couldn't read the file
 */
void test_state_write_overflow(void)
{
	static char	text[8192];
	char		p[1024];
	size_t		n = 0;
	int		i;

	fake_setup();
	TEST_ASSERT(plan(CONF_TWO, &conf, err, sizeof(err)) == 0);
	for (i = 0; i < FAB_MAX_TARGETS * 2 - 1; i++) {
		n += snprintf(text + n, sizeof(text) - n, "iscsi " BASE ".t%d\n", i);
		/* A symlink keeps rmdir from removing the target */
		snprintf(p, sizeof(p), "d=%s/iscsi/" BASE ".t%d; mkdir -p $d && ln -s x $d/busy",
			 cfs_root, i);
		TEST_ASSERT(system(p) == 0);
	}
	put_state(text);
	TEST_CHECK(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) != 0);
	TEST_CHECK_(strstr(err, "cannot write ") != NULL, "error: %s", err);
	TEST_CHECK(!exists("iscsi/%s%s", W10, ""));
	TEST_CHECK(!strcmp(state_text(), text));

	/* One target fewer fits */
	conf.n_targets = 1;
	TEST_CHECK_(fab_apply(&fabric_iscsi, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK(exists("iscsi/%s%s", W10, ""));
	fake_teardown();
}

/* A target that can't be recorded is not left behind unowned */
void test_unrecorded_target_is_removed(void)
{
	char	p[600];

	fake_setup();
	plan_fc();
	fakefc_block_state = 1;
	TEST_CHECK(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) != 0);
	fakefc_block_state = 0;
	TEST_CHECK_(strstr(err, "cannot write ") != NULL, "error: %s", err);
	TEST_CHECK(!exists("fakefc/%s%s", FC_B, ""));
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\n"),
		    "state: %s", state_text());

	/* So the next apply creates and records it */
	snprintf(p, sizeof(p), "%s.tmp", state);
	TEST_ASSERT(rmdir(p) == 0);
	TEST_CHECK_(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "fakefc " FC_A "\nfakefc " FC_B "\n"),
		    "state: %s", state_text());
	fake_teardown();
}

/* Allowed network is iSCSI's: another fabric neither loads nor records it */
void test_other_fabric_leaves_firewall(void)
{
	fake_setup();
	TEST_ASSERT(plan(CONF_NET, &conf, err, sizeof(err)) == 0);
	strcpy(conf.targets[0].wwn, FC_A);
	nft_log();
	put_state("nft mhvtl_fabrics\n");
	TEST_ASSERT_(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_ASSERT_(fab_apply(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		     "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "nft mhvtl_fabrics\nfakefc " FC_A "\n"),
		    "state: %s", state_text());
	TEST_CHECK_(fab_remove(&fabric_fakefc, &conf, err, sizeof(err)) == 0,
		    "%s", err);
	TEST_CHECK_(!strcmp(state_text(), "nft mhvtl_fabrics\n"),
		    "state: %s", state_text());
	TEST_CHECK_(!strstr(nft_log(), "ARGS"), "nft was called");
	fake_teardown();
}

TEST_LIST = {
	{ "parse_full", test_parse_full },
	{ "parse_field_names_are_loose", test_parse_field_names_are_loose },
	{ "parse_errors", test_parse_errors },
	{ "iscsi_names", test_iscsi_names },
	{ "base_name_must_be_iqn", test_base_name_must_be_iqn },
	{ "parse_portals_that_coexist", test_parse_portals_that_coexist },
	{ "parse_allowed_networks", test_parse_allowed_networks },
	{ "nft_ruleset", test_nft_ruleset },
	{ "secret_never_in_error", test_secret_never_in_error },
	{ "chap_secret_length", test_chap_secret_length },
	{ "chap_secret_one_direction", test_chap_secret_one_direction },
	{ "warn_short_secret", test_warn_short_secret },
	{ "warn_allowed_network", test_warn_allowed_network },
	{ "per_initiator_chap", test_per_initiator_chap },
	{ "per_initiator_chap_errors", test_per_initiator_chap_errors },
	{ "demo_mode_chap", test_demo_mode_chap },
	{ "warn_no_chap", test_warn_no_chap },
	{ "warn_shared_secret", test_warn_shared_secret },
	{ "plan_library", test_plan_library },
	{ "plan_errors", test_plan_errors },
	{ "plan_base_name_required", test_plan_base_name_required },
	{ "device_lun", test_device_lun },
	{ "apply_builds_tree", test_apply_builds_tree },
	{ "apply_builds_tree_demo", test_apply_builds_tree_demo },
	{ "apply_demo_initiator_chap", test_apply_demo_initiator_chap },
	{ "apply_per_initiator_chap", test_apply_per_initiator_chap },
	{ "apply_reconciles", test_apply_reconciles },
	{ "apply_prunes_lun", test_apply_prunes_lun },
	{ "apply_lun_moves_backstore", test_apply_lun_moves_backstore },
	{ "apply_pr_slot_swap", test_apply_pr_slot_swap },
	{ "apply_pr_move_to_free_lun", test_apply_pr_move_to_free_lun },
	{ "apply_pr_removed_lun", test_apply_pr_removed_lun },
	{ "apply_pr_others_not_protected", test_apply_pr_others_not_protected },
	{ "apply_pr_target_renamed", test_apply_pr_target_renamed },
	{ "apply_pr_unreadable", test_apply_pr_unreadable },
	{ "apply_pr_listing_full", test_apply_pr_listing_full },
	{ "apply_keeps_unremovable_stale_target", test_apply_keeps_unremovable_stale_target },
	{ "remove_finds_target_with_old_name", test_remove_finds_target_with_old_name },
	{ "remove_skips_empty_state_name", test_remove_skips_empty_state_name },
	{ "apply_waits_for_backstore", test_apply_waits_for_backstore },
	{ "status_json", test_status_json },
	{ "apply_firewall", test_apply_firewall },
	{ "remove_keeps_firewall_for_stuck_target", test_remove_keeps_firewall_for_stuck_target },
	{ "apply_fails_without_firewall", test_apply_fails_without_firewall },
	{ "no_networks_no_nft", test_no_networks_no_nft },
	{ "state_records_firewall_first", test_state_records_firewall_first },
	{ "state_keeps_other_fabrics", test_state_keeps_other_fabrics },
	{ "state_owns_only_created_targets", test_state_owns_only_created_targets },
	{ "apply_refuses_foreign_target", test_apply_refuses_foreign_target },
	{ "apply_refuses_late_foreign_target", test_apply_refuses_late_foreign_target },
	{ "state_skips_malformed_line", test_state_skips_malformed_line },
	{ "unreadable_state_is_kept", test_unreadable_state_is_kept },
	{ "state_overflow_changes_nothing", test_state_overflow_changes_nothing },
	{ "state_duplicate_lines", test_state_duplicate_lines },
	{ "state_write_overflow", test_state_write_overflow },
	{ "unrecorded_target_is_removed", test_unrecorded_target_is_removed },
	{ "other_fabric_leaves_firewall", test_other_fabric_leaves_firewall },
	{ NULL, NULL }
};
