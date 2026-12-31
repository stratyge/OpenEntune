/* cp-app: wired iAP2 link, identification, MFi authentication and CarPlay start.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * Ported from the GPLv3 nbt_carplay reference (Copyright (C) 2026 Valentin
 * Radu), trimmed to the wired CarPlay flow.
 */
#include "iap2/Iap2.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/Compat.h"
#include "crypto/Crypto.h"

/* MFi authentication chip, implemented in mfi/MfiChip.c (same signatures as
 * the reference's cp_acp.c). */
int acp_open(void);
int acp_cert(const unsigned char **cert, unsigned *n);
int acp_sign(const unsigned char *challenge, unsigned clen,
             unsigned char *sig, unsigned *slen);
int acp_major(void);

enum { CONTROL = 10 };

static pthread_mutex_t g_chip = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_authenticated;
static volatile int g_carplay_started;
static volatile int g_stop_link;

unsigned iap2_checksum(const unsigned char *b, unsigned n) {
    unsigned s = 0, i;
    for (i = 0; i < n; ++i) s += b[i];
    return (unsigned char)(0x100 - (s & 0xff));
}

int iap2_build_packet(unsigned char *out, unsigned cap, unsigned control,
                      unsigned seq, unsigned last_rx, unsigned session,
                      const unsigned char *payload, unsigned payload_n) {
    const unsigned len = 9u + (payload_n ? payload_n + 1u : 0u);
    if (!out || cap < len || len > 65535u) return -1;
    out[0] = 0xff;
    out[1] = 0x5a;
    put16(out + 2, len);
    out[4] = (unsigned char)control;
    out[5] = (unsigned char)seq;
    out[6] = (unsigned char)last_rx;
    out[7] = (unsigned char)session;
    out[8] = (unsigned char)iap2_checksum(out, 8);
    if (payload_n) {
        memcpy(out + 9, payload, payload_n);
        out[9 + payload_n] = (unsigned char)iap2_checksum(payload, payload_n);
    }
    return (int)len;
}

int iap2_parse_packet(const unsigned char *in, unsigned n,
                      struct iap2_packet *out) {
    unsigned len, pn;
    if (!in || !out || n < 9 || in[0] != 0xff || in[1] != 0x5a) return -1;
    len = get16(in + 2);
    if (len < 9 || len > n || iap2_checksum(in, 8) != in[8]) return -1;
    pn = len > 9 ? len - 10 : 0;
    if (len > 9 && iap2_checksum(in + 9, pn) != in[9 + pn]) return -1;
    out->control = in[4];
    out->seq = in[5];
    out->last_rx = in[6];
    out->session = in[7];
    out->payload = in + 9;
    out->payload_n = pn;
    return 0;
}

unsigned iap2_param_put(unsigned char *b, unsigned at, unsigned id,
                        const void *data, unsigned n) {
    put16(b + at, n + 4);
    put16(b + at + 2, id);
    if (n && data) memcpy(b + at + 4, data, n);
    return at + 4 + n;
}

unsigned iap2_param_str(unsigned char *b, unsigned at, unsigned id,
                        const char *s) {
    return iap2_param_put(b, at, id, s, (unsigned)strlen(s) + 1);
}

unsigned iap2_param_u8(unsigned char *b, unsigned at, unsigned id, unsigned v) {
    const unsigned char x = (unsigned char)v;
    return iap2_param_put(b, at, id, &x, 1);
}

unsigned iap2_param_u16(unsigned char *b, unsigned at, unsigned id,
                        unsigned v) {
    unsigned char x[2];
    put16(x, v);
    return iap2_param_put(b, at, id, x, 2);
}

unsigned iap2_param_u32(unsigned char *b, unsigned at, unsigned id,
                        unsigned v) {
    unsigned char x[4];
    put32(x, v);
    return iap2_param_put(b, at, id, x, 4);
}

const unsigned char *iap2_param_find(const unsigned char *p, unsigned n,
                                     unsigned id, unsigned *len) {
    unsigned at = 0;
    while (at + 4 <= n) {
        const unsigned l = get16(p + at), i = get16(p + at + 2);
        if (l < 4 || at + l > n) return 0;
        if (i == id) {
            if (len) *len = l - 4;
            return p + at + 4;
        }
        at += l;
    }
    return 0;
}

