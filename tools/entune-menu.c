/* entune-menu: fullscreen stock-unit USB menu for the 13.5CY head unit.
 *
 * Launched from a USB flash drive by HfofshbSnnk.ti (decoded by stock
 * start.sh).  The menu draws an 800x480 Screen overlay above the stock HMI
 * and reads panel touch through ACUA, temporarily taking touch away from the
 * native listeners and restoring them on exit.
 *
 * Current actions:
 *   - Backup unit: runs backup.sh from the USB root.  The script follows the
 *     known-good start.sh dump procedure but leaves shutdown to this menu and
 *     omits the unsafe "pidin fds" probe.
 *   - Run OpenEntune from USB: starts SSH and openentuned from the USB root
 *     with OPENENTUNE_*_APP paths pointing at the USB binaries, then exits the
 *     menu so the stock UI returns until a phone connects.
 *   - Install OpenEntune: placeholder for a future release.
 *   - Exit to stock UI: restores native touch and closes the overlay.
 *
 * Safety:
 *   - No key listener is registered (group 0x80000041 entries cannot be
 *     removed and an abandoned queue can hard-reset the unit).
 *   - Touch listener pno defaults to 0x7f05 (openentuned uses 0x7f02/0x7f03,
 *     touch_diag 0x7f04, mic capture 0x7f10).
 *   - The native touch listener snapshot is kept in /tmp/entune_menu_touch.bak
 *     and is restored before reconfiguring on a subsequent run.
 *   - Never touches /dev/i2c4, vehicle.exe, kingdom.exe, or /fs/sd0 config.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <signal.h>
#include <setjmp.h>
#include <ucontext.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>
#include <pthread.h>
#include <dlfcn.h>

#include <screen/screen.h>

#include "acua_gotfix.h"
#include "system_info.h"
#include "system_status.h"
#include "boot_slot_info.h"
#include "maintenance_log.h"
#include "slot_backup.h"
#include "oe_sha256.h"
#include "ifs_image.h"
#include "install_payload.h"
#include "oe_font.h"
#include "oe_draw.h"
#include "openentune/Logging.h"

/* DA01 (DM814X, single Cortex-A8) target: offset of _sys_GetPno within this
 * unit's libacua.so, read directly from its dynamic symbol table (readelf
 * -sD). The DA11 reference value (0x6a584) does not apply here -- this
 * unit's libacua.so is a different build (distinct telemetry/PMU symbol
 * set), not just a firmware revision shift like the 0167 case. */
#define OFF_GETPNO      0x68608u
#define CMD_TOUCH       0x80000040u
#define MSG_TOUCH       0x210
#define RCV_SIZE        0x410
#define DEFAULT_PNO     0x7f05
#define DEFAULT_ZORDER  3000000
#define DRAIN_MAX       40
#define POLL_US         5000

/* Child processes must not inherit this menu's QNX Screen / ACUA / socket
 * connections.  Keeping those connections open across fork+exec into the
 * long-lived openentuned/SSH processes can destabilize the stock ACUA
 * services when the menu exits. */
static void close_extra_fds(void)
{
    int fd;
    for (fd = 3; fd < 1024; fd++) close(fd);
}

#define SCR_W 800
#define SCR_H 480

/* Main menu grid: 2 rows x 4 columns of large square buttons.  Slots 0..5
 * are occupied; slots 6 and 7 (bottom-right) are reserved for expansion. */
#define GRID_COLS    4
#define GRID_ROWS    2
#define GRID_SLOTS   8
#define GRID_X       20
#define GRID_Y       100
#define GRID_W       181
#define GRID_H       168
#define GRID_GAP_X   12
#define GRID_GAP_Y   10

#define MENU_SNAPSHOT   "/tmp/entune_menu_touch.bak"
#define BACKUP_STATUS   "/tmp/entune-backup.status"
#define BACKUP_LOG      "/tmp/entune-backup.log"
#define OPENENTUNE_LOG  "/tmp/openentuned.log"
#define START_SSH_LOG   "/tmp/start_ssh.log"
#define MAINT_STATUS    "/tmp/entune-maint.status"
#define MAINT_LOG       "/tmp/entune-maint.log"
#define STORAGE_ROWS    8

/* ---- logging --------------------------------------------------------- */

static void say(const char *fmt, ...)
{
    va_list ap;
    char buf[1024];

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("[entune-menu] %s\n", buf);
    fflush(stdout);
}

static long now_ms(void)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long)tv.tv_sec * 1000L + (long)(tv.tv_usec / 1000);
}

/* ---- ACUA / libacua bootstrap --------------------------------------- */

typedef int  (*fn_setup)(void);
typedef unsigned short (*fn_getpno)(void);
typedef int  (*fn_setinfo)(unsigned short, unsigned, unsigned, unsigned);
typedef int  (*fn_reg)(unsigned short, unsigned, unsigned short,
                       unsigned short);
typedef void (*fn_unreg)(unsigned short);
typedef int  (*fn_delivery)(unsigned short, unsigned, unsigned char,
                            unsigned char, unsigned short, unsigned short,
                            unsigned short);
typedef int  (*fn_delivery_local)(unsigned short, unsigned, unsigned char,
                                  unsigned char);
typedef int  (*fn_rcv)(unsigned short, unsigned short, void *, int);
typedef int  (*fn_regnode)(unsigned, int, int);

static void *acua_handle;
static fn_setup acua_setup;
static fn_getpno acua_getpno;
static fn_setinfo acua_setinfo;
static fn_reg acua_reg;
static fn_unreg acua_unreg;
static fn_delivery acua_delivery;
static fn_delivery_local acua_delivery_local;
static fn_rcv acua_rcv;
static fn_regnode acua_regnode;

static unsigned short g_pno = DEFAULT_PNO;
static sigjmp_buf g_acua_jmp;
static volatile sig_atomic_t g_acua_guard;
static volatile sig_atomic_t g_acua_fault;
static volatile sig_atomic_t g_stop;
static int g_touch_registered;
static int g_native_touched;

static void on_stop_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void on_fault_signal(int sig, siginfo_t *si, void *ucv)
{
    (void)si;
    (void)ucv;
    if (g_acua_guard) {
        g_acua_fault = 1;
        siglongjmp(g_acua_jmp, 1);
    }
    {
        struct sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(sig, &dfl, NULL);
        raise(sig);
    }
}

#define ACUA_GUARD_BEGIN() (g_acua_guard = 1, sigsetjmp(g_acua_jmp, 1))
#define ACUA_GUARD_END()   (g_acua_guard = 0)

/* ---- vehicle.exe listener table ------------------------------------ */

/* DA01 target: found by scanning vehicle.exe's live RW data segment
 * (base 0x133ad8, size 0x12078 per its own ELF program headers) for the
 * table's shape -- a count followed by that many valid-looking entries.
 * One unambiguous match, 9 entries, sane pno/hres/vres values. The DA11
 * reference's hardcoded 0x14a7a4 falls entirely outside this unit's
 * smaller data segment. */
#define REG_COUNT   0x14560cu
#define REG_BASE    0x145610u
#define REG_STRIDE  0x18
#define REG_MAX     30

typedef struct {
    unsigned       group;
    unsigned short pno, interval, hres, vres;
    unsigned char  flag, op;
    unsigned char  dispatch;
    unsigned char  removed;
} reg_ent;

static int as_open(int pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/as", pid);
    return open(path, O_RDONLY);
}

static int as_read(int fd, unsigned addr, void *buf, int len)
{
    unsigned char *p = (unsigned char *)buf;
    int got = 0;
    if (lseek(fd, (off_t)addr, SEEK_SET) == (off_t)-1) return -1;
    while (got < len) {
        int n = (int)read(fd, p + got, (size_t)(len - got));
        if (n <= 0) return -1;
        got += n;
    }
    return 0;
}

static int read_regs(int pid, reg_ent *out, int max)
{
    unsigned char b[REG_MAX * REG_STRIDE];
    unsigned char c[4];
    unsigned cnt;
    int fd, i, n;

    fd = as_open(pid);
    if (fd < 0) return -1;
    if (as_read(fd, REG_COUNT, c, 4) != 0) { close(fd); return -1; }
    memcpy(&cnt, c, 4);
    if (cnt > REG_MAX) cnt = REG_MAX;
    if (cnt > (unsigned)max) cnt = (unsigned)max;
    n = (int)cnt * REG_STRIDE;
    if (n && as_read(fd, REG_BASE, b, n) != 0) { close(fd); return -1; }
    close(fd);

    for (i = 0; i < (int)cnt; i++) {
        const unsigned char *p = b + i * REG_STRIDE;
        memcpy(&out[i].group, p, 4);
        memcpy(&out[i].pno, p + 4, 2);
        out[i].flag     = p[6];
        out[i].op       = p[7];
        memcpy(&out[i].interval, p + 8, 2);
        memcpy(&out[i].hres, p + 10, 2);
        memcpy(&out[i].vres, p + 12, 2);
        out[i].dispatch = p[0x10];
        out[i].removed  = 0;
    }
    return (int)cnt;
}

static int pid_looks_like_vehicle(int pid)
{
    reg_ent e[REG_MAX];
    int n = read_regs(pid, e, REG_MAX);
    if (n <= 0) return 0;
    if (e[0].group != CMD_TOUCH && e[0].group != 0x80000041u &&
        e[0].group != 0x80000042u) return 0;
    return e[0].pno != 0;
}

static int find_vehicle_pid(void)
{
    FILE *f;
    char line[256];
    int pid = 0;

    f = popen("pidin ar 2>/dev/null", "r");
    if (f) {
        while (fgets(line, sizeof(line), f))
            if (strstr(line, "vehicle.exe")) { pid = atoi(line); break; }
        pclose(f);
    }
    if (pid > 0) return pid;

    {
        DIR *d = opendir("/proc");
        struct dirent *de;
        if (d) {
            while ((de = readdir(d)) != NULL) {
                int p = atoi(de->d_name);
                if (p <= 0) continue;
                if (pid_looks_like_vehicle(p)) { pid = p; break; }
            }
            closedir(d);
        }
    }
    return pid;
}

static int snap_write(int pid, const reg_ent *e, int n)
{
    FILE *f = fopen(MENU_SNAPSHOT, "w");
    int i;
    if (!f) return -1;
    fprintf(f, "# entune-menu listener snapshot, vehicle.exe pid %d\n", pid);
    fprintf(f, "# idx group      pno  interval hres vres flag op disp\n");
    for (i = 0; i < n; i++)
        fprintf(f, "%d %08x %04x %u %u %u %u %u %u\n", i, e[i].group,
                e[i].pno, e[i].interval, e[i].hres, e[i].vres,
                e[i].flag, e[i].op, e[i].dispatch);
    fclose(f);
    return 0;
}

static int snap_read(reg_ent *out, int max, int *pid)
{
    FILE *f = fopen(MENU_SNAPSHOT, "r");
    char line[256];
    int n = 0;

    if (!f) return -1;
    while (fgets(line, sizeof(line), f)) {
        unsigned idx, g, p, iv, hr, vr, fl, op, dp;
        if (line[0] == '#') {
            int p2;
            if (pid && sscanf(line, "# entune-menu listener snapshot,"
                              " vehicle.exe pid %d", &p2) == 1)
                *pid = p2;
            continue;
        }
        if (sscanf(line, "%u %x %x %u %u %u %u %u %u", &idx, &g, &p, &iv,
                   &hr, &vr, &fl, &op, &dp) != 9)
            continue;
        if (n >= max) break;
        out[n].group    = g;
        out[n].pno      = (unsigned short)p;
        out[n].interval = (unsigned short)iv;
        out[n].hres     = (unsigned short)hr;
        out[n].vres     = (unsigned short)vr;
        out[n].flag     = (unsigned char)fl;
        out[n].op       = (unsigned char)op;
        out[n].dispatch = (unsigned char)dp;
        out[n].removed  = 0;
        n++;
    }
    fclose(f);
    return n;
}

static int restore_entries(int pid, reg_ent *e, int n, int only_removed,
                           int verbose)
{
    reg_ent cur[REG_MAX];
    int nc, i, j, ok = 0, skip = 0, bad = 0;

    nc = read_regs(pid, cur, REG_MAX);
    if (nc < 0) return -1;

    for (i = 0; i < n; i++) {
        int r, dup = 0;
        if (e[i].group != CMD_TOUCH) continue;
        if (only_removed && !e[i].removed) continue;
        for (j = 0; j < nc; j++)
            if (cur[j].group == e[i].group && cur[j].pno == e[i].pno &&
                cur[j].interval == e[i].interval &&
                cur[j].hres == e[i].hres && cur[j].vres == e[i].vres &&
                cur[j].dispatch == e[i].dispatch) {
                dup = 1;
                break;
            }
        if (dup) { skip++; continue; }
        if (e[i].dispatch) {
            if (!acua_delivery_local) { bad++; continue; }
            r = acua_delivery_local(e[i].pno, e[i].group, 1, e[i].flag);
        } else {
            if (!acua_delivery) { bad++; continue; }
            r = acua_delivery(e[i].pno, e[i].group, 1, e[i].flag,
                              e[i].interval, e[i].hres, e[i].vres);
        }
        if (r == 0) {
            ok++;
            /* Remember the restored entry so duplicate records in a
             * snapshot cannot register the same listener twice. */
            if (nc < REG_MAX) {
                cur[nc] = e[i];
                cur[nc].removed = 0;
                nc++;
            }
        } else {
            bad++;
        }
        if (verbose)
            say("restore 0x%04x group 0x%08x -> %d",
                e[i].pno, e[i].group, r);
    }
    if (verbose || bad)
        say("restore: %d re-registered, %d present, %d failed",
            ok, skip, bad);
    return bad ? -1 : 0;
}

static int acua_takeover(int want, int restore_only)
{
    int vpid, nsnap, i, j, rc;
    reg_ent snap[REG_MAX];
    unsigned short done[REG_MAX];
    int ndone = 0;
    int oldpid = 0;
    reg_ent oldsnap[REG_MAX];
    int oldn;

    if (!acua_delivery) {
        say("takeover: DeliveryEntry unavailable");
        return -1;
    }
    vpid = find_vehicle_pid();
    if (vpid <= 0) {
        say("takeover: cannot locate vehicle.exe");
        return -1;
    }

    /* Recover a previous abnormal menu exit before taking a new snapshot. */
    oldn = snap_read(oldsnap, REG_MAX, &oldpid);
    if (oldn > 0 && oldpid == vpid) {
        if (ACUA_GUARD_BEGIN()) { ACUA_GUARD_END(); return -1; }
        restore_entries(vpid, oldsnap, oldn, 0, 0);
        ACUA_GUARD_END();
    }

    if (restore_only) {
        say("restore: %s (vehicle pid %d)", MENU_SNAPSHOT, vpid);
        return oldn > 0 ? 0 : 1;
    }

    /* Drain any stale touch entry for our own pno from a crashed run. */
    for (i = 0; i < DRAIN_MAX; i++) {
        if (ACUA_GUARD_BEGIN()) { ACUA_GUARD_END(); return -1; }
        rc = acua_delivery((unsigned short)want, CMD_TOUCH, 2, 1, 0, 0, 0);
        ACUA_GUARD_END();
        if (rc != 0) break;
    }

    nsnap = read_regs(vpid, snap, REG_MAX);
    if (nsnap <= 0) {
        say("takeover: cannot read listener table of pid %d", vpid);
        return -1;
    }
    if (snap_write(vpid, snap, nsnap) != 0)
        say("takeover: WARNING cannot write %s", MENU_SNAPSHOT);
    /* From here on cleanup must restore the snapshot even after a fault. */
    g_native_touched = 1;

    say("takeover: vehicle.exe pid %d, %d listener entries", vpid, nsnap);
    for (i = 0; i < nsnap; i++) {
        if (snap[i].group != CMD_TOUCH || snap[i].pno == want) continue;
        for (j = 0; j < ndone; j++)
            if (done[j] == snap[i].pno) break;
        if (j < ndone) continue;
        done[ndone++] = snap[i].pno;
        if (ACUA_GUARD_BEGIN()) { ACUA_GUARD_END(); return -1; }
        rc = acua_delivery(snap[i].pno, CMD_TOUCH, 2, 1, 0, 0, 0);
        ACUA_GUARD_END();
        say("takeover: unregister 0x%04x -> %d", snap[i].pno, rc);
        if (rc == 0) {
            for (j = 0; j < nsnap; j++)
                if (snap[j].pno == snap[i].pno &&
                    snap[j].group == CMD_TOUCH)
                    snap[j].removed = 1;
        }
    }
    g_native_touched = 1;

    if (ACUA_GUARD_BEGIN()) { ACUA_GUARD_END(); return -1; }
    rc = acua_reg((unsigned short)want, 100, 800, 480);
    ACUA_GUARD_END();
    say("register(0x%04x, 100, 800, 480) -> %d", want, rc);
    if (rc != 0) {
        /* Put back what we removed before reporting failure. */
        if (acua_delivery) {
            if (!ACUA_GUARD_BEGIN()) {
                restore_entries(vpid, snap, nsnap, 1, 0);
            }
            ACUA_GUARD_END();
            g_native_touched = 0;
        }
        return -1;
    }
    g_touch_registered = 1;
    return 0;
}

static void acua_cleanup(void)
{
    int vpid;
    reg_ent snap[REG_MAX];
    int nsnap;

    if (g_touch_registered && acua_unreg) {
        if (!ACUA_GUARD_BEGIN()) {
            acua_unreg(g_pno);
        }
        ACUA_GUARD_END();
        g_touch_registered = 0;
    }
    if (g_native_touched) {
        vpid = find_vehicle_pid();
        if (vpid > 0) {
            nsnap = snap_read(snap, REG_MAX, NULL);
            if (nsnap > 0) {
                if (!ACUA_GUARD_BEGIN()) {
                    /* Loaded from disk, so removed flags are not present;
                     * restore_entries skips entries already in the live table. */
                    restore_entries(vpid, snap, nsnap, 0, 1);
                }
                ACUA_GUARD_END();
            }
        }
        g_native_touched = 0;
    }
}

