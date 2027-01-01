/* Host test of mfi/MfiChip.c against a simulated chip that fails in the ways
 * seen on the DA01: silent in the middle of the certificate, signatures that
 * do not fit, silent after signing.  Time is simulated, so it runs at once.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

/* The few QNX names the driver uses. */
typedef struct { const void *p; size_t n; } fake_iov;
#define iov_t fake_iov
typedef union {
    struct { uint16_t type, combine_len; int32_t dcmd, nbytes, zero; } i;
    struct { int32_t zero, ret_val, nbytes, zero2; } o;
} io_devctl_t;
#define _IO_MSG 0x113
#define _IO_DEVCTL 0x106
#define SETIOV(v, a, l) ((v)->p = (a), (v)->n = (l))
#define PROT_NOCACHE 0

static long fake_send(int fd, fake_iov *s, int sn, iov_t *r, int rn);
static int fake_sleep(const struct timespec *t, struct timespec *left);
static void *fake_map(uint64_t address);
static int fake_open(const char *path, int flags);
#define MsgSendv fake_send
#define nanosleep fake_sleep
#define mmap_device_memory(a, n, p, f, phys) fake_map(phys)
#define munmap_device_memory(a, n) ((void)(a))
#define open fake_open
#define close(fd) ((void)(fd))
#include "../src/mfi/MfiChip.c"
#undef open
#undef close
#undef nanosleep

static uint32_t g_regs[BANKS][1024];
static long long g_now = 1000;
static int g_resets;
/* faults */
static int silent_page;  /* this certificate page silences the chip once */
static int page_always;  /* ... every time */
static int bad_signs;    /* so many signatures do not fit */
static int then_silent;  /* after them the chip is silent until a reset */
static unsigned signs, g_reg, g_len, g_write;

static void ready(int on) {
    uint32_t *in = &g_regs[BANK2][kGpioDataIn / 4];
    *in = on ? *in | kPinReady : *in & ~kPinReady;
}

long long ms_now(void) { return g_now; }
void say(const char *f, ...) {
    va_list a;
    va_start(a, f);
    printf("  %6lld ", g_now);
    vprintf(f, a);
    printf("\n");
    va_end(a);
}
void sayv(const char *f, ...) { (void)f; }
int acp_signature_fits(const unsigned char *c, unsigned cn, const unsigned char *d,
                       unsigned dn, const unsigned char *s, unsigned sn) {
    (void)c; (void)cn; (void)d; (void)dn; (void)sn;
    return s[1] == 0x77;
}

static int fake_open(const char *path, int flags) { (void)path; (void)flags; return 5; }
static void *fake_map(uint64_t address) {
    int i;
    for (i = 0; i < BANKS; ++i)
        if (kGpioBase[i] == address) return g_regs[i];
    return 0;
}
static int fake_sleep(const struct timespec *t, struct timespec *left) {
    uint32_t *off = &g_regs[BANK3][kGpioClear / 4];
    (void)left;
    g_now += t->tv_sec * 1000 + t->tv_nsec / 1000000;
    if (*off & kPinPower) { /* switched off: a reset */
        *off = 0;
        ++g_resets;
        ready(1);
    }
    return 0;
}

static long fake_send(int fd, fake_iov *s, int sn, iov_t *r, int rn) {
    const struct SpiMsg *m = s[0].p;
    const unsigned char *tx;
    unsigned char *rx;
    unsigned i;
    (void)fd; (void)sn;
    if (m->type == _IO_DEVCTL) return 0;
    tx = s[1].p;
    rx = rn ? (unsigned char *)r[0].p : 0;
    g_now += 2;
    if (!g_len) { /* header */
        g_reg = tx[0] & 0x7f;
        g_write = tx[0] & 0x80;
        g_len = tx[1];
        if (rx) memset(rx, 0, s[1].n);
        if (!g_write && silent_page && g_reg == (unsigned)silent_page) {
            if (!page_always) silent_page = 0;
            g_len = 0;
            ready(0);
        }
        return 0;
    }
    if (!g_write) {
        memset(rx, 0, g_len);
        if (g_reg == kRegCertLen) { rx[0] = 908 >> 8; rx[1] = 908 & 255; }
        else if (g_reg >= kRegCertData && g_reg < kRegCertData + 8)
            for (i = 0; i < g_len; ++i) rx[i] = (unsigned char)(g_reg * 31 + i);
        else if (g_reg == kRegAuthCtrl) rx[0] = 0x10;
        else if (g_reg == kRegSigLen) rx[1] = 128;
        else if (g_reg == kRegSigData) {
            ++signs;
            rx[0] = (unsigned char)signs;
            rx[1] = signs > (unsigned)bad_signs ? 0x77 : 1;
            if (then_silent && signs == (unsigned)bad_signs) ready(0);
        } else rx[0] = 3;
    } else if (g_reg == kRegAuthCtrl) g_now += 255;
    g_len = 0;
    return 0;
}

static int run(const char *name, int page, int always, int bad, int silent,
               int want_cert, int want_sign, long long limit) {
    const unsigned char *cert = 0;
    unsigned char d[20] = {1}, sig[128];
    unsigned n = 0, sl = 0, i, ok = 1;
    long long t0;
    int c, r = -1;
    memset(g_regs, 0, sizeof(g_regs));
    g_regs[BANK2][kGpioOe / 4] = kPinReady;
    ready(1);
    silent_page = page; page_always = always; bad_signs = bad; then_silent = silent;
    signs = g_len = 0;
    g_resets = g_failed = g_certn = g_nocheck = 0;
    printf("%s\n", name);
    c = acp_open() == 0 ? acp_cert(&cert, &n) : -1;
    if (!c) {
        for (i = 0; i < n; ++i)
            ok &= cert[i] == (unsigned char)((kRegCertData + i / 128) * 31 + i % 128);
        t0 = g_now;
        r = acp_sign(d, sizeof(d), sig, &sl);
    } else
        t0 = 1000;
    printf("  certificate %s, signature %s, %d resets, signing took %lld ms, failed=%d\n",
           c ? "no" : "yes", r ? "no" : "yes", g_resets, c ? 0 : g_now - t0,
           mfi_failed());
    ok = ok && !c == want_cert && !r == want_sign &&
         mfi_failed() == !(want_cert && want_sign) && (c || g_now - t0 <= limit);
    mfi_shutdown();
    g_now = 1000;
    if (!ok) printf("  WRONG\n");
    return !ok;
}

int main(void) {
    int bad = 0;
    bad += run("healthy chip", 0, 0, 0, 0, 1, 1, 400);
    bad += run("silent once at page 0x33", 0x33, 0, 0, 0, 1, 1, 400);
    bad += run("silent at page 0x33 always", 0x33, 1, 0, 0, 0, 0, 0);
    bad += run("two signatures do not fit, then silent", 0, 0, 2, 1, 1, 1, 4000);
    bad += run("no signature ever fits", 0, 0, 1000, 0, 1, 0, 8000);
    printf(bad ? "test_mfi_chip: FAILED\n" : "test_mfi_chip: OK (5 cases)\n");
    return bad != 0;
}
