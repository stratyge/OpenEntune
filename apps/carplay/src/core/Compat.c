/* cp-app: shared runtime helpers for the C protocol modules.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "core/Compat.h"

#include "openentune/Logging.h"

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/platform_util.h"

struct cp_options g_opt = {
    .width = 800,
    .height = 480,
    .view_height = 480,
    .fps = 30,
    .width_mm = 0,
    .height_mm = 0,
    .state_dir = 0, /* chosen by state_dir() */
    .right_hand_drive = 0,
    .rounded = 0,
    .audio = 1,
    .mic = 1,
    .media_out = 0,
    .prompt_out = 0,
    .car_name = "OpenEntune",
    .device_id = "",
    .bt_id = "",
};
volatile int g_picture_w, g_picture_h;
volatile int g_stop;

void cp_request_stop(void) { g_stop = 1; }

static pthread_mutex_t g_log = PTHREAD_MUTEX_INITIALIZER;

void cpCompatInit(void) {
    {
        /* Test: ask for a smaller picture, such as 640x384.  The physical size
         * shrinks with it, so that buttons and text keep their size. */
        const char *env = getenv("CP_PICTURE");
        int w = 0, h = 0;
        if (env && sscanf(env, "%dx%d", &w, &h) == 2 && w >= 320 && w <= 800 &&
            h >= 240 && h <= 480 && w % 16 == 0 && h % 16 == 0) {
            g_opt.width = w;
            g_opt.height = g_opt.view_height = h;
            g_opt.width_mm = (169 * w + 400) / 800;
            g_opt.height_mm = (101 * h + 240) / 480;
        }
    }
    if (g_opt.width <= 0) g_opt.width = 800;
    if (g_opt.height <= 0) g_opt.height = 480;
    if (g_opt.view_height <= 0 || g_opt.view_height > g_opt.height)
        g_opt.view_height = g_opt.height;
    if (g_opt.fps <= 0) g_opt.fps = 30;
    {
        /* Frames/s we ask the iPhone for. */
        const char *env = getenv("CP_MAX_FPS");
        const int fps = env ? atoi(env) : 0;
        if (fps >= 5 && fps <= 60) g_opt.fps = fps;
    }
    if (g_opt.width_mm <= 0) g_opt.width_mm = 169;
    if (g_opt.height_mm <= 0) g_opt.height_mm = 101;
    if (g_opt.car_name[0] == '\0')
        strcpy(g_opt.car_name, "OpenEntune");
}

static void say_va(const char *fmt, va_list ap) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    pthread_mutex_lock(&g_log);
    printf("%5ld.%03ld [cp-app] ", (long)(ts.tv_sec % 100000),
           (long)(ts.tv_nsec / 1000000));
    vprintf(fmt, ap);
    putchar('\n');
    pthread_mutex_unlock(&g_log);
}

void say(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    say_va(fmt, ap);
    va_end(ap);
}

void sayi(const char *fmt, ...) {
    if (!openentune_log_enabled(OPENENTUNE_LOG_INFO)) return;
    va_list ap;
    va_start(ap, fmt);
    say_va(fmt, ap);
    va_end(ap);
}

void sayv(const char *fmt, ...) {
    if (!openentune_verbose()) return;
    va_list ap;
    va_start(ap, fmt);
    say_va(fmt, ap);
    va_end(ap);
}

void cp_step(int rank, const char *fmt, ...) {
    (void)rank;
    if (!openentune_verbose()) return;
    va_list ap;
    char text[160];
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    sayv("step: %s", text);
}

long long ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

void sleep_ms(unsigned ms) {
    struct timespec t;
    t.tv_sec = ms / 1000;
    t.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {
    }
}

void cond_init_mono(pthread_cond_t *c) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
}

void deadline_mono(struct timespec *t, unsigned ms) {
    clock_gettime(CLOCK_MONOTONIC, t);
    t->tv_sec += ms / 1000;
    t->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t->tv_nsec >= 1000000000L) {
        t->tv_nsec -= 1000000000L;
        ++t->tv_sec;
    }
}

void put16(unsigned char *p, unsigned v) {
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}
void put32(unsigned char *p, unsigned v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}
unsigned get16(const unsigned char *p) {
    return ((unsigned)p[0] << 8) | p[1];
}
unsigned get32(const unsigned char *p) {
    return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) |
           ((unsigned)p[2] << 8) | p[3];
}
void put16le(unsigned char *p, unsigned v) {
    p[0] = (unsigned char)v;
    p[1] = (unsigned char)(v >> 8);
}
void put32le(unsigned char *p, unsigned v) {
    put16le(p, v & 0xffff);
    put16le(p + 2, v >> 16);
}
void put64le(unsigned char *p, unsigned long long v) {
    put32le(p, (unsigned)v);
    put32le(p + 4, (unsigned)(v >> 32));
}
unsigned get16le(const unsigned char *p) {
    return ((unsigned)p[1] << 8) | p[0];
}
unsigned get32le(const unsigned char *p) {
    return (get16le(p + 2) << 16) | get16le(p);
}

