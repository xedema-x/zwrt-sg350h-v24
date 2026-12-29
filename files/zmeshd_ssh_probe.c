/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_ssh_probe.c — non-blocking, read-only SSH telemetry collector.
 *
 * Stock ZTE OEM agents (BE5100 Pro+ / BE6800 Pro+) never report real operating
 * bandwidth or TX power over 1905.1: Device Information TLV 0x03 always fills
 * bandwidth code 0 and no 0x8F Operating Channel Report is ever sent.  The
 * device itself however exposes both via `iw dev` and `sendcmd ... p WLANBase`.
 *
 * This collector forks dbclient at most once every 20 seconds, rotates across
 * online zte_oem nodes, reads stdout non-blockingly with a hard timeout, and
 * applies the parsed values to the canonical node IR.  The daemon main loop is
 * never blocked by SSH I/O.
 */
#include "zmeshd_ssh_probe.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define ZMESH_SSH_MAX_IF  4U
#define ZMESH_SSH_MAX_ROW 4U

struct zmesh_iw_rec {
	char    ssid[33];
	uint8_t channel;
	uint16_t width;
};

struct zmesh_wlan_rec {
	uint8_t  band;
	uint8_t  txpower;
	uint16_t target_power;
	uint8_t  standard;
	uint8_t  bandwidth; /* WLANBase BandWidth enum (2=40MHz, 4=160MHz) */
	uint8_t  power_enhance; /* WLANBase PowerEnhance: 1=穿墙(high), 0=标准(middle) */
	bool     valid;
};

void zmeshd_ssh_probe_init(struct zmesh_ssh_probe *p)
{
	if (!p)
		return;
	memset(p, 0, sizeof(*p));
	p->fd = -1;
}

static void probe_parse_iw(const char *buf, size_t len,
			   struct zmesh_iw_rec *out, size_t *n_out)
{
	char line[512];
	char ssid[33] = "";
	bool ap = false;
	size_t pos = 0U;
	size_t n = 0U;

	*n_out = 0U;
	while (pos < len && n < ZMESH_SSH_MAX_IF) {
		size_t linelen = 0U;
		while (pos < len && buf[pos] != '\n' && linelen < sizeof(line) - 1U) {
			line[linelen++] = buf[pos++];
		}
		if (pos < len && buf[pos] == '\n')
			pos++;
		line[linelen] = '\0';

		const char *t = line;
		while (*t == ' ' || *t == '\t')
			t++;
		if (strncmp(t, "Interface ", 10) == 0) {
			ssid[0] = '\0';
			ap = false;
		} else if (strstr(line, "ssid ") != NULL) {
			const char *s = strstr(line, "ssid ") + 5;
			(void)snprintf(ssid, sizeof(ssid), "%.32s", s);
		} else if (strstr(line, "type AP") != NULL) {
			ap = true;
		} else if (ap && strstr(line, "channel ") != NULL &&
			   strstr(line, "width: ") != NULL) {
			unsigned ch = 0U, w = 0U;
			const char *c = strstr(line, "channel ");
			const char *b = strstr(line, "width: ");
			if (c && b && sscanf(c + 8, "%u", &ch) == 1 &&
			    sscanf(b + 7, "%u", &w) == 1 && ch > 0U && ch <= 196U &&
			    w >= 5U && w <= 640U) {
				memcpy(out[n].ssid, ssid, sizeof(out[n].ssid));
				out[n].channel = (uint8_t)ch;
				out[n].width = (uint16_t)w;
				n++;
				ap = false;
			}
		}
	}
	*n_out = n;
}

static void probe_parse_wlanbase(const char *buf, size_t len,
				 struct zmesh_wlan_rec *out, size_t *n_out)
{
	char line[512];
	struct zmesh_wlan_rec cur;
	unsigned row = 0U;
	bool in_tbl = false;
	bool in_row = false;
	size_t pos = 0U;
	size_t n = 0U;

