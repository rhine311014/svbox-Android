/* SPDX-License-Identifier: MIT */
/* Guest `su` for svbox-Android, installed set-user-ID root at /system/xbin/su.
 *
 * svbox emulates set-user-ID on exec, so this program starts with the calling
 * app as real uid and container root as effective uid. It asks the host-side
 * broker whether that app may have root, then becomes the target user and
 * execs the shell in place: terminal, signals, working directory and exit
 * status need no forwarding.
 *
 * Freestanding and static on purpose. svbox does not set AT_SECURE, so a
 * dynamically linked set-user-ID program would honour the caller's LD_PRELOAD
 * and could be made to skip the authorization below. Being a static PIE
 * without a dynamic linker it must also contain no relocations: no static
 * tables of pointers. */
#include <stddef.h>
#include <stdint.h>

#include "su_proto.h"

#ifndef __aarch64__
#error "svbox su targets aarch64 only"
#endif

#define NR_setgroups 159
#define NR_close 57
#define NR_write 64
#define NR_read 63
#define NR_ppoll 73
#define NR_exit_group 94
#define NR_setresuid 147
#define NR_getresuid 148
#define NR_setresgid 149
#define NR_socket 198
#define NR_connect 203
#define NR_execve 221

#define EINTR 4
#define POLLIN 1
#define AF_UNIX 1
#define SOCK_STREAM 1
#define SOCK_CLOEXEC 02000000

#define REPLY_TIMEOUT_S 60
#define CMD_BUF 131072
#define MAX_ENV 1024
#define MAX_ARGS 1024
#define MAX_GROUPS 32

#define DEFAULT_SHELL "/system/bin/sh"
#define DEFAULT_PATH "PATH=/product/bin:/apex/com.android.runtime/bin:/apex/com.android.art/bin:" \
                     "/system_ext/bin:/system/bin:/system/xbin:/odm/bin:/vendor/bin:/vendor/xbin"

static long sys(long n, long a, long b, long c, long d, long e)
{
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
                     : "memory", "cc");
    return x0;
}

/* The compiler may emit calls to these even when freestanding. */
void *memset(void *dst, int c, size_t n)
{
    volatile unsigned char *p = dst;
    while (n--) *p++ = (unsigned char)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    volatile unsigned char *d = dst;
    const unsigned char *s = src;
    while (n--) *d++ = *s++;
    return dst;
}

