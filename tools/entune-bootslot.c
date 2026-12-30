/*
 * entune-bootslot: inspect or change the Entune 2.0 /prog1 <-> /prog2
 * boot slot through the stock backup-data interface.
 *
 * The QSPI boot record is logical backup-data ID 100 ("SHRN" + selector).
 * The stock firmware accesses it through libacua.so's Backup_DataRd/Wt API:
 *
 *   offset 0x004  FROM_SYS_UPTBL_MNG          next boot side (0xaa=/prog1, 0x55=/prog2)
 *   offset 0x31c  FROM_SYS_ERR_RESET_CNT      boot/error counter; IPL toggles sides above 9
 *   offset 0x31d  FROM_SYS_ROLLBACK_FLAG      rollback flag set by the stock VUP path
 *   offset 0x344  FROM_SYS_VUP_INSTALL_STSFLG VUP install status (left unchanged)
 *
 * libacua.so has no DT_NEEDED entries and its PLT is not relocated when
 * dlopen()ed on QNX 6.5, so open it the same way OpenEntune's microphone/touch
 * code does and repair its GOT with the generated table.
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include "acua_gotfix.h"
#include "maintenance_log.h"
#include "slot_maintenance.h"
#include "openentune/Logging.h"

#define BOOT_DATA_ID 100u
#define BOOT_DATA_SIZE 0x400u
#define OFF_BOOT_SIDE 0x004u
#define OFF_ERR_RESET_CNT 0x31cu
#define OFF_ROLLBACK_FLAG 0x31du
#define OFF_INSTALL_STATUS 0x344u
#define AUTO_COUNTER_THRESHOLD 7u

#define SIDE_PROG1 0xaau
#define SIDE_PROG2 0x55u

/* DA01 target value; see docs/da01-notes.md. DA11 reference: 0x6a584u. */
#define OFF_SYS_GET_PNO 0x68608u

#define LOADJUDGE_PAGE 0x9fe1d000ull
#define LOADJUDGE_OFF 0xec4u
#define LOADJUDGE_LEN 0x2000u

/* The IPL scans this QSPI window for backup records. */
#define QSPI_SCAN_BASE 0x5c380000ull
#define QSPI_SCAN_LEN 0x80000u
#define QSPI_BLOCK_SIZE 0x10000u
#define QSPI_BLOCK_COUNT 8u

#define LIBACUA_PATH "/fs/sd0/libacua.so"
#define LIBCPP_PATH "/fs/sd0/libcpp.so.4"

typedef int (*fn_setup_mm21)(void);
typedef int (*fn_backup_data_rd)(unsigned id, unsigned offset, void *buf,
                                 unsigned size);
typedef int (*fn_backup_data_wt)(unsigned id, const void *buf, unsigned offset,
                                 unsigned size);
typedef int (*fn_sys_async_fwt)(void);

struct boot_ops {
    void *handle;
    fn_backup_data_rd rd;
    fn_backup_data_wt wt;
    fn_sys_async_fwt async_fwt;
};

static int dbg_enabled;
static unsigned g_libacua_base;

#define DBG(...)                                                               \
    do {                                                                       \
        if (dbg_enabled) {                                                     \
            fprintf(stderr, "entune-bootslot[dbg]: " __VA_ARGS__);            \
            fflush(stderr);                                                    \
        }                                                                      \
    } while (0)

static void on_fault(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = (ucontext_t *)ucv;
    unsigned *g = uc->uc_mcontext.cpu.gpr;
    fprintf(stderr,
            "entune-bootslot[dbg]: signal %d addr=%p pc=0x%08x lr=0x%08x "
            "sp=0x%08x",
            sig, si ? si->si_addr : (void *)0, g[15], g[14], g[13]);
    if (g_libacua_base)
        fprintf(stderr, " pc_libacua=+0x%06x lr_libacua=+0x%06x",
                g[15] - g_libacua_base, g[14] - g_libacua_base);
    fprintf(stderr, "\n");
    _exit(128 + sig);
}

static const char *side_name(unsigned char side)
{
    if (side == SIDE_PROG1)
        return "prog1";
    if (side == SIDE_PROG2)
        return "prog2";
    return "invalid";
}