static unsigned put_u16s(unsigned char *b, unsigned at, unsigned id,
                         const unsigned short *v, unsigned count) {
    unsigned char x[256];
    unsigned i;
    if (count > sizeof(x) / 2) count = sizeof(x) / 2;
    for (i = 0; i < count; ++i) put16(x + 2 * i, v[i]);
    return iap2_param_put(b, at, id, x, 2 * count);
}

static int build_identification(const struct iap2_carplay *cp,
                                unsigned char *b, unsigned cap, int basic) {
    static const unsigned short sent[] = {
        0x5000, 0x5002, 0x5200, 0x5203, 0xae00, 0xae02, 0x4157, 0x4159,
        0x4154, 0x4156, 0xae03, 0x4301, 0x6800, 0x6802, 0x6803};
    static const unsigned short taken[] = {
        0xea00, 0xea01, 0x5001, 0x5201, 0x5202, 0x5204, 0xae01, 0x4158,
        0x4155, 0x4300, 0x6801};
    unsigned char g[256];
    unsigned at = 0, gn;
    if (!cp || !b || cap < 512) return -1;
    at = iap2_param_str(b, at, 0, g_opt.car_name[0] ? g_opt.car_name : "OpenEntune");
    at = iap2_param_str(b, at, 1, "Entune");
    at = iap2_param_str(b, at, 2, "OpenEntune");
    at = iap2_param_str(b, at, 3, "openentune-carplay");
    at = iap2_param_str(b, at, 4, "1.0");
    at = iap2_param_str(b, at, 5, "1.0");
    at = put_u16s(b, at, 6, sent, basic ? sizeof(sent) / sizeof(sent[0])
                                        : sizeof(sent) / sizeof(sent[0]));
    at = put_u16s(b, at, 7, taken, sizeof(taken) / sizeof(taken[0]));
    at = iap2_param_u8(b, at, 8, 2);  /* USB host transport */
    at = iap2_param_u16(b, at, 9, 20);
    gn = iap2_param_u8(g, 0, 0, 1);
    gn = iap2_param_str(g, gn, 1, "com.openentune.carplay");
    gn = iap2_param_u8(g, gn, 2, 0);
    at = iap2_param_put(b, at, 10, g, gn);
    at = iap2_param_str(b, at, 12, "en");
    at = iap2_param_str(b, at, 13, "en");
    gn = iap2_param_u16(g, 0, 0, 0);
    gn = iap2_param_str(g, gn, 1, "USBHostTransport");
    gn = iap2_param_put(g, gn, 2, 0, 0);
    gn = iap2_param_u8(g, gn, 3, cp->ncm_interface);
    gn = iap2_param_put(g, gn, 4, 0, 0);
    at = iap2_param_put(b, at, 16, g, gn);
    gn = iap2_param_u16(g, 0, 0, 0);
    gn = iap2_param_str(g, gn, 1, "Media Playback Remote");
    gn = iap2_param_u8(g, gn, 2, 1);
    at = iap2_param_put(b, at, 18, g, gn);
    gn = iap2_param_u16(g, 0, 0, 1);
    gn = iap2_param_str(g, gn, 1, "Instrument Cluster");
    gn = iap2_param_u16(g, gn, 2, 64);
    gn = iap2_param_u16(g, gn, 3, 64);
    gn = iap2_param_u16(g, gn, 4, 64);
    gn = iap2_param_u16(g, gn, 5, 64);
    gn = iap2_param_u16(g, gn, 6, 8);
    gn = iap2_param_u16(g, gn, 7, 64);
    gn = iap2_param_u16(g, gn, 8, 8);
    at = iap2_param_put(b, at, 30, g, gn);
    return (int)at;
}

int iap2_build_identification(const struct iap2_carplay *cp,
                              unsigned char *params, unsigned cap, int basic) {
    return build_identification(cp, params, cap, basic);
}