static int acua_init(int want, int restore_only)
{
    unsigned base;
    unsigned short got;

    if (!dlopen("/fs/sd0/libcpp.so.4", RTLD_NOW | RTLD_GLOBAL))
        say("libcpp preload failed: %s", dlerror());
    acua_handle = dlopen("/fs/sd0/libacua.so", RTLD_NOW | RTLD_GLOBAL);
    if (!acua_handle) {
        say("dlopen libacua failed: %s", dlerror());
        return -1;
    }
    base = (unsigned)dlsym(acua_handle, "_sys_GetPno") - OFF_GETPNO;
    {
        int grc;
        if (ACUA_GUARD_BEGIN()) { ACUA_GUARD_END(); return -1; }
        grc = acua_gotfix_apply(acua_handle, base);
        ACUA_GUARD_END();
        if (grc < 0) { say("GOT repair failed"); return -1; }
    }

    acua_setup = (fn_setup)dlsym(acua_handle, "_sys_SetupMM21API");
    acua_getpno = (fn_getpno)dlsym(acua_handle, "_sys_GetPno");
    acua_setinfo = (fn_setinfo)dlsym(acua_handle, "_sys_SetThreadInfo");
    acua_reg = (fn_reg)dlsym(acua_handle, "Sw_Manager_registerListener_Touch");
    acua_unreg = (fn_unreg)dlsym(acua_handle,
                                 "Sw_Manager_unregisterListener_Touch");
    acua_delivery = (fn_delivery)dlsym(acua_handle,
                                       "_Z24Sw_Manager_DeliveryEntrytjhhttt");
    acua_delivery_local = (fn_delivery_local)dlsym(
        acua_handle, "Sw_Manager_DeliveryEntry_Local");
    acua_rcv = (fn_rcv)dlsym(acua_handle, "_sys_RcvMsg");
    acua_regnode = (fn_regnode)dlsym(acua_handle,
                                     "ArtMsg_RegisterNode_mm21");
    if (!acua_setup || !acua_getpno || !acua_setinfo || !acua_reg ||
        !acua_rcv) {
        say("libacua missing required symbols");
        return -1;
    }

    if (ACUA_GUARD_BEGIN()) { ACUA_GUARD_END(); return -1; }
    say("SetupMM21API -> %d", acua_setup());
    say("SetThreadInfo -> %d", acua_setinfo((unsigned short)want,
                                            (unsigned)getpid(),
                                            (unsigned)pthread_self(), 0));
    got = acua_getpno();
    ACUA_GUARD_END();
    if (got != (unsigned short)want) {
        say("_sys_GetPno returned 0x%04x, wanted 0x%04x; stopping",
            got, want);
        return -1;
    }
    if (acua_regnode) {
        if (ACUA_GUARD_BEGIN()) { ACUA_GUARD_END(); return -1; }
        acua_regnode(got, (int)getpid(), (int)pthread_self());
        ACUA_GUARD_END();
    }
    if (restore_only) {
        if (!acua_delivery) return -1;
        return acua_takeover((int)want, 1) == 0 ? 0 : 1;
    }
    if (acua_takeover(want, 0) != 0) return -1;

    /* Drain stale queued messages for our pno. */
    {
        unsigned char buf[RCV_SIZE];
        int k, drained = 0;
        for (k = 0; k < 256; k++) {
            int r;
            if (ACUA_GUARD_BEGIN()) { ACUA_GUARD_END(); break; }
            r = acua_rcv(g_pno, RCV_SIZE, buf, 1);
            ACUA_GUARD_END();
            if (r != 1) break;
            drained++;
        }
        if (drained) say("drained %d stale ACUA message(s)", drained);
    }
    if (g_acua_fault) return -1;
    return 0;
}

/* ---- Screen / UI ---------------------------------------------------- */

typedef struct {
    unsigned char *pixels;
    int stride;
} canvas_t;

static screen_context_t g_ctx;
static screen_window_t g_win;
static screen_buffer_t g_bufs[2];
static unsigned char *g_ptrs[2];
static int g_strides[2];
static int g_nbuf;
static int g_curbuf;
static int g_screen_ok;

static unsigned int rgb(int r, int g, int b)
{
    return (unsigned int)b | ((unsigned int)g << 8) |
           ((unsigned int)r << 16) | 0xff000000u;
}

static void fill_rect(canvas_t *cv, int x, int y, int w, int h,
                      unsigned int color)
{
    oe_fill_rect_bgra(cv->pixels, cv->stride, SCR_W, SCR_H, x, y, w, h,
                      color);
}

static int text_width(const char *s, int sc)
{
    return (int)strlen(s) * OE_FONT_ADVANCE * sc;
}

static void draw_text(canvas_t *cv, int x, int y, int sc, const char *s,
                      unsigned int color)
{
    for (; *s; s++) {
        const unsigned char *g = oe_font_glyph(*s, 1);
        int col, row;
        for (col = 0; col < 5; col++) {
            unsigned char bits = g[col];
            for (row = 0; row < OE_FONT_HEIGHT; row++) {
                if (bits & (1 << row))
                    fill_rect(cv, x + col * sc, y + row * sc, sc, sc, color);
            }
        }
        x += OE_FONT_ADVANCE * sc;
    }
}

static void draw_text_clipped(canvas_t *cv, int x, int y, int sc, int maxw,
                              const char *s, unsigned int color)
{
    char buf[256];
    int n = (int)strlen(s);
    int maxchars = maxw / (6 * sc);
    if (maxchars < 1) return;
    if (n > maxchars) n = maxchars;
    if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
    memcpy(buf, s, (size_t)n);
    buf[n] = '\0';
    draw_text(cv, x, y, sc, buf, color);
}

static void draw_text_centered(canvas_t *cv, int x, int y, int w, int sc,
                               const char *s, unsigned int color)
{
    int tw = text_width(s, sc);
    int tx = x + (w - tw) / 2;
    draw_text(cv, tx, y, sc, s, color);
}

/* Draw explicit newline-separated lines centered in a box. */
static void draw_lines_centered(canvas_t *cv, int x, int y, int w, int h,
                                int sc, const char *s, unsigned int color)
{
    char copy[256];
    char *lines[8];
    int n = 0, i;
    char *p = copy;
    size_t len = strlen(s);
    if (len >= sizeof(copy)) len = sizeof(copy) - 1;
    memcpy(copy, s, len);
    copy[len] = '\0';
    while (*p && n < 8) {
        char *nl = strchr(p, '\n');
        lines[n++] = p;
        if (nl) {
            *nl = '\0';
            p = nl + 1;
        } else {
            break;
        }
    }
    if (n == 0) return;
    {
        int lh = 8 * sc;
        int total = n * lh - sc;
        int ty = y + (h - total) / 2;
        for (i = 0; i < n; i++) {
            int tw = text_width(lines[i], sc);
            draw_text(cv, x + (w - tw) / 2, ty, sc, lines[i], color);
            ty += lh;
        }
    }
}

static void draw_header(canvas_t *cv, const char *title, const char *sub,
                        unsigned int accent)
{
    fill_rect(cv, 0, 0, SCR_W, 92, accent);
    fill_rect(cv, 0, 90, SCR_W, 2, rgb(70, 120, 165));
    draw_text(cv, 28, 18, 3, title, rgb(247, 250, 255));
    if (sub && *sub)
        draw_text(cv, 28, 60, 2, sub, rgb(190, 220, 240));
}

enum {
    SCR_MAIN = 0,
    SCR_CONFIRM_BACKUP,
    SCR_CONFIRM_RUN,
    SCR_CONFIRM_REBOOT,
    SCR_BACKUP,
    SCR_BACKUP_RESULT,
    SCR_SYSTEM_INFO,
    SCR_MESSAGE,
    SCR_CONFIRM_BOOT,
    SCR_CONFIRM_UNINSTALL,
    SCR_BOOT_MANAGER,
    SCR_BOOT_RESTORE_SELECT,
    SCR_MANAGE_INSTALL,
    SCR_MAINT_PROGRESS,
    SCR_MAINT_RESULT
};

enum {
    BTN_NONE = -1,
    BTN_MAIN_BACKUP = 100,
    BTN_MAIN_RUN = 101,
    BTN_MAIN_SYSTEM = 102,
    BTN_MAIN_INSTALL = 103,
    BTN_MAIN_REBOOT = 104,
    BTN_MAIN_EXIT = 105,
    BTN_MAIN_BOOT = 106,
    BTN_CONFIRM_START = 200,
    BTN_CONFIRM_CANCEL = 201,
    BTN_MSG_OK = 300,
    BTN_RESULT_BACK = 400,
    BTN_RESULT_SHUTDOWN = 401,
    BTN_INFO_BACK = 500,
    BTN_INFO_STATUS = 501,
    BTN_INFO_IDENTITY = 502,
    BTN_INFO_STORE_PREV = 503,
    BTN_INFO_STORE_NEXT = 504,
    BTN_BOOT_TOGGLE = 600,
    BTN_BOOT_BACKUP1 = 601,
    BTN_BOOT_BACKUP2 = 602,
    BTN_BOOT_RESTORE = 603,
    BTN_BOOT_BACK = 604,
    BTN_BOOT_RBACK = 605,
    BTN_BOOT_BRESTORE1 = 606,
    BTN_BOOT_BRESTORE2 = 607,
    BTN_MAINT_RESULT_OK = 700,
    BTN_MAINT_RESULT_REBOOT = 701,
    BTN_MANAGE_INSTALL = 800,
    BTN_MANAGE_UNINSTALL = 801,
    BTN_MANAGE_BACK = 802
};

static void draw_button(canvas_t *cv, int x, int y, int w, int h,
                        const char *label, int scale, int enabled,
                        int pressed)
{
    unsigned int bg, fg, edge;
    if (!enabled) {
        bg = rgb(24, 29, 36);
        fg = rgb(100, 110, 122);
        edge = rgb(44, 52, 62);
    } else if (pressed) {
        bg = rgb(44, 112, 162);
        fg = rgb(255, 255, 255);
        edge = rgb(120, 185, 230);
    } else {
        bg = rgb(30, 58, 88);
        fg = rgb(245, 250, 255);
        edge = rgb(70, 115, 155);
    }
    fill_rect(cv, x, y, w, h, edge);
    fill_rect(cv, x + 2, y + 2, w - 4, h - 4, bg);
    draw_text_centered(cv, x, y + (h - 7 * scale) / 2, w, scale, label, fg);
}

/* ---- menu state ----------------------------------------------------- */

static int g_screen = SCR_MAIN;
static int g_pressed = BTN_NONE;
static char g_root[256];
static int g_have_backup_script;
static int g_have_openentuned;
static int g_have_touch_diag;
static int g_have_cp_app;
static int g_have_aa_app;
static int g_have_start_ssh;
static char g_backup_out[256];
static int g_confirm_done;
static int g_backup_child = -1;
static long g_backup_start_ms;
static int g_backup_shown_pct;
static char g_backup_state[16];
static char g_backup_msg[128];
static char g_backup_out_status[256];
static char g_backup_log_tail[160];
static char g_result_state[16];
static char g_result_msg[128];
static char g_result_out[256];
static char g_result_detail[160];
static char g_msg_title[64];
static char g_msg_line1[128];
static char g_msg_line2[128];
static int g_msg_next = SCR_MAIN;
static int g_launched;
static int g_shutdown_requested;
static int g_reboot_requested;
static int g_cleaned;
static int g_exit_code;
static struct oe_system_info g_sysinfo;
static int g_have_p6_payload;

/* System Info live page */
static int g_info_page; /* 0 = status, 1 = identity */
static int g_storage_page;
static struct oe_cpu_state g_cpu_state;
static int g_cpu_open;
static struct oe_cpu_sample g_cpu_sample;
static struct oe_mem_sample g_mem_sample;
static struct oe_storage_sample g_storage_sample;
static long g_last_live_ms;

/* Boot slot / maintenance */
static char g_helper[320];
static struct oe_boot_slot_info g_boot_info;
static int g_boot_loaded;
static int g_confirm_kind; /* 1 toggle, 2 backup, 3 restore; 5..8 manage install/uninstall */
static int g_confirm_slot; /* 1 or 2 */
static int g_confirm_return = SCR_MAIN;
static char g_cf_title[96], g_cf_sub[128], g_cf_l1[320], g_cf_l2[400];
static char g_cf_l3[320], g_cf_l4[320], g_cf_start[24];
static unsigned int g_cf_accent;
static int g_maint_child = -1;
static int g_maint_op; /* 1 toggle,2 backup,3 restore,5 install-payload,6 install-full,7 switch,8 uninstall */
static long g_maint_start_ms;
static int g_maint_pct;
static char g_maint_msg[160];
static char g_maint_detail[256];
static char g_maint_state[16];
static char g_maint_result_state[16];
static char g_maint_result_msg[160];
static char g_maint_result_detail[256];
static char g_maint_result_op[24];
static struct oe_ifs_info g_ifs1;
static struct oe_ifs_info g_ifs2;
static int g_ifs1_known;
static int g_ifs2_known;
static int g_install_source_ok;
static char g_install_missing[256];

/* ---- SPID identity (for backup destination display) ------------- */

static int file_exists_nonempty(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && st.st_size > 0;
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int compute_backup_out(char *out, size_t outsz)
{
    return oe_backup_folder(g_root, out, outsz);
}

/* ---- backup status handling ----------------------------------------- */

static int split_status(const char *line, char *state, size_t statesz,
                        int *pct, char *msg, size_t msgsz,
                        char *out, size_t outsz)
{
    char copy[512];
    char *p1, *p2, *p3;
    size_t n;

    snprintf(copy, sizeof(copy), "%s", line);
    n = strlen(copy);
    while (n > 0 && (copy[n - 1] == '\n' || copy[n - 1] == '\r'))
        copy[--n] = '\0';
    p1 = strchr(copy, '|');
    if (!p1) return -1;
    *p1++ = '\0';
    p2 = strchr(p1, '|');
    if (!p2) return -1;
    *p2++ = '\0';
    p3 = strchr(p2, '|');
    if (!p3) return -1;
    *p3++ = '\0';

    snprintf(state, statesz, "%s", copy);
    *pct = atoi(p1);
    snprintf(msg, msgsz, "%s", p2);
    if (out && outsz) snprintf(out, outsz, "%s", p3);
    return 0;
}

static int read_backup_status(char *state, size_t statesz, int *pct,
                              char *msg, size_t msgsz,
                              char *out, size_t outsz)
{
    FILE *f = fopen(BACKUP_STATUS, "r");
    char line[512];
    int ok = -1;
    if (!f) return -1;
    if (fgets(line, sizeof(line), f))
        ok = split_status(line, state, statesz, pct, msg, msgsz, out, outsz);
    fclose(f);
    return ok;
}

static void last_log_line(char *out, size_t outsz)
{
    FILE *f = fopen(BACKUP_LOG, "r");
    char line[512];
    char best[512];
    size_t i, n;

    if (!f) { out[0] = '\0'; return; }
    best[0] = '\0';
    while (fgets(line, sizeof(line), f)) {
        n = strlen(line);
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';
        for (i = 0; i < n; i++)
            if ((unsigned char)line[i] < 32 || (unsigned char)line[i] >= 127)
                line[i] = ' ';
        if (n > 0) snprintf(best, sizeof(best), "%s", line);
    }
    fclose(f);
    snprintf(out, outsz, "%s", best);
}

static void poll_backup_progress(void)
{
    char state[16], msg[128], out[256];
    int pct;
    /* The status file only gets a new line at coarse script milestones, and
     * on this unit we've seen it never update at all. Always refresh from
     * the raw script log too, so a wedged/early-stuck backup.sh is visible
     * on screen even with zero status-file writes -- every echo in the
     * script lands here unbuffered, well before any milestone is reached. */
    last_log_line(g_backup_log_tail, sizeof(g_backup_log_tail));
    if (read_backup_status(state, sizeof(state), &pct, msg, sizeof(msg),
                           out, sizeof(out)) == 0) {
        if (strcmp(state, g_backup_state) != 0 ||
            pct != g_backup_shown_pct ||
            strcmp(msg, g_backup_msg) != 0) {
            snprintf(g_backup_state, sizeof(g_backup_state), "%s", state);
            snprintf(g_backup_msg, sizeof(g_backup_msg), "%s", msg);
            snprintf(g_backup_out_status, sizeof(g_backup_out_status), "%s", out);
            g_backup_shown_pct = pct;
            return;
        }
    }
}

/* ---- actions --------------------------------------------------------- */

static void set_message(const char *title, const char *l1, const char *l2,
                        int next)
{
    snprintf(g_msg_title, sizeof(g_msg_title), "%s", title);
    snprintf(g_msg_line1, sizeof(g_msg_line1), "%s", l1 ? l1 : "");
    snprintf(g_msg_line2, sizeof(g_msg_line2), "%s", l2 ? l2 : "");
    g_msg_next = next;
    g_screen = SCR_MESSAGE;
}

static int find_process(const char *needle)
{
    FILE *f = popen("pidin ar 2>/dev/null", "r");
    char line[512];
    int found = 0;
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, needle)) { found = 1; break; }
    }
    pclose(f);
    return found;
}

static int is_dir_path(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void refresh_p6_payload(void)
{
    g_have_p6_payload = is_dir_path("/fs/sd0/p6/openentune");
}

static int resolve_helper(void)
{
    if (g_helper[0] && access(g_helper, X_OK) == 0) return 0;
    if (oe_find_bootslot_helper(g_root, g_helper, sizeof(g_helper)) == 0)
        return 0;
    g_helper[0] = '\0';
    return -1;
}

static int reload_boot_info(void)
{
    memset(&g_boot_info, 0, sizeof(g_boot_info));
    g_boot_loaded = 0;
    if (resolve_helper() != 0) return -1;
    if (oe_boot_slot_query(g_helper, &g_boot_info) == 0)
        g_boot_loaded = 1;
    return g_boot_loaded ? 0 : -1;
}

static void refresh_manage_state(void)
{
    refresh_p6_payload();
    reload_boot_info();
    g_ifs1_known = (oe_ifs_inspect("/prog1/secondary.ifs", &g_ifs1,
                                    NULL, 0) == 0);
    g_ifs2_known = (oe_ifs_inspect("/prog2/secondary.ifs", &g_ifs2,
                                    NULL, 0) == 0);
    g_install_missing[0] = '\0';
    g_install_source_ok = (oe_payload_source_missing(
                               g_root, g_install_missing,
                               sizeof(g_install_missing)) == 0);
}

static void live_close(void)
{
    if (g_cpu_open) oe_cpu_state_close(&g_cpu_state);
    g_cpu_open = 0;
}

static void live_enter(void)
{
    int i;
    live_close();
    memset(&g_cpu_sample, 0, sizeof(g_cpu_sample));
    for (i = 0; i < OE_MAX_CPUS; i++) g_cpu_sample.core[i] = -1;
    memset(&g_mem_sample, 0, sizeof(g_mem_sample));
    memset(&g_storage_sample, 0, sizeof(g_storage_sample));
    g_storage_page = 0;
    g_cpu_open = (oe_cpu_state_init(&g_cpu_state) == 0);
    g_cpu_sample.ncpu = g_cpu_open ? g_cpu_state.ncpu : 1;
    if (g_cpu_sample.ncpu < 1) g_cpu_sample.ncpu = 1;
    oe_read_memory(&g_mem_sample);
    oe_read_storage(&g_storage_sample);
    g_last_live_ms = now_ms();
}

static int live_tick(long now)
{
    int i;
    if (now - g_last_live_ms < 1000) return 0;
    if (g_cpu_open) {
        struct oe_cpu_sample s;
        if (oe_cpu_sample(&g_cpu_state, &s) == 0) g_cpu_sample = s;
    } else {
        memset(&g_cpu_sample, 0, sizeof(g_cpu_sample));
        for (i = 0; i < OE_MAX_CPUS; i++) g_cpu_sample.core[i] = -1;
    }
    oe_read_memory(&g_mem_sample);
    oe_read_storage(&g_storage_sample);
    if (g_storage_page * STORAGE_ROWS >= g_storage_sample.count)
        g_storage_page = 0;
    g_last_live_ms = now;
    return 1;
}

static void maint_status_write(const char *state, int pct, const char *msg,
                               const char *detail)
{
    char tmp[128];
    FILE *f;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    snprintf(tmp, sizeof(tmp), "%s.tmp", MAINT_STATUS);
    f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%s|%d|%s|%s\n", state ? state : "RUNNING", pct,
            msg ? msg : "", detail ? detail : "");
    fflush(f);
    fclose(f);
    rename(tmp, MAINT_STATUS);
}