static void usage(FILE *out, const char *argv0)
{
    fprintf(out,
            "usage: %s <command> [args]\n"
            "\n"
            "commands:\n"
            "  status          show current boot slot and persistent boot record\n"
            "  current         print currently booted slot (prog1|prog2)\n"
            "  next            print persistent next-boot slot (prog1|prog2)\n"
            "  prog1           set next boot to /prog1 (0xaa)\n"
            "  prog2           set next boot to /prog2 (0x55)\n"
            "  set <prog1|prog2>  set next boot explicitly\n"
            "  toggle          toggle persistent next-boot slot\n"
            "  op-toggle <usb-root> [status-file]\n"
            "                  logged toggle for the menus (requires USB drive)\n"
            "  backup <prog1|prog2> <usb-root> [status-file]\n"
            "                  back up one slot image to the USB backup folder\n"
            "  restore <backup-slot> <target-slot> <usb-root> [status-file]\n"
            "                  restore a slot backup to the passive slot\n"
            "  wait-commit     wait until the QSPI backup blocks are valid/stable\n"
            "  auto-maintain   reset boot counter when active==next and near cycle\n",
            argv0);
}

/* Open libcpp and libacua, repair libacua's GOT, and return the API calls. */
static int boot_ops_open(struct boot_ops *ops)
{
    void *cpp;
    void *acua;
    unsigned base;
    void *sym;
    fn_setup_mm21 setup_mm21;
    int rc;
    int saved_stdout = -1;
    int nullfd = -1;
    int patched;

    memset(ops, 0, sizeof(*ops));

    DBG("dlopen %s\n", LIBCPP_PATH);
    cpp = dlopen(LIBCPP_PATH, RTLD_NOW | RTLD_GLOBAL);
    if (!cpp) {
        fprintf(stderr, "entune-bootslot: dlopen %s failed: %s\n",
                LIBCPP_PATH, dlerror());
        return -1;
    }

    DBG("dlopen %s\n", LIBACUA_PATH);
    acua = dlopen(LIBACUA_PATH, RTLD_NOW | RTLD_GLOBAL);
    if (!acua) {
        fprintf(stderr, "entune-bootslot: dlopen %s failed: %s\n",
                LIBACUA_PATH, dlerror());
        return -1;
    }

    sym = dlsym(acua, "_sys_GetPno");
    if (!sym) {
        fprintf(stderr, "entune-bootslot: libacua missing _sys_GetPno\n");
        return -1;
    }
    base = (unsigned)(uintptr_t)sym - OFF_SYS_GET_PNO;
    g_libacua_base = base;
    DBG("libacua handle=%p _sys_GetPno=%p base=0x%08x\n", acua, sym, base);
    if (!base) {
        fprintf(stderr, "entune-bootslot: could not determine libacua base\n");
        return -1;
    }

    /* Keep acua_gotfix_apply()'s diagnostic off stdout for script callers. */
    if (!dbg_enabled) {
        fflush(stdout);
        saved_stdout = dup(STDOUT_FILENO);
        nullfd = open("/dev/null", O_WRONLY);
        if (saved_stdout >= 0 && nullfd >= 0)
            dup2(nullfd, STDOUT_FILENO);
    }

    DBG("repairing libacua GOT\n");
    patched = acua_gotfix_apply(acua, base);

    fflush(stdout);
    if (saved_stdout >= 0) {
        dup2(saved_stdout, STDOUT_FILENO);
        close(saved_stdout);
    }
    if (nullfd >= 0)
        close(nullfd);

    DBG("gotfix patched=%d\n", patched);
    if (patched < 0) {
        fprintf(stderr, "entune-bootslot: libacua GOT repair failed\n");
        return -1;
    }

    setup_mm21 = (fn_setup_mm21)dlsym(acua, "_sys_SetupMM21API");
    if (!setup_mm21) {
        fprintf(stderr,
                "entune-bootslot: libacua missing _sys_SetupMM21API\n");
        return -1;
    }
    DBG("calling _sys_SetupMM21API\n");
    rc = setup_mm21();
    DBG("_sys_SetupMM21API returned %d\n", rc);
    if (rc != 0) {
        fprintf(stderr,
                "entune-bootslot: _sys_SetupMM21API() failed: %d\n", rc);
        return -1;
    }

    ops->rd = (fn_backup_data_rd)dlsym(acua, "Backup_DataRd");
    ops->wt = (fn_backup_data_wt)dlsym(acua, "Backup_DataWt");
    ops->async_fwt = (fn_sys_async_fwt)dlsym(acua, "_sys_AsyncFWt");
    DBG("Backup_DataRd=%p Backup_DataWt=%p _sys_AsyncFWt=%p\n", ops->rd,
        ops->wt, ops->async_fwt);
    if (!ops->rd || !ops->wt) {
        fprintf(stderr,
                "entune-bootslot: libacua missing Backup_DataRd/Wt\n");
        return -1;
    }
    if (!ops->async_fwt)
        fprintf(stderr,
                "entune-bootslot: warning: libacua missing _sys_AsyncFWt\n");

    ops->handle = acua;
    return 0;
}

