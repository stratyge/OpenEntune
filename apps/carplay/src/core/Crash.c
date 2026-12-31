/* cp-app: crash report and USB cleanup for fatal signals.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * cp-app is a fixed-address executable, so the pc/lr/stack values printed here
 * go straight into addr2line with the unstripped build/cp-app/cp-app.
 */
#include "core/Crash.h"

#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <ucontext.h>
#include <unistd.h>

#include "usb/CpUsb.h"

extern char __executable_start[];
extern char etext[];

static volatile sig_atomic_t g_crashing;
static pthread_t g_crash_thread;

static void put(const char *s, int n) {
    if (n > 0) (void)write(STDOUT_FILENO, s, (size_t)n);
}

static void on_crash(int sig, siginfo_t *info, void *arg) {
    const ucontext_t *uc = (const ucontext_t *)arg;
    char b[256];
    if (g_crashing) {
        /* A second thread, or a fault in this handler. */
        if (pthread_equal(pthread_self(), g_crash_thread)) _exit(128 + sig);
        for (;;) pause();   /* the first thread, or its alarm, ends us */
    }
    g_crash_thread = pthread_self();
    g_crashing = 1;
    /* Never hang here: SIGALRM's default action ends the process. */
    signal(SIGALRM, SIG_DFL);
    alarm(4);

    put(b, snprintf(b, sizeof(b), "\n[cp-app] CRASH signal %d code %d addr %p tid %d\n",
                    sig, info ? info->si_code : 0, info ? info->si_addr : 0,
                    (int)pthread_self()));
    if (uc) {
        const uint32_t *r = (const uint32_t *)uc->uc_mcontext.cpu.gpr;
        const uint32_t lo = (uint32_t)(uintptr_t)__executable_start;
        const uint32_t hi = (uint32_t)(uintptr_t)etext;
        int i, shown = 0;
        for (i = 0; i < 16; i += 4)
            put(b, snprintf(b, sizeof(b), "[cp-app] r%-2d %08x %08x %08x %08x\n", i,
                            (unsigned)r[i], (unsigned)r[i + 1],
                            (unsigned)r[i + 2], (unsigned)r[i + 3]));
        put(b, snprintf(b, sizeof(b), "[cp-app] pc %08x lr %08x text %08x-%08x\n",
                        (unsigned)r[ARM_REG_PC], (unsigned)r[ARM_REG_LR],
                        (unsigned)lo, (unsigned)hi));
        if (r[ARM_REG_PC] >= lo && r[ARM_REG_PC] < hi && !(r[ARM_REG_PC] & 3))
            put(b, snprintf(b, sizeof(b), "[cp-app] insn %08x\n",
                            (unsigned)*(const uint32_t *)(uintptr_t)r[ARM_REG_PC]));
        fsync(STDOUT_FILENO);
        /* Possible return addresses. Last, because it may fault near the top
         * of a stack; everything above is already written. */
        if (!(r[ARM_REG_SP] & 3)) {
            const uint32_t *sp = (const uint32_t *)(uintptr_t)r[ARM_REG_SP];
            /* Stay in the current page and the next one at most. */
            const uint32_t *end = (const uint32_t *)(((uintptr_t)sp | 0xfffu) + 1);
            put("[cp-app] stack", 14);
            for (; sp < end && shown < 24; ++sp)
                if (*sp >= lo && *sp < hi) {
                    put(b, snprintf(b, sizeof(b), " %08x", (unsigned)*sp));
                    ++shown;
                }
            put("\n", 1);
        }
    }
    /* io-usb can crash, and restart the head unit with it, when a client dies
     * with transfers still queued (see usb_xfer). */
    put("[cp-app] ending USB transfers\n", 30);
    usb_crash_close();
    put("[cp-app] USB transfers ended\n", 29);
    fsync(STDOUT_FILENO);
    signal(sig, SIG_DFL);
    raise(sig);
}

void cp_crash_install(void) {
    static const int sigs[] = {SIGBUS, SIGSEGV, SIGILL, SIGFPE, SIGABRT};
    struct sigaction sa;
    unsigned i;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_crash;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); ++i)
        sigaction(sigs[i], &sa, 0);
}