static int build_carplay_start(const struct iap2_carplay *cp,
                               unsigned char *b, unsigned cap) {
    unsigned char g[256];
    unsigned at = 0, gn;
    if (!cp || !b || cap < 256) return -1;
    gn = iap2_param_str(g, 0, 0, cp->address ? cp->address : "");
    at = iap2_param_put(b, at, 0, g, gn);
    at = iap2_param_u32(b, at, 2, cp->port);
    at = iap2_param_str(b, at, 3, cp->mac ? cp->mac : "");
    at = iap2_param_str(b, at, 4, cp->public_key ? cp->public_key : "");
    at = iap2_param_str(b, at, 5, cp->source_version ? cp->source_version : "950.7.1");
    return (int)at;
}

int iap2_build_carplay_start(const struct iap2_carplay *cp,
                             unsigned char *params, unsigned cap) {
    return build_carplay_start(cp, params, cap);
}

/* ---- one link ---- */

struct link {
    const struct iap2_io *io;
    const struct iap2_carplay *cp;
    int mode;
    const char *name;
    unsigned char in[140000];
    unsigned inn;
    unsigned sent_seq, last_rx, synced, peer_maxlen, peer_acks, peer_window;
    unsigned acked, syn_sent, normal;
    long long syn_at;
    unsigned char csm[140000];
    unsigned csmn;
    unsigned char frame[70000], msg[70000];
    int identified, authenticated, failed, started, carplay_sent, basic;
    int repeats;
    long long start_at; /* last CarPlayStartSession */
};

static int wire(struct link *l, const unsigned char *f, unsigned n) {
    return l->io->write(l->io->ctx, f, n);
}

static int link_packet(struct link *l, unsigned control, unsigned seq,
                       unsigned session, const unsigned char *p, unsigned n) {
    const int len = iap2_build_packet(l->frame, sizeof(l->frame), control, seq,
                                      l->last_rx, session, p, n);
    if (len < 0) return -1;
    return wire(l, l->frame, (unsigned)len);
}

static int csm_send(struct link *l, unsigned id, const unsigned char *params,
                    unsigned n) {
    unsigned char *m = l->msg;
    unsigned off = 0;
    const unsigned chunk = l->peer_maxlen > 10 ? l->peer_maxlen - 10 : 1000;
    if (n + 6 > sizeof(l->msg)) return -1;
    m[0] = 0x40;
    m[1] = 0x40;
    put16(m + 2, n + 6);
    put16(m + 4, id);
    memcpy(m + 6, params, n);
    while (off < n + 6) {
        const unsigned k = n + 6 - off < chunk ? n + 6 - off : chunk;
        l->sent_seq = (l->sent_seq + 1) & 0xff;
        if (link_packet(l, 0x40, l->sent_seq, CONTROL, m + off, k)) return -1;
        off += k;
    }
    return 0;
}

static int send_identification(struct link *l) {
    unsigned char b[2048];
    const int n = build_identification(l->cp, b, sizeof(b), l->basic);
    if (n < 0) return -1;
    return csm_send(l, 0x1d01, b, (unsigned)n);
}

static const unsigned char MEDIA_REMOTE[] = {
    0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,
    0x95, 0x04, 0x09, 0xb0, 0x09, 0xb1, 0x09, 0xb5, 0x09, 0xb6, 0x81, 0x02,
    0x75, 0x04, 0x95, 0x01, 0x81, 0x03, 0xc0};