static int read_status_path(const char *path, char *state, size_t statesz,
                            int *pct, char *msg, size_t msgsz,
                            char *out, size_t outsz)
{
    FILE *f = fopen(path, "r");
    char line[512];
    int ok = -1;
    if (!f) return -1;
    if (fgets(line, sizeof(line), f))
        ok = split_status(line, state, statesz, pct, msg, msgsz, out, outsz);
    fclose(f);
    return ok;
}

static int usb_ready_or_message(int return_screen)
{
    if (oe_backup_folder_ready(g_root, g_backup_out,
                               sizeof(g_backup_out)) == 0)
        return 1;
    set_message("USB DRIVE REQUIRED",
                "INSERT A WRITABLE USB FLASH DRIVE.",
                "BOOT SLOT AND UNINSTALL CHANGES REQUIRE THE BACKUP FOLDER.",
                return_screen);
    return 0;
}

static pid_t find_process_pid(const char *needle)
{
    FILE *f = popen("pidin ar 2>/dev/null", "r");
    char line[512];
    pid_t found = -1;
    if (!f) return -1;
    while (fgets(line, sizeof(line), f)) {
        char *end = NULL;
        long pid;
        if (!strstr(line, needle)) continue;
        pid = strtol(line, &end, 10);
        if (end != line && pid > 0) {
            found = (pid_t)pid;
            break;
        }
    }
    pclose(f);
    return found;
}

static int process_alive(pid_t pid)
{
    if (pid <= 0) return 0;
    if (kill(pid, 0) == 0) return 1;
    return errno == EPERM;
}

static void count_tree(const char *path, unsigned long *entries,
                       unsigned long *bytes)
{
    struct stat st;
    DIR *d;
    struct dirent *de;
    if (lstat(path, &st) != 0) return;
    (*entries)++;
    if (S_ISDIR(st.st_mode)) {
        d = opendir(path);
        if (!d) return;
        while ((de = readdir(d)) != NULL) {
            char child[640];
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            if (snprintf(child, sizeof(child), "%s/%s", path, de->d_name) >=
                (int)sizeof(child))
                continue;
            count_tree(child, entries, bytes);
        }
        closedir(d);
    } else if (S_ISREG(st.st_mode)) {
        (*bytes) += (unsigned long)st.st_size;
    }
}

static int delete_tree(const char *path, unsigned long total,
                       unsigned long *done, const char *status_path,
                       char *err, size_t errsz, long *last_update)
{
    struct stat st;
    if (lstat(path, &st) != 0) {
        snprintf(err, errsz, "CANNOT STAT REMOVAL PATH");
        return -1;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *de;
        if (!d) {
            snprintf(err, errsz, "CANNOT OPEN DIRECTORY");
            return -1;
        }
        while ((de = readdir(d)) != NULL) {
            char child[640];
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
                continue;
            if (snprintf(child, sizeof(child), "%s/%s", path, de->d_name) >=
                (int)sizeof(child)) {
                closedir(d);
                snprintf(err, errsz, "PATH TOO LONG");
                return -1;
            }
            if (delete_tree(child, total, done, status_path, err, errsz,
                            last_update) != 0) {
                closedir(d);
                return -1;
            }
        }
        closedir(d);
        if (rmdir(path) != 0) {
            snprintf(err, errsz, "REMOVE DIRECTORY FAILED");
            return -1;
        }
    } else {
        if (unlink(path) != 0) {
            snprintf(err, errsz, "REMOVE FILE FAILED");
            return -1;
        }
    }
    (*done)++;
    {
        long now = now_ms();
        if (total == 0 || *done == total || now - *last_update >= 250) {
            int pct = total ? (int)((*done * 100UL) / total) : 99;
            maint_status_write("RUNNING", pct < 99 ? pct : 99,
                               "REMOVING OPENENTUNE FILES",
                               "/FS/SD0/P6/OPENENTUNE");
            *last_update = now;
        }
    }
    return 0;
}

static void log_counter_buf(unsigned counter, int have, char *out,
                            size_t outsz)
{
    if (have) snprintf(out, outsz, "%u", counter);
    else snprintf(out, outsz, "unknown");
}

/* ---- manage installation worker ------------------------------------ */

struct worker_prog {
    int base;
    int span;
};

static void worker_prog_cb(void *ctx, int pct, const char *msg,
                           const char *detail)
{
    struct worker_prog *wp = (struct worker_prog *)ctx;
    int overall = wp->base + (pct * wp->span) / 100;
    maint_status_write("RUNNING", overall, msg, detail);
}

static void worker_get_state(char *active, size_t asz, char *next,
                             size_t nsz, char *count, size_t csz)
{
    struct oe_boot_slot_info bi;
    snprintf(active, asz, "unknown");
    snprintf(next, nsz, "unknown");
    snprintf(count, csz, "unknown");
    if (resolve_helper() == 0 && oe_boot_slot_query(g_helper, &bi) == 0) {
        if (bi.active_known) snprintf(active, asz, "%s", bi.active);
        if (bi.next_known) snprintf(next, nsz, "%s", bi.next);
        log_counter_buf(bi.counter, 1, count, csz);
    }
}

static int worker_log_begin(const char *op, const char *extra,
                            const char *active, const char *next,
                            const char *count)
{
    char line[1800];
    snprintf(line, sizeof(line),
             "MAINT BEGIN op=%s active=%s next=%s counter=%s %s",
             op, active, next, count, extra ? extra : "");
    return oe_log_operation(g_root, "%s", line);
}

static void worker_log_result(const char *op, const char *status,
                              const char *extra, const char *active,
                              const char *next, const char *count,
                              const char *error)
{
    char line[1800];
    snprintf(line, sizeof(line),
             "MAINT RESULT op=%s status=%s active=%s next=%s counter=%s %s%s%s",
             op, status, active, next, count, extra ? extra : "",
             error && *error ? " error=" : "", error ? error : "");
    oe_log_operation(g_root, "%s", line);
}

static void worker_early_fail(const char *op, const char *extra,
                              const char *active, const char *next,
                              const char *count, const char *err)
{
    worker_log_begin(op, extra, active, next, count);
    worker_log_result(op, "FAIL", extra, active, next, count, err);
    maint_status_write("FAIL", 0, err, extra ? extra : "");
}

static int worker_stop_openentuned(void)
{
    pid_t pid = find_process_pid("openentuned");
    int i;
    if (pid <= 0) return 0;
    maint_status_write("RUNNING", 2, "STOPPING OPENENTUNED", "PLEASE WAIT");
    kill(pid, SIGTERM);
    for (i = 0; i < 50; i++) {
        if (!process_alive(pid)) return 0;
        usleep(100000);
    }
    return process_alive(pid) ? -1 : 0;
}

static int worker_read_last_line(const char *path, char *out, size_t outsz)
{
    FILE *f = fopen(path, "r");
    char line[512];
    char best[512];
    best[0] = '\0';
    if (!f) {
        if (out && outsz) out[0] = '\0';
        return -1;
    }
    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);
        size_t i;
        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r'))
            line[--n] = '\0';
        for (i = 0; i < n; i++) {
            unsigned char c = (unsigned char)line[i];
            if (c < 32 || c == '|') line[i] = ' ';
        }
        if (n > 0) snprintf(best, sizeof(best), "%s", line);
    }
    fclose(f);
    if (out && outsz) snprintf(out, outsz, "%s", best);
    return 0;
}

static int worker_run_helper_capture(char *const argv[],
                                     const char *logpath, int *exitcode,
                                     char *last, size_t lastsz)
{
    pid_t pid;
    int status = 0;

    if (last && lastsz) last[0] = '\0';
    *exitcode = -1;
    pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int fd = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        fd = open("/dev/null", O_RDONLY);
        if (fd >= 0) {
            dup2(fd, STDIN_FILENO);
            if (fd > 2) close(fd);
        }
        close_extra_fds();
        execv(argv[0], argv);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(status))
        *exitcode = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        *exitcode = 128 + WTERMSIG(status);
    else
        *exitcode = 255;
    worker_read_last_line(logpath, last, lastsz);
    return 0;
}

static int worker_query_next_matches(const char *slot)
{
    struct oe_boot_slot_info bi;
    if (oe_boot_slot_query(g_helper, &bi) != 0) return -1;
    return (bi.next_known && !strcmp(bi.next, slot)) ? 1 : 0;
}

static int worker_wait_commit(char *last, size_t lastsz, int *exitcode)
{
    char *argv[4];
    argv[0] = g_helper;
    argv[1] = (char *)"wait-commit";
    argv[2] = NULL;
    return worker_run_helper_capture(argv, "/tmp/entune-bootslot.commit.log",
                                     exitcode, last, lastsz);
}

static int worker_set_boot_slot(const char *slot, char *detail,
                                size_t detailsz, char *err, size_t errsz)
{
    char last_set[200] = "";
    char last_commit[200] = "";
    int set_exit = -1, commit_exit = -1;
    int set_attempts = 0, commit_attempts = 0;
    int next_ok = -1, commit_ok = 0;
    char *argv[5];

    if (resolve_helper() != 0) {
        if (err && errsz) snprintf(err, errsz, "HELPER NOT FOUND");
        if (detail && detailsz) detail[0] = '\0';
        return -1;
    }
    argv[0] = g_helper;
    argv[1] = (char *)"set";
    argv[2] = (char *)slot;
    argv[3] = NULL;
    for (set_attempts = 1; set_attempts <= 2; set_attempts++) {
        if (worker_run_helper_capture(argv, "/tmp/entune-bootslot.set.log",
                                      &set_exit, last_set,
                                      sizeof(last_set)) != 0) {
            set_exit = -1;
            snprintf(last_set, sizeof(last_set), "HELPER SPAWN FAILED");
        }
        next_ok = worker_query_next_matches(slot);
        if (next_ok == 1) break;
        sleep(1);
    }
    if (next_ok != 1) {
        if (err && errsz) snprintf(err, errsz, "BOOT SLOT UPDATE FAILED");
        if (detail && detailsz)
            snprintf(detail, detailsz,
                     "helper_set_exit=%d set_attempts=%d record=not-%s note=%s",
                     set_exit, set_attempts, slot, last_set);
        return -1;
    }
    argv[1] = (char *)"wait-commit";
    argv[2] = NULL;
    for (commit_attempts = 1; commit_attempts <= 2; commit_attempts++) {
        if (worker_wait_commit(last_commit, sizeof(last_commit),
                               &commit_exit) != 0) {
            commit_exit = -1;
            snprintf(last_commit, sizeof(last_commit),
                     "COMMIT HELPER SPAWN FAILED");
        }
        if (commit_exit == 0) {
            commit_ok = 1;
            break;
        }
        if (commit_attempts == 1 && commit_exit == 2 &&
            strstr(last_commit, "unknown command") != NULL &&
            set_exit == 0) {
            /* Older helper without wait-commit: a successful set already
             * waited for the QSPI commit internally. */
            commit_ok = 1;
            snprintf(last_commit, sizeof(last_commit),
                     "LEGACY HELPER SET EXIT 0 ALREADY WAITED");
            break;
        }
        sleep(1);
    }
    if (!commit_ok) {
        if (err && errsz) snprintf(err, errsz, "QSPI COMMIT NOT CONFIRMED");
        if (detail && detailsz)
            snprintf(detail, detailsz,
                     "helper_set_exit=%d set_attempts=%d record=%s commit_exit=%d commit_attempts=%d note=%s commit_note=%s",
                     set_exit, set_attempts, slot, commit_exit, commit_attempts,
                     last_set, last_commit);
        return -1;
    }
    if (detail && detailsz) {
        if (set_exit != 0 || set_attempts > 1 || commit_attempts > 1)
            snprintf(detail, detailsz,
                     "helper_set_exit=%d set_attempts=%d record=%s commit=OK commit_attempts=%d note=%s commit_note=%s",
                     set_exit, set_attempts, slot, commit_attempts, last_set,
                     last_commit);
        else
            snprintf(detail, detailsz,
                     "helper_set_exit=0 set_attempts=1 record=%s commit=OK",
                     slot);
    }
    return 0;
}

static int worker_root_space_for(const char *path)
{
    struct stat st;
    struct statvfs sv;
    unsigned long long avail;
    if (stat(path, &st) != 0 || st.st_size <= 0) return -1;
    if (statvfs("/", &sv) != 0) return -1;
    avail = (unsigned long long)sv.f_bavail *
            (unsigned long long)(sv.f_frsize ? sv.f_frsize : sv.f_bsize);
    return avail >= (unsigned long long)st.st_size ? 0 : -1;
}