static int read_boot_record(const struct boot_ops *ops, unsigned char *buf)
{
    int rc;

    memset(buf, 0, BOOT_DATA_SIZE);
    DBG("calling Backup_DataRd(id=%u, off=0, size=0x%x)\n", BOOT_DATA_ID,
        BOOT_DATA_SIZE);
    rc = ops->rd(BOOT_DATA_ID, 0, buf, BOOT_DATA_SIZE);
    DBG("Backup_DataRd returned %d\n", rc);
    if (rc != 0) {
        fprintf(stderr,
                "entune-bootslot: Backup_DataRd(id=%u) failed: %d\n",
                BOOT_DATA_ID, rc);
        return -1;
    }
    if (memcmp(buf, "SHRN", 4) != 0) {
        fprintf(stderr,
                "entune-bootslot: unexpected SHRN signature: "
                "%02x %02x %02x %02x\n",
                buf[0], buf[1], buf[2], buf[3]);
        return -1;
    }
    return 0;
}

/* Read the loadjudge byte left by the bootloader for the current boot. */
static int read_current_side(unsigned char *out)
{
    void *p;
    volatile unsigned char *b;

    p = mmap_device_memory(0, LOADJUDGE_LEN,
                           PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
                           LOADJUDGE_PAGE);
    if (p == MAP_FAILED || p == (void *)-1) {
        fprintf(stderr,
                "entune-bootslot: mmap_device_memory(0x%llx) failed: %s\n",
                (unsigned long long)LOADJUDGE_PAGE, strerror(errno));
        return -1;
    }
    b = (volatile unsigned char *)p;
    *out = b[LOADJUDGE_OFF];
    munmap(p, LOADJUDGE_LEN);
    return 0;
}

/* Check the eight 64 KiB QSPI backup blocks and hash their contents. */
static int qspi_scan_state(const unsigned char *map, uint64_t *hash_out)
{
    uint64_t h = 1469598103934665603ull;
    size_t i;
    unsigned b;
    int valid = 1;

    for (b = 0; b < QSPI_BLOCK_COUNT; b++) {
        const unsigned char *blk = map + (size_t)b * QSPI_BLOCK_SIZE;
        unsigned j;
        for (j = 0; j < 12; j++) {
            if (blk[j] != 0xeEu)
                valid = 0;
            if (blk[QSPI_BLOCK_SIZE - 16u + j] != 0xeEu)
                valid = 0;
        }
    }
    for (i = 0; i < QSPI_SCAN_LEN; i++) {
        h ^= map[i];
        h *= 1099511628211ull;
    }
    *hash_out = h;
    return valid;
}

/*
 * Backup_DataWt()/AsyncFWt() hands the update to peripheral.exe, which
 * compacts/erases the QSPI backup blocks asynchronously.  Do not return
 * until the physical flash is valid again and its content has changed.
 */