static void start_control(struct link *l) {
    unsigned char b[512], g[64];
    unsigned at, gn;
    /* PowerSourceUpdate (0xae03): 1000 mA, charging. */
    at = iap2_param_u16(b, 0, 0, 1000);
    at = iap2_param_u8(b, at, 1, 1);
    csm_send(l, 0xae03, b, at);
    /* NowPlaying subscriptions (0x5000). */
    gn = iap2_param_put(g, 0, 1, 0, 0);
    gn = iap2_param_put(g, gn, 4, 0, 0);
    gn = iap2_param_put(g, gn, 6, 0, 0);
    gn = iap2_param_put(g, gn, 12, 0, 0);
    gn = iap2_param_put(g, gn, 26, 0, 0);
    at = iap2_param_put(b, 0, 0, g, gn);
    gn = iap2_param_put(g, 0, 0, 0, 0);
    gn = iap2_param_put(g, gn, 1, 0, 0);
    gn = iap2_param_put(g, gn, 2, 0, 0);
    gn = iap2_param_put(g, gn, 3, 0, 0);
    gn = iap2_param_put(g, gn, 7, 0, 0);
    at = iap2_param_put(b, at, 1, g, gn);
    csm_send(l, 0x5000, b, at);
    /* Start route guidance (0x5200) and subscriptions (0xae00 / 0x4157 / 0x4154). */
    at = iap2_param_u16(b, 0, 0, 1);
    csm_send(l, 0x5200, b, at);
    at = iap2_param_put(b, 0, 4, 0, 0);
    at = iap2_param_put(b, at, 5, 0, 0);
    at = iap2_param_put(b, at, 6, 0, 0);
    csm_send(l, 0xae00, b, at);
    at = iap2_param_put(b, 0, 0, 0, 0);
    at = iap2_param_put(b, at, 4, 0, 0);
    at = iap2_param_put(b, at, 5, 0, 0);
    csm_send(l, 0x4157, b, at);
    at = iap2_param_put(b, 0, 0, 0, 0);
    at = iap2_param_put(b, at, 1, 0, 0);
    at = iap2_param_put(b, at, 2, 0, 0);
    at = iap2_param_put(b, at, 3, 0, 0);
    at = iap2_param_put(b, at, 4, 0, 0);
    at = iap2_param_put(b, at, 11, 0, 0);
    csm_send(l, 0x4154, b, at);
    /* StartHID (0x6800) media playback remote, report descriptor. */
    at = iap2_param_u16(b, 0, 0, 0);
    at = iap2_param_u16(b, at, 1, 2);
    at = iap2_param_u16(b, at, 2, 1);
    at = iap2_param_put(b, at, 4, MEDIA_REMOTE, sizeof(MEDIA_REMOTE));
    csm_send(l, 0x6800, b, at);
    l->started = 1;
}

static void carplay_start(struct link *l) {
    unsigned char b[512];
    const int n = build_carplay_start(l->cp, b, sizeof(b));
    if (n < 0) return;
    sayv("%s: CarPlayStartSession [%s]:%u, %s", l->name,
        l->cp->address ? l->cp->address : "?", l->cp->port,
        l->cp->mac ? l->cp->mac : "?");
    csm_send(l, 0x4301, b, (unsigned)n);
    l->carplay_sent = 1;
    l->start_at = ms_now();
    g_carplay_started = 1;
    cp_step(14, "CarPlay: waiting for the iPhone to connect");
}