static void manage_worker(int op)
{
    const char *dest = "/fs/sd0/p6/openentune";
    const char *removing = "/fs/sd0/p6/openentune.removing";
    const char *prog1 = "/prog1/secondary.ifs";
    const char *prog2 = "/prog2/secondary.ifs";
    const char *prog1_new = "/prog1/secondary.ifs.new";
    char folder[256], active[16], next[16], count[32];
    char err[200], missing[256], extra[1000], phase_op[32];
    char sha1[65], sha2[65], extra2[1200];
    char bdetail[700], berr[200], extra_tmp[1600];
    struct worker_prog wp;
    struct oe_ifs_info i1, i2;
    int phase_begun = 0;
    int payload_exists, hook;
    unsigned long entries = 0, bytes = 0, done = 0;
    long last_update = 0;

    /* Do not call setsid(): on QNX 6.5 it tears down the shared
     * session's ArtMsg_Server/ACUA services. */
    if (oe_backup_folder_ready(g_root, folder, sizeof(folder)) != 0) {
        maint_status_write("FAIL", 0, "USB DRIVE REQUIRED",
                           "INSERT A WRITABLE USB DRIVE");
        _exit(1);
    }
    worker_get_state(active, sizeof(active), next, sizeof(next), count,
                     sizeof(count));
    err[0] = '\0';
    phase_op[0] = '\0';
    extra[0] = '\0';

#define MANAGER_BEGIN(opname, ex)                                              \
    do {                                                                       \
        snprintf(phase_op, sizeof(phase_op), "%s", opname);                    \
        snprintf(extra, sizeof(extra), "%s", ex);                              \
        if (worker_log_begin(phase_op, extra, active, next, count) != 0) {     \
            maint_status_write("FAIL", 0, "USB LOG WRITE FAILED", folder);     \
            _exit(1);                                                          \
        }                                                                      \
        phase_begun = 1;                                                       \
    } while (0)

#define MANAGER_OK()                                                           \
    do {                                                                       \
        worker_log_result(phase_op, "OK", extra, active, next, count, NULL);   \
        phase_begun = 0;                                                       \
    } while (0)

#define MANAGER_FAIL(msg_)                                                     \
    do {                                                                       \
        snprintf(err, sizeof(err), "%s", msg_);                                \
        goto fail;                                                             \
    } while (0)

    if (op == 5 || op == 6) {
        if (oe_payload_source_missing(g_root, missing, sizeof(missing)) != 0) {
            snprintf(err, sizeof(err), "MISSING USB PAYLOAD: %s", missing);
            worker_early_fail("install-payload", g_root, active, next, count,
                              err);
            _exit(1);
        }
    }

    if (op == 5) {
        snprintf(extra2, sizeof(extra2),
                 "source=%s dest=%s mode=payload-only", g_root, dest);
        MANAGER_BEGIN("install-payload", extra2);
        if (worker_stop_openentuned() != 0)
            MANAGER_FAIL("STOP OPENENTUNED FIRST");
        wp.base = 5;
        wp.span = 70;
        if (oe_install_payload(g_root, dest, worker_prog_cb, &wp, err,
                               sizeof(err)) != 0)
            goto fail;
        MANAGER_OK();
        MANAGER_BEGIN("install-set-next", "target=prog1");
        maint_status_write("RUNNING", 90, "UPDATING NEXT BOOT SLOT",
                           "WAITING FOR QSPI COMMIT");
        if (worker_set_boot_slot("prog1", bdetail, sizeof(bdetail), berr,
                                 sizeof(berr)) != 0) {
            snprintf(extra_tmp, sizeof(extra_tmp), "%s %s bootslot_error=%s",
                     extra, bdetail, berr);
            snprintf(extra, sizeof(extra), "%s", extra_tmp);
            MANAGER_FAIL("INSTALLED; NEXT BOOT NOT SET");
        }
        snprintf(extra_tmp, sizeof(extra_tmp), "%s %s", extra, bdetail);
        snprintf(extra, sizeof(extra), "%s", extra_tmp);
        worker_get_state(active, sizeof(active), next, sizeof(next), count,
                         sizeof(count));
        MANAGER_OK();
        maint_status_write("DONE", 100, "INSTALL COMPLETE",
                           "REBOOT UNIT TO START OPENENTUNE");
        _exit(0);
    }

    if (op == 6) {
        if (worker_root_space_for(prog1) != 0) {
            snprintf(err, sizeof(err), "NOT ENOUGH ROOT SPACE FOR PROG1");
            worker_early_fail("install-image", "source=/prog2/secondary.ifs dest=/prog1/secondary.ifs",
                              active, next, count, err);
            _exit(1);
        }
        if (oe_ifs_inspect(prog1, &i1, err, sizeof(err)) != 0 ||
            oe_ifs_inspect(prog2, &i2, err, sizeof(err)) != 0 ||
            i1.hooked || i2.hooked) {
            if (!err[0] || i1.hooked || i2.hooked)
                snprintf(err, sizeof(err), "BOOT SLOT IMAGE NOT STOCK");
            worker_early_fail("install-image", "source=/prog2/secondary.ifs dest=/prog1/secondary.ifs",
                              active, next, count, err);
            _exit(1);
        }
        if (oe_sha256_file(prog1, sha1, err, sizeof(err)) != 0 ||
            oe_sha256_file(prog2, sha2, err, sizeof(err)) != 0) {
            worker_early_fail("install-image", "source=/prog2/secondary.ifs dest=/prog1/secondary.ifs",
                              active, next, count, err);
            _exit(1);
        }
        if (strcmp(sha1, sha2) != 0) {
            snprintf(err, sizeof(err), "SLOT IMAGES DIFFER");
            worker_early_fail("install-image", "source=/prog2/secondary.ifs dest=/prog1/secondary.ifs",
                              active, next, count, err);
            _exit(1);
        }
        snprintf(extra2, sizeof(extra2),
                 "source=%s dest=%s temp=%s stock_sha256=%s",
                 prog2, prog1, prog1_new, sha1);
        MANAGER_BEGIN("install-image", extra2);
        unlink(prog1_new);
        wp.base = 5;
        wp.span = 45;
        if (oe_ifs_build_hooked(prog2, prog1_new, worker_prog_cb, &wp, err,
                                sizeof(err)) != 0)
            goto fail;
        if (oe_sha256_file(prog1_new, sha2, err, sizeof(err)) != 0) goto fail;
        if (rename(prog1_new, prog1) != 0) {
            unlink(prog1_new);
            MANAGER_FAIL("CANNOT REPLACE PROG1 IMAGE");
        }
        {
            char tmp[1200];
            snprintf(tmp, sizeof(tmp), "%s sha256=%s", extra, sha2);
            snprintf(extra, sizeof(extra), "%s", tmp);
        }
        MANAGER_OK();

        snprintf(extra2, sizeof(extra2),
                 "source=%s dest=%s mode=install-or-update", g_root, dest);
        MANAGER_BEGIN("install-payload", extra2);
        if (worker_stop_openentuned() != 0)
            MANAGER_FAIL("STOP OPENENTUNED FIRST");
        wp.base = 52;
        wp.span = 38;
        if (oe_install_payload(g_root, dest, worker_prog_cb, &wp, err,
                               sizeof(err)) != 0)
            goto fail;
        MANAGER_OK();

        MANAGER_BEGIN("install-set-next", "target=prog1");
        maint_status_write("RUNNING", 92, "UPDATING NEXT BOOT SLOT",
                           "WAITING FOR QSPI COMMIT");
        if (worker_set_boot_slot("prog1", bdetail, sizeof(bdetail), berr,
                                 sizeof(berr)) != 0) {
            snprintf(extra_tmp, sizeof(extra_tmp), "%s %s bootslot_error=%s",
                     extra, bdetail, berr);
            snprintf(extra, sizeof(extra), "%s", extra_tmp);
            MANAGER_FAIL("INSTALLED; NEXT BOOT NOT SET");
        }
        snprintf(extra_tmp, sizeof(extra_tmp), "%s %s", extra, bdetail);
        snprintf(extra, sizeof(extra), "%s", extra_tmp);
        worker_get_state(active, sizeof(active), next, sizeof(next), count,
                         sizeof(count));
        MANAGER_OK();
        maint_status_write("DONE", 100, "INSTALL COMPLETE",
                           "REBOOT UNIT TO START OPENENTUNE");
        _exit(0);
    }

    if (op == 7) {
        if (oe_ifs_inspect(prog1, &i1, err, sizeof(err)) != 0 ||
            oe_ifs_inspect(prog2, &i2, err, sizeof(err)) != 0 ||
            i1.hooked || i2.hooked) {
            if (!err[0] || i1.hooked || i2.hooked)
                snprintf(err, sizeof(err), "BOOT SLOT IMAGE NOT STOCK");
            worker_early_fail("install-switch-slot", "target=prog2",
                              active, next, count, err);
            _exit(1);
        }
        if (oe_sha256_file(prog1, sha1, err, sizeof(err)) != 0 ||
            oe_sha256_file(prog2, sha2, err, sizeof(err)) != 0 ||
            strcmp(sha1, sha2) != 0) {
            if (!err[0]) snprintf(err, sizeof(err), "SLOT IMAGES DIFFER");
            worker_early_fail("install-switch-slot", "target=prog2",
                              active, next, count, err);
            _exit(1);
        }
        snprintf(extra2, sizeof(extra2),
                 "source=%s compare=%s target=prog2 stock_sha256=%s",
                 prog1, prog2, sha1);
        MANAGER_BEGIN("install-switch-slot", extra2);
        maint_status_write("RUNNING", 60, "UPDATING NEXT BOOT SLOT",
                           "WAITING FOR QSPI COMMIT");
        if (worker_set_boot_slot("prog2", bdetail, sizeof(bdetail), berr,
                                 sizeof(berr)) != 0) {
            snprintf(extra_tmp, sizeof(extra_tmp), "%s %s bootslot_error=%s",
                     extra, bdetail, berr);
            snprintf(extra, sizeof(extra), "%s", extra_tmp);
            MANAGER_FAIL("BOOT SLOT UPDATE FAILED");
        }
        snprintf(extra_tmp, sizeof(extra_tmp), "%s %s", extra, bdetail);
        snprintf(extra, sizeof(extra), "%s", extra_tmp);
        worker_get_state(active, sizeof(active), next, sizeof(next), count,
                         sizeof(count));
        MANAGER_OK();
        maint_status_write("DONE", 100, "NEXT BOOT SET TO PROG2",
                           "REBOOT UNIT AND RESTART INSTALL FROM USB");
        _exit(0);
    }

    if (op == 8) {
        if (oe_ifs_inspect(prog1, &i1, err, sizeof(err)) != 0) {
            worker_early_fail("uninstall-hook", "path=/prog1/secondary.ifs",
                              active, next, count, err);
            _exit(1);
        }
        payload_exists = is_dir_path(dest);
        hook = i1.hooked;
        if (!payload_exists && !hook) {
            worker_early_fail("uninstall-payload", "path=/fs/sd0/p6/openentune",
                              active, next, count, "NOT INSTALLED");
            _exit(1);
        }
        if (hook) {
            if (oe_ifs_inspect(prog2, &i2, err, sizeof(err)) != 0 ||
                i2.hooked) {
                if (!err[0] || i2.hooked)
                    snprintf(err, sizeof(err),
                             "NO STOCK PROG2 IMAGE TO RESTORE");
                worker_early_fail("uninstall-hook", "path=/prog2/secondary.ifs",
                                  active, next, count, err);
                _exit(1);
            }
            if (worker_root_space_for(prog2) != 0) {
                worker_early_fail("uninstall-hook", "restore_stock=prog1",
                                  active, next, count,
                                  "NOT ENOUGH ROOT SPACE TO RESTORE PROG1");
                _exit(1);
            }
            snprintf(extra2, sizeof(extra2),
                     "source=%s dest=%s temp=%s restore_stock=prog1",
                     prog2, prog1, prog1_new);
            MANAGER_BEGIN("uninstall-hook", extra2);
            unlink(prog1_new);
            wp.base = 5;
            wp.span = 45;
            if (oe_ifs_copy_image(prog2, prog1_new, worker_prog_cb, &wp, err,
                                  sizeof(err)) != 0)
                goto fail;
            if (oe_sha256_file(prog2, sha1, err, sizeof(err)) != 0 ||
                oe_sha256_file(prog1_new, sha2, err, sizeof(err)) != 0)
                goto fail;
            if (strcmp(sha1, sha2) != 0) {
                unlink(prog1_new);
                MANAGER_FAIL("RESTORED IMAGE HASH MISMATCH");
            }
            if (rename(prog1_new, prog1) != 0) {
                unlink(prog1_new);
                MANAGER_FAIL("CANNOT RESTORE STOCK PROG1");
            }
            {
                char tmp[1200];
                snprintf(tmp, sizeof(tmp), "%s sha256=%s", extra, sha2);
                snprintf(extra, sizeof(extra), "%s", tmp);
            }
            MANAGER_OK();
        }
        if (payload_exists) {
            snprintf(extra2, sizeof(extra2),
                     "path=%s removes=config,carplay-state", dest);
            MANAGER_BEGIN("uninstall-payload", extra2);
            if (worker_stop_openentuned() != 0)
                MANAGER_FAIL("STOP OPENENTUNED FIRST");
            unlink(removing);
            if (rename(dest, removing) != 0)
                MANAGER_FAIL("RENAME PAYLOAD FAILED");
            count_tree(removing, &entries, &bytes);
            last_update = 0;
            if (delete_tree(removing, entries, &done, MAINT_STATUS, err,
                            sizeof(err), &last_update) != 0)
                goto fail;
            if (is_dir_path(removing) || is_dir_path(dest))
                MANAGER_FAIL("PAYLOAD DIRECTORY STILL PRESENT");
            {
                char tmp[1200];
                snprintf(tmp, sizeof(tmp),
                         "%s removed_entries=%lu removed_bytes=%lu remains=/map,/prog1,/prog2",
                         extra, entries, bytes);
                snprintf(extra, sizeof(extra), "%s", tmp);
            }
            MANAGER_OK();
        }
        maint_status_write("DONE", 100, "UNINSTALL COMPLETE",
                           "PAYLOAD AND/OR BOOT HOOK REMOVED");
        _exit(0);
    }

    snprintf(err, sizeof(err), "UNKNOWN INSTALL OPERATION");
    goto fail;

fail:
    if (phase_begun)
        worker_log_result(phase_op, "FAIL", extra, active, next, count, err);
    maint_status_write("FAIL", 30, err, extra[0] ? extra : dest);
    _exit(1);
#undef MANAGER_BEGIN
#undef MANAGER_OK
#undef MANAGER_FAIL
}

static int spawn_maint_helper(char *const argv[], const char *logpath)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int fd;
        /* Do not call setsid(): on QNX 6.5 it tears down the shared
         * session's ArtMsg_Server/ACUA services. */
        fd = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        fd = open("/dev/null", O_RDONLY);
        if (fd >= 0) {
            dup2(fd, STDIN_FILENO);
            if (fd > 2) close(fd);
        }
        close_extra_fds();
        execv(argv[0], argv);
        _exit(127);
    }
    return (int)pid;
}

static void open_boot_manager(void)
{
    reload_boot_info();
    g_screen = SCR_BOOT_MANAGER;
}

static void open_confirm_boot(int kind, int slot)
{
    char src[400], info[400], dest[64];
    int passive_slot;

    g_confirm_kind = kind;
    g_confirm_slot = slot;
    g_confirm_return = SCR_BOOT_MANAGER;
    g_cf_l1[0] = g_cf_l2[0] = g_cf_l3[0] = g_cf_l4[0] = '\0';
    if (kind == 1) {
        const char *next = g_boot_info.next_known ? g_boot_info.next : NULL;
        const char *target = next ? (!strcmp(next, "prog1") ? "prog2" : "prog1")
                                  : NULL;
        if (!target) {
            set_message("BOOT SLOT UNAVAILABLE", "NEXT BOOT SLOT IS UNKNOWN.",
                        "CHECK THE BOOT RECORD BEFORE CHANGING IT.",
                        SCR_BOOT_MANAGER);
            return;
        }
        snprintf(g_cf_title, sizeof(g_cf_title), "TOGGLE NEXT BOOT SLOT?");
        snprintf(g_cf_sub, sizeof(g_cf_sub), "REBOOT LATER TO USE THE NEW SLOT");
        g_cf_accent = rgb(90, 68, 18);
        snprintf(g_cf_start, sizeof(g_cf_start), "TOGGLE");
        snprintf(g_cf_l1, sizeof(g_cf_l1), "CURRENT NEXT: %s",
                 g_boot_info.next_known ? g_boot_info.next : "UNKNOWN");
        snprintf(g_cf_l2, sizeof(g_cf_l2), "NEW NEXT: %s", target);
        if (!strcmp(target, "prog2"))
            snprintf(g_cf_l3, sizeof(g_cf_l3),
                     "PROG2 MAY BE STOCK AND NOT RUN OPENENTUNE.");
        else
            snprintf(g_cf_l3, sizeof(g_cf_l3),
                     "PROG1 BOOTS OPENENTUNE WHEN ITS HOOK IS PRESENT.");
        snprintf(g_cf_l4, sizeof(g_cf_l4),
                 "QSPI COMMIT TAKES A FEW SECONDS.");
        g_screen = SCR_CONFIRM_BOOT;
        return;
    }
    if (kind == 2) {
        if (oe_slot_backup_paths(g_root, slot == 1 ? "prog1" : "prog2",
                                 src, sizeof(src), info, sizeof(info)) != 0) {
            set_message("USB DRIVE REQUIRED", "CANNOT RESOLVE BACKUP FOLDER.",
                        "INSERT A WRITABLE USB DRIVE.", SCR_BOOT_MANAGER);
            return;
        }
        snprintf(g_cf_title, sizeof(g_cf_title), "BACK UP %s SLOT?",
                 slot == 1 ? "PROG1" : "PROG2");
        snprintf(g_cf_sub, sizeof(g_cf_sub),
                 "WRITES TO THE USB BACKUP FOLDER");
        g_cf_accent = rgb(28, 68, 112);
        snprintf(g_cf_start, sizeof(g_cf_start), "BACK UP");
        snprintf(g_cf_l1, sizeof(g_cf_l1), "SOURCE: /PROG%d/SECONDARY.IFS",
                 slot);
        snprintf(g_cf_l2, sizeof(g_cf_l2), "DEST: %s", src);
        snprintf(g_cf_l3, sizeof(g_cf_l3),
                 "COPY IS CHECKSUMMED BEFORE BACKUP FINISHES.");
        snprintf(g_cf_l4, sizeof(g_cf_l4),
                 "DO NOT UNPLUG USB DURING COPY.");
        g_screen = SCR_CONFIRM_BOOT;
        return;
    }
    if (kind == 3) {
        const char *active = g_boot_info.active_known ? g_boot_info.active : NULL;
        if (!active) {
            set_message("ACTIVE SLOT UNKNOWN",
                        "CANNOT DETERMINE WHICH SLOT IS PASSIVE.",
                        "NO PASSIVE SLOT WRITE WILL BE ATTEMPTED.",
                        SCR_BOOT_MANAGER);
            return;
        }
        passive_slot = strcmp(active, "prog1") == 0 ? 2 : 1;
        if (oe_slot_backup_paths(g_root, slot == 1 ? "prog1" : "prog2",
                                 src, sizeof(src), info, sizeof(info)) != 0) {
            set_message("USB DRIVE REQUIRED", "CANNOT RESOLVE BACKUP FOLDER.",
                        "INSERT A WRITABLE USB DRIVE.", SCR_BOOT_MANAGER);
            return;
        }
        snprintf(dest, sizeof(dest), "/PROG%d/SECONDARY.IFS", passive_slot);
        snprintf(g_cf_title, sizeof(g_cf_title), "RESTORE %s BACKUP?",
                 slot == 1 ? "PROG1" : "PROG2");
        snprintf(g_cf_sub, sizeof(g_cf_sub),
                 "OVERWRITES THE PASSIVE BOOT SLOT");
        g_cf_accent = rgb(90, 68, 18);
        snprintf(g_cf_start, sizeof(g_cf_start), "RESTORE");
        snprintf(g_cf_l1, sizeof(g_cf_l1), "SOURCE: %s", src);
        snprintf(g_cf_l2, sizeof(g_cf_l2), "DEST: %s", dest);
        snprintf(g_cf_l3, sizeof(g_cf_l3),
                 "CHECKSUM IS VERIFIED BEFORE REPLACING PASSIVE.");
        snprintf(g_cf_l4, sizeof(g_cf_l4),
                 "DO NOT POWER OFF DURING RESTORE.");
        g_confirm_slot = slot;
        g_screen = SCR_CONFIRM_BOOT;
        return;
    }
}

static void open_manage_install(void)
{
    refresh_manage_state();
    g_screen = SCR_MANAGE_INSTALL;
}

static void manage_start_install(void)
{
    struct oe_ifs_info i1;
    char err[160];

    if (!usb_ready_or_message(SCR_MANAGE_INSTALL)) return;
    refresh_manage_state();
    if (!g_install_source_ok) {
        set_message("USB PAYLOAD INCOMPLETE", g_install_missing,
                    "COPY THE MISSING PAYLOAD FILES TO THE USB ROOT.",
                    SCR_MANAGE_INSTALL);
        return;
    }
    if (!g_boot_loaded || !g_boot_info.active_known) {
        set_message("ACTIVE SLOT UNKNOWN",
                    "CANNOT DETERMINE THE CURRENT BOOT SLOT.",
                    "NO INSTALL CHANGE WILL BE STARTED.", SCR_MANAGE_INSTALL);
        return;
    }
    if (oe_ifs_inspect("/prog1/secondary.ifs", &i1, err, sizeof(err)) != 0) {
        set_message("PROG1 IMAGE UNREADABLE", err,
                    "INSTALL ABORTED WITHOUT CHANGES.", SCR_MANAGE_INSTALL);
        return;
    }
    g_confirm_return = SCR_MANAGE_INSTALL;
    g_cf_l1[0] = g_cf_l2[0] = g_cf_l3[0] = g_cf_l4[0] = '\0';
    if (i1.hooked) {
        g_confirm_kind = 5;
        snprintf(g_cf_title, sizeof(g_cf_title), "INSTALL / UPDATE PAYLOAD?");
        snprintf(g_cf_sub, sizeof(g_cf_sub), "PROG1 IS ALREADY HOOKED");
        g_cf_accent = rgb(28, 68, 112);
        snprintf(g_cf_start, sizeof(g_cf_start), "INSTALL");
        snprintf(g_cf_l1, sizeof(g_cf_l1), "SOURCE: %s", g_root);
        snprintf(g_cf_l2, sizeof(g_cf_l2), "DEST: /FS/SD0/P6/OPENENTUNE");
        if (g_have_p6_payload)
            snprintf(g_cf_l3, sizeof(g_cf_l3),
                     "REPLACES PAYLOAD; KEEPS CONFIG AND CARPLAY.");
        else
            snprintf(g_cf_l3, sizeof(g_cf_l3),
                     "INSTALLS PAYLOAD TO INTERNAL P6 STORAGE.");
        snprintf(g_cf_l4, sizeof(g_cf_l4),
                 "NEXT BOOT SLOT WILL BE SET TO PROG1.");
        g_screen = SCR_CONFIRM_BOOT;
        return;
    }
    if (!strcmp(g_boot_info.active, "prog1")) {
        g_confirm_kind = 7;
        snprintf(g_cf_title, sizeof(g_cf_title), "SWITCH TO PROG2?");
        snprintf(g_cf_sub, sizeof(g_cf_sub),
                 "REQUIRED BEFORE INSTALLING ON PROG1");
        g_cf_accent = rgb(90, 68, 18);
        snprintf(g_cf_start, sizeof(g_cf_start), "SWITCH TO PROG2");
        snprintf(g_cf_l1, sizeof(g_cf_l1),
                 "PROG1 IS ACTIVE AND NOT HOOKED.");
        snprintf(g_cf_l2, sizeof(g_cf_l2),
                 "BOTH SLOTS MUST BE IDENTICAL STOCK IMAGES.");
        snprintf(g_cf_l3, sizeof(g_cf_l3),
                 "NEXT BOOT WILL BE SET TO PROG2.");
        snprintf(g_cf_l4, sizeof(g_cf_l4),
                 "REBOOT, THEN RESTART INSTALL FROM USB.");
        g_screen = SCR_CONFIRM_BOOT;
        return;
    }
    g_confirm_kind = 6;
    snprintf(g_cf_title, sizeof(g_cf_title), "INSTALL OPENENTUNE?");
    snprintf(g_cf_sub, sizeof(g_cf_sub),
             "BUILD HOOKED PROG1 AND INSTALL PAYLOAD");
    g_cf_accent = rgb(19, 78, 56);
    snprintf(g_cf_start, sizeof(g_cf_start), "INSTALL");
    snprintf(g_cf_l1, sizeof(g_cf_l1), "SOURCE IFS: /PROG2/SECONDARY.IFS");
    snprintf(g_cf_l2, sizeof(g_cf_l2),
             "DEST: /PROG1/SECONDARY.IFS + P6 PAYLOAD");
    snprintf(g_cf_l3, sizeof(g_cf_l3),
             "REQUIRES IDENTICAL STOCK SLOTS AND FREE SPACE.");
    snprintf(g_cf_l4, sizeof(g_cf_l4),
             "NEXT BOOT SLOT WILL BE SET TO PROG1.");
    g_screen = SCR_CONFIRM_BOOT;
}

