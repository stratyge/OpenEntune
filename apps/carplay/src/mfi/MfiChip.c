/* cp-app: MFi authentication chip driver for 13TDANNA-DA01 (DM814x).
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * DA01 wires the chip to SPI (/dev/spi0), not to I2C as DA11 does.  Pins,
 * sequence, delays and framing follow the stock CPdrv_* driver in DA01
 * 01014E; see docs/da01-notes.md.
 *   GPIO3.19  power            GPIO3.18, GPIO0.7  reset / mode lines
 *   GPIO2.21  chip ready (input, high = ready)
 * A transfer is [register | 0x80 for write][length][data], sent as a 2-byte
 * header and then the body, each after waiting for ready.  The register map
 * is the same as on I2C.  /dev/i2c2 is the touch controller's bus on DA01
 * and is never opened here.
 */
#include "mfi/MfiChip.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/iomsg.h>
#include <sys/mman.h>
#include <sys/neutrino.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "core/Compat.h"
#include "crypto/Crypto.h"

static const char *kSpiPath = "/dev/spi0";

/* spi-master messages, as sent by the stock spi_*() client functions. */
static const uint32_t kDcmdSpiGetDevInfo = 0x401c0513u;
static const uint32_t kDcmdSpiSetCfg = 0x80080511u;
static const uint16_t kSpiMgrId = 0xf001u;
static const uint16_t kSpiMsgWrite = 2;
static const uint16_t kSpiMsgExchange = 3;
static const uint32_t kSpiDevDefault = 0xffffu;
static const uint32_t kSpiMode = 0xb08u;

/* First the stock settings, then fallbacks (125 kHz is the bus default).
 * Flag 0x40000000 locks the device to this descriptor until close; while
 * another client holds the lock, spi-master answers EPERM. */
static const struct SpiVariant {
    uint32_t flag;
    uint32_t clock;
} kVariants[] = {
    {0x40000000u, 75000u},
    {0u, 75000u},
    {0x40000000u, 125000u},
    {0u, 125000u},
};
enum { kVariantCount = sizeof(kVariants) / sizeof(kVariants[0]) };

static const uint8_t kRegDeviceVersion = 0x00;
static const uint8_t kRegDeviceId = 0x04;
static const uint8_t kRegErrorCode = 0x05;
static const uint8_t kRegAuthCtrl = 0x10;
static const uint8_t kRegSigLen = 0x11;
static const uint8_t kRegSigData = 0x12;
static const uint8_t kRegChallengeLen = 0x20;
static const uint8_t kRegChallengeData = 0x21;
static const uint8_t kRegCertLen = 0x30;
static const uint8_t kRegCertData = 0x31;

static const uint32_t kGpioBase[] = {0x48032000u, 0x481ac000u, 0x481ae000u};
enum { BANK0, BANK2, BANK3, BANKS };
static const uint32_t kGpioOe = 0x134u; /* 1 = input */
static const uint32_t kGpioDataIn = 0x138u;
static const uint32_t kGpioDataOut = 0x13cu;
static const uint32_t kGpioClear = 0x190u;
static const uint32_t kGpioSet = 0x194u;
static const uint32_t kPinPower = 1u << 19;  /* GPIO3 */
static const uint32_t kPinLineA = 1u << 18;  /* GPIO3 */
static const uint32_t kPinLineB = 1u << 7;   /* GPIO0 */
static const uint32_t kPinReady = 1u << 21;  /* GPIO2 */

/* Signing takes about 260 ms.  The chip sometimes falls silent instead and
 * needs a reset; the iPhone closes the connection after about 10 s, so find out
 * early enough to sign again. */
enum { kReadyTimeoutMs = 1000, kSignTimeoutMs = 1500, kSignBudgetMs = 5000, kMaxBody = 128 };

struct SpiInfo {
    uint32_t device;
    char name[16];
    uint32_t mode;
    uint32_t clock;
};

