/* SPDX-License-Identifier: MIT */
/* Opens /lib64/x.so (a link to /apex/x.so, same basename), then /lib64/y.so. */
static long sys4(long n, long a, long b, long c, long d)
{
    register long x8 __asm__("x8") = n, x0 __asm__("x0") = a, x1 __asm__("x1") = b,
                  x2 __asm__("x2") = c, x3 __asm__("x3") = d;
    __asm__ volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory", "cc");
    return x0;
}

static char first_byte(const char *path)
{
    char c = '?';
    long fd = sys4(56, -100, (long)path, 0, 0); /* openat */
    if (fd < 0) return '-';
    sys4(63, fd, (long)&c, 1, 0); /* read */
    sys4(57, fd, 0, 0, 0); /* close */
    return c;
}

void _start(void)
{
    char out[5];
    out[0] = first_byte("/lib64/x.so");
    out[1] = first_byte("/lib64/y.so");
    out[2] = first_byte("/lib64/z.so");
    out[3] = first_byte("/lib64/y.so");
    out[4] = '\n';
    sys4(64, 1, (long)out, 5, 0); /* write */
    sys4(94, 0, 0, 0, 0); /* exit_group */
    for (;;) ;
}