static int wait_for_qspi_commit(const unsigned char *map, uint64_t before)
{
    uint64_t hash = 0, last = 0;
    int valid = 0;
    int stable = 0;
    int changed = 0;
    int i;

    for (i = 0; i < 600; i++) {
        valid = qspi_scan_state(map, &hash);
        if (valid && hash != before) {
            changed = 1;
            if (stable > 0 && hash == last)
                stable++;
            else
                stable = 1;
            last = hash;
            if (stable >= 3)
                return 0;
        } else {
            stable = 0;
        }
        usleep(100000);
    }
    fprintf(stderr,
            "entune-bootslot: timed out waiting for QSPI commit "
            "(valid=%d changed=%d)\n",
            valid, changed);
    return -1;
}

static int write_boot_record(const struct boot_ops *ops, unsigned char *buf)
{
    void *qspi_map = NULL;
    const unsigned char *qspi;
    uint64_t before_hash = 0;
    int rc;
    unsigned char verify[BOOT_DATA_SIZE];

    qspi = (const unsigned char *)mmap_device_memory(
        0, QSPI_SCAN_LEN, PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
        QSPI_SCAN_BASE);
    if (qspi == MAP_FAILED || qspi == (void *)-1) {
        fprintf(stderr,
                "entune-bootslot: warning: cannot map QSPI for commit check; "
                "using a fixed delay\n");
        qspi = NULL;
    } else {
        qspi_map = (void *)qspi;
        qspi_scan_state(qspi, &before_hash);
        DBG("QSPI before write: hash=0x%016llx\n",
            (unsigned long long)before_hash);
    }

    rc = ops->wt(BOOT_DATA_ID, buf, 0, BOOT_DATA_SIZE);
    if (rc != 0) {
        fprintf(stderr,
                "entune-bootslot: Backup_DataWt(id=%u) failed: %d\n",
                BOOT_DATA_ID, rc);
        if (qspi_map)
            munmap(qspi_map, QSPI_SCAN_LEN);
        return -1;
    }

    if (ops->async_fwt) {
        rc = ops->async_fwt();
        if (rc != 0) {
            fprintf(stderr,
                    "entune-bootslot: _sys_AsyncFWt() failed: %d\n", rc);
            if (qspi_map)
                munmap(qspi_map, QSPI_SCAN_LEN);
            return -1;
        }
    }

    if (qspi_map) {
        rc = wait_for_qspi_commit(qspi, before_hash);
        munmap(qspi_map, QSPI_SCAN_LEN);
        if (rc != 0)
            return -1;
    } else {
        /* Conservative fallback for the asynchronous flash rewrite. */
        usleep(3000000);
    }

    rc = read_boot_record(ops, verify);
    if (rc != 0)
        return -1;
    if (verify[OFF_BOOT_SIDE] != buf[OFF_BOOT_SIDE] ||
        verify[OFF_ERR_RESET_CNT] != buf[OFF_ERR_RESET_CNT] ||
        verify[OFF_ROLLBACK_FLAG] != buf[OFF_ROLLBACK_FLAG]) {
        fprintf(stderr,
                "entune-bootslot: read-back mismatch "
                "(side=0x%02x/0x%02x counter=%u/%u rollback=%u/%u)\n",
                verify[OFF_BOOT_SIDE], buf[OFF_BOOT_SIDE],
                verify[OFF_ERR_RESET_CNT], buf[OFF_ERR_RESET_CNT],
                verify[OFF_ROLLBACK_FLAG], buf[OFF_ROLLBACK_FLAG]);
        return -1;
    }
    return 0;
}

static int cmd_status(const struct boot_ops *ops)
{
    unsigned char buf[BOOT_DATA_SIZE];
    unsigned char current = 0;
    int have_current;

    if (read_boot_record(ops, buf) != 0)
        return 1;
    have_current = (read_current_side(&current) == 0);

    printf("current=%s", have_current ? side_name(current) : "unknown");
    if (have_current)
        printf(" (0x%02x)", current);
    printf("\n");
    printf("next=%s (0x%02x)\n", side_name(buf[OFF_BOOT_SIDE]),
           buf[OFF_BOOT_SIDE]);
    printf("counter=%u\n", buf[OFF_ERR_RESET_CNT]);
    printf("rollback=%u\n", buf[OFF_ROLLBACK_FLAG]);
    printf("install_status=%u\n", buf[OFF_INSTALL_STATUS]);
    if (have_current)
        printf("pending_switch=%s\n",
               (current == buf[OFF_BOOT_SIDE]) ? "no" : "yes");
    return 0;
}

