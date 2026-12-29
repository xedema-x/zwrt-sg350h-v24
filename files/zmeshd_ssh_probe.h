/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * zmeshd_ssh_probe.h — non-blocking, read-only SSH telemetry collector for
 * ZTE OEM nodes whose stock 1905 agent never reports operating bandwidth or
 * TX power (0x03 bandwidth code is always 0, no 0x8F Operating Channel Report).
 *
 * Reads `iw dev` + `sendcmd cspd.dbd_task.DB p WLANBase` from a node via
 * dbclient using an ed25519 identity installed at /etc/zmesh/zte_node_ed25519.
 * No configuration is ever written on the node.
 */
#ifndef ZMESHD_SSH_PROBE_H
#define ZMESHD_SSH_PROBE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "zmesh_ir.h"

#define ZMESH_SSH_PROBE_KEY         "/etc/zmesh/zte_node_ed25519"
#define ZMESH_SSH_PROBE_USER        "Z500_w9bZ"
#define ZMESHD_SSH_PROBE_INTERVAL_MS 20000ULL
#define ZMESHD_SSH_PROBE_TIMEOUT_MS  8000ULL
#define ZMESHD_SSH_PROBE_STALE_MS    180000ULL
#define ZMESHD_SSH_PROBE_BUF_SZ      16384U

struct zmesh_ssh_probe {
	pid_t    pid;
	int      fd;
	uint8_t  al[6];
	uint64_t start_ms;
	uint64_t last_try_ms;
	uint64_t last_ok_ms;
	size_t   rr;
	size_t   len;
	bool     overflow;
	char     buf[ZMESH_SSH_PROBE_BUF_SZ];
};

void zmeshd_ssh_probe_init(struct zmesh_ssh_probe *p);
void zmeshd_ssh_probe_poll(struct zmesh_ssh_probe *p,
			   struct zmesh_node_ir *nodes, size_t node_count,
			   uint64_t now_ms);

#endif /* ZMESHD_SSH_PROBE_H */