static void on_message(struct link *l, unsigned id, const unsigned char *p,
                       unsigned n) {
    unsigned char out[1400], sig[128];
    unsigned at, len, sl;
    const unsigned char *v;
    if (id != 0x5001 && id != 0xae01 && id != 0x5201 && id != 0x5202 &&
        id != 0x5204)
        sayv("%s: <- %04x (%u bytes)", l->name, id, n + 6);
    switch (id) {
    case 0x1d00:
        send_identification(l);
        break;
    case 0x1d02:
        sayv("%s: identification accepted", l->name);
        l->identified = 1;
        break;
    case 0x1d03: {
        unsigned a = 0;
        say("%s: identification rejected", l->name);
        while (a + 4 <= n) {
            const unsigned k = get16(p + a);
            say("%s:   rejected parameter %u", l->name, get16(p + a + 2));
            if (k < 4) break;
            a += k;
        }
        if (!l->basic) {
            l->basic = 1;
            send_identification(l);
        } else
            l->failed = 1;
        break;
    }
    case 0xaa00: {
        const unsigned char *cert = 0;
        unsigned cn = 0;
        int r;
        pthread_mutex_lock(&g_chip);
        r = acp_cert(&cert, &cn);
        pthread_mutex_unlock(&g_chip);
        if (r || !cn) {
            say("%s: MFi certificate unavailable", l->name);
            l->failed = 1;
            break;
        }
        at = iap2_param_put(out, 0, 0, cert, cn);
        csm_send(l, 0xaa01, out, at);
        break;
    }
    case 0xaa02: {
        int r = -1;
        v = iap2_param_find(p, n, 0, &len);
        if (v) {
            pthread_mutex_lock(&g_chip);
            r = acp_sign(v, len, sig, &sl);
            pthread_mutex_unlock(&g_chip);
        }
        if (r) {
            say("%s: MFi signing failed", l->name);
            l->failed = 1;
            break;
        }
        at = iap2_param_put(out, 0, 0, sig, sl);
        csm_send(l, 0xaa03, out, at);
        break;
    }
    case 0xaa04:
        say("%s: authentication FAILED", l->name);
        l->failed = 1;
        break;
    case 0xaa05:
        sayv("%s: authentication succeeded", l->name);
        l->authenticated = 1;
        g_authenticated = 1;
        if (!l->started) start_control(l);
        break;
    case 0x4300: {
        unsigned l2;
        const unsigned char *a;
        if ((v = iap2_param_find(p, n, 0, &len)) != 0 &&
            (a = iap2_param_find(v, len, 0, &l2)) != 0 && l2)
            sayv("%s: CarPlay available over USB: %s", l->name,
                a[0] ? "yes" : "no");
        carplay_start(l);
        break;
    }
    default:
        break;
    }
}

static void csm_in(struct link *l, const unsigned char *b, unsigned n) {
    if (n > sizeof(l->csm) - l->csmn) l->csmn = 0;
    memcpy(l->csm + l->csmn, b, n);
    l->csmn += n;
    for (;;) {
        unsigned skip = 0, len;
        while (skip + 1 < l->csmn &&
               !(l->csm[skip] == 0x40 && l->csm[skip + 1] == 0x40))
            ++skip;
        if (skip) {
            memmove(l->csm, l->csm + skip, l->csmn - skip);
            l->csmn -= skip;
        }
        if (l->csmn < 6) return;
        len = get16(l->csm + 2);
        if (len < 6) {
            memmove(l->csm, l->csm + 1, --l->csmn);
            continue;
        }
        if (l->csmn < len) return;
        on_message(l, get16(l->csm + 4), l->csm + 6, len - 6);
        memmove(l->csm, l->csm + len, l->csmn - len);
        l->csmn -= len;
    }
}

static int send_syn(struct link *l) {
    static const unsigned char wired[19] = {1, 4, 0xff, 0xff, 0, 0, 0, 0, 0,
                                            0, 10, 0, 2, 11, 2, 1, 12, 1, 2};
    l->syn_sent++;
    l->syn_at = ms_now();
    return link_packet(l, 0x80, l->sent_seq, 0, wired, sizeof(wired));
}