static void manage_start_uninstall(void)
{
    int payload_exists, hook;

    if (!usb_ready_or_message(SCR_MANAGE_INSTALL)) return;
    refresh_manage_state();
    if (!g_ifs1_known) {
        set_message("PROG1 IMAGE UNREADABLE",
                    "CANNOT INSPECT /PROG1/SECONDARY.IFS.",
                    "UNINSTALL ABORTED WITHOUT CHANGES.",
                    SCR_MANAGE_INSTALL);
        return;
    }
    payload_exists = g_have_p6_payload;
    hook = g_ifs1.hooked;
    if (!payload_exists && !hook) {
        set_message("NOT INSTALLED", "NOTHING TO UNINSTALL ON THIS UNIT.",
                    "SELECT BACK TO RETURN.", SCR_MANAGE_INSTALL);
        return;
    }
    if (hook && (!g_ifs2_known || g_ifs2.hooked)) {
        set_message("NO STOCK PROG2 IMAGE",
                    "PROG1 IS HOOKED BUT PROG2 IS NOT USABLE STOCK.",
                    "UNINSTALL ABORTED WITHOUT CHANGES.",
                    SCR_MANAGE_INSTALL);
        return;
    }
    g_confirm_kind = 8;
    g_confirm_return = SCR_MANAGE_INSTALL;
    snprintf(g_cf_title, sizeof(g_cf_title), "UNINSTALL OPENENTUNE?");
    snprintf(g_cf_sub, sizeof(g_cf_sub), "REMOVE PAYLOAD AND/OR BOOT HOOK");
    g_cf_accent = rgb(100, 36, 36);
    snprintf(g_cf_start, sizeof(g_cf_start), "UNINSTALL");
    snprintf(g_cf_l1, sizeof(g_cf_l1),
             "PAYLOAD: /FS/SD0/P6/OPENENTUNE");
    if (hook)
        snprintf(g_cf_l2, sizeof(g_cf_l2),
                 "RESTORE STOCK PROG1 FROM PROG2");
    else
        snprintf(g_cf_l2, sizeof(g_cf_l2), "NO BOOT IMAGE CHANGE");
    snprintf(g_cf_l3, sizeof(g_cf_l3),
             "REMOVES CONFIG AND CARPLAY PAIRING.");
    snprintf(g_cf_l4, sizeof(g_cf_l4), "THIS CANNOT BE UNDONE.");
    g_screen = SCR_CONFIRM_BOOT;
}

static void start_boot_action(void)
{
    char *argv[8];
    char slotbuf[8], targetbuf[8];
    int pid;

    if (!usb_ready_or_message(SCR_BOOT_MANAGER)) return;
    if (resolve_helper() != 0) {
        set_message("HELPER NOT FOUND",
                    "ENTUNE-BOOTSLOT WAS NOT FOUND.",
                    "INSTALL THE PAYLOAD OR RUN FROM A COMPLETE USB DRIVE.",
                    SCR_BOOT_MANAGER);
        return;
    }
    unlink(MAINT_STATUS);
    snprintf(g_maint_msg, sizeof(g_maint_msg), "STARTING OPERATION...");
    g_maint_detail[0] = '\0';
    g_maint_pct = 0;
    g_maint_state[0] = '\0';
    g_maint_start_ms = now_ms();
    g_maint_op = g_confirm_kind;
    if (g_confirm_kind == 1) {
        snprintf(g_maint_result_op, sizeof(g_maint_result_op), "toggle");
        argv[0] = g_helper; argv[1] = "op-toggle"; argv[2] = g_root;
        argv[3] = MAINT_STATUS; argv[4] = NULL;
    } else if (g_confirm_kind == 2) {
        snprintf(g_maint_result_op, sizeof(g_maint_result_op), "backup");
        snprintf(slotbuf, sizeof(slotbuf), "prog%d", g_confirm_slot);
        argv[0] = g_helper; argv[1] = "backup"; argv[2] = slotbuf;
        argv[3] = g_root; argv[4] = MAINT_STATUS; argv[5] = NULL;
    } else {
        const char *active = g_boot_info.active_known ? g_boot_info.active : "";
        snprintf(g_maint_result_op, sizeof(g_maint_result_op), "restore");
        snprintf(slotbuf, sizeof(slotbuf), "prog%d", g_confirm_slot);
        snprintf(targetbuf, sizeof(targetbuf), "%s",
                 !strcmp(active, "prog1") ? "prog2" : "prog1");
        argv[0] = g_helper; argv[1] = "restore"; argv[2] = slotbuf;
        argv[3] = targetbuf; argv[4] = g_root; argv[5] = MAINT_STATUS;
        argv[6] = NULL;
    }
    pid = spawn_maint_helper(argv, MAINT_LOG);
    if (pid < 0) {
        snprintf(g_maint_result_state, sizeof(g_maint_result_state), "FAIL");
        snprintf(g_maint_result_msg, sizeof(g_maint_result_msg),
                 "COULD NOT START MAINTENANCE HELPER");
        g_maint_result_detail[0] = '\0';
        g_screen = SCR_MAINT_RESULT;
        return;
    }
    g_maint_child = pid;
    g_screen = SCR_MAINT_PROGRESS;
}

static void start_manage_worker(int op)
{
    pid_t pid;
    const char *dest = "/fs/sd0/p6/openentune";

    if (!usb_ready_or_message(SCR_MANAGE_INSTALL)) return;
    unlink(MAINT_STATUS);
    switch (op) {
    case 5:
        snprintf(g_maint_msg, sizeof(g_maint_msg), "INSTALLING PAYLOAD...");
        snprintf(g_maint_result_op, sizeof(g_maint_result_op),
                 "install-payload");
        break;
    case 6:
        snprintf(g_maint_msg, sizeof(g_maint_msg), "INSTALLING OPENENTUNE...");
        snprintf(g_maint_result_op, sizeof(g_maint_result_op), "install-full");
        break;
    case 7:
        snprintf(g_maint_msg, sizeof(g_maint_msg), "SWITCHING TO PROG2...");
        snprintf(g_maint_result_op, sizeof(g_maint_result_op),
                 "install-switch");
        break;
    default:
        snprintf(g_maint_msg, sizeof(g_maint_msg), "UNINSTALLING...");
        snprintf(g_maint_result_op, sizeof(g_maint_result_op), "uninstall");
        break;
    }
    snprintf(g_maint_detail, sizeof(g_maint_detail), "%s", dest);
    g_maint_pct = 0;
    g_maint_state[0] = '\0';
    g_maint_start_ms = now_ms();
    g_maint_op = op;
    pid = fork();
    if (pid < 0) {
        snprintf(g_maint_result_state, sizeof(g_maint_result_state), "FAIL");
        snprintf(g_maint_result_msg, sizeof(g_maint_result_msg),
                 "COULD NOT START MAINTENANCE WORKER");
        g_maint_result_detail[0] = '\0';
        g_screen = SCR_MAINT_RESULT;
        return;
    }
    if (pid == 0) {
        int fd = open(MAINT_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        fd = open("/dev/null", O_RDONLY);
        if (fd >= 0) {
            dup2(fd, STDIN_FILENO);
            if (fd > 2) close(fd);
        }
        close_extra_fds();
        manage_worker(op);
        _exit(1);
    }
    g_maint_child = (int)pid;
    g_screen = SCR_MAINT_PROGRESS;
}

static void poll_maint_progress(void)
{
    char state[16], msg[160], out[256];
    int pct;
    if (read_status_path(MAINT_STATUS, state, sizeof(state), &pct, msg,
                         sizeof(msg), out, sizeof(out)) == 0) {
        snprintf(g_maint_state, sizeof(g_maint_state), "%s", state);
        snprintf(g_maint_msg, sizeof(g_maint_msg), "%s", msg);
        snprintf(g_maint_detail, sizeof(g_maint_detail), "%s", out);
        g_maint_pct = pct;
    }
}

static void finish_maint_child(int status)
{
    char state[16], msg[160], out[256];
    int pct = 0, okexit = WIFEXITED(status) && WEXITSTATUS(status) == 0;

    g_maint_child = -1;
    if (read_status_path(MAINT_STATUS, state, sizeof(state), &pct, msg,
                         sizeof(msg), out, sizeof(out)) != 0) {
        state[0] = '\0';
        msg[0] = '\0';
        out[0] = '\0';
    }
    if (!strcmp(state, "DONE") && okexit) {
        snprintf(g_maint_result_state, sizeof(g_maint_result_state), "DONE");
        snprintf(g_maint_result_msg, sizeof(g_maint_result_msg), "%s", msg);
    } else {
        snprintf(g_maint_result_state, sizeof(g_maint_result_state), "FAIL");
        if (msg[0] && strcmp(state, "RUNNING") != 0)
            snprintf(g_maint_result_msg, sizeof(g_maint_result_msg), "%s",
                     msg);
        else if (WIFEXITED(status))
            snprintf(g_maint_result_msg, sizeof(g_maint_result_msg),
                     "OPERATION FAILED (EXIT %d)", WEXITSTATUS(status));
        else
            snprintf(g_maint_result_msg, sizeof(g_maint_result_msg),
                     "OPERATION STOPPED UNEXPECTEDLY");
    }
    snprintf(g_maint_result_detail, sizeof(g_maint_result_detail), "%s",
             out[0] ? out : g_maint_detail);
    if (g_maint_op >= 1 && g_maint_op <= 3) reload_boot_info();
    if (g_maint_op >= 5) refresh_manage_state();
    say("maintenance %s finished: %s (%s)", g_maint_result_op,
        g_maint_result_state, g_maint_result_msg);
    g_screen = SCR_MAINT_RESULT;
}

static int spawn_script_bg(const char *script, const char *logpath)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int fd;
        /* Do not call setsid(): on QNX 6.5 it tears down the shared
         * session's ArtMsg_Server/ACUA services. */
        fd = open(logpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        fd = open("/dev/null", O_RDONLY);
        if (fd >= 0) {
            dup2(fd, STDIN_FILENO);
            if (fd > 2) close(fd);
        }
        close_extra_fds();
        execlp("sh", "sh", script, (char *)NULL);
        _exit(127);
    }
    return (int)pid;
}

static int spawn_openentuned_bg(void)
{
    char path[320];
    char aa[320], cp[320], diag[320], cfg[320];
    pid_t pid;

    snprintf(path, sizeof(path), "%s/openentuned", g_root);
    snprintf(aa, sizeof(aa), "%s/aa-app", g_root);
    snprintf(cp, sizeof(cp), "%s/cp-app", g_root);
    snprintf(diag, sizeof(diag), "%s/touch_diag", g_root);
    snprintf(cfg, sizeof(cfg), "%s/openentune.conf", g_root);

    setenv("OPENENTUNE_AA_APP", aa, 1);
    setenv("OPENENTUNE_CP_APP", cp, 1);
    setenv("OPENENTUNE_TOUCH_DIAG", diag, 1);
    setenv("OPENENTUNE_CONFIG", cfg, 1);

    pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int fd;
        /* Do not call setsid(): on QNX 6.5 it tears down the shared
         * session's ArtMsg_Server/ACUA services. */
        fd = open(OPENENTUNE_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        fd = open("/dev/null", O_RDONLY);
        if (fd >= 0) {
            dup2(fd, STDIN_FILENO);
            if (fd > 2) close(fd);
        }
        close_extra_fds();
        execl(path, path, (char *)NULL);
        _exit(127);
    }
    return (int)pid;
}

static void cleanup_all(void);

static void launch_from_usb(void)
{
    char ssh1[320], ssh2[320];
    const char *ssh = NULL;
    int sshpid, apppid;

    say("launching OpenEntune from %s", g_root);
    snprintf(ssh1, sizeof(ssh1), "%s/ssh/start_ssh.sh", g_root);
    snprintf(ssh2, sizeof(ssh2), "%s/start_ssh.sh", g_root);
    if (file_exists(ssh1)) ssh = ssh1;
    else if (file_exists(ssh2)) ssh = ssh2;

    cleanup_all();
    g_cleaned = 1;

    if (ssh) {
        sshpid = spawn_script_bg(ssh, START_SSH_LOG);
        say("started SSH script pid %d (%s)", sshpid, ssh);
    } else {
        say("SSH script not found on USB; starting OpenEntune only");
    }
    apppid = spawn_openentuned_bg();
    if (apppid > 0) {
        say("started openentuned pid %d; log %s", apppid, OPENENTUNE_LOG);
        g_launched = 1;
    } else {
        say("failed to start openentuned: %s", strerror(errno));
        g_exit_code = 1;
    }
    g_stop = 1;
}

static void do_power_action(const char *action)
{
    say("%s", action);
    sync();
    execl("/proc/boot/shutdown", "shutdown", (char *)NULL);
    execlp("shutdown", "shutdown", (char *)NULL);
    say("%s command failed: %s", action, strerror(errno));
}

static void stop_backup_child(void)
{
    int status, i;
    if (g_backup_child <= 0) return;
    say("stopping backup child pid %d", g_backup_child);
    kill(-g_backup_child, SIGTERM);
    kill(g_backup_child, SIGTERM);
    for (i = 0; i < 20; i++) {
        if (waitpid(g_backup_child, &status, WNOHANG) == g_backup_child) {
            g_backup_child = -1;
            return;
        }
        usleep(100000);
    }
    kill(-g_backup_child, SIGKILL);
    kill(g_backup_child, SIGKILL);
    waitpid(g_backup_child, &status, 0);
    g_backup_child = -1;
}