static int cmd_next(const struct boot_ops *ops)
{
    unsigned char buf[BOOT_DATA_SIZE];

    if (read_boot_record(ops, buf) != 0)
        return 1;
    if (buf[OFF_BOOT_SIDE] != SIDE_PROG1 &&
        buf[OFF_BOOT_SIDE] != SIDE_PROG2) {
        fprintf(stderr, "entune-bootslot: invalid boot side 0x%02x\n",
                buf[OFF_BOOT_SIDE]);
        return 1;
    }
    printf("%s\n", side_name(buf[OFF_BOOT_SIDE]));
    return 0;
}

static int cmd_set(const struct boot_ops *ops, unsigned char target)
{
    unsigned char buf[BOOT_DATA_SIZE];

    if (read_boot_record(ops, buf) != 0)
        return 1;
    if (buf[OFF_BOOT_SIDE] != SIDE_PROG1 &&
        buf[OFF_BOOT_SIDE] != SIDE_PROG2) {
        fprintf(stderr,
                "entune-bootslot: refusing to overwrite invalid boot side "
                "0x%02x\n",
                buf[OFF_BOOT_SIDE]);
        return 1;
    }

    /* Idempotent re-run: the record is already queued for this side. */
    if (buf[OFF_BOOT_SIDE] == target && buf[OFF_ERR_RESET_CNT] == 0 &&
        buf[OFF_ROLLBACK_FLAG] == 1) {
        printf("next=%s\n", side_name(target));
        return 0;
    }

    /* Match VUP's slot-change record and start a fresh fallback window. */
    buf[OFF_BOOT_SIDE] = target;
    buf[OFF_ERR_RESET_CNT] = 0;
    buf[OFF_ROLLBACK_FLAG] = 1;

    if (write_boot_record(ops, buf) != 0)
        return 1;
    printf("next=%s\n", side_name(target));
    return 0;
}

static int cmd_toggle(const struct boot_ops *ops)
{
    unsigned char buf[BOOT_DATA_SIZE];

    if (read_boot_record(ops, buf) != 0)
        return 1;
    if (buf[OFF_BOOT_SIDE] == SIDE_PROG1)
        return cmd_set(ops, SIDE_PROG2);
    if (buf[OFF_BOOT_SIDE] == SIDE_PROG2)
        return cmd_set(ops, SIDE_PROG1);
    fprintf(stderr, "entune-bootslot: invalid boot side 0x%02x\n",
            buf[OFF_BOOT_SIDE]);
    return 1;
}

/* Read active/next/counter for operation logs.  Missing pieces are returned
 * as "unknown" so backup/restore can still run without libacua. */
static void read_log_state(const struct boot_ops *ops, int have_ops,
                           char *active, size_t activesz,
                           char *next, size_t nextsz,
                           unsigned *counter, int *have_counter)
{
    unsigned char buf[BOOT_DATA_SIZE];
    unsigned char current = 0;

    snprintf(active, activesz, "unknown");
    snprintf(next, nextsz, "unknown");
    *counter = 0;
    *have_counter = 0;
    if (read_current_side(&current) == 0) {
        if (current == SIDE_PROG1 || current == SIDE_PROG2)
            snprintf(active, activesz, "%s", side_name(current));
    }
    if (have_ops && read_boot_record(ops, buf) == 0) {
        if (buf[OFF_BOOT_SIDE] == SIDE_PROG1 ||
            buf[OFF_BOOT_SIDE] == SIDE_PROG2)
            snprintf(next, nextsz, "%s", side_name(buf[OFF_BOOT_SIDE]));
        *counter = buf[OFF_ERR_RESET_CNT];
        *have_counter = 1;
    }
}

