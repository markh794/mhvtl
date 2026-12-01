/*
 * nftables source address filter for mhvtl-fabrics. See include/fabrics.h.
 *
 * LIO's node ACLs match initiator names, not addresses, so "Allowed network"
 * in fabrics.conf is enforced by a table of our own, inet mhvtl_fabrics (see
 * fab_nft_ruleset() for its content). Rules match the portal ports, not
 * their addresses: every listener on such a port is filtered, and IPv4
 * connections to a dual-stack [::] socket are matched as IPv4.
 *
 * The table is replaced in one "nft -f" transaction, "add table" first so
 * "delete table" succeeds when it does not exist yet: the ports are never
 * unfiltered between the old and the new rules (nft(8), "TABLES").
 * https://www.netfilter.org/projects/nftables/manpage.html
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fabrics.h"

char fab_nft_path[512] = "nft";

#define TABLE		"inet " FAB_NFT_TABLE
#define NFT_NOEXEC	127	/* nft_run(): nft could not be executed */

int fab_ports(const struct fab_conf *conf, int *ports, int max)
{
	int i, j, n = 0;

	if (!conf->n_portals && max > 0)
		ports[n++] = 3260;	/* the default portal, 0.0.0.0:3260 */
	for (i = 0; i < conf->n_portals && n < max; i++) {
		for (j = 0; j < n && ports[j] != conf->portals[i].port; j++)
			;
		if (j == n)
			ports[n++] = conf->portals[i].port;
	}
	return n;
}

static void put_set(FILE *fp, const struct fab_conf *conf, int ipv6)
{
	int i, n = 0;

	fprintf(fp, "\tset allowed%d {\n\t\ttype %s\n\t\tflags interval\n",
		ipv6 ? 6 : 4, ipv6 ? "ipv6_addr" : "ipv4_addr");
	for (i = 0; i < conf->n_networks; i++)
		if (conf->networks[i].ipv6 == ipv6)
			fprintf(fp, "%s%s/%d", n++ ? ", " : "\t\telements = { ",
				conf->networks[i].addr, conf->networks[i].prefix);
	fputs(n ? " }\n\t}\n" : "\t}\n", fp);
}

void fab_nft_ruleset(FILE *fp, const struct fab_conf *conf, const int *ports,
		     int n_ports)
{
	int i;

	fputs("add table " TABLE "\ndelete table " TABLE "\n"
	      "table " TABLE " {\n"
	      "\tset ports {\n\t\ttype inet_service\n\t\telements = { ", fp);
	for (i = 0; i < n_ports; i++)
		fprintf(fp, "%s%d", i ? ", " : "", ports[i]);
	fputs(" }\n\t}\n", fp);
	put_set(fp, conf, 0);
	put_set(fp, conf, 1);
	fputs("\tchain input {\n"
	      "\t\ttype filter hook input priority 0; policy accept;\n"
	      "\t\tiifname \"lo\" accept\n"
	      "\t\ttcp dport @ports ip saddr @allowed4 accept\n"
	      "\t\ttcp dport @ports ip6 saddr @allowed6 accept\n"
	      "\t\ttcp dport @ports drop\n"
	      "\t}\n}\n", fp);
}

/*
 * Run nft with up to four args, its stderr captured in errout. Returns its
 * exit status, NFT_NOEXEC when it cannot be executed, -1 on other errors.
 */
static int nft_run(const char *a1, const char *a2, const char *a3,
		   const char *a4, char *errout, size_t errlen)
{
	const char	*argv[] = { fab_nft_path, a1, a2, a3, a4, NULL };
	int		 pfd[2], st, fd;
	size_t		 got = 0;
	ssize_t		 r;
	pid_t		 pid;

	errout[0] = '\0';
	if (pipe2(pfd, O_CLOEXEC))
		return -1;
	fflush(NULL);
	pid = fork();
	if (pid == 0) {
		if ((fd = open("/dev/null", O_RDWR | O_CLOEXEC)) >= 0) {
			dup2(fd, STDIN_FILENO);
			dup2(fd, STDOUT_FILENO);
		}
		dup2(pfd[1], STDERR_FILENO);
		execvp(argv[0], (char *const *)argv);
		_exit(NFT_NOEXEC);
	}
	close(pfd[1]);
	while (pid > 0 && (r = read(pfd[0], errout + got, errlen - 1 - got)) != 0) {
		if (r < 0 && errno != EINTR)
			break;
		if (r > 0)
			got += r;
		if (got + 1 >= errlen)
			break;
	}
	errout[got] = '\0';
	close(pfd[0]);
	if (pid < 0)
		return -1;
	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* nft's first error line, from "Error: " on (it may follow a file:line) */
static const char *nft_error(char *s, int r)
{
	char *nl = strchr(s, '\n'), *e;

	if (r == NFT_NOEXEC)
		return "cannot be run; install nftables";
	if (nl)
		*nl = '\0';
	e = strstr(s, "Error: ");
	if (e)
		s = e + 7;
	return *s ? s : "failed";
}

/* The kernel's ENOENT: the table does not exist */
static int nft_absent(const char *out, int r)
{
	return r > 0 && r != NFT_NOEXEC && strstr(out, "No such file or directory");
}

int fab_firewall_loaded(void)
{
	char	out[512];
	int	r = nft_run("list", "table", "inet", FAB_NFT_TABLE, out,
			    sizeof(out));

	return !r ? 1 : nft_absent(out, r) ? 0 : -1;
}

int fab_firewall_remove(char *errbuf, size_t errlen)
{
	char	out[512];
	int	r = nft_run("delete", "table", "inet", FAB_NFT_TABLE, out,
			    sizeof(out));

	if (!r || nft_absent(out, r))
		return 0;
	snprintf(errbuf, errlen, "cannot delete nftables table " TABLE ": %s %s",
		 fab_nft_path, nft_error(out, r));
	return -1;
}

int fab_firewall_load(const char *dir, const struct fab_conf *conf,
		      const int *ports, int n_ports, char *errbuf, size_t errlen)
{
	char	 path[600], out[512];
	FILE	*fp;
	int	 fd, r;

	/* nft -f reads the ruleset from a private file next to the state */
	snprintf(path, sizeof(path), "%s/fabrics.nft.XXXXXX", dir);
	fd = mkstemp(path);
	if (fd < 0 || !(fp = fdopen(fd, "w"))) {
		if (fd >= 0) {
			close(fd);
			unlink(path);
		}
		snprintf(errbuf, errlen, "cannot write the nftables ruleset in %s: %s",
			 dir, strerror(errno));
		return -1;
	}
	fab_nft_ruleset(fp, conf, ports, n_ports);
	r = fclose(fp) ? -1 : nft_run("-f", path, NULL, NULL, out, sizeof(out));
	unlink(path);
	if (r) {
		snprintf(errbuf, errlen,
			 "Allowed network: %s cannot load nftables table " TABLE ": %s",
			 fab_nft_path, r < 0 ? strerror(errno) : nft_error(out, r));
		return r == NFT_NOEXEC ? -2 : -1;
	}
	return 0;
}