struct SpiMsg {
    uint16_t type;
    uint16_t combine_len;
    uint16_t mgrid;
    uint16_t subtype;
    uint32_t device;
    uint32_t len;
};

typedef char spi_info_size[sizeof(struct SpiInfo) == 28 ? 1 : -1];
typedef char spi_msg_size[sizeof(struct SpiMsg) == 16 ? 1 : -1];

static pthread_mutex_t g_m = PTHREAD_MUTEX_INITIALIZER;
static int g_fd = -1;
static uint32_t g_device;
static uint32_t g_flag;
static int g_trace; /* transfers still to be logged */
static volatile uint8_t *g_gpio[BANKS];
static int g_was_on;
static int g_failed;
static unsigned char g_cert[1280];
static unsigned g_certn;
static unsigned char g_version[8];
static int g_nocheck;
static int g_last_fit = -1;

static void sleep_ms_local(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000);
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static uint16_t be16(const unsigned char *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t gpio_get(int bank, uint32_t reg) {
    return *(volatile uint32_t *)(g_gpio[bank] + reg);
}

static void gpio_put(int bank, uint32_t pin, int high) {
    *(volatile uint32_t *)(g_gpio[bank] + (high ? kGpioSet : kGpioClear)) = pin;
    __sync_synchronize();
}

static void gpio_unmap_locked(void) {
    int i;
    for (i = 0; i < BANKS; ++i) {
        if (g_gpio[i]) munmap_device_memory((void *)g_gpio[i], 4096);
        g_gpio[i] = 0;
    }
}

static int gpio_map_locked(void) {
    int i;
    if (g_gpio[BANK3]) return 0;
    for (i = 0; i < BANKS; ++i) {
        void *p = mmap_device_memory(0, 4096,
                                     PROT_READ | PROT_WRITE | PROT_NOCACHE, 0,
                                     kGpioBase[i]);
        if (p == MAP_FAILED) {
            say("mfi: mmap GPIO 0x%08x failed: %s", (unsigned)kGpioBase[i],
                strerror(errno));
            gpio_unmap_locked();
            return -1;
        }
        g_gpio[i] = (volatile uint8_t *)p;
    }
    /* Stock firmware sets the directions at boot.  Anything else means this
     * is not the wiring we know: leave every pin alone. */
    if ((gpio_get(BANK3, kGpioOe) & (kPinPower | kPinLineA)) ||
        (gpio_get(BANK0, kGpioOe) & kPinLineB) ||
        !(gpio_get(BANK2, kGpioOe) & kPinReady)) {
        say("mfi: unexpected pin directions (OE0 %08x OE2 %08x OE3 %08x): "
            "not touching the chip",
            (unsigned)gpio_get(BANK0, kGpioOe),
            (unsigned)gpio_get(BANK2, kGpioOe),
            (unsigned)gpio_get(BANK3, kGpioOe));
        gpio_unmap_locked();
        return -1;
    }
    g_was_on = (gpio_get(BANK3, kGpioDataOut) & kPinPower) != 0;
    sayv("mfi: chip was %s, ready pin %s", g_was_on ? "on" : "off",
         (gpio_get(BANK2, kGpioDataIn) & kPinReady) ? "high" : "low");
    return 0;
}

static void chip_off_locked(void) {
    gpio_put(BANK3, kPinLineA, 0);
    gpio_put(BANK0, kPinLineB, 0);
    sleep_ms_local(1);
    gpio_put(BANK3, kPinPower, 0);
}

static void chip_on_locked(void) {
    gpio_put(BANK3, kPinPower, 1);
    sleep_ms_local(50);
    gpio_put(BANK3, kPinLineA, 1);
    sleep_ms_local(30);
    gpio_put(BANK0, kPinLineB, 1);
    gpio_put(BANK0, kPinLineB, 0);
}

static void chip_reset_locked(void) {
    chip_off_locked();
    sleep_ms_local(50);
    chip_on_locked();
}

/* Stock iPod support shares the chip, so hand it back as it was found. */
static void chip_release_locked(void) {
    if (!g_gpio[BANK3]) return;
    if (!g_was_on) chip_off_locked();
    gpio_unmap_locked();
}

static int wait_ready_locked(void) {
    const long long t0 = ms_now();
    if (!g_gpio[BANK2]) return -1;
    do {
        sleep_ms_local(1);
        if (gpio_get(BANK2, kGpioDataIn) & kPinReady) return 0;
    } while (ms_now() - t0 < kReadyTimeoutMs);
    return -1;
}

static int spi_devctl(uint32_t dcmd, uint32_t nbytes, uint32_t *device,
                      void *in, size_t inn, void *out, size_t outn) {
    io_devctl_t msg;
    iov_t siov[3], riov[2];
    memset(&msg, 0, sizeof(msg));
    msg.i.type = _IO_DEVCTL;
    msg.i.combine_len = (uint16_t)(sizeof(msg.i) + (in ? 4 + inn : 0));
    msg.i.dcmd = (int32_t)dcmd;
    msg.i.nbytes = (int32_t)nbytes;
    SETIOV(&siov[0], &msg.i, sizeof(msg.i));
    SETIOV(&siov[1], device, 4);
    SETIOV(&siov[2], in, inn);
    SETIOV(&riov[0], &msg.o, sizeof(msg.o));
    SETIOV(&riov[1], out, outn);
    return MsgSendv(g_fd, siov, in ? 3 : 2, riov, out ? 2 : 0) == -1 ? -1 : 0;
}

static int spi_setup_locked(const struct SpiVariant *v) {
    uint32_t cfg[2];
    uint32_t device = g_device;
    cfg[0] = kSpiMode;
    cfg[1] = v->clock;
    g_flag = v->flag;
    if (spi_devctl(kDcmdSpiSetCfg, 0xc, &device, cfg, sizeof(cfg), 0, 0)) {
        say("mfi: SPI setup failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static int spi_open_locked(void) {
    struct SpiInfo info;
    uint32_t device = kSpiDevDefault;
    memset(&info, 0, sizeof(info));
    g_fd = open(kSpiPath, O_RDWR);
    if (g_fd < 0) {
        say("mfi: open %s failed: %s", kSpiPath, strerror(errno));
        return -1;
    }
    if (spi_devctl(kDcmdSpiGetDevInfo, 0x2c, &device, 0, 0, &info,
                   sizeof(info))) {
        say("mfi: SPI device info failed: %s", strerror(errno));
        goto fail;
    }
    g_device = info.device;
    sayv("mfi: %s device 0x%x \"%.16s\", was mode 0x%x at %u Hz", kSpiPath,
         (unsigned)info.device, info.name, (unsigned)info.mode,
         (unsigned)info.clock);
    return 0;
fail:
    close(g_fd);
    g_fd = -1;
    return -1;
}

static long spi_send(const unsigned char *tx, unsigned char *rx, size_t len) {
    struct SpiMsg m;
    iov_t siov[2], riov[1];
    m.type = _IO_MSG;
    m.combine_len = sizeof(m);
    m.mgrid = kSpiMgrId;
    m.subtype = rx ? kSpiMsgExchange : kSpiMsgWrite;
    m.device = g_device | g_flag;
    m.len = (uint32_t)len;
    SETIOV(&siov[0], &m, sizeof(m));
    SETIOV(&siov[1], (void *)tx, len);
    SETIOV(&riov[0], rx, len);
    return MsgSendv(g_fd, siov, 2, riov, rx ? 1 : 0);
}

static int spi_part_locked(const unsigned char *tx, unsigned char *rx,
                           size_t len) {
    long rc;
    int err, pin;
    if (wait_ready_locked()) {
        if (g_trace > 0) {
            --g_trace;
            sayv("mfi:   ready pin stayed low");
        }
        return -1;
    }
    if (rx) memset(rx, 0x55, len); /* tells "no data" from "zeros" */
    errno = 0;
    rc = spi_send(tx, rx, len);
    err = rc == -1 ? errno : 0;
    if (g_trace > 0) {
        const unsigned char *r = rx ? rx : tx;
        --g_trace;
        pin = (gpio_get(BANK2, kGpioDataIn) & kPinReady) != 0;
        sayv("mfi:   %s %u: tx %02x %02x, %s %02x %02x, rc %ld errno %d (%s), "
             "ready %d", rx ? "exchange" : "write", (unsigned)len, tx[0],
             len > 1 ? tx[1] : 0, rx ? "rx" : "-", r[0], len > 1 ? r[1] : 0,
             rc, err, err ? strerror(err) : "ok", pin);
    }
    return rc == -1 ? -1 : 0;
}

static int chip_write_locked(uint8_t reg, const unsigned char *data,
                             size_t len) {
    unsigned char head[2];
    if (g_fd < 0 || !len || len > kMaxBody) return -1;
    head[0] = (unsigned char)(reg | 0x80);
    head[1] = (unsigned char)len;
    if (spi_part_locked(head, 0, 2)) return -1;
    return spi_part_locked(data, 0, len);
}

static int chip_read_locked(uint8_t reg, unsigned char *out, size_t len) {
    unsigned char head[2], echo[2], fill[kMaxBody];
    if (g_fd < 0 || !len || len > kMaxBody) return -1;
    head[0] = reg;
    head[1] = (unsigned char)len;
    memset(fill, 0xaa, len);
    if (spi_part_locked(head, echo, 2)) return -1;
    return spi_part_locked(fill, out, len);
}

static int write_retry_locked(uint8_t reg, const unsigned char *data,
                              size_t len, int attempts) {
    int i;
    for (i = 0; i < attempts; ++i) {
        if (chip_write_locked(reg, data, len) == 0) return 0;
        sleep_ms_local(20);
    }
    return -1;
}

static int read_retry_locked(uint8_t reg, unsigned char *out, size_t len,
                             int attempts) {
    int i;
    for (i = 0; i < attempts; ++i) {
        if (chip_read_locked(reg, out, len) == 0) return 0;
        sleep_ms_local(20);
    }
    return -1;
}

/* An answer that a dead or silent bus (all 00, all ff, filler) cannot give. */
static int plausible(const unsigned char *b, size_t n) {
    size_t i;
    for (i = 0; i < n; ++i)
        if (b[i] != 0x00 && b[i] != 0xff && b[i] != 0xaa && b[i] != 0x55)
            return 1;
    return 0;
}

static int read_identity_locked(void) {
    unsigned char lb[2];
    unsigned i, len;
    memset(g_version, 0, sizeof(g_version));
    if (wait_ready_locked()) return -1; /* do not time out on every register */
    /* The certificate length decides: stock reads it, and it must make sense.
     * Versions are informative; read one at a time because reading several
     * registers at once is not proven over SPI. */
    for (i = 0; i < 4; ++i)
        chip_read_locked((uint8_t)(kRegDeviceVersion + i), g_version + i, 1);
    chip_read_locked(kRegDeviceId, g_version + 4, 4);
    if (chip_read_locked(kRegCertLen, lb, 2)) return -1;
    len = be16(lb);
    return plausible(lb, 2) && len >= 256 && len <= sizeof(g_cert) ? 0 : -1;
}

static int open_locked(void) {
    int i;
    if (g_fd >= 0) return 0;
    if (gpio_map_locked()) goto fail;
    if (spi_open_locked()) goto fail;
    for (i = 0; i < kVariantCount; ++i) {
        const struct SpiVariant *v = &kVariants[i];
        g_trace = 14;
        sayv("mfi: try %d: %s, %u Hz", i + 1, v->flag ? "locked" : "unlocked",
             (unsigned)v->clock);
        if (spi_setup_locked(v)) continue;
        chip_reset_locked();
        sleep_ms_local(50);
        if (read_identity_locked() == 0) break;
        say("mfi: try %d: no valid answer (ready pin %s)", i + 1,
            (gpio_get(BANK2, kGpioDataIn) & kPinReady) ? "high" : "low");
    }
    g_trace = 0;
    if (i == kVariantCount) {
        say("mfi: pins OE0 %08x IN2 %08x OE3 %08x OUT3 %08x",
            (unsigned)gpio_get(BANK0, kGpioOe),
            (unsigned)gpio_get(BANK2, kGpioDataIn),
            (unsigned)gpio_get(BANK3, kGpioOe),
            (unsigned)gpio_get(BANK3, kGpioDataOut));
        goto fail;
    }
    sayv("mfi: chip version 0x%02x, firmware 0x%02x, protocol %u.%u, "
         "device id %02x%02x%02x%02x", g_version[0], g_version[1],
         g_version[2], g_version[3], g_version[4], g_version[5], g_version[6],
         g_version[7]);
    return 0;
fail:
    if (g_fd >= 0) close(g_fd);
    g_fd = -1;
    chip_release_locked();
    g_failed = 1;
    return -1;
}

int acp_open(void) {
    int r;
    pthread_mutex_lock(&g_m);
    r = open_locked();
    pthread_mutex_unlock(&g_m);
    return r;
}

int acp_major(void) {
    int major;
    pthread_mutex_lock(&g_m);
    if (g_fd < 0) open_locked();
    major = g_version[2] ? g_version[2] : 2;
    pthread_mutex_unlock(&g_m);
    return major;
}

static int read_cert_locked(void) {
    unsigned char lb[2];
    unsigned total, got = 0, h = 2166136261u, i, resets = 0;
    if (g_certn) return 0;
    if (read_retry_locked(kRegCertLen, lb, sizeof(lb), 5)) {
        say("mfi: certificate length read failed");
        return -1;
    }
    total = be16(lb);
    if (!total || total > sizeof(g_cert) || total == 0xffff) {
        say("mfi: invalid certificate length %u", total);
        return -1;
    }
    while (got < total) {
        size_t chunk = total - got;
        uint8_t reg = (uint8_t)(kRegCertData + got / 128);
        if (chunk > 128) chunk = 128;
        if (read_retry_locked(reg, g_cert + got, chunk, 2)) {
            say("mfi: certificate page 0x%02x failed at %u", reg, got);
            if (++resets > 2) return -1;
            /* Seen on the unit: silent in the middle of the certificate. */
            say("mfi: resetting the chip and reading on");
            chip_reset_locked();
            sleep_ms_local(50);
            continue;
        }
        got += (unsigned)chunk;
    }
    for (i = 0; i < total; ++i) h = (h ^ g_cert[i]) * 16777619u;
    g_certn = total;
    sayv("mfi: certificate %u bytes, check %08x", g_certn, h);
    return 0;
}

int acp_cert(const unsigned char **cert, unsigned *n) {
    int r = -1;
    pthread_mutex_lock(&g_m);
    if (open_locked()) goto out;
    if (read_cert_locked()) {
        g_failed = 1;
        goto out;
    }
    *cert = g_cert;
    *n = g_certn;
    r = 0;
out:
    pthread_mutex_unlock(&g_m);
    return r;
}

static int sign_once_locked(const unsigned char *challenge, unsigned clen,
                            unsigned char *sig, unsigned *slen,
                            unsigned *reads) {
    unsigned char lb[2], b[1], status = 0;
    unsigned i, n;
    long long t0 = ms_now();
    if (wait_ready_locked()) { /* once here, not for each of the retries */
        say("mfi: not ready to sign (OUT3 %08x IN2 %08x)",
            (unsigned)gpio_get(BANK3, kGpioDataOut),
            (unsigned)gpio_get(BANK2, kGpioDataIn));
        return -1;
    }
    lb[0] = (unsigned char)(clen >> 8);
    lb[1] = (unsigned char)clen;
    if (write_retry_locked(kRegChallengeLen, lb, 2, 5) ||
        write_retry_locked(kRegChallengeData, challenge, clen, 5)) {
        say("mfi: challenge write failed");
        return -1;
    }
    b[0] = 1;
    if (write_retry_locked(kRegAuthCtrl, b, 1, 5)) {
        say("mfi: auth start failed");
        return -1;
    }
    for (i = 0; i < 1000 && ms_now() - t0 < kSignTimeoutMs; ++i) {
        sleep_ms_local(5);
        if (chip_read_locked(kRegAuthCtrl, b, 1) == 0) {
            status = b[0];
            if ((status & 0x70) == 0x10 || (status & 0x80)) break;
        }
    }
    if (reads) *reads += i + 1;
    if ((status & 0x70) != 0x10) {
        unsigned char err = 0;
        say("mfi: signing ended status=0x%02x after %lld ms", status,
            ms_now() - t0);
        if ((gpio_get(BANK2, kGpioDataIn) & kPinReady) &&
            read_retry_locked(kRegErrorCode, &err, 1, 1) == 0)
            say("mfi: error code 0x%02x", err);
        return -1;
    }
    if (read_retry_locked(kRegSigLen, lb, 2, 5)) return -1;
    n = be16(lb);
    if (!n || n > 128) {
        say("mfi: invalid signature length %u", n);
        return -1;
    }
    if (read_retry_locked(kRegSigData, sig, n, 5)) return -1;
    *slen = n;
    return 0;
}

int acp_sign(const unsigned char *challenge, unsigned clen,
             unsigned char *sig, unsigned *slen) {
    unsigned char prev[128];
    unsigned prevn = 0, reads = 0, tries;
    long long t0 = ms_now();
    int r = -1, fit = -1;
    if (!challenge || clen == 0 || clen > 128) return -1;
    pthread_mutex_lock(&g_m);
    if (open_locked()) goto out;
    if (!g_certn && read_cert_locked()) goto out;
    for (tries = 1;; ++tries) {
        const int last = tries >= 6 || ms_now() - t0 > kSignBudgetMs;
        if (sign_once_locked(challenge, clen, sig, slen, &reads)) {
            r = -1;
            if (last) {
                g_failed = 1;
                break;
            }
            /* Seen on the unit: the chip signs once, then stays silent. */
            say("mfi: resetting the chip and signing again");
            chip_reset_locked();
            sleep_ms_local(50);
            continue;
        }
        r = 0;
        fit = g_nocheck ? -1
                        : acp_signature_fits(g_cert, g_certn, challenge, clen,
                                             sig, *slen);
        if (fit) break;
        if (*slen == prevn && !memcmp(prev, sig, prevn)) {
            g_nocheck = 1;
            say("mfi: same signature twice does not fit the certificate; "
                "verification disabled");
            break;
        }
        if (last) {
            /* The iPhone would refuse it: better to start over. */
            say("mfi: signature %u does not fit the certificate", tries);
            r = -1;
            g_failed = 1;
            break;
        }
        say("mfi: signature %u does not fit the certificate: resetting the "
            "chip and signing again", tries);
        memcpy(prev, sig, *slen);
        prevn = *slen;
        chip_reset_locked();
        sleep_ms_local(50);
    }
    if (!r)
        sayv("mfi: signed %u bytes in %lld ms, %u status reads, %s", clen,
            ms_now() - t0, reads,
            fit > 0 ? "verified against certificate"
                    : fit < 0 ? "not verified" : "does NOT fit certificate");
out:
    g_last_fit = fit;
    pthread_mutex_unlock(&g_m);
    return r;
}

int mfi_last_fit(void) { return g_last_fit; }

int mfi_failed(void) { return g_failed; }

int mfi_identity(unsigned char out[8]) {
    int r;
    pthread_mutex_lock(&g_m);
    r = open_locked();
    memcpy(out, g_version, sizeof(g_version));
    pthread_mutex_unlock(&g_m);
    return r;
}

void mfi_shutdown(void) {
    pthread_mutex_lock(&g_m);
    if (g_fd >= 0) {
        close(g_fd);
        g_fd = -1;
    }
    chip_release_locked();
    pthread_mutex_unlock(&g_m);
}