static int cmd_op_toggle(const struct boot_ops *ops, const char *usb_root,
                         const char *status_path)
{
    unsigned char buf[BOOT_DATA_SIZE];
    unsigned char current = 0;
    char folder[256], active[16], next[16], target[8], logline[600];
    unsigned counter;

    if (oe_backup_folder_ready(usb_root, folder, sizeof(folder)) != 0) {
        oe_op_status_write(status_path, "FAIL", 0, "USB DRIVE REQUIRED",
                           "INSERT A WRITABLE USB DRIVE");
        return 1;
    }
    if (read_boot_record(ops, buf) != 0) {
        oe_op_status_write(status_path, "FAIL", 0, "BOOT RECORD READ FAILED",
                           "");
        return 1;
    }
    if (buf[OFF_BOOT_SIDE] != SIDE_PROG1 &&
        buf[OFF_BOOT_SIDE] != SIDE_PROG2) {
        oe_op_status_write(status_path, "FAIL", 0, "INVALID NEXT BOOT SLOT",
                           "");
        return 1;
    }
    snprintf(next, sizeof(next), "%s", side_name(buf[OFF_BOOT_SIDE]));
    snprintf(target, sizeof(target), "%s", strcmp(next, "prog1") == 0
                                                     ? "prog2" : "prog1");
    if (read_current_side(&current) == 0 &&
        (current == SIDE_PROG1 || current == SIDE_PROG2)) {
        snprintf(active, sizeof(active), "%s", side_name(current));
    } else {
        snprintf(active, sizeof(active), "unknown");
    }
    counter = buf[OFF_ERR_RESET_CNT];
    snprintf(logline, sizeof(logline),
             "MAINT BEGIN op=toggle active=%s next=%s counter=%u target=%s cmd=entune-bootslot op-toggle %s",
             active, next, counter, target, usb_root);
    if (oe_log_operation(usb_root, "%s", logline) != 0) {
        oe_op_status_write(status_path, "FAIL", 0, "USB LOG WRITE FAILED",
                           folder);
        return 1;
    }
    buf[OFF_BOOT_SIDE] = strcmp(target, "prog1") == 0 ? SIDE_PROG1 : SIDE_PROG2;
    buf[OFF_ERR_RESET_CNT] = 0;
    buf[OFF_ROLLBACK_FLAG] = 1;
    if (write_boot_record(ops, buf) != 0) {
        snprintf(logline, sizeof(logline),
                 "MAINT RESULT op=toggle status=FAIL active=%s next=%s counter=%u target=%s error=QSPI WRITE FAILED",
                 active, next, counter, target);
        oe_log_operation(usb_root, "%s", logline);
        oe_op_status_write(status_path, "FAIL", 50, "BOOT RECORD WRITE FAILED",
                           target);
        return 1;
    }
    snprintf(logline, sizeof(logline),
             "MAINT RESULT op=toggle status=OK active=%s next=%s counter=0 target=%s",
             active, target, target);
    oe_log_operation(usb_root, "%s", logline);
    oe_op_status_write(status_path, "DONE", 100, "NEXT BOOT SLOT UPDATED",
                       target);
    return 0;
}

static int wait_for_qspi_stable(int attempts)
{
    void *qspi_map;
    const unsigned char *qspi;
    uint64_t hash = 0, last = 0;
    int valid = 0, stable = 0;
    int i;

    qspi_map = mmap_device_memory(0, QSPI_SCAN_LEN,
                                  PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
                                  QSPI_SCAN_BASE);
    if (qspi_map == MAP_FAILED || qspi_map == (void *)-1) {
        fprintf(stderr, "entune-bootslot: cannot map QSPI for commit check: %s\n",
                strerror(errno));
        return -1;
    }
    qspi = (const unsigned char *)qspi_map;
    for (i = 0; i < attempts; i++) {
        valid = qspi_scan_state(qspi, &hash);
        if (valid) {
            if (stable > 0 && hash == last)
                stable++;
            else
                stable = 1;
            last = hash;
            if (stable >= 3) {
                munmap(qspi_map, QSPI_SCAN_LEN);
                return 0;
            }
        } else {
            stable = 0;
        }
        usleep(100000);
    }
    munmap(qspi_map, QSPI_SCAN_LEN);
    fprintf(stderr,
            "entune-bootslot: QSPI commit not confirmed (valid=%d)\n", valid);
    return -1;
}

static int cmd_wait_commit(void)
{
    if (wait_for_qspi_stable(300) != 0) return 1;
    printf("commit=ok\n");
    return 0;
}