	*n_out = 0U;
	memset(out, 0, ZMESH_SSH_MAX_ROW * sizeof(*out));
	while (pos < len && n < ZMESH_SSH_MAX_ROW) {
		size_t linelen = 0U;
		while (pos < len && buf[pos] != '\n' && linelen < sizeof(line) - 1U) {
			line[linelen++] = buf[pos++];
		}
		if (pos < len && buf[pos] == '\n')
			pos++;
		line[linelen] = '\0';

		if (strstr(line, "<Tbl name=\"WLANBase\"") != NULL) {
			in_tbl = true;
			continue;
		}
		if (!in_tbl)
			continue;
		if (strstr(line, "</Tbl>") != NULL)
			break;
		if (strstr(line, "<Row No=\"") != NULL) {
			(void)sscanf(strstr(line, "<Row No=\"") + 9, "%u", &row);
			memset(&cur, 0, sizeof(cur));
			in_row = true;
			continue;
		}
		if (in_row && strstr(line, "</Row>") != NULL) {
			if (row < ZMESH_SSH_MAX_ROW) {
				out[row] = cur;
				out[row].valid = true;
				if (row + 1U > n)
					n = row + 1U;
			}
			in_row = false;
			continue;
		}
		if (!in_row)
			continue;
		if (strstr(line, "<DM name=\"Band\" val=\"") != NULL) {
			unsigned v = 0U;
			(void)sscanf(strstr(line, "val=\"") + 5, "%u", &v);
			cur.band = (uint8_t)v;
		} else if (strstr(line, "<DM name=\"TxPower\" val=\"") != NULL) {
			int v = 0;
			(void)sscanf(strstr(line, "val=\"") + 5, "%d", &v);
			cur.txpower = (v >= 0 && v <= 255) ? (uint8_t)v : 0U;
		} else if (strstr(line, "<DM name=\"TargetPower\" val=\"") != NULL) {
			int v = 0;
			(void)sscanf(strstr(line, "val=\"") + 5, "%d", &v);
			cur.target_power = (v >= 0 && v <= 65535) ? (uint16_t)v : 0U;
		} else if (strstr(line, "<DM name=\"Standard\" val=\"") != NULL) {
			unsigned v = 0U;
			(void)sscanf(strstr(line, "val=\"") + 5, "%u", &v);
			cur.standard = (uint8_t)v;
		} else if (strstr(line, "<DM name=\"BandWidth\" val=\"") != NULL) {
			unsigned v = 0U;
			(void)sscanf(strstr(line, "val=\"") + 5, "%u", &v);
			cur.bandwidth = (v <= 255U) ? (uint8_t)v : 0U;
		} else if (strstr(line, "<DM name=\"PowerEnhance\" val=\"") != NULL) {
			unsigned v = 0U;
			(void)sscanf(strstr(line, "val=\"") + 5, "%u", &v);
			cur.power_enhance = (v != 0U) ? 1U : 0U;
		}
	}
	*n_out = n;
}

static void probe_apply(struct zmesh_node_ir *nd, const char *out, size_t len)
{
	struct zmesh_iw_rec iw[ZMESH_SSH_MAX_IF];
	struct zmesh_wlan_rec wl[ZMESH_SSH_MAX_ROW];
	size_t ni = 0U, nw = 0U, r;
	bool applied = false;

	if (!nd || !out || len == 0U)
		return;
	probe_parse_iw(out, len, iw, &ni);
	probe_parse_wlanbase(out, len, wl, &nw);

	for (r = 0U; r < nd->radio_count && r < ZMESH_MAX_RADIOS; ++r) {
		struct zmesh_radio_ir *rd = &nd->radios[r];
		const struct zmesh_iw_rec *mi = NULL;
		const struct zmesh_wlan_rec *mw = NULL;
		size_t k;

		/* Match iw dev AP entry by band + current channel first, then band
		 * alone.  SSID is only a last resort: ZTE OEM radios may carry the
		 * same SSID string on both bands, so SSID-first matching could map
		 * both radios onto one AP entry. */
		for (k = 0U; k < ni; ++k) {
			uint8_t b = (iw[k].channel <= 14U) ? 0U : 1U;
			if (b == rd->band &&
			    (rd->channel == 0U || rd->channel == iw[k].channel)) {
				mi = &iw[k];
				break;
			}
		}
		if (!mi) {
			for (k = 0U; k < ni; ++k) {
				uint8_t b = (iw[k].channel <= 14U) ? 0U : 1U;
				if (b == rd->band) {
					mi = &iw[k];
					break;
				}
			}
		}
		if (!mi && rd->ssid[0] != '\0') {
			for (k = 0U; k < ni; ++k) {
				if (iw[k].ssid[0] != '\0' &&
				    strcmp(rd->ssid, iw[k].ssid) == 0) {
					mi = &iw[k];
					break;
				}
			}
		}
		for (k = 0U; k < nw; ++k) {
			if (wl[k].valid && wl[k].band == rd->band) {
				mw = &wl[k];
				break;
			}
		}
		if (!mi && !mw)
			continue;

		if (mi) {
			rd->channel = mi->channel;
			rd->bw_mhz = mi->width;
			(void)snprintf(rd->htmode, sizeof(rd->htmode), "EHT%u",
				       (unsigned)mi->width);
			/* 2.4G channel <= 14, 5G channel >= 36 */
			rd->band = (mi->channel <= 14U) ? 0U : 1U;
		} else if (mw) {
			/* Fallback if `iw dev` yielded no usable AP record: the
			 * WLANBase BandWidth enum was verified against `iw dev`
			 * on real SR7115 / SR7310 nodes (2 = 40 MHz, 4 = 160 MHz). */
			uint16_t bw = 0U;
			if (mw->bandwidth == 2U)
				bw = 40U;
			else if (mw->bandwidth == 4U)
				bw = 160U;
			if (bw > 0U) {
				rd->bw_mhz = bw;
			(void)snprintf(rd->htmode, sizeof(rd->htmode),
				       "EHT%u", (unsigned)bw);
			}
		}
		if (rd->bw_mhz > 0U)
			rd->ssh_bw_valid = true;
		if (mw) {
			/* Verified on SR7115 / SR7310 / SR7110_Black WLANBase:
			 *   穿墙 (high)   = TxPower 1 + PowerEnhance 1
			 *   标准 (middle) = TxPower 1 + PowerEnhance 0
			 *   节能 (low)    = TxPower 5 + PowerEnhance 0
			 * TxPower is a vendor level index, not dBm; PowerEnhance
			 * distinguishes 穿墙 from 标准 when TxPower is 1. */
			if (mw->txpower == 1U)
				(void)snprintf(rd->power_level, sizeof(rd->power_level),
					       mw->power_enhance ? "high" : "middle");
			else if (mw->txpower >= 2U)
				(void)snprintf(rd->power_level, sizeof(rd->power_level), "low");
			/* TargetPower is a vendor-internal level, not a dBm measurement. */
			rd->txpower = 0;
			rd->txpower_label[0] = '\0';
		}
		applied = true;
	}
	if (applied)
		nd->ssh_telemetry_ok = true;
}

