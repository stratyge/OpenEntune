/* cp-app: wired iAP2 (iAP2 link, identification, MFi authentication, CarPlay start).
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Ported and trimmed to the wired CarPlay path from the GPLv3 nbt_carplay
 * reference (Copyright (C) 2026 Valentin Radu).  Wireless/Bluetooth and the
 * optional cluster/location features are intentionally not part of cp-app's
 * wired milestone.
 */
#ifndef CP_APP_IAP2_H
#define CP_APP_IAP2_H

#ifdef __cplusplus
extern "C" {
#endif

struct iap2_carplay {
    const char *address;    /* our IPv6 link-local address on the NCM link */
    unsigned port;          /* AirPlay port (7000) */
    const char *mac;        /* "aa:bb:cc:dd:ee:ff" */
    const char *public_key; /* hex Ed25519 */
    const char *source_version;
    unsigned ncm_interface; /* NCM control interface number */
    int right_hand_drive;
    int touch_screen;       /* advertise an 800x480 capacitive display */
    /* Optional: whether to repeat CarPlayStartSession, last sent at sent_ms. */
    int (*start_again)(long long now, long long sent_ms);
};

struct iap2_io {
    int (*write)(void *ctx, const unsigned char *b, unsigned n);
    int (*read)(void *ctx, unsigned char *b, unsigned n, unsigned ms);
    void *ctx;
};

enum { IAP2_WIRED = 0, IAP2_BLUETOOTH = 1, IAP2_TUNNEL = 2 };

struct iap2_packet {
    unsigned control;
    unsigned seq;
    unsigned last_rx;
    unsigned session;
    const unsigned char *payload;
    unsigned payload_n;
};

/* checksum: two's complement sum of bytes (0x100 - sum & 0xff). */
unsigned iap2_checksum(const unsigned char *b, unsigned n);

/* Build a link packet with the 0xff 0x5a header, both checksums and payload. */
int iap2_build_packet(unsigned char *out, unsigned cap, unsigned control,
                      unsigned seq, unsigned last_rx, unsigned session,
                      const unsigned char *payload, unsigned payload_n);

/* Parse one complete packet at `in` (length in the header must fit n). 0 = ok. */
int iap2_parse_packet(const unsigned char *in, unsigned n,
                      struct iap2_packet *out);

/* Parameter encoding helpers used by iAP2 messages. */
unsigned iap2_param_put(unsigned char *b, unsigned at, unsigned id,
                        const void *data, unsigned n);
unsigned iap2_param_str(unsigned char *b, unsigned at, unsigned id,
                        const char *s);
unsigned iap2_param_u8(unsigned char *b, unsigned at, unsigned id, unsigned v);
unsigned iap2_param_u16(unsigned char *b, unsigned at, unsigned id,
                        unsigned v);
unsigned iap2_param_u32(unsigned char *b, unsigned at, unsigned id,
                        unsigned v);
const unsigned char *iap2_param_find(const unsigned char *p, unsigned n,
                                     unsigned id, unsigned *len);

/* IdentificationInformation (0x1d01) body, without the 6-byte CSM header. */
int iap2_build_identification(const struct iap2_carplay *cp,
                              unsigned char *params, unsigned cap,
                              int basic);

/* CarPlayStartSession (0x4301) body, without the 6-byte CSM header. */
int iap2_build_carplay_start(const struct iap2_carplay *cp,
                             unsigned char *params, unsigned cap);

/* Run one wired iAP2 link until it ends. Returns 0 when authentication
 * succeeded (CarPlayStartSession may still wait for CarPlayAvailability),
 * -1 on link/authentication failure. */
int iap2_run(const struct iap2_io *io, const struct iap2_carplay *cp, int mode);

/* Optional status flags queried by the session loop. */
int iap2_authenticated(void);
int iap2_carplay_started(void);

#ifdef __cplusplus
}
#endif

#endif