static void start_backup(void)
{
    char script[320];
    pid_t pid;

    compute_backup_out(g_backup_out, sizeof(g_backup_out));
    snprintf(script, sizeof(script), "%s/backup.sh", g_root);
    unlink(BACKUP_STATUS);
    unlink(BACKUP_LOG);
    g_backup_state[0] = '\0';
    g_backup_msg[0] = '\0';
    g_backup_out_status[0] = '\0';
    g_backup_shown_pct = 0;
    g_backup_log_tail[0] = '\0';
    g_backup_start_ms = now_ms();
    g_backup_child = -1;

    say("starting backup -> %s", g_backup_out);
    pid = fork();
    if (pid < 0) {
        snprintf(g_result_state, sizeof(g_result_state), "FAIL");
        snprintf(g_result_msg, sizeof(g_result_msg),
                 "COULD NOT START BACKUP SCRIPT");
        snprintf(g_result_out, sizeof(g_result_out), "%s", g_backup_out);
        g_result_detail[0] = '\0';
        g_screen = SCR_BACKUP_RESULT;
        return;
    }
    if (pid == 0) {
        int fd;
        /* Do not call setsid(): on QNX 6.5 it tears down the shared
         * session's ArtMsg_Server/ACUA services. */
        fd = open(BACKUP_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        fd = open("/dev/null", O_RDONLY);
        if (fd >= 0) {
            dup2(fd, STDIN_FILENO);
            if (fd > 2) close(fd);
        }
        close_extra_fds();
        execlp("sh", "sh", script, g_root, BACKUP_STATUS, (char *)NULL);
        _exit(127);
    }
    g_backup_child = (int)pid;
    g_screen = SCR_BACKUP;
}

static void finish_backup_child(int status)
{
    char state[16], msg[128], out[256];
    int pct = 0, okexit;
    int rc = -1;

    okexit = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (read_backup_status(state, sizeof(state), &pct, msg, sizeof(msg),
                           out, sizeof(out)) == 0) {
        rc = 0;
    } else {
        state[0] = '\0';
        msg[0] = '\0';
        out[0] = '\0';
    }
    g_backup_child = -1;

    if (rc == 0 && !strcmp(state, "DONE") && okexit) {
        snprintf(g_result_state, sizeof(g_result_state), "DONE");
        snprintf(g_result_msg, sizeof(g_result_msg), "%s", msg);
    } else if (rc == 0 && !strcmp(state, "SKIP") && okexit) {
        snprintf(g_result_state, sizeof(g_result_state), "SKIP");
        snprintf(g_result_msg, sizeof(g_result_msg), "%s", msg);
    } else {
        snprintf(g_result_state, sizeof(g_result_state), "FAIL");
        if (rc == 0 && state[0] && strcmp(state, "RUNNING") != 0)
            snprintf(g_result_msg, sizeof(g_result_msg), "%s", msg);
        else if (WIFEXITED(status))
            snprintf(g_result_msg, sizeof(g_result_msg),
                     "BACKUP SCRIPT FAILED (EXIT %d)", WEXITSTATUS(status));
        else
            snprintf(g_result_msg, sizeof(g_result_msg),
                     "BACKUP SCRIPT STOPPED UNEXPECTEDLY");
    }
    snprintf(g_result_out, sizeof(g_result_out), "%s",
             out[0] ? out : g_backup_out);
    last_log_line(g_result_detail, sizeof(g_result_detail));
    say("backup finished: %s (%s)", g_result_state, g_result_msg);
    if (g_result_detail[0]) say("backup log: %s", g_result_detail);
    g_screen = SCR_BACKUP_RESULT;
}

static void enter_system_info(void)
{
    oe_read_system_info(&g_sysinfo);
    g_info_page = 0;
    live_enter();
    reload_boot_info();
    g_screen = SCR_SYSTEM_INFO;
}

static void open_restore_select(void)
{
    if (!g_boot_info.active_known) reload_boot_info();
    if (!g_boot_info.active_known) {
        set_message("ACTIVE SLOT UNKNOWN",
                    "CANNOT DETERMINE WHICH SLOT IS PASSIVE.",
                    "NO PASSIVE SLOT WRITE WILL BE ATTEMPTED.",
                    SCR_BOOT_MANAGER);
        return;
    }
    g_screen = SCR_BOOT_RESTORE_SELECT;
}

static void activate_button(int btn)
{
    if (btn == BTN_MAIN_BACKUP) {
        if (!g_have_backup_script) {
            set_message("BACKUP UNAVAILABLE",
                        "BACKUP.SH NOT FOUND ON THIS USB DRIVE.",
                        g_root, SCR_MAIN);
            return;
        }
        compute_backup_out(g_backup_out, sizeof(g_backup_out));
        {
            char done[320];
            snprintf(done, sizeof(done), "%s/done", g_backup_out);
            if (file_exists_nonempty(done)) {
                set_message("BACKUP ALREADY EXISTS", g_backup_out,
                            "REMOVE OR RENAME THIS FOLDER TO DUMP AGAIN.",
                            SCR_MAIN);
                return;
            }
        }
        g_confirm_done = 0;
        g_screen = SCR_CONFIRM_BACKUP;
        return;
    }
    if (btn == BTN_MAIN_RUN) {
        if (!g_have_openentuned) {
            set_message("OPENENTUNE NOT FOUND",
                        "OPENENTUNED IS MISSING FROM THIS USB DRIVE.",
                        g_root, SCR_MAIN);
            return;
        }
        if (find_process("openentuned")) {
            set_message("ALREADY RUNNING",
                        "OPENENTUNE IS ALREADY RUNNING ON THIS UNIT.",
                        "EXIT TO STOCK UI OR STOP IT BEFORE RELAUNCHING.",
                        SCR_MAIN);
            return;
        }
        g_screen = SCR_CONFIRM_RUN;
        return;
    }
    if (btn == BTN_MAIN_SYSTEM) {
        enter_system_info();
        return;
    }
    if (btn == BTN_MAIN_INSTALL) {
        open_manage_install();
        return;
    }
    if (btn == BTN_MAIN_BOOT) {
        open_boot_manager();
        return;
    }
    if (btn == BTN_MAIN_REBOOT) {
        g_screen = SCR_CONFIRM_REBOOT;
        return;
    }
    if (btn == BTN_MAIN_EXIT) {
        g_stop = 1;
        return;
    }
    if (btn == BTN_CONFIRM_CANCEL) {
        if (g_screen == SCR_CONFIRM_BOOT || g_screen == SCR_CONFIRM_UNINSTALL)
            g_screen = g_confirm_return;
        else
            g_screen = SCR_MAIN;
        return;
    }
    if (btn == BTN_CONFIRM_START) {
        if (g_screen == SCR_CONFIRM_BACKUP) start_backup();
        else if (g_screen == SCR_CONFIRM_RUN) launch_from_usb();
        else if (g_screen == SCR_CONFIRM_REBOOT) {
            g_reboot_requested = 1;
            g_stop = 1;
        } else if (g_screen == SCR_CONFIRM_BOOT) {
            if (g_confirm_kind >= 5) start_manage_worker(g_confirm_kind);
            else start_boot_action();
        }
        return;
    }
    if (btn == BTN_INFO_BACK) {
        live_close();
        g_screen = SCR_MAIN;
        return;
    }
    if (btn == BTN_INFO_STATUS) {
        if (g_info_page != 0) {
            g_info_page = 0;
            live_enter();
            reload_boot_info();
        }
        return;
    }
    if (btn == BTN_INFO_IDENTITY) {
        if (g_info_page != 1) {
            g_info_page = 1;
            live_close();
        }
        return;
    }
    if (btn == BTN_INFO_STORE_PREV) {
        if (g_storage_page > 0) g_storage_page--;
        return;
    }
    if (btn == BTN_INFO_STORE_NEXT) {
        int maxpage = (g_storage_sample.count - 1) / STORAGE_ROWS;
        if (g_storage_page < maxpage) g_storage_page++;
        return;
    }
    if (btn == BTN_BOOT_TOGGLE) {
        open_confirm_boot(1, 0);
        return;
    }
    if (btn == BTN_BOOT_BACKUP1) {
        open_confirm_boot(2, 1);
        return;
    }
    if (btn == BTN_BOOT_BACKUP2) {
        open_confirm_boot(2, 2);
        return;
    }
    if (btn == BTN_BOOT_RESTORE) {
        open_restore_select();
        return;
    }
    if (btn == BTN_BOOT_BACK) {
        g_screen = SCR_MAIN;
        return;
    }
    if (btn == BTN_BOOT_RBACK) {
        g_screen = SCR_BOOT_MANAGER;
        return;
    }
    if (btn == BTN_BOOT_BRESTORE1 || btn == BTN_BOOT_BRESTORE2) {
        int slot = (btn == BTN_BOOT_BRESTORE1) ? 1 : 2;
        struct oe_slot_backup_info bi;
        if (oe_slot_backup_read_info(g_root, slot == 1 ? "prog1" : "prog2",
                                     &bi) != 0) {
            set_message("BACKUP NOT AVAILABLE",
                        slot == 1 ? "NO VALID PROG1 BACKUP ON USB."
                                  : "NO VALID PROG2 BACKUP ON USB.",
                        "CREATE A SLOT BACKUP FROM THE BOOT SLOT MENU.",
                        SCR_BOOT_RESTORE_SELECT);
            return;
        }
        open_confirm_boot(3, slot);
        return;
    }
    if (btn == BTN_MSG_OK) {
        g_screen = g_msg_next;
        return;
    }
    if (btn == BTN_RESULT_BACK) {
        g_screen = SCR_MAIN;
        return;
    }
    if (btn == BTN_RESULT_SHUTDOWN) {
        g_shutdown_requested = 1;
        g_stop = 1;
        return;
    }
    if (btn == BTN_MANAGE_INSTALL) {
        manage_start_install();
        return;
    }
    if (btn == BTN_MANAGE_UNINSTALL) {
        manage_start_uninstall();
        return;
    }
    if (btn == BTN_MANAGE_BACK) {
        g_screen = SCR_MAIN;
        return;
    }
    if (btn == BTN_MAINT_RESULT_OK) {
        if (g_maint_op >= 1 && g_maint_op <= 3)
            g_screen = SCR_BOOT_MANAGER;
        else if (g_maint_op >= 5)
            open_manage_install();
        else
            g_screen = SCR_MAIN;
        return;
    }
    if (btn == BTN_MAINT_RESULT_REBOOT) {
        g_screen = SCR_CONFIRM_REBOOT;
        return;
    }
}

/* ---- rendering ------------------------------------------------------- */

static void grid_cell_rect(int slot, int *x, int *y, int *w, int *h)
{
    int col = slot % GRID_COLS;
    int row = slot / GRID_COLS;
    *x = GRID_X + col * (GRID_W + GRID_GAP_X);
    *y = GRID_Y + row * (GRID_H + GRID_GAP_Y);
    *w = GRID_W;
    *h = GRID_H;
}

static void draw_main(canvas_t *cv)
{
    static const char *titles[7] = {
        "BACKUP\nUNIT",
        "RUN\nOPENENTUNE\nFROM USB",
        "SYSTEM\nINFO",
        "MANAGE\nINSTALLATION",
        "REBOOT\nUNIT",
        "EXIT TO\nSTOCK UI",
        "BOOT\nSLOT"
    };
    char footer[200];
    int i;
    int avail[7];

    avail[0] = g_have_backup_script;
    avail[1] = g_have_openentuned;
    avail[2] = 1;
    avail[3] = 1;
    avail[4] = 1;
    avail[5] = 1;
    avail[6] = 1;

    fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
    draw_header(cv, "OPENENTUNE USB", "ENTUNE 2.0 STOCK UNIT MENU",
                rgb(18, 72, 122));

    for (i = 0; i < GRID_SLOTS; i++) {
        int x, y, w, h;
        grid_cell_rect(i, &x, &y, &w, &h);
        if (i >= 7) {
            fill_rect(cv, x, y, w, h, rgb(29, 37, 48));
            fill_rect(cv, x + 2, y + 2, w - 4, h - 4, rgb(13, 18, 25));
            continue;
        }
        int pressed = (g_pressed == BTN_MAIN_BACKUP + i);
        unsigned int bg, edge, fg;
        const char *label = titles[i];
        if (avail[i]) {
            if (i == 4) {
                bg = pressed ? rgb(132, 48, 48) : rgb(56, 25, 25);
                edge = pressed ? rgb(225, 130, 120) : rgb(138, 60, 60);
            } else {
                bg = pressed ? rgb(37, 92, 138) : rgb(27, 48, 70);
                edge = pressed ? rgb(120, 180, 225) : rgb(68, 112, 155);
            }
            fg = rgb(244, 249, 255);
        } else {
            bg = rgb(20, 26, 34);
            edge = rgb(46, 56, 68);
            fg = rgb(118, 130, 145);
        }
        fill_rect(cv, x, y, w, h, edge);
        fill_rect(cv, x + 2, y + 2, w - 4, h - 4, bg);
        draw_lines_centered(cv, x + 8, y + 8, w - 16, h - 16, 2,
                            label, fg);
    }

    snprintf(footer, sizeof(footer), "USB: %s  -  TOUCH TAKEOVER ACTIVE",
             g_root);
    draw_text_clipped(cv, 32, 456, 2, 736, footer, rgb(130, 148, 168));
}

static void draw_confirm(canvas_t *cv)
{
    char l1[160], l2[160], l3[160], l4[160];
    const char *title, *sub, *start_label;
    unsigned int accent;

    if (g_screen == SCR_CONFIRM_BOOT || g_screen == SCR_CONFIRM_UNINSTALL) {
        fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
        draw_header(cv, g_cf_title, g_cf_sub, g_cf_accent);
        draw_text_clipped(cv, 48, 126, 2, 704, g_cf_l1, rgb(230, 238, 248));
        draw_text_clipped(cv, 48, 156, 2, 704, g_cf_l2, rgb(175, 205, 230));
        draw_text_clipped(cv, 48, 198, 2, 704, g_cf_l3, rgb(175, 205, 230));
        draw_text_clipped(cv, 48, 228, 2, 704, g_cf_l4, rgb(175, 205, 230));
        draw_button(cv, 40, 370, 340, 68, "CANCEL", 3, 1,
                    g_pressed == BTN_CONFIRM_CANCEL);
        draw_button(cv, 420, 370, 340, 68, g_cf_start, 3, 1,
                    g_pressed == BTN_CONFIRM_START);
        return;
    }

    if (g_screen == SCR_CONFIRM_BACKUP) {
        char done[320];
        title = "START BACKUP?";
        sub = "THIS WRITES TO THE USB FLASH DRIVE";
        accent = rgb(90, 68, 18);
        start_label = "START";
        snprintf(l1, sizeof(l1), "DESTINATION:");
        snprintf(l2, sizeof(l2), "%s", g_backup_out);
        snprintf(l3, sizeof(l3), "DUMPS LOGS, RAM, NOR AND EMMC (~4 GB).");
        snprintf(l4, sizeof(l4), "TAKES ABOUT 15 MINUTES - DO NOT UNPLUG.");
        snprintf(done, sizeof(done), "%s/done", g_backup_out);
        if (file_exists_nonempty(done))
            snprintf(l1, sizeof(l1), "BACKUP ALREADY EXISTS - WILL SKIP");
    } else if (g_screen == SCR_CONFIRM_RUN) {
        title = "RUN OPENENTUNE?";
        sub = "STARTS FROM THE USB FLASH DRIVE";
        accent = rgb(19, 78, 56);
        start_label = "START";
        snprintf(l1, sizeof(l1), "OPENENTUNED: %s/openentuned", g_root);
        snprintf(l2, sizeof(l2), "AA: %s/aa-app   CP: %s/cp-app", g_root, g_root);
        if (g_have_touch_diag)
            snprintf(l3, sizeof(l3), "TOUCH DIAG: %s/touch_diag", g_root);
        else
            snprintf(l3, sizeof(l3), "TOUCH DIAG: NOT FOUND ON USB");
        snprintf(l4, sizeof(l4), "LOG: /TMP/OPENENTUNE.LOG");
    } else {
        title = "REBOOT UNIT?";
        sub = "RESTART THE HEAD UNIT";
        accent = rgb(100, 36, 36);
        start_label = "REBOOT";
        snprintf(l1, sizeof(l1), "REBOOT THE HEAD UNIT NOW?");
        snprintf(l2, sizeof(l2), "ACTIVE PHONE SESSIONS WILL CLOSE.");
        snprintf(l3, sizeof(l3), "THE UNIT WILL RESTART AUTOMATICALLY.");
        snprintf(l4, sizeof(l4), "SELECT CANCEL TO RETURN TO THE MENU.");
    }
    fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
    draw_header(cv, title, sub, accent);
    draw_text_clipped(cv, 48, 126, 2, 704, l1, rgb(230, 238, 248));
    draw_text_clipped(cv, 48, 156, 2, 704, l2, rgb(175, 205, 230));
    draw_text_clipped(cv, 48, 198, 2, 704, l3, rgb(175, 205, 230));
    draw_text_clipped(cv, 48, 228, 2, 704, l4, rgb(175, 205, 230));
    if (g_screen == SCR_CONFIRM_RUN) {
        draw_text_clipped(cv, 48, 270, 2, 704,
                          "STOCK UI RETURNS UNTIL A PHONE CONNECTS.",
                          rgb(145, 165, 185));
        draw_text_clipped(cv, 48, 300, 2, 704,
                          "USE DOUBLE APPS FOR THE OPENENTUNE SELECTOR.",
                          rgb(145, 165, 185));
    }

    draw_button(cv, 40, 370, 340, 68, "CANCEL", 3, 1,
                g_pressed == BTN_CONFIRM_CANCEL);
    draw_button(cv, 420, 370, 340, 68, start_label, 3, 1,
                g_pressed == BTN_CONFIRM_START);
}

static void draw_usage_bar(canvas_t *cv, int x, int y, int w, int h,
                           int pct, unsigned int fill)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    fill_rect(cv, x, y, w, h, rgb(42, 55, 72));
    fill_rect(cv, x + 2, y + 2, w - 4, h - 4, rgb(18, 28, 40));
    if (pct > 0)
        fill_rect(cv, x + 2, y + 2, ((w - 4) * pct) / 100, h - 4, fill);
}

static void draw_info_tabs(canvas_t *cv)
{
    draw_button(cv, 24, 392, 176, 52, "BACK", 2, 1,
                g_pressed == BTN_INFO_BACK);
    draw_button(cv, 212, 392, 266, 52, "STATUS", 2, 1,
                g_pressed == BTN_INFO_STATUS);
    draw_button(cv, 490, 392, 286, 52, "IDENTITY", 2, 1,
                g_pressed == BTN_INFO_IDENTITY);
}

static void draw_system_info(canvas_t *cv)
{
    if (g_info_page == 1) {
        char lines[10][256];
        int i, y = 102;

        snprintf(lines[0], sizeof(lines[0]), "DIST: %s", g_sysinfo.dist);
        snprintf(lines[1], sizeof(lines[1]), "PART: %s", g_sysinfo.part);
        snprintf(lines[2], sizeof(lines[2]), "MODEL: %s", g_sysinfo.model);
        snprintf(lines[3], sizeof(lines[3]), "PLATFORM: %s",
                 g_sysinfo.platform);
        snprintf(lines[4], sizeof(lines[4]), "VEHICLE: %s", g_sysinfo.vehicle);
        snprintf(lines[5], sizeof(lines[5]), "SERIAL: %s", g_sysinfo.serial);
        snprintf(lines[6], sizeof(lines[6]), "MAIN FW: %s", g_sysinfo.main_fw);
        snprintf(lines[7], sizeof(lines[7]), "J5 FW: %s", g_sysinfo.j5_fw);
        snprintf(lines[8], sizeof(lines[8]), "NAV FW: %s", g_sysinfo.nav_fw);
        snprintf(lines[9], sizeof(lines[9]), "OS: %s %s %s",
                 g_sysinfo.os_sys, g_sysinfo.os_release,
                 g_sysinfo.os_version);

        fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
        draw_header(cv, "SYSTEM INFO", "UNIT IDENTITY AND FIRMWARE",
                    rgb(28, 68, 112));
        for (i = 0; i < 10; i++) {
            draw_text_clipped(cv, 36, y, 2, 728, lines[i],
                              rgb(230, 239, 250));
            y += 25;
        }
        draw_info_tabs(cv);
        return;
    }

    {
        char buf[128], used[24], total[24], freeb[24];
        int i, y, row;
        int pct = 0;
        int xleft = 28, barx = 150, barw = 218;

        fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
        draw_header(cv, "SYSTEM INFO", "LIVE SYSTEM STATUS",
                    rgb(28, 68, 112));

        y = 108;
        for (i = 0; i < 2; i++) {
            if (g_cpu_sample.valid && i < g_cpu_sample.ncpu &&
                g_cpu_sample.core[i] >= 0) {
                pct = g_cpu_sample.core[i];
                snprintf(buf, sizeof(buf), "CPU%d %d%%", i, pct);
            } else {
                pct = 0;
                snprintf(buf, sizeof(buf), "CPU%d --", i);
            }
            draw_text(cv, xleft, y, 2, buf, rgb(230, 239, 250));
            draw_usage_bar(cv, barx, y + 1, barw, 14, pct, rgb(54, 158, 104));
            y += 25;
            if (g_cpu_sample.ncpu <= 1) break;
        }
        if (g_cpu_sample.valid) {
            pct = g_cpu_sample.overall;
            snprintf(buf, sizeof(buf), "OVERALL %d%%", pct);
        } else {
            pct = 0;
            snprintf(buf, sizeof(buf), "OVERALL --");
        }
        draw_text(cv, xleft, y + 2, 2, buf, rgb(210, 228, 247));
        draw_usage_bar(cv, barx, y + 3, barw, 14, pct, rgb(64, 128, 196));

        y = 194;
        if (g_mem_sample.valid) {
            oe_format_size(g_mem_sample.used_bytes, used, sizeof(used));
            oe_format_size(g_mem_sample.total_bytes, total, sizeof(total));
            oe_format_size(g_mem_sample.free_bytes, freeb, sizeof(freeb));
            pct = g_mem_sample.total_bytes
                      ? (int)((g_mem_sample.used_bytes * 100ULL) /
                              g_mem_sample.total_bytes)
                      : 0;
            snprintf(buf, sizeof(buf), "MEM %s/%s", used, total);
            draw_text_clipped(cv, xleft, y, 2, 330, buf, rgb(230, 239, 250));
            draw_usage_bar(cv, barx, y + 22, barw, 14, pct, rgb(164, 126, 48));
            snprintf(buf, sizeof(buf), "FREE %s", freeb);
            draw_text(cv, xleft, y + 42, 2, buf, rgb(178, 208, 235));
        } else {
            draw_text(cv, xleft, y, 2, "MEM UNAVAILABLE", rgb(190, 200, 214));
        }

        y = 276;
        if (g_boot_loaded && g_boot_info.active_known) {
            snprintf(buf, sizeof(buf), "ACTIVE SLOT: %s", g_boot_info.active);
            draw_text(cv, xleft, y, 2, buf, rgb(230, 239, 250));
            snprintf(buf, sizeof(buf), "NEXT SLOT: %s",
                     g_boot_info.next_known ? g_boot_info.next : "UNKNOWN");
            draw_text(cv, xleft, y + 24, 2, buf, rgb(178, 208, 235));
            snprintf(buf, sizeof(buf), "COUNTER: %u", g_boot_info.counter);
            draw_text(cv, xleft, y + 48, 2, buf, rgb(178, 208, 235));
        } else {
            draw_text(cv, xleft, y, 2, "ACTIVE SLOT: UNKNOWN",
                      rgb(230, 190, 120));
            draw_text(cv, xleft, y + 24, 2, "NEXT SLOT: UNKNOWN",
                      rgb(178, 208, 235));
        }

        draw_text(cv, 384, 106, 2, "STORAGE USED/FREE", rgb(190, 220, 240));
        if (g_storage_sample.count > STORAGE_ROWS) {
            int prev_pressed = g_pressed == BTN_INFO_STORE_PREV;
            int next_pressed = g_pressed == BTN_INFO_STORE_NEXT;
            draw_button(cv, 708, 102, 30, 24, "<", 2, 1, prev_pressed);
            draw_button(cv, 742, 102, 30, 24, ">", 2, 1, next_pressed);
        }
        if (g_storage_sample.count <= 0) {
            draw_text(cv, 384, 136, 2, "UNAVAILABLE", rgb(190, 200, 214));
        } else {
            int start = g_storage_page * STORAGE_ROWS;
            y = 136;
            for (row = 0; row < STORAGE_ROWS; row++) {
                struct oe_storage_entry *e;
                char us[24], fs[24];
                i = start + row;
                if (i >= g_storage_sample.count) break;
                e = &g_storage_sample.entries[i];
                oe_format_size(e->used_bytes, us, sizeof(us));
                oe_format_size(e->free_bytes, fs, sizeof(fs));
                snprintf(buf, sizeof(buf), "%s %s/%s", e->label, us, fs);
                if ((int)strlen(buf) > 31) buf[31] = '\0';
                draw_text(cv, 384, y, 2, buf, rgb(220, 233, 248));
                y += 22;
            }
        }
        draw_info_tabs(cv);
    }
}