static void link_in(struct link *l) {
    for (;;) {
        unsigned skip = 0, len, control, seq, session, pn;
        const unsigned char *pl;
        struct iap2_packet pk;
        while (skip + 1 < l->inn &&
               !(l->in[skip] == 0xff && l->in[skip + 1] == 0x5a)) {
            if (l->in[skip] == 0xff && skip + 6 <= l->inn &&
                l->in[skip + 1] == 0x55) {
                skip += 6;
                continue;
            }
            ++skip;
        }
        if (skip) {
            memmove(l->in, l->in + skip, l->inn - skip);
            l->inn -= skip;
        }
        if (l->inn < 9) return;
        if (iap2_checksum(l->in, 8) != l->in[8]) {
            memmove(l->in, l->in + 1, --l->inn);
            continue;
        }
        len = get16(l->in + 2);
        if (len < 9) {
            memmove(l->in, l->in + 1, --l->inn);
            continue;
        }
        if (l->inn < len) return;
        if (iap2_parse_packet(l->in, l->inn, &pk) != 0) {
            say("%s: bad packet ignored", l->name);
            memmove(l->in, l->in + len, l->inn - len);
            l->inn -= len;
            continue;
        }
        control = pk.control;
        seq = pk.seq;
        session = pk.session;
        pl = pk.payload;
        pn = pk.payload_n;
        if (control & 0x10) {
            say("%s: the iPhone reset the link", l->name);
            l->failed = 1;
        } else {
            if (control & 0x80) {
                if (pn >= 10) {
                    l->peer_window = pl[1] ? pl[1] : 1;
                    l->peer_maxlen = get16(pl + 2);
                    l->peer_acks = pl[9];
                    sayv("%s: iPhone link %u outstanding, %u bytes", l->name,
                        pl[1], l->peer_maxlen);
                }
                l->last_rx = seq;
                l->synced = 1;
                link_packet(l, 0x40, l->sent_seq, 0, 0, 0);
            }
            if (control & 0x40) {
                l->acked = l->in[6];
                if (!l->normal && l->synced) {
                    l->normal = 1;
                    sayv("%s: link up", l->name);
                    cp_step(10, "CarPlay: the iPhone is checking the car");
                }
            }
            if (control == 0x40 && pn) {
                if (seq == ((l->last_rx + 1) & 0xff)) {
                    l->last_rx = seq;
                    if (session == CONTROL) csm_in(l, pl, pn);
                }
                if (l->peer_acks) link_packet(l, 0x40, l->sent_seq, 0, 0, 0);
            }
        }
        memmove(l->in, l->in + len, l->inn - len);
        l->inn -= len;
    }
}

int iap2_authenticated(void) { return g_authenticated; }
int iap2_carplay_started(void) { return g_carplay_started; }

int iap2_run(const struct iap2_io *io, const struct iap2_carplay *cp, int mode) {
    static const unsigned char marker[6] = {0xff, 0x55, 0x02, 0x00, 0xee, 0x10};
    struct link *l;
    long long last_poll;
    if (!io || !cp || !io->write || !io->read) return -1;
    l = (struct link *)calloc(1, sizeof(*l));
    if (!l) return -1;
    l->io = io;
    l->cp = cp;
    l->mode = mode;
    l->name = "iap2";
    g_authenticated = 0;
    g_carplay_started = 0;
    g_stop_link = 0;
    l->sent_seq = l->acked = 99;
    l->peer_window = 1;
    l->syn_at = ms_now();
    cp_step(9, "CarPlay: connecting to the iPhone");
    if (wire(l, marker, sizeof(marker)) || send_syn(l)) {
        free(l);
        return -1;
    }
    last_poll = ms_now();
    while (!g_stop && !l->failed) {
        unsigned char b[16384];
        const int n = io->read(io->ctx, b, sizeof(b), 300);
        if (n < 0) {
            if (l->authenticated && l->carplay_sent) break;
            sayv("%s: the connection ended", l->name);
            break;
        }
        if (n > 0) {
            if ((unsigned)n > sizeof(l->in) - l->inn) l->inn = 0;
            memcpy(l->in + l->inn, b, (unsigned)n);
            l->inn += (unsigned)n;
            link_in(l);
        }
        if (!l->synced && l->syn_sent && l->syn_sent < 10 &&
            ms_now() - l->syn_at > 5000) {
            send_syn(l);
        }
        /* At most three: more would not help, and each one is a request to
         * start over. */
        if (l->carplay_sent && l->repeats < 3 && cp->start_again &&
            ms_now() - l->start_at >= 2000 &&
            cp->start_again(ms_now(), l->start_at)) {
            ++l->repeats;
            sayv("%s: no connection from the iPhone: asking again (%d)",
                 l->name, l->repeats);
            carplay_start(l);
        }
        if (ms_now() - last_poll > 1000) last_poll = ms_now();
    }
    g_stop_link = 1;
    if (l->authenticated && l->carplay_sent) {
        /* Keep the link alive until the caller closes it; returning while the
         * iPhone still needs iAP2 would also drop the carkit TLS stream. */
    }
    {
        const int ok = l->authenticated && !l->failed;
        sayv("%s: link over%s", l->name, ok ? "" : " (failed)");
        free(l);
        return ok ? 0 : -1;
    }
}