static size_t length(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

static int equal(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static int starts_with(const char *s, const char *prefix)
{
    while (*prefix)
        if (*s++ != *prefix++) return 0;
    return 1;
}

static void print(int fd, const char *s) { sys(NR_write, fd, (long)s, (long)length(s), 0, 0); }

__attribute__((noreturn)) static void quit(int status)
{
    for (;;) sys(NR_exit_group, status, 0, 0, 0, 0);
}

__attribute__((noreturn)) static void fail(const char *what, const char *detail)
{
    print(2, "su: ");
    print(2, what);
    if (detail) { print(2, ": "); print(2, detail); }
    print(2, "\n");
    quit(1);
}

static void usage(int fd)
{
    print(fd,
          "SVBox su\n\n"
          "Usage: su [options] [user [command [argument...]]]\n\n"
          "  -c, --command COMMAND          run COMMAND (and all following arguments) with the shell\n"
          "  -g, --group GROUP              primary group\n"
          "  -G, --supp-group GROUP         supplementary group (repeatable)\n"
          "  -s, --shell SHELL              use SHELL instead of " DEFAULT_SHELL "\n"
          "  -, -l, --login                 start a login shell\n"
          "  -m, -p, --preserve-environment keep HOME, SHELL, USER and LOGNAME\n"
          "  -v, --version                  print the version\n"
          "  -V                             print the version code\n"
          "  -h, --help                     print this help\n\n"
          "Accepted for compatibility without effect: -mm, -M, --mount-master, -t PID, -Z CONTEXT\n");
}

/* Decimal id below 2^32 - 1 (which means "keep" to setresuid). */
static int parse_id(const char *s, uint32_t *out)
{
    uint64_t v = 0;
    if (!*s) return 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return 0;
        v = v * 10 + (uint64_t)(*s - '0');
        if (v >= 0xffffffffull) return 0;
    }
    *out = (uint32_t)v;
    return 1;
}

static uint32_t parse_user(const char *s)
{
    uint32_t id = 0;
    if (parse_id(s, &id)) return id;
    if (equal(s, "root")) return 0;
    if (equal(s, "system")) return 1000;
    if (equal(s, "shell")) return 2000;
    fail("unknown user", s);
}

struct options {
    uint32_t to_uid, gid;
    int gid_set, login, preserve;
    uint32_t groups[MAX_GROUPS];
    int group_count;
    const char *shell;
    const char *command; /* NULL: none given. */
};

static char command_buf[CMD_BUF];

/* argv[from..] joined with spaces; the length actually needed. */
static size_t join(char *out, size_t cap, char **argv, int from, int argc)
{
    size_t n = 0;
    for (int i = from; i < argc; i++) {
        if (i > from) { if (n + 1 < cap) out[n] = ' '; n++; }
        for (const char *p = argv[i]; *p; p++) { if (n + 1 < cap) out[n] = *p; n++; }
    }
    out[n < cap ? n : cap - 1] = 0;
    return n;
}

static const char *value_of(char **argv, int argc, int *i)
{
    if (*i + 1 >= argc) fail("option needs an argument", argv[*i]);
    return argv[++*i];
}

/* Options from argv[i] on; the index of the first other argument. */
static int parse_options(struct options *o, char **argv, int argc, int i)
{
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-') break;
        if (equal(a, "--")) { i++; break; }
        if (equal(a, "-c") || equal(a, "--command")) {
            if (i + 1 >= argc) fail("option needs an argument", a);
            if (join(command_buf, sizeof(command_buf), argv, i + 1, argc) >= sizeof(command_buf))
                fail("command too long", NULL);
            o->command = command_buf;
            return argc;
        }
        if (equal(a, "-") || equal(a, "-l") || equal(a, "--login")) o->login = 1;
        else if (equal(a, "-m") || equal(a, "-p") || equal(a, "--preserve-environment")) o->preserve = 1;
        else if (equal(a, "-s") || equal(a, "--shell")) o->shell = value_of(argv, argc, &i);
        else if (equal(a, "-g") || equal(a, "--group")) {
            if (!parse_id(value_of(argv, argc, &i), &o->gid)) fail("invalid group", argv[i]);
            o->gid_set = 1;
        } else if (equal(a, "-G") || equal(a, "--supp-group")) {
            if (o->group_count == MAX_GROUPS) fail("too many groups", NULL);
            if (!parse_id(value_of(argv, argc, &i), &o->groups[o->group_count]))
                fail("invalid group", argv[i]);
            o->group_count++;
        } else if (equal(a, "-t") || equal(a, "--target") || equal(a, "-Z") || equal(a, "--context"))
            (void)value_of(argv, argc, &i);
        else if (equal(a, "-mm") || equal(a, "-M") || equal(a, "--mount-master")) continue;
        else if (equal(a, "-v") || equal(a, "--version")) { print(1, "1.0:SVBOXSU\n"); quit(0); }
        else if (equal(a, "-V")) { print(1, "1\n"); quit(0); }
        else if (equal(a, "-h") || equal(a, "--help")) { usage(1); quit(0); }
        else { print(2, "su: unknown option: "); print(2, a); print(2, "\n"); usage(2); quit(2); }
    }
    return i;
}

static int authorized(uint32_t to_uid, const char *command)
{
    struct { uint16_t family; char path[108]; } addr;
    struct sv_su_request req;
    struct sv_su_reply reply;
    memset(&addr, 0, sizeof(addr));
    memset(&req, 0, sizeof(req));
    memset(&reply, 0, sizeof(reply));
    addr.family = AF_UNIX;
    memcpy(addr.path, SVBOX_SU_GUEST_SOCKET, sizeof(SVBOX_SU_GUEST_SOCKET));

    req.magic = SVBOX_SU_MAGIC;
    req.version = SVBOX_SU_VERSION;
    req.to_uid = to_uid;
    while (command && command[req.cmd_len] && req.cmd_len < SVBOX_SU_CMD_MAX) {
        req.cmd[req.cmd_len] = command[req.cmd_len];
        req.cmd_len++;
    }

    long fd = sys(NR_socket, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, 0, 0);
    if (fd < 0) return 0;
    if (sys(NR_connect, fd, (long)&addr, 2 + sizeof(SVBOX_SU_GUEST_SOCKET), 0, 0) < 0) {
        sys(NR_close, fd, 0, 0, 0, 0);
        print(2, "su: root access is not enabled for this device\n");
        return 0;
    }
    for (size_t done = 0; done < sizeof(req);) {
        long n = sys(NR_write, fd, (long)((char *)&req + done), (long)(sizeof(req) - done), 0, 0);
        if (n == -EINTR) continue;
        if (n <= 0) goto out;
        done += (size_t)n;
    }
    for (size_t done = 0; done < sizeof(reply);) {
        struct { int fd; short events, revents; } p = { (int)fd, POLLIN, 0 };
        struct { long s, ns; } limit = { REPLY_TIMEOUT_S, 0 };
        long n = sys(NR_ppoll, (long)&p, 1, (long)&limit, 0, 0);
        if (n == -EINTR) continue;
        if (n <= 0) goto out;
        n = sys(NR_read, fd, (long)((char *)&reply + done), (long)(sizeof(reply) - done), 0, 0);
        if (n == -EINTR) continue;
        if (n <= 0) goto out;
        done += (size_t)n;
    }
out:
    sys(NR_close, fd, 0, 0, 0, 0);
    return reply.magic == SVBOX_SU_MAGIC && reply.decision == SVBOX_SU_ALLOW;
}