static int backup_available(int slot)
{
    struct oe_slot_backup_info bi;
    return oe_slot_backup_read_info(g_root, slot == 1 ? "prog1" : "prog2",
                                    &bi) == 0;
}

static void draw_manage_install(canvas_t *cv)
{
    char buf[256];
    int payload = g_have_p6_payload;
    int hook = g_ifs1_known && g_ifs1.hooked;
    int uninstall_enabled = payload || hook;
    const char *p1 = !g_ifs1_known ? "UNKNOWN"
                                    : (g_ifs1.hooked ? "HOOKED" : "STOCK");
    const char *p2 = !g_ifs2_known ? "UNKNOWN"
                                    : (g_ifs2.hooked ? "HOOKED" : "STOCK");
    const char *install_label = (payload || hook) ? "REINSTALL / UPDATE"
                                                  : "INSTALL OPENENTUNE";

    fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
    draw_header(cv, "MANAGE INSTALLATION", "PAYLOAD AND BOOT IMAGE",
                rgb(28, 68, 112));

    snprintf(buf, sizeof(buf), "P6 PAYLOAD: %s",
             payload ? "INSTALLED" : "ABSENT");
    draw_text(cv, 32, 106, 2, buf, rgb(230, 239, 250));
    snprintf(buf, sizeof(buf), "PROG1: %s   PROG2: %s", p1, p2);
    draw_text(cv, 32, 132, 2, buf, rgb(210, 228, 247));
    if (g_boot_loaded && g_boot_info.active_known) {
        snprintf(buf, sizeof(buf), "ACTIVE: %s  NEXT: %s  COUNTER: %u",
                 g_boot_info.active,
                 g_boot_info.next_known ? g_boot_info.next : "UNKNOWN",
                 g_boot_info.counter);
        draw_text_clipped(cv, 32, 158, 2, 736, buf, rgb(178, 208, 235));
    } else {
        draw_text(cv, 32, 158, 2, "ACTIVE/NEXT: UNKNOWN",
                  rgb(230, 190, 120));
    }
    draw_text(cv, 32, 184, 2,
              g_install_source_ok ? "USB PAYLOAD: READY"
                                  : "USB PAYLOAD: INCOMPLETE",
              g_install_source_ok ? rgb(150, 215, 170)
                                  : rgb(240, 150, 150));
    if (!g_install_source_ok && g_install_missing[0])
        draw_text_clipped(cv, 32, 208, 1, 736, g_install_missing,
                          rgb(200, 190, 170));
    draw_text_clipped(cv, 32, 226, 1, 736,
                      "USB DRIVE AND WRITABLE BACKUP FOLDER REQUIRED",
                      rgb(150, 168, 188));

    draw_button(cv, 24, 248, 364, 64, install_label, 2,
                g_install_source_ok, g_pressed == BTN_MANAGE_INSTALL);
    draw_button(cv, 412, 248, 364, 64, "UNINSTALL OPENENTUNE", 2,
                uninstall_enabled, g_pressed == BTN_MANAGE_UNINSTALL);
    draw_button(cv, 240, 356, 320, 60, "BACK", 2, 1,
                g_pressed == BTN_MANAGE_BACK);
}

static void draw_boot_manager(canvas_t *cv)
{
    char buf[160];

    fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
    draw_header(cv, "BOOT SLOT MANAGER", "ACTIVE, NEXT AND BOOT COUNTER",
                rgb(28, 68, 112));
    if (g_boot_loaded && g_boot_info.next_known) {
        snprintf(buf, sizeof(buf), "ACTIVE: %s",
                 g_boot_info.active_known ? g_boot_info.active : "UNKNOWN");
        draw_text(cv, 36, 112, 2, buf, rgb(230, 239, 250));
        snprintf(buf, sizeof(buf), "NEXT: %s%s", g_boot_info.next,
                 g_boot_info.pending ? "  (PENDING REBOOT)" : "");
        draw_text_clipped(cv, 36, 140, 2, 728, buf, rgb(210, 228, 247));
        snprintf(buf, sizeof(buf), "COUNTER: %u", g_boot_info.counter);
        draw_text(cv, 36, 168, 2, buf, rgb(178, 208, 235));
    } else {
        draw_text(cv, 36, 112, 2, "BOOT RECORD UNAVAILABLE",
                  rgb(230, 190, 120));
        draw_text(cv, 36, 140, 2, "CHECK HELPER AND BOOT RECORD.",
                  rgb(178, 208, 235));
    }
    draw_text_clipped(cv, 36, 194, 1, 728,
                      "USB DRIVE REQUIRED FOR ALL CHANGES",
                      rgb(150, 168, 188));

    draw_button(cv, 24, 222, 240, 58, "TOGGLE NEXT", 2, 1,
                g_pressed == BTN_BOOT_TOGGLE);
    draw_button(cv, 280, 222, 240, 58, "BACK UP PROG1", 2, 1,
                g_pressed == BTN_BOOT_BACKUP1);
    draw_button(cv, 536, 222, 240, 58, "BACK UP PROG2", 2, 1,
                g_pressed == BTN_BOOT_BACKUP2);
    draw_button(cv, 24, 296, 380, 58, "RESTORE PASSIVE SLOT", 2, 1,
                g_pressed == BTN_BOOT_RESTORE);
    draw_button(cv, 420, 296, 356, 58, "BACK", 2, 1,
                g_pressed == BTN_BOOT_BACK);
}

static void draw_restore_select(canvas_t *cv)
{
    char buf[160];
    int p1 = backup_available(1);
    int p2 = backup_available(2);

    fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
    draw_header(cv, "RESTORE PASSIVE SLOT", "CHOOSE A SLOT BACKUP",
                rgb(90, 68, 18));
    snprintf(buf, sizeof(buf), "ACTIVE: %s   PASSIVE: %s",
             g_boot_info.active_known ? g_boot_info.active : "UNKNOWN",
             g_boot_info.active_known
                 ? (strcmp(g_boot_info.active, "prog1") == 0 ? "prog2"
                                                              : "prog1")
                 : "UNKNOWN");
    draw_text_clipped(cv, 36, 112, 2, 728, buf, rgb(230, 239, 250));
    draw_text(cv, 36, 144, 2, "OVERWRITES ONLY THE PASSIVE SLOT.",
              rgb(178, 208, 235));

    draw_text(cv, 50, 188, 2, p1 ? "PROG1 BACKUP: AVAILABLE"
                                 : "PROG1 BACKUP: NOT FOUND",
              p1 ? rgb(160, 225, 180) : rgb(180, 160, 140));
    draw_text(cv, 420, 188, 2, p2 ? "PROG2 BACKUP: AVAILABLE"
                                  : "PROG2 BACKUP: NOT FOUND",
              p2 ? rgb(160, 225, 180) : rgb(180, 160, 140));
    draw_button(cv, 36, 228, 348, 74, "PROG1 BACKUP", 2, p1,
                g_pressed == BTN_BOOT_BRESTORE1);
    draw_button(cv, 416, 228, 348, 74, "PROG2 BACKUP", 2, p2,
                g_pressed == BTN_BOOT_BRESTORE2);
    draw_button(cv, 240, 380, 320, 60, "BACK", 2, 1,
                g_pressed == BTN_BOOT_RBACK);
}

static void draw_maint_progress(canvas_t *cv)
{
    const char *title = "MAINTENANCE";
    const char *sub = "DO NOT POWER OFF OR UNPLUG USB";
    char pctbuf[16];
    int pct = g_maint_pct;
    int barw;

    if (g_maint_op == 1) title = "UPDATE NEXT BOOT SLOT";
    else if (g_maint_op == 2) title = "BACK UP BOOT SLOT";
    else if (g_maint_op == 3) title = "RESTORE PASSIVE SLOT";
    else if (g_maint_op == 4) title = "UNINSTALL OPENENTUNE";
    if (g_maint_op == 1) sub = "WAIT FOR QSPI COMMIT - DO NOT POWER OFF";

    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
    draw_header(cv, title, sub, rgb(78, 62, 20));
    draw_text_clipped(cv, 48, 106, 2, 704,
                      g_maint_msg[0] ? g_maint_msg : "STARTING...",
                      rgb(235, 242, 250));
    snprintf(pctbuf, sizeof(pctbuf), "%d%%", pct);
    draw_text_centered(cv, 0, 148, SCR_W, 4, pctbuf, rgb(250, 252, 255));
    fill_rect(cv, 50, 202, 700, 34, rgb(42, 55, 72));
    fill_rect(cv, 52, 204, 696, 30, rgb(18, 28, 40));
    barw = (696 * pct) / 100;
    if (barw > 0) fill_rect(cv, 52, 204, barw, 30, rgb(54, 158, 104));
    draw_text_clipped(cv, 48, 254, 2, 704,
                      g_maint_detail[0] ? g_maint_detail : g_backup_out,
                      rgb(178, 208, 235));
    draw_text_clipped(cv, 48, 344, 2, 704,
                      "OPERATION RUNS IN THE BACKGROUND.",
                      rgb(165, 182, 200));
    draw_text_clipped(cv, 48, 372, 2, 704,
                      "PLEASE KEEP POWER AND USB CONNECTED.",
                      rgb(238, 190, 96));
    draw_text_clipped(cv, 48, 414, 2, 704,
                      "RESULT IS LOGGED IN THE USB BACKUP FOLDER.",
                      rgb(150, 168, 188));
}

static void draw_maint_result(canvas_t *cv)
{
    const char *title = "OPERATION FAILED";
    unsigned int accent = rgb(112, 34, 34);
    char detail[360];
    int done = !strcmp(g_maint_result_state, "DONE");
    int offer_reboot = done && g_maint_op >= 5 && g_maint_op <= 7;

    if (done) {
        if (!strcmp(g_maint_result_op, "install-payload") ||
            !strcmp(g_maint_result_op, "install-full"))
            title = "INSTALL COMPLETE";
        else if (!strcmp(g_maint_result_op, "install-switch"))
            title = "NEXT BOOT SET TO PROG2";
        else if (!strcmp(g_maint_result_op, "uninstall"))
            title = "UNINSTALL COMPLETE";
        else if (!strcmp(g_maint_result_op, "toggle"))
            title = "NEXT BOOT SLOT UPDATED";
        else if (!strcmp(g_maint_result_op, "backup"))
            title = "SLOT BACKUP COMPLETE";
        else
            title = "PASSIVE SLOT RESTORED";
        accent = rgb(22, 92, 60);
    }
    fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
    draw_header(cv, title, "OPENENTUNE MAINTENANCE", accent);
    draw_text_clipped(cv, 48, 120, 2, 704, g_maint_result_msg,
                      rgb(238, 244, 252));
    if (g_maint_result_detail[0]) {
        snprintf(detail, sizeof(detail), "%s", g_maint_result_detail);
        draw_text_clipped(cv, 48, 160, 1, 704, detail,
                          rgb(180, 198, 218));
    }
    draw_text_clipped(cv, 48, 200, 2, 704, "OPERATION LOG:",
                      rgb(150, 178, 204));
    draw_text_clipped(cv, 48, 224, 1, 704,
                      "<USB_BACKUP_FOLDER>/LOGS/MAINTENANCE.LOG",
                      rgb(210, 229, 247));
    if (done) {
        if (g_maint_op == 5 || g_maint_op == 6)
            draw_text_clipped(cv, 48, 270, 2, 704,
                              "REBOOT UNIT TO START OPENENTUNE.",
                              rgb(150, 215, 170));
        else if (g_maint_op == 7)
            draw_text_clipped(cv, 48, 270, 2, 704,
                              "REBOOT, THEN RESTART USB INSTALL.",
                              rgb(150, 215, 170));
        else
            draw_text_clipped(cv, 48, 270, 2, 704,
                              "DETAILS RECORDED FOR UART RECOVERY.",
                              rgb(150, 215, 170));
    } else {
        draw_text_clipped(cv, 48, 270, 2, 704,
                          "CHECK OPERATION LOG AND STATUS.",
                          rgb(240, 150, 150));
    }
    if (offer_reboot) {
        draw_button(cv, 24, 384, 360, 60, "BACK TO MENU", 2, 1,
                    g_pressed == BTN_MAINT_RESULT_OK);
        draw_button(cv, 416, 384, 360, 60, "REBOOT UNIT", 2, 1,
                    g_pressed == BTN_MAINT_RESULT_REBOOT);
    } else {
        draw_button(cv, 240, 380, 320, 64, "OK", 3, 1,
                    g_pressed == BTN_MAINT_RESULT_OK);
    }
}

static void draw_backup(canvas_t *cv)
{
    char pctbuf[16];
    char elapsed[64];
    long secs = (now_ms() - g_backup_start_ms) / 1000L;
    int pct = g_backup_shown_pct;
    int barw;

    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
    draw_header(cv, "BACKUP UNIT", "DO NOT UNPLUG THE USB FLASH DRIVE",
                rgb(78, 62, 20));

    if (g_backup_msg[0])
        draw_text_clipped(cv, 48, 106, 2, 704, g_backup_msg,
                          rgb(235, 242, 250));
    else
        draw_text_clipped(cv, 48, 106, 2, 704, "STARTING BACKUP...",
                          rgb(235, 242, 250));

    snprintf(pctbuf, sizeof(pctbuf), "%d%%", pct);
    draw_text_centered(cv, 0, 148, SCR_W, 4, pctbuf, rgb(250, 252, 255));

    fill_rect(cv, 50, 202, 700, 34, rgb(42, 55, 72));
    fill_rect(cv, 52, 204, 696, 30, rgb(18, 28, 40));
    barw = (696 * pct) / 100;
    if (barw > 0) fill_rect(cv, 52, 204, barw, 30, rgb(54, 158, 104));

    draw_text_clipped(cv, 48, 254, 2, 704,
                      g_backup_out_status[0] ? g_backup_out_status :
                                               g_backup_out,
                      rgb(178, 208, 235));
    snprintf(elapsed, sizeof(elapsed), "ELAPSED: %02ld:%02ld",
             secs / 60, secs % 60);
    draw_text(cv, 48, 288, 2, elapsed, rgb(178, 208, 235));

    draw_text_clipped(cv, 48, 316, 2, 704,
                      g_backup_log_tail[0] ? g_backup_log_tail :
                                             "(no script output yet)",
                      rgb(140, 160, 180));

    draw_text_clipped(cv, 48, 344, 2, 704,
                      "WRITES IDENTITY, LOGS, RAM, NOR AND EMMC (~4 GB).",
                      rgb(165, 182, 200));
    draw_text_clipped(cv, 48, 372, 2, 704,
                      "THIS CAN TAKE ABOUT 15 MINUTES.",
                      rgb(165, 182, 200));
    draw_text_clipped(cv, 48, 414, 2, 704,
                      "PLEASE KEEP POWER AND USB CONNECTED.",
                      rgb(238, 190, 96));
}

static void draw_result(canvas_t *cv)
{
    const char *title;
    unsigned int accent;
    char detail[200];

    if (!strcmp(g_result_state, "DONE")) {
        title = "BACKUP COMPLETE";
        accent = rgb(22, 92, 60);
    } else if (!strcmp(g_result_state, "SKIP")) {
        title = "BACKUP ALREADY EXISTS";
        accent = rgb(84, 68, 20);
    } else {
        title = "BACKUP FAILED";
        accent = rgb(112, 34, 34);
    }

    fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
    draw_header(cv, title, "USB BACKUP RESULT", accent);
    draw_text_clipped(cv, 48, 120, 2, 704, g_result_msg,
                      rgb(238, 244, 252));
    draw_text(cv, 48, 166, 2, "OUTPUT FOLDER:", rgb(150, 178, 204));
    draw_text_clipped(cv, 48, 192, 2, 704, g_result_out,
                      rgb(210, 229, 247));
    if (g_result_detail[0]) {
        snprintf(detail, sizeof(detail), "LOG: %s", g_result_detail);
        draw_text_clipped(cv, 48, 232, 1, 704, detail,
                          rgb(150, 168, 188));
    }
    draw_text_clipped(cv, 48, 262, 2, 704,
                      "DETAILS: /TMP/ENTUNE-BACKUP.LOG",
                      rgb(150, 168, 188));
    if (!strcmp(g_result_state, "DONE"))
        draw_text_clipped(cv, 48, 294, 2, 704,
                          "BACKUP COMPLETE - SAFE TO SHUT DOWN.",
                          rgb(150, 215, 170));
    else if (!strcmp(g_result_state, "SKIP"))
        draw_text_clipped(cv, 48, 294, 2, 704,
                          "EXISTING BACKUP LEFT UNCHANGED.",
                          rgb(230, 200, 130));
    else
        draw_text_clipped(cv, 48, 294, 2, 704,
                          "NO DONE MARKER WRITTEN - CHECK USB SPACE/LOG.",
                          rgb(240, 150, 150));

    draw_button(cv, 40, 370, 340, 68, "BACK TO MENU", 2, 1,
                g_pressed == BTN_RESULT_BACK);
    draw_button(cv, 420, 370, 340, 68, "SHUTDOWN UNIT", 2, 1,
                g_pressed == BTN_RESULT_SHUTDOWN);
}