/* Autodiscovered ZTE OEM nodes never get mgmt_ip populated (that field is
 * only filled by the explicit adopt RPC).  Their AL-MAC is the radio interface
 * MAC, so the kernel ARP table on br-lan maps it directly to the IP assigned
 * by the main router.  Fall back to ARP lookup when mgmt_ip is empty. */
static bool probe_resolve_ip(const struct zmesh_node_ir *nd,
			     char *out, size_t out_sz)
{
	FILE *fp;
	char line[256];

	if (nd->mgmt_ip[0] && strncmp(nd->mgmt_ip, "unix:", 5U) != 0 &&
	    strchr(nd->mgmt_ip, ':') == NULL &&
	    strlen(nd->mgmt_ip) < out_sz) {
		(void)snprintf(out, out_sz, "%s", nd->mgmt_ip);
		return true;
	}

	fp = fopen("/proc/net/arp", "r");
	if (!fp)
		return false;
	while (fgets(line, sizeof(line), fp) != NULL) {
		char ip[64], htype[32], flags[32], hw[64], mask[32], dev[32];
		unsigned int m[6];
		size_t i;
		bool match = true;

		/* Columns: IP address, HW type, Flags, HW address, Mask, Device */
		if (sscanf(line, "%63s %31s %31s %63s %31s %31s",
			   ip, htype, flags, hw, mask, dev) != 6)
			continue;
		if (strcmp(flags, "0x2") != 0)
			continue;
		if (sscanf(hw, "%2x:%2x:%2x:%2x:%2x:%2x",
			   &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6)
			continue;
		for (i = 0U; i < 6U; ++i) {
			if ((uint8_t)m[i] != nd->al_mac[i]) {
				match = false;
				break;
			}
		}
		if (!match || strlen(ip) >= out_sz)
			continue;
		(void)snprintf(out, out_sz, "%s", ip);
		fclose(fp);
		return true;
	}
	fclose(fp);
	return false;
}

static bool probe_start(struct zmesh_ssh_probe *p,
			struct zmesh_node_ir *nodes, size_t node_count,
			uint64_t now_ms)
{
	size_t tries;
	int pipefd[2];
	pid_t pid;
	char ipbuf[64];
	const char *ip;

	if (!nodes || node_count == 0U || now_ms - p->last_try_ms < ZMESH_SSH_PROBE_INTERVAL_MS)
		return false;
	p->last_try_ms = now_ms;
	for (tries = 0U; tries < node_count; ++tries) {
		struct zmesh_node_ir *nd;
		p->rr = (p->rr + 1U) % node_count;
		nd = &nodes[p->rr];
		if (!nd->online || strcmp(nd->proto_id, "zte_oem") != 0)
			continue;
		if (!probe_resolve_ip(nd, ipbuf, sizeof(ipbuf)))
			continue;
		ip = ipbuf;

		if (pipe(pipefd) != 0)
			return false;
		pid = fork();
		if (pid == 0) {
			int devnull;
			close(pipefd[0]);
			(void)dup2(pipefd[1], STDOUT_FILENO);
			close(pipefd[1]);
			devnull = open("/dev/null", O_WRONLY);
			if (devnull >= 0) {
				(void)dup2(devnull, STDERR_FILENO);
				close(devnull);
			}
			execlp("dbclient", "dbclient", "-y", "-T", "-i",
			       ZMESH_SSH_PROBE_KEY, "-l", ZMESH_SSH_PROBE_USER,
			       ip, "iw dev; sendcmd cspd.dbd_task.DB p WLANBase",
			       (char *)NULL);
			_exit(127);
		}
		close(pipefd[1]);
		if (pid < 0) {
			close(pipefd[0]);
			return false;
		}
		(void)fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
		p->pid = pid;
		p->fd = pipefd[0];
		p->start_ms = now_ms;
		p->len = 0U;
		p->overflow = false;
		memcpy(p->al, nd->al_mac, 6U);
		return true;
	}
	/* No eligible node found; try again soon rather than waiting a full cycle. */
	p->last_try_ms = (now_ms > 1000ULL) ? (now_ms - 1000ULL) : 0ULL;
	return false;
}

static void probe_finish(struct zmesh_ssh_probe *p,
			 struct zmesh_node_ir *nodes, size_t node_count,
			 uint64_t now_ms)
{
	int status = 0;
	bool done = false;
	size_t i;

	if (waitpid(p->pid, &status, WNOHANG) == p->pid)
		done = true;
	else if (now_ms - p->start_ms >= ZMESH_SSH_PROBE_TIMEOUT_MS) {
		(void)kill(p->pid, SIGKILL);
		(void)waitpid(p->pid, &status, 0);
		done = true;
	}
	if (!done)
		return;

	if (p->fd >= 0)
		close(p->fd);
	p->fd = -1;
	p->pid = 0;
	if (status == 0 && p->len > 0U && !p->overflow) {
		for (i = 0U; i < node_count; ++i) {
			if (memcmp(nodes[i].al_mac, p->al, 6U) == 0) {
				probe_apply(&nodes[i], p->buf, p->len);
				if (nodes[i].ssh_telemetry_ok)
					p->last_ok_ms = now_ms;
				break;
			}
		}
	}
}

void zmeshd_ssh_probe_poll(struct zmesh_ssh_probe *p,
			   struct zmesh_node_ir *nodes, size_t node_count,
			   uint64_t now_ms)
{
	if (!p)
		return;
	if (p->pid > 0) {
		if (p->fd >= 0 && p->len < sizeof(p->buf) - 1U) {
			for (;;) {
				ssize_t n = read(p->fd, p->buf + p->len,
						 sizeof(p->buf) - 1U - p->len);
				if (n > 0) {
					p->len += (size_t)n;
					continue;
				}
				if (n == 0 || errno != EAGAIN)
					break;
				break;
			}
			p->buf[p->len] = '\0';
		}
		if (p->len >= sizeof(p->buf) - 1U)
			p->overflow = true;
		probe_finish(p, nodes, node_count, now_ms);
		return;
	}
	if (p->last_ok_ms > 0ULL && now_ms - p->last_ok_ms > ZMESH_SSH_PROBE_STALE_MS) {
		/* SSH became unavailable (e.g. node reboot) — drop stale live values
		 * and release the bandwidth guard so 1905 fallback can take over. */
		size_t i;
		for (i = 0U; i < node_count; ++i) {
			uint8_t r;
			nodes[i].ssh_telemetry_ok = false;
			for (r = 0U; r < nodes[i].radio_count && r < ZMESH_MAX_RADIOS; ++r) {
				if (nodes[i].radios[r].ssh_bw_valid) {
					nodes[i].radios[r].ssh_bw_valid = false;
					nodes[i].radios[r].bw_mhz = 0U;
					nodes[i].radios[r].htmode[0] = '\0';
				}
			}
		}
		p->last_ok_ms = 0ULL;
	}
	(void)probe_start(p, nodes, node_count, now_ms);
}