static char *new_env[MAX_ENV + 8];
static char *new_argv[MAX_ARGS + 8];
static char shell_env[4096];

static char **build_env(char **envp, const struct options *o)
{
    int n = 0, has_path = 0;
    for (; *envp; envp++) {
        const char *e = *envp;
        /* The caller's loader settings are for its own process: Termux's
         * LD_PRELOAD, for one, breaks a root shell. */
        if (starts_with(e, "LD_")) continue;
        if (!o->preserve && (starts_with(e, "HOME=") || starts_with(e, "SHELL=") ||
                             starts_with(e, "USER=") || starts_with(e, "LOGNAME=")))
            continue;
        if (starts_with(e, "PATH=")) has_path = 1;
        if (n == MAX_ENV) fail("environment too large", NULL);
        new_env[n++] = *envp;
    }
    if (!has_path) new_env[n++] = (char *)DEFAULT_PATH;
    if (!o->preserve) {
        size_t len = length(o->shell);
        if (len + sizeof("SHELL=") > sizeof(shell_env)) fail("shell path too long", NULL);
        memcpy(shell_env, "SHELL=", 6);
        memcpy(shell_env + 6, o->shell, len + 1);
        new_env[n++] = shell_env;
        new_env[n++] = (char *)"HOME=/";
        if (o->to_uid == 0) {
            new_env[n++] = (char *)"USER=root";
            new_env[n++] = (char *)"LOGNAME=root";
        }
    }
    new_env[n] = NULL;
    return new_env;
}

__attribute__((noreturn, used)) void su_main(long *sp)
{
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    char **envp = argv + argc + 1;

    struct options o;
    memset(&o, 0, sizeof(o));
    o.shell = DEFAULT_SHELL;

    int i = parse_options(&o, argv, argc, 1);
    if (!o.command && i < argc) {
        o.to_uid = parse_user(argv[i++]);
        i = parse_options(&o, argv, argc, i); /* su USER -c COMMAND */
    }
    int direct = !o.command && i < argc; /* AOSP style: su USER PROGRAM ARG... */

    /* This also makes svbox publish the ids of this process, which is what
     * the broker identifies the caller by: before the connect. */
    uint32_t ruid = 0xffffffffu, euid = 0xffffffffu, suid = 0xffffffffu;
    if (sys(NR_getresuid, (long)&ruid, (long)&euid, (long)&suid, 0, 0) < 0 || euid != 0)
        fail("not installed set-user-ID root", NULL);
    if (ruid != 0) {
        const char *shown = o.command;
        if (direct) {
            join(command_buf, sizeof(command_buf), argv, i, argc);
            shown = command_buf;
        }
        if (!authorized(o.to_uid, shown)) fail("permission denied", NULL);
    }

    if (!o.gid_set) o.gid = o.to_uid;
    if (o.group_count == 0) o.groups[o.group_count++] = o.gid;
    if (sys(NR_setgroups, o.group_count, (long)o.groups, 0, 0, 0) < 0 ||
        sys(NR_setresgid, o.gid, o.gid, o.gid, 0, 0) < 0 ||
        sys(NR_setresuid, o.to_uid, o.to_uid, o.to_uid, 0, 0) < 0)
        fail("cannot switch user", NULL);

    int n = 0;
    new_argv[n++] = o.login ? (char *)"-sh" : (char *)o.shell;
    if (o.command) {
        new_argv[n++] = (char *)"-c";
        new_argv[n++] = (char *)o.command;
    } else if (direct) {
        if (argc - i > MAX_ARGS) fail("too many arguments", NULL);
        new_argv[n++] = (char *)"-c";
        new_argv[n++] = (char *)"exec \"$@\"";
        new_argv[n++] = (char *)"su";
        while (i < argc) new_argv[n++] = argv[i++];
    }
    new_argv[n] = NULL;
    sys(NR_execve, (long)o.shell, (long)new_argv, (long)build_env(envp, &o), 0, 0);
    fail("cannot run", o.shell);
}

__asm__(".text\n"
        ".globl _start\n"
        ".type _start, %function\n"
        "_start:\n"
        "    mov x29, xzr\n"
        "    mov x30, xzr\n"
        "    mov x0, sp\n"
        "    and sp, x0, #~15\n"
        "    b su_main\n");