static void draw_message(canvas_t *cv)
{
    fill_rect(cv, 0, 0, SCR_W, SCR_H, rgb(9, 13, 20));
    draw_header(cv, g_msg_title, "ENTUNE USB MENU", rgb(28, 60, 92));
    if (g_msg_line1[0])
        draw_text_clipped(cv, 48, 142, 2, 704, g_msg_line1,
                          rgb(232, 240, 250));
    if (g_msg_line2[0])
        draw_text_clipped(cv, 48, 176, 2, 704, g_msg_line2,
                          rgb(175, 198, 220));
    draw_button(cv, 240, 380, 320, 64, "OK", 3, 1,
                g_pressed == BTN_MSG_OK);
}

static void render_ui(void)
{
    canvas_t cv;
    int rect[4] = {0, 0, SCR_W, SCR_H};

    if (!g_screen_ok || g_nbuf <= 0) return;
    cv.pixels = g_ptrs[g_curbuf];
    cv.stride = g_strides[g_curbuf];
    if (!cv.pixels) return;

    if (g_screen == SCR_MAIN) draw_main(&cv);
    else if (g_screen == SCR_CONFIRM_BACKUP || g_screen == SCR_CONFIRM_RUN ||
             g_screen == SCR_CONFIRM_REBOOT ||
             g_screen == SCR_CONFIRM_BOOT ||
             g_screen == SCR_CONFIRM_UNINSTALL)
        draw_confirm(&cv);
    else if (g_screen == SCR_BACKUP) draw_backup(&cv);
    else if (g_screen == SCR_BACKUP_RESULT) draw_result(&cv);
    else if (g_screen == SCR_SYSTEM_INFO) draw_system_info(&cv);
    else if (g_screen == SCR_BOOT_MANAGER) draw_boot_manager(&cv);
    else if (g_screen == SCR_BOOT_RESTORE_SELECT) draw_restore_select(&cv);
    else if (g_screen == SCR_MANAGE_INSTALL) draw_manage_install(&cv);
    else if (g_screen == SCR_MAINT_PROGRESS) draw_maint_progress(&cv);
    else if (g_screen == SCR_MAINT_RESULT) draw_maint_result(&cv);
    else draw_message(&cv);

    screen_post_window(g_win, g_bufs[g_curbuf], 1, rect, 0);
    g_curbuf = (g_curbuf + 1) % g_nbuf;
}

static int init_screen(int zorder)
{
    int attempt;
    int dcount = 0;
    screen_display_t disp = NULL;

    for (attempt = 0; attempt < 8; attempt++) {
        g_ctx = NULL;
        if (screen_create_context(&g_ctx, SCREEN_APPLICATION_CONTEXT) != 0) {
            g_ctx = NULL;
            usleep(250000);
            continue;
        }
        screen_get_context_property_iv(g_ctx, SCREEN_PROPERTY_DISPLAY_COUNT,
                                        &dcount);
        screen_get_context_property_pv(g_ctx, SCREEN_PROPERTY_DISPLAYS,
                                        (void **)&disp);
        if (!disp) {
            screen_destroy_context(g_ctx);
            g_ctx = NULL;
            usleep(250000);
            continue;
        }
        if (screen_create_window(&g_win, g_ctx) == 0) break;
        g_win = NULL;
        screen_destroy_context(g_ctx);
        g_ctx = NULL;
        usleep(250000);
    }
    if (!g_ctx || !g_win) {
        say("screen window creation failed: %s", strerror(errno));
        return -1;
    }

    {
        int size[2] = {SCR_W, SCR_H};
        int pos[2] = {0, 0};
        int fmt = SCREEN_FORMAT_RGBA8888;
        int usage = SCREEN_USAGE_WRITE | SCREEN_USAGE_NATIVE;
        int vis = 1;
        int i;

        screen_set_window_property_iv(g_win, SCREEN_PROPERTY_SIZE, size);
        screen_set_window_property_iv(g_win, SCREEN_PROPERTY_POSITION, pos);
        screen_set_window_property_iv(g_win, SCREEN_PROPERTY_FORMAT, &fmt);
        screen_set_window_property_iv(g_win, SCREEN_PROPERTY_USAGE, &usage);
        screen_set_window_property_iv(g_win, SCREEN_PROPERTY_ZORDER, &zorder);
        screen_set_window_property_pv(g_win, SCREEN_PROPERTY_DISPLAY,
                                       (void **)&disp);
        if (screen_create_window_buffers(g_win, 2) != 0) {
            say("screen_create_window_buffers failed: %s", strerror(errno));
            return -1;
        }
        screen_get_window_property_pv(g_win, SCREEN_PROPERTY_RENDER_BUFFERS,
                                       (void **)g_bufs);
        g_nbuf = 0;
        for (i = 0; i < 2; i++) {
            void *ptr = NULL;
            int stride = 0;
            if (!g_bufs[i]) continue;
            if (screen_get_buffer_property_pv(g_bufs[i], SCREEN_PROPERTY_POINTER,
                                              &ptr) != 0 ||
                screen_get_buffer_property_iv(g_bufs[i], SCREEN_PROPERTY_STRIDE,
                                              &stride) != 0 ||
                !ptr || stride < SCR_W * 4)
                continue;
            g_ptrs[g_nbuf] = (unsigned char *)ptr;
            g_strides[g_nbuf] = stride;
            g_nbuf++;
        }
        if (g_nbuf <= 0) {
            say("no usable Screen buffers");
            return -1;
        }
        screen_set_window_property_iv(g_win, SCREEN_PROPERTY_VISIBLE, &vis);
        say("Screen ready: zorder %d, %d buffer(s)", zorder, g_nbuf);
    }
    g_screen_ok = 1;
    return 0;
}

static void destroy_screen(void)
{
    if (g_screen_ok) {
        if (g_win) screen_destroy_window(g_win);
        if (g_ctx) screen_destroy_context(g_ctx);
        g_win = NULL;
        g_ctx = NULL;
        g_screen_ok = 0;
    }
}

static void cleanup_all(void)
{
    if (g_cleaned) return;
    live_close();
    stop_backup_child();
    acua_cleanup();
    destroy_screen();
    g_cleaned = 1;
}

/* ---- touch input ----------------------------------------------------- */

static int ui_hit(int x, int y)
{
    if (g_screen == SCR_MAIN) {
        int i;
        for (i = 0; i < 7; i++) {
            int bx, by, bw, bh;
            grid_cell_rect(i, &bx, &by, &bw, &bh);
            if (x >= bx && x < bx + bw && y >= by && y < by + bh)
                return BTN_MAIN_BACKUP + i;
        }
        return BTN_NONE;
    }
    if (g_screen == SCR_CONFIRM_BACKUP || g_screen == SCR_CONFIRM_RUN ||
        g_screen == SCR_CONFIRM_REBOOT || g_screen == SCR_CONFIRM_BOOT ||
        g_screen == SCR_CONFIRM_UNINSTALL) {
        if (x >= 40 && x < 380 && y >= 370 && y < 438)
            return BTN_CONFIRM_CANCEL;
        if (x >= 420 && x < 760 && y >= 370 && y < 438)
            return BTN_CONFIRM_START;
        return BTN_NONE;
    }
    if (g_screen == SCR_SYSTEM_INFO) {
        if (x >= 24 && x < 200 && y >= 392 && y < 444)
            return BTN_INFO_BACK;
        if (x >= 212 && x < 478 && y >= 392 && y < 444)
            return BTN_INFO_STATUS;
        if (x >= 490 && x < 776 && y >= 392 && y < 444)
            return BTN_INFO_IDENTITY;
        if (g_info_page == 0 && g_storage_sample.count > STORAGE_ROWS &&
            y >= 102 && y < 126) {
            if (x >= 708 && x < 738) return BTN_INFO_STORE_PREV;
            if (x >= 742 && x < 772) return BTN_INFO_STORE_NEXT;
        }
        return BTN_NONE;
    }
    if (g_screen == SCR_BOOT_MANAGER) {
        if (x >= 24 && x < 264 && y >= 222 && y < 280)
            return BTN_BOOT_TOGGLE;
        if (x >= 280 && x < 520 && y >= 222 && y < 280)
            return BTN_BOOT_BACKUP1;
        if (x >= 536 && x < 776 && y >= 222 && y < 280)
            return BTN_BOOT_BACKUP2;
        if (x >= 24 && x < 404 && y >= 296 && y < 354)
            return BTN_BOOT_RESTORE;
        if (x >= 420 && x < 776 && y >= 296 && y < 354)
            return BTN_BOOT_BACK;
        return BTN_NONE;
    }
    if (g_screen == SCR_BOOT_RESTORE_SELECT) {
        if (x >= 36 && x < 384 && y >= 228 && y < 302)
            return BTN_BOOT_BRESTORE1;
        if (x >= 416 && x < 764 && y >= 228 && y < 302)
            return BTN_BOOT_BRESTORE2;
        if (x >= 240 && x < 560 && y >= 380 && y < 440)
            return BTN_BOOT_RBACK;
        return BTN_NONE;
    }
    if (g_screen == SCR_MESSAGE) {
        if (x >= 240 && x < 560 && y >= 380 && y < 444)
            return BTN_MSG_OK;
        return BTN_NONE;
    }
    if (g_screen == SCR_BACKUP_RESULT) {
        if (x >= 40 && x < 380 && y >= 370 && y < 438)
            return BTN_RESULT_BACK;
        if (x >= 420 && x < 760 && y >= 370 && y < 438)
            return BTN_RESULT_SHUTDOWN;
        return BTN_NONE;
    }
    if (g_screen == SCR_MANAGE_INSTALL) {
        if (x >= 24 && x < 388 && y >= 248 && y < 312)
            return BTN_MANAGE_INSTALL;
        if (x >= 412 && x < 776 && y >= 248 && y < 312)
            return BTN_MANAGE_UNINSTALL;
        if (x >= 240 && x < 560 && y >= 356 && y < 416)
            return BTN_MANAGE_BACK;
        return BTN_NONE;
    }
    if (g_screen == SCR_MAINT_RESULT) {
        int offer_reboot = (!strcmp(g_maint_result_state, "DONE") &&
                            g_maint_op >= 5 && g_maint_op <= 7);
        if (offer_reboot) {
            if (x >= 24 && x < 384 && y >= 384 && y < 444)
                return BTN_MAINT_RESULT_OK;
            if (x >= 416 && x < 776 && y >= 384 && y < 444)
                return BTN_MAINT_RESULT_REBOOT;
            return BTN_NONE;
        }
        if (x >= 240 && x < 560 && y >= 380 && y < 444)
            return BTN_MAINT_RESULT_OK;
        return BTN_NONE;
    }
    return BTN_NONE;
}

static int handle_touch_msg(const unsigned char *buf, int *dirty)
{
    unsigned short cmd = *(const unsigned short *)(buf + 0x08);
    unsigned short len = *(const unsigned short *)(buf + 0x0a);
    const unsigned char *p = buf + 0x10;
    int state, x, y;

    if (cmd != MSG_TOUCH) return 0;
    if (len < 0x10) return 0;
    state = p[4];
    x = p[8] | (p[9] << 8);
    y = p[10] | (p[11] << 8);
    if (x < 0) x = 0;
    if (x >= SCR_W) x = SCR_W - 1;
    if (y < 0) y = 0;
    if (y >= SCR_H) y = SCR_H - 1;

    if (state == 2) { /* press */
        int hit = ui_hit(x, y);
        if (hit != g_pressed) {
            g_pressed = hit;
            *dirty = 1;
        }
    } else if (state == 4) { /* release */
        int hit = ui_hit(x, y);
        int was = g_pressed;
        g_pressed = BTN_NONE;
        *dirty = 1;
        if (was != BTN_NONE && hit == was) {
            activate_button(was);
        }
    }
    return 1;
}

/* ---- usage / main ---------------------------------------------------- */

static void usage(const char *prog)
{
    printf(
"entune-menu - stock-unit USB menu for the Entune 2.0 13.5CY head unit\n"
"\n"
"usage: %s [options]\n"
"\n"
"options\n"
"  --root <dir>       USB root containing backup.sh/openentuned (default:\n"
"                     directory of this binary, else /fs/U0)\n"
"  --pno <hex>        ACUA touch node (default 0x7f05)\n"
"  --zorder <n>       Screen overlay z-order (default 3000000)\n"
"  --restore          restore the saved native touch snapshot and exit\n"
"  -h, --help         this help\n", prog);
}

int main(int argc, char **argv)
{
    openentune_log_init(1);
    int i, rc, zorder = DEFAULT_ZORDER;
    int restore_only = 0;
    int dirty = 1;
    long last_render = 0;
    long last_status_poll = 0;
    unsigned char buf[RCV_SIZE];
    struct sigaction sa, st;

    setvbuf(stdout, NULL, _IOLBF, 0);

    g_root[0] = '\0';
    if (argc > 0 && argv[0] && argv[0][0] == '/') {
        const char *slash = strrchr(argv[0], '/');
        if (slash && slash != argv[0]) {
            size_t n = (size_t)(slash - argv[0]);
            if (n >= sizeof(g_root)) n = sizeof(g_root) - 1;
            memcpy(g_root, argv[0], n);
            g_root[n] = '\0';
        }
    }
    if (!g_root[0]) snprintf(g_root, sizeof(g_root), "/fs/U0");

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--root") && i + 1 < argc) {
            snprintf(g_root, sizeof(g_root), "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--pno") && i + 1 < argc) {
            g_pno = (unsigned short)strtoul(argv[++i], NULL, 0);
        } else if (!strcmp(argv[i], "--zorder") && i + 1 < argc) {
            zorder = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--restore")) {
            restore_only = 1;
        } else {
            printf("unknown option %s (try -h)\n", argv[i]);
            return 2;
        }
    }
    if (g_pno == 0) g_pno = DEFAULT_PNO;

    memset(&st, 0, sizeof(st));
    st.sa_handler = on_stop_signal;
    sigemptyset(&st.sa_mask);
    sigaction(SIGINT, &st, NULL);
    sigaction(SIGTERM, &st, NULL);
    sigaction(SIGHUP, &st, NULL);

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_fault_signal;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    say("root=%s pno=0x%04x zorder=%d", g_root, g_pno, zorder);
    if (acua_init((int)g_pno, restore_only) != 0) {
        say("ACUA initialization failed");
        acua_cleanup();
        return 1;
    }
    if (restore_only) {
        say("native touch listeners restored");
        return 0;
    }

    {
        char p[320];
        snprintf(p, sizeof(p), "%s/backup.sh", g_root);
        g_have_backup_script = access(p, R_OK) == 0;
        snprintf(p, sizeof(p), "%s/openentuned", g_root);
        g_have_openentuned = access(p, X_OK) == 0;
        snprintf(p, sizeof(p), "%s/touch_diag", g_root);
        g_have_touch_diag = access(p, X_OK) == 0;
        snprintf(p, sizeof(p), "%s/cp-app", g_root);
        g_have_cp_app = access(p, X_OK) == 0;
        snprintf(p, sizeof(p), "%s/aa-app", g_root);
        g_have_aa_app = access(p, X_OK) == 0;
        snprintf(p, sizeof(p), "%s/ssh/start_ssh.sh", g_root);
        g_have_start_ssh = access(p, R_OK) == 0 ||
                           access(p, X_OK) == 0;
    }
    say("usb: backup=%d openentuned=%d aa=%d cp=%d diag=%d ssh=%d",
        g_have_backup_script, g_have_openentuned, g_have_aa_app,
        g_have_cp_app, g_have_touch_diag, g_have_start_ssh);
    oe_read_system_info(&g_sysinfo);
    refresh_p6_payload();
    resolve_helper();
    say("p6 payload=%d bootslot helper=%s", g_have_p6_payload,
        g_helper[0] ? g_helper : "not found");
    say("system: %s %s main=%s j5=%s nav=%s",
        g_sysinfo.os_sys, g_sysinfo.os_release, g_sysinfo.main_fw,
        g_sysinfo.j5_fw, g_sysinfo.nav_fw);

    if (init_screen(zorder) != 0) {
        cleanup_all();
        return 1;
    }
    render_ui();
    last_render = now_ms();

    while (!g_stop) {
        long now = now_ms();

        if (ACUA_GUARD_BEGIN()) {
            g_stop = 1;
            break;
        }
        for (i = 0; i < 64; i++) {
            rc = acua_rcv(g_pno, RCV_SIZE, buf, 1);
            if (rc != 1) break;
            handle_touch_msg(buf, &dirty);
        }
        ACUA_GUARD_END();
        if (g_acua_fault) {
            say("libacua fault in receive loop");
            g_exit_code = 9;
            break;
        }

        now = now_ms();
        if (g_screen == SCR_SYSTEM_INFO && g_info_page == 0) {
            if (live_tick(now)) dirty = 1;
        }
        if (g_screen == SCR_MAINT_PROGRESS && g_maint_child > 0) {
            if (now - last_status_poll >= 200) {
                int oldpct = g_maint_pct;
                char oldmsg[160];
                snprintf(oldmsg, sizeof(oldmsg), "%s", g_maint_msg);
                poll_maint_progress();
                if (oldpct != g_maint_pct ||
                    strcmp(oldmsg, g_maint_msg) != 0)
                    dirty = 1;
                last_status_poll = now;
            }
            {
                int status;
                pid_t r = waitpid(g_maint_child, &status, WNOHANG);
                if (r == g_maint_child) {
                    finish_maint_child(status);
                    dirty = 1;
                    g_pressed = BTN_NONE;
                }
            }
        }
        if (g_screen == SCR_BACKUP && g_backup_child > 0) {
            if (now - last_status_poll >= 200) {
                int oldpct = g_backup_shown_pct;
                char oldmsg[128], oldtail[160];
                snprintf(oldmsg, sizeof(oldmsg), "%s", g_backup_msg);
                snprintf(oldtail, sizeof(oldtail), "%s", g_backup_log_tail);
                poll_backup_progress();
                if (oldpct != g_backup_shown_pct ||
                    strcmp(oldmsg, g_backup_msg) != 0 ||
                    strcmp(oldtail, g_backup_log_tail) != 0)
                    dirty = 1;
                last_status_poll = now;
            }
            {
                int status;
                pid_t r = waitpid(g_backup_child, &status, WNOHANG);
                if (r == g_backup_child) {
                    finish_backup_child(status);
                    dirty = 1;
                    g_pressed = BTN_NONE;
                }
            }
        }

        if (g_screen == SCR_BACKUP && g_backup_child > 0) {
            long elapsed = (now - g_backup_start_ms) / 1000L;
            static long last_elapsed = -1;
            if (elapsed != last_elapsed) {
                last_elapsed = elapsed;
                dirty = 1;
            }
        }

        if (dirty || now - last_render >= 1000) {
            render_ui();
            last_render = now;
            dirty = 0;
        }

        usleep(POLL_US);
    }

    cleanup_all();
    if (g_shutdown_requested) do_power_action("shutting down");
    if (g_reboot_requested) do_power_action("rebooting");
    say("exiting (launched=%d exit=%d)", g_launched, g_exit_code);
    return g_exit_code;
}