void tohex(char *out, const unsigned char *b, unsigned n) {
    static const char d[] = "0123456789abcdef";
    unsigned i;
    for (i = 0; i < n; ++i) {
        out[2 * i] = d[b[i] >> 4];
        out[2 * i + 1] = d[b[i] & 15];
    }
    out[2 * n] = 0;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int hex_decode(const char *text, unsigned char *out, unsigned n) {
    unsigned i;
    if (!text || strlen(text) != 2u * n) return -1;
    for (i = 0; i < n; ++i) {
        int hi = hexval(text[2 * i]), lo = hexval(text[2 * i + 1]);
        if (hi < 0 || lo < 0) return -1;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    return 0;
}

/* ---- random numbers: mbedTLS CTR-DRBG, shared by all protocol threads ---- */

static mbedtls_entropy_context g_entropy;
static mbedtls_ctr_drbg_context g_drbg;
static pthread_mutex_t g_rng = PTHREAD_MUTEX_INITIALIZER;
static int g_rng_ready;

int cp_random_init(void) {
    if (g_rng_ready) return 0;
    mbedtls_entropy_init(&g_entropy);
    mbedtls_ctr_drbg_init(&g_drbg);
    if (mbedtls_ctr_drbg_seed(&g_drbg, mbedtls_entropy_func, &g_entropy,
                              (const unsigned char *)"openentune-cp-app", 18)) {
        mbedtls_ctr_drbg_free(&g_drbg);
        mbedtls_entropy_free(&g_entropy);
        return -1;
    }
    g_rng_ready = 1;
    return 0;
}

int cp_rng(void *ctx, unsigned char *out, size_t n) {
    int r = 0;
    (void)ctx;
    if (!g_rng_ready && cp_random_init()) return -1;
    pthread_mutex_lock(&g_rng);
    while (n && !r) {
        size_t k = n > 1024 ? 1024 : n;
        r = mbedtls_ctr_drbg_random(&g_drbg, out, k);
        out += k;
        n -= k;
    }
    pthread_mutex_unlock(&g_rng);
    return r;
}

void cp_random(void *out, size_t n) {
    if (cp_rng(0, (unsigned char *)out, n)) {
        say("random: generator failed");
        abort();
    }
}

unsigned cp_rand32(void) {
    unsigned v = 0;
    cp_random(&v, sizeof(v));
    return v;
}

/* ---- files ---- */

int file_read(const char *path, void *buf, unsigned size) {
    FILE *f = fopen(path, "rb");
    size_t n;
    if (!f) return -1;
    n = fread(buf, 1, size, f);
    if (ferror(f)) {
        fclose(f);
        return -1;
    }
    fclose(f);
    return (int)n;
}

int file_write(const char *path, const void *data, unsigned n) {
    char tmp[320];
    FILE *f;
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
        return -1;
    f = fopen(tmp, "wb");
    if (!f) return -1;
    if (n && fwrite(data, 1, n, f) != n) {
        fclose(f);
        unlink(tmp);
        return -1;
    }
    if (fclose(f)) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path)) {
        /* FAT may refuse to rename over an existing file. */
        unlink(path);
        if (rename(tmp, path)) {
            unlink(tmp);
            return -1;
        }
    }
    return 0;
}

/* Keys and pairing records: next to an installed OpenEntune, or on the USB
 * stick when running from it. */
static const char *state_dir(void) {
    static const char *const dirs[][2] = {
        {"/fs/sd0/p6/openentune", "/fs/sd0/p6/openentune/carplay"},
        {"/fs/U0", "/fs/U0/openentune-carplay"},
    };
    unsigned i;
    if (g_opt.state_dir) return g_opt.state_dir;
    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i)
        if (access(dirs[i][0], W_OK) == 0) return dirs[i][1];
    return "/tmp/openentune-carplay";
}

static void state_path(char *out, unsigned size, const char *name) {
    snprintf(out, size, "%s/%s", state_dir(), name);
}

int state_read(const char *name, void *buf, unsigned size) {
    char p[320];
    state_path(p, sizeof(p), name);
    return file_read(p, buf, size);
}

int state_write(const char *name, const void *data, unsigned n) {
    char p[320];
    mkdir(state_dir(), 0700);
    state_path(p, sizeof(p), name);
    if (file_write(p, data, n)) {
        say("state: %s could not be written", p);
        return -1;
    }
    chmod(p, 0600);
    return 0;
}

void flag_set(const char *path, const char *text) {
    char tmp[320];
    FILE *f;
    if (!path) return;
    if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
        return;
    f = fopen(tmp, "w");
    if (!f) return;
    if (text) fputs(text, f);
    if (fclose(f) != 0) {
        unlink(tmp);
        return;
    }
    chmod(tmp, 0644);
    if (rename(tmp, path) != 0) unlink(tmp);
}

void flag_clear(const char *path) {
    if (path) unlink(path);
}

void cp_wipe(void *p, size_t n) { mbedtls_platform_zeroize(p, n); }