static int cmd_auto_maintain(const struct boot_ops *ops)
{
    unsigned char buf[BOOT_DATA_SIZE];
    unsigned char verify[BOOT_DATA_SIZE];
    unsigned char current = 0;
    unsigned previous_counter;

    if (read_boot_record(ops, buf) != 0) {
        printf("result=fail reason=read-record\n");
        return 1;
    }
    if (read_current_side(&current) != 0 ||
        (current != SIDE_PROG1 && current != SIDE_PROG2)) {
        printf("result=fail reason=read-current\n");
        return 1;
    }
    if (buf[OFF_BOOT_SIDE] != current) {
        printf("result=skip reason=next-differs active=%s next=%s\n",
               side_name(current), side_name(buf[OFF_BOOT_SIDE]));
        return 0;
    }
    if (buf[OFF_INSTALL_STATUS] != 0) {
        printf("result=skip reason=install-status=%u active=%s\n",
               buf[OFF_INSTALL_STATUS], side_name(current));
        return 0;
    }
    previous_counter = buf[OFF_ERR_RESET_CNT];
    if (previous_counter < AUTO_COUNTER_THRESHOLD) {
        printf("result=skip reason=counter-low counter=%u active=%s\n",
               previous_counter, side_name(current));
        return 0;
    }
    buf[OFF_ERR_RESET_CNT] = 0;
    buf[OFF_ROLLBACK_FLAG] = 1;
    if (write_boot_record(ops, buf) == 0) {
        printf("result=ok active=%s previous_counter=%u counter=0\n",
               side_name(current), previous_counter);
        return 0;
    }
    /* The logical record may already be updated even if the commit wait
     * returned an error; confirm before reporting failure. */
    if (read_boot_record(ops, verify) == 0 &&
        verify[OFF_BOOT_SIDE] == current &&
        verify[OFF_ERR_RESET_CNT] == 0 &&
        verify[OFF_ROLLBACK_FLAG] == 1 &&
        wait_for_qspi_stable(300) == 0) {
        printf("result=ok active=%s previous_counter=%u counter=0 "
               "note=confirmed-after-write-error\n",
               side_name(current), previous_counter);
        return 0;
    }
    printf("result=fail reason=commit active=%s previous_counter=%u\n",
           side_name(current), previous_counter);
    return 1;
}

