/* cp-app: small shared runtime helpers for the C protocol modules.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * The low-level CarPlay modules (crypto, bplist, lockdown, iAP2, AirPlay, NCM)
 * use these helpers.  They deliberately do not include the C++ platform
 * bridge; only Session/PlatformBridge talk OpenEntune IPC.
 */
#ifndef CP_APP_CORE_COMPAT_H
#define CP_APP_CORE_COMPAT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Runtime options shared by the protocol modules.  Defaults are the Entune
 * 2.0 panel (800x480, 30 fps).  Only state_dir is ever written, and only
 * below /fs/sd0/p6/openentune/carplay on the target. */
struct cp_options {
    int width, height, view_height, fps;
    int width_mm, height_mm;
    const char *state_dir;
    int right_hand_drive;
    int rounded;
    int audio, mic;
    const char *media_out, *prompt_out;
    /* car name reported to the iPhone */
    char car_name[33];
    /* device identifiers reported in /info */
    char device_id[18], bt_id[18];
};

extern struct cp_options g_opt;
/* Size of the picture the iPhone sends; 0 until its stream says so. */
extern volatile int g_picture_w, g_picture_h;
extern volatile int g_stop;
void cp_request_stop(void);

/* Session progress ranks (only forward stages are logged). */
enum {
    STEP_CHIP = 1, STEP_USB, STEP_USB_MODE, STEP_BOARD, STEP_BOARD_READY,
    STEP_WAIT_PHONE, STEP_PHONE_BT, STEP_PAIRING, STEP_TRUST, STEP_LINK,
    STEP_IDENTIFY, STEP_AUTH, STEP_START, STEP_WIFI, STEP_NETWORK,
    STEP_AIRPLAY_PAIR, STEP_SCREEN, STEP_PICTURE, STEP_READY
};

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void sayi(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void sayv(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
long long ms_now(void);
void sleep_ms(unsigned ms);
void cp_step(int rank, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

void put16(unsigned char *p, unsigned v);
void put32(unsigned char *p, unsigned v);
unsigned get16(const unsigned char *p);
unsigned get32(const unsigned char *p);
void put16le(unsigned char *p, unsigned v);
void put32le(unsigned char *p, unsigned v);
void put64le(unsigned char *p, unsigned long long v);
unsigned get16le(const unsigned char *p);
unsigned get32le(const unsigned char *p);
void tohex(char *out, const unsigned char *b, unsigned n);
int hex_decode(const char *text, unsigned char *out, unsigned n);

int cp_random_init(void);
int cp_rng(void *ctx, unsigned char *out, size_t n);
void cp_random(void *out, size_t n);
unsigned cp_rand32(void);

int file_read(const char *path, void *buf, unsigned size);
int file_write(const char *path, const void *data, unsigned n);
int state_read(const char *name, void *buf, unsigned size);
int state_write(const char *name, const void *data, unsigned n);
void flag_set(const char *path, const char *text);
void flag_clear(const char *path);
void cpCompatInit(void);

#ifdef __cplusplus
}
#endif

#endif
