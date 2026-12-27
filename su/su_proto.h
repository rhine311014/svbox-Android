/* SPDX-License-Identifier: MIT */
/* Wire format between the guest `su` (svbox_su.c) and the host-side
 * authorization broker (su_broker.cpp). One request and one reply per
 * connection. The request carries no caller identity: the broker derives it
 * from SO_PEERCRED and svbox's published container credentials. */
#ifndef SVBOX_SU_PROTO_H
#define SVBOX_SU_PROTO_H

#include <stdint.h>

#define SVBOX_SU_SOCKET_NAME "svbox_su"
#define SVBOX_SU_GUEST_SOCKET "/dev/socket/" SVBOX_SU_SOCKET_NAME
#define SVBOX_SU_MAGIC 0x55535653u /* 'SVSU' */
#define SVBOX_SU_VERSION 1u
#define SVBOX_SU_CMD_MAX 480

struct sv_su_request {
    uint32_t magic;
    uint32_t version;
    uint32_t to_uid;
    uint32_t cmd_len;            /* 0: interactive shell */
    char cmd[SVBOX_SU_CMD_MAX];  /* Display only, possibly truncated. */
};

enum { SVBOX_SU_DENY = 0, SVBOX_SU_ALLOW = 1 };

struct sv_su_reply {
    uint32_t magic;
    uint32_t decision;
};

#endif /* SVBOX_SU_PROTO_H */