int main(int argc, char **argv)
{
    openentune_log_init(0);
    struct boot_ops ops;
    const char *cmd;

    dbg_enabled = getenv("ENTUNE_BOOTSLOT_DEBUG") != NULL || openentune_verbose();
    if (dbg_enabled) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = on_fault;
        sa.sa_flags = SA_SIGINFO;
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
    }

    if (argc < 2 || strcmp(argv[1], "-h") == 0 ||
        strcmp(argv[1], "--help") == 0) {
        usage(argc < 2 ? stderr : stdout, argv[0]);
        return argc < 2 ? 2 : 0;
    }
    cmd = argv[1];

    if (strcmp(cmd, "op-toggle") == 0) {
        const char *status_path;
        if (argc != 3 && argc != 4) {
            fprintf(stderr,
                    "entune-bootslot: op-toggle requires <usb-root> [status-file]\n");
            return 2;
        }
        status_path = argc == 4 ? argv[3] : NULL;
        if (boot_ops_open(&ops) != 0) {
            oe_op_status_write(status_path, "FAIL", 0,
                               "BOOT RECORD OPEN FAILED", "");
            return 1;
        }
        return cmd_op_toggle(&ops, argv[2], status_path);
    }

    if (strcmp(cmd, "backup") == 0) {
        const char *slot, *usb_root, *status_path;
        char active[16], next[16];
        unsigned counter = 0;
        int have_counter = 0, have_ops;
        if (argc != 4 && argc != 5) {
            fprintf(stderr,
                    "entune-bootslot: backup requires <prog1|prog2> <usb-root> [status-file]\n");
            return 2;
        }
        slot = argv[2];
        usb_root = argv[3];
        status_path = argc == 5 ? argv[4] : NULL;
        if (strcmp(slot, "prog1") != 0 && strcmp(slot, "prog2") != 0) {
            fprintf(stderr, "entune-bootslot: backup slot must be prog1 or prog2\n");
            return 2;
        }
        have_ops = (boot_ops_open(&ops) == 0);
        read_log_state(&ops, have_ops, active, sizeof(active), next,
                       sizeof(next), &counter, &have_counter);
        return oe_slot_backup_run(slot, usb_root, status_path, active, next,
                                  counter, have_counter);
    }

    if (strcmp(cmd, "restore") == 0) {
        const char *backup_slot, *target_slot, *usb_root, *status_path;
        char active[16], next[16];
        unsigned counter = 0;
        int have_counter = 0, have_ops;
        if (argc != 5 && argc != 6) {
            fprintf(stderr,
                    "entune-bootslot: restore requires <backup-slot> <target-slot> <usb-root> [status-file]\n");
            return 2;
        }
        backup_slot = argv[2];
        target_slot = argv[3];
        usb_root = argv[4];
        status_path = argc == 6 ? argv[5] : NULL;
        if ((strcmp(backup_slot, "prog1") != 0 &&
             strcmp(backup_slot, "prog2") != 0) ||
            (strcmp(target_slot, "prog1") != 0 &&
             strcmp(target_slot, "prog2") != 0)) {
            fprintf(stderr,
                    "entune-bootslot: restore slots must be prog1 or prog2\n");
            return 2;
        }
        have_ops = (boot_ops_open(&ops) == 0);
        read_log_state(&ops, have_ops, active, sizeof(active), next,
                       sizeof(next), &counter, &have_counter);
        return oe_slot_restore_run(backup_slot, target_slot, usb_root,
                                   status_path, active, next, counter,
                                   have_counter);
    }

    if (strcmp(cmd, "prog1") == 0 || strcmp(cmd, "prog2") == 0) {
        /* handled after bootstrap; still validate argument count */
    } else if (strcmp(cmd, "status") != 0 &&
               strcmp(cmd, "current") != 0 &&
               strcmp(cmd, "next") != 0 &&
               strcmp(cmd, "toggle") != 0 &&
               strcmp(cmd, "wait-commit") != 0 &&
               strcmp(cmd, "auto-maintain") != 0 &&
               strcmp(cmd, "set") != 0) {
        fprintf(stderr, "entune-bootslot: unknown command '%s'\n", cmd);
        usage(stderr, argv[0]);
        return 2;
    }

    if (strcmp(cmd, "set") == 0) {
        const char *arg = argv[2];
        if (argc != 3 || (strcmp(arg, "prog1") != 0 &&
                          strcmp(arg, "prog2") != 0)) {
            fprintf(stderr,
                    "entune-bootslot: 'set' requires prog1 or prog2\n");
            return 2;
        }
    } else if (argc != 2) {
        fprintf(stderr, "entune-bootslot: unexpected extra arguments\n");
        return 2;
    }

    /* Reading the loadjudge byte needs no libacua bootstrap. */
    if (strcmp(cmd, "current") == 0) {
        unsigned char current = 0;
        if (read_current_side(&current) != 0)
            return 1;
        if (current != SIDE_PROG1 && current != SIDE_PROG2) {
            fprintf(stderr,
                    "entune-bootslot: invalid current loadjudge 0x%02x\n",
                    current);
            return 1;
        }
        printf("%s\n", side_name(current));
        return 0;
    }

    if (strcmp(cmd, "wait-commit") == 0)
        return cmd_wait_commit();

    if (boot_ops_open(&ops) != 0)
        return 1;

    if (strcmp(cmd, "auto-maintain") == 0)
        return cmd_auto_maintain(&ops);
    if (strcmp(cmd, "status") == 0)
        return cmd_status(&ops);
    if (strcmp(cmd, "next") == 0)
        return cmd_next(&ops);
    if (strcmp(cmd, "prog1") == 0)
        return cmd_set(&ops, SIDE_PROG1);
    if (strcmp(cmd, "prog2") == 0)
        return cmd_set(&ops, SIDE_PROG2);
    if (strcmp(cmd, "set") == 0)
        return cmd_set(&ops, strcmp(argv[2], "prog1") == 0 ? SIDE_PROG1
                                                            : SIDE_PROG2);
    return cmd_toggle(&ops);
}
