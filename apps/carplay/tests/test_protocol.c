/* cp-app host test: iAP2 framing/session, lockdown TCP sequence helper,
 * AirPlay request/response, TLV8, /info plist and loopback /info request.
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "airplay/AirPlay.h"
#include "bplist/Bplist.h"
#include "core/Compat.h"
#include "crypto/Crypto.h"
#include "iap2/Iap2.h"
#include "lockdown/Lockdown.h"
#include "net/Net.h"

static int g_failed, g_checks;
static void check(int ok, const char *what) {
    ++g_checks;
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_failed = 1;
}

/* Fake MFi chip for the protocol tests. */
static const unsigned char FAKE_CERT[] = {0x30, 0x82, 0x01, 0x00, 0xde, 0xad, 0xbe, 0xef};
static unsigned g_signs;
int acp_cert(const unsigned char **cert, unsigned *n) {
    *cert = FAKE_CERT;
    *n = sizeof(FAKE_CERT);
    return 0;
}
int acp_sign(const unsigned char *challenge, unsigned clen,
             unsigned char *sig, unsigned *slen) {
    unsigned i;
    ++g_signs;
    for (i = 0; i < 128; ++i) sig[i] = (unsigned char)(challenge[i % clen] ^ i);
    *slen = 128;
    return 0;
}
int acp_major(void) { return 2; }
int acp_open(void) { return 0; }

static void test_tcp_new_part(void) {
    unsigned skip = 99;
    check(tcp_new_part(100, 50, 100, &skip) == 50 && skip == 0, "tcp new segment");
    check(tcp_new_part(50, 50, 100, &skip) == 0 && skip == 0, "tcp repeat");
    check(tcp_new_part(80, 50, 100, &skip) == 30 && skip == 20, "tcp overlap");
    check(tcp_new_part(101, 50, 100, &skip) == -1, "tcp gap");
    check(tcp_new_part(0xfffffff0u, 0x20, 0xfffffff8u, &skip) == 0x18 &&
              skip == 8,
          "tcp sequence wrap");
}

static void test_bplist_roundtrip(void) {
    struct bp *d = bp_dict(), *back;
    unsigned char *enc;
    unsigned n = 0;
    const char *text;
    bp_set(d, "name", bp_str("Andr\xc3\xa9 \xf0\x9f\x9a\x97"));
    bp_set(d, "width", bp_int(800));
    bp_set(d, "big", bp_uint(0x8000000000000000ULL));
    bp_set(d, "data", bp_data("\x00\x01\x02", 3));
    enc = bp_encode(d, &n);
    back = enc ? bp_decode(enc, n) : 0;
    text = back ? bp_text(back, "name") : 0;
    check(text && !strcmp(text, "Andr\xc3\xa9 \xf0\x9f\x9a\x97"),
          "bplist UTF-8/UTF-16 round-trip");
    check(back && bp_num_or(back, "width", 0) == 800, "bplist integer");
    check(back && bp_get(back, "big") &&
              bp_get(back, "big")->u == 0x8000000000000000ULL,
          "bplist 128-bit integer");
    check(back && bp_get(back, "data") && bp_get(back, "data")->n == 3,
          "bplist data");
    bp_free(back);
    free(enc);
    bp_free(d);
}

/* ---- iAP2 simulated link ---- */

struct fake_link {
    unsigned char queue[8192];
    unsigned qlen, qoff;
    unsigned seq;
    unsigned ident_seen;
    unsigned got_aa01, got_aa03, got_4301;
    int sent_1d00;
    int done;
    long long until; /* keep the link up until then (repeat test) */
};

static void fake_queue_packet(struct fake_link *f, unsigned control,
                              unsigned session, const unsigned char *payload,
                              unsigned n) {
    unsigned char pkt[2048];
    int len = iap2_build_packet(pkt, sizeof(pkt), control, f->seq++, 0, session,
                                payload, n);
    if (len > 0 && f->qlen + (unsigned)len <= sizeof(f->queue)) {
        memcpy(f->queue + f->qlen, pkt, (unsigned)len);
        f->qlen += (unsigned)len;
    }
}

static void fake_queue_csm(struct fake_link *f, unsigned id,
                           const unsigned char *params, unsigned n) {
    unsigned char msg[2048];
    msg[0] = 0x40;
    msg[1] = 0x40;
    put16(msg + 2, n + 6);
    put16(msg + 4, id);
    if (n) memcpy(msg + 6, params, n);
    fake_queue_packet(f, 0x40, 10, msg, n + 6);
}

static int fake_write(void *ctx, const unsigned char *b, unsigned n) {
    struct fake_link *f = (struct fake_link *)ctx;
    struct iap2_packet pk;
    if (n < 9 || b[0] != 0xff || b[1] != 0x5a) return 0;
    if (iap2_parse_packet(b, n, &pk) != 0) return -1;
    if (pk.control & 0x80) { /* our SYN -> answer with iPhone SYN */
        static const unsigned char syn[19] = {1, 4, 0xff, 0xff, 0, 0, 0, 0, 0,
                                              0, 10, 0, 2, 11, 2, 1, 12, 1, 2};
        fake_queue_packet(f, 0x80, 0, syn, sizeof(syn));
        return 0;
    }
    if (pk.control == 0x40 && pk.session == 0 && !f->sent_1d00) {
        f->sent_1d00 = 1;
        fake_queue_csm(f, 0x1d00, 0, 0); /* iPhone asks for identification */
        return 0;
    }
    if (pk.control == 0x40 && pk.session == 10 && pk.payload_n >= 6 &&
        pk.payload[0] == 0x40 && pk.payload[1] == 0x40) {
        const unsigned id = get16(pk.payload + 4);
        const unsigned char *params = pk.payload + 6;
        const unsigned pn = pk.payload_n - 6;
        unsigned l;
        const unsigned char *v;
        if (id == 0x1d01) {
            ++f->ident_seen;
            v = iap2_param_find(params, pn, 16, &l);
            check(v != 0, "iAP2 identification has USBHostTransport");
            fake_queue_csm(f, 0x1d02, 0, 0); /* accepted */
            fake_queue_csm(f, 0xaa00, 0, 0); /* request MFi certificate */
        } else if (id == 0xaa01) {
            v = iap2_param_find(params, pn, 0, &l);
            check(v && l == sizeof(FAKE_CERT) && !memcmp(v, FAKE_CERT, l),
                  "iAP2 sends chip certificate");
            f->got_aa01 = 1;
            {
                unsigned char ch[20], param[64];
                unsigned pn;
                memset(ch, 0x5a, sizeof(ch));
                pn = iap2_param_put(param, 0, 0, ch, sizeof(ch));
                fake_queue_csm(f, 0xaa02, param, pn);
            }
        } else if (id == 0xaa03) {
            f->got_aa03 = 1;
            check(pn >= 128, "iAP2 sends MFi signature");
            fake_queue_csm(f, 0xaa05, 0, 0); /* authentication succeeded */
        } else if (id == 0xae03 && f->got_aa01 && f->got_aa03) {
            /* Answer CarPlayAvailability (0x4300) with USB available=1. */
            static const unsigned char av[] = {0, 5, 0, 0, 0, 1};
            fake_queue_csm(f, 0x4300, av, sizeof(av));
        } else if (id == 0x4301) {
            ++f->got_4301;
            v = iap2_param_find(params, pn, 0, &l);
            check(v && iap2_param_find(v, l, 0, &l) != 0,
                  "CarPlayStartSession contains address group");
            check(pn >= 4, "CarPlayStartSession params present");
            check(strstr((const char *)params, "fe80::1") != 0 ||
                      iap2_param_find(params, pn, 3, &l) != 0,
                  "CarPlayStartSession MAC/parameters");
            if (!f->until) f->done = 1;
        }
    }
    return 0;
}

static int fake_read(void *ctx, unsigned char *b, unsigned n, unsigned ms) {
    struct fake_link *f = (struct fake_link *)ctx;
    (void)ms;
    if (f->qoff >= f->qlen) {
        if (f->done) return -1;
        if (f->until) {
            sleep_ms(5);
            return ms_now() < f->until ? 0 : -1;
        }
        static int spins;
        if (++spins > 10000) return -1;
        return 0;
    }
    {
        unsigned k = f->qlen - f->qoff;
        if (k > n) k = n;
        memcpy(b, f->queue + f->qoff, k);
        f->qoff += k;
        return (int)k;
    }
}

static int always_again(long long now, long long sent) {
    return now > sent;
}

static void test_iap2(void) {
    unsigned char pkt[64], params[1024];
    struct iap2_packet out;
    struct fake_link f;
    struct iap2_io io = {fake_write, fake_read, &f};
    struct iap2_carplay cp = {"fe80::1", 7000, "02:11:22:33:44:55",
                              "00112233445566778899aabbccddeeff", "950.7.1", 4,
                              0, 1};
    int n, r;
    memset(&f, 0, sizeof(f));
    check(iap2_build_packet(pkt, sizeof(pkt), 0x40, 5, 4, 10, 0, 0) > 0 &&
              pkt[0] == 0xff && pkt[1] == 0x5a,
          "iAP2 packet header");
    check(iap2_parse_packet(pkt, 9, &out) == 0 && out.seq == 5 &&
              out.session == 10 && out.payload_n == 0,
          "iAP2 packet parse");
    pkt[8] ^= 1;
    check(iap2_parse_packet(pkt, 9, &out) != 0, "iAP2 bad checksum rejected");
    n = iap2_build_identification(&cp, params, sizeof(params), 0);
    check(n > 100 && iap2_param_find(params, (unsigned)n, 0, &(unsigned){0}) &&
              iap2_param_find(params, (unsigned)n, 16, &(unsigned){0}) &&
              iap2_param_find(params, (unsigned)n, 18, &(unsigned){0}),
          "iAP2 identification groups");
    n = iap2_build_carplay_start(&cp, params, sizeof(params));
    check(n > 30 && iap2_param_find(params, (unsigned)n, 3, &(unsigned){0}) &&
              iap2_param_find(params, (unsigned)n, 4, &(unsigned){0}) &&
              iap2_param_find(params, (unsigned)n, 5, &(unsigned){0}),
          "iAP2 CarPlayStartSession groups");
    r = iap2_run(&io, &cp, IAP2_WIRED);
    check(r == 0, "iAP2 simulated wired session authenticates and starts");
    check(iap2_authenticated() && iap2_carplay_started(),
          "iAP2 status flags");
    check(f.ident_seen && f.got_aa01 && f.got_aa03 && f.got_4301,
          "iAP2 exchange reached CarPlayStartSession");
    check(f.got_4301 == 1, "iAP2 CarPlayStartSession sent once by default");
    memset(&f, 0, sizeof(f));
    f.until = ms_now() + 9500;
    cp.start_again = always_again;
    r = iap2_run(&io, &cp, IAP2_WIRED);
    check(r == 0 && f.got_4301 == 4,
          "iAP2 CarPlayStartSession repeated three times at most");
}

/* ---- AirPlay helpers and /info ---- */

static void test_airplay(void) {
    static const char req[] =
        "GET /info RTSP/1.0\r\nCSeq: 7\r\nContent-Length: 3\r\n\r\nabc";
    struct airplay_request q;
    struct airplay_response a;
    unsigned char *wire;
    unsigned wn = 0;
    int used = airplay_parse_request((const unsigned char *)req, sizeof(req) - 1, &q);
    check(used == (int)(sizeof(req) - 1) && !strcmp(q.method, "GET") &&
              !strcmp(q.path, "/info") && q.has_cseq && q.cseq == 7 &&
              q.body_n == 3 && !memcmp(q.body, "abc", 3),
          "AirPlay request parse");
    memset(&a, 0, sizeof(a));
    a.status = 200;
    a.type = "application/x-apple-binary-plist";
    a.body = (unsigned char *)"xyz";
    a.body_n = 3;
    wire = airplay_build_response(&q, &a, &wn);
    check(wire && wn > 20 && strstr((char *)wire, "RTSP/1.0 200 OK") &&
              strstr((char *)wire, "CSeq: 7") &&
              strstr((char *)wire, "Content-Length: 3"),
          "AirPlay response build");
    free(wire);

    /* TLV8 fragmentation */
    {
        unsigned char longval[300], buf[700], got[400];
        unsigned at = 0;
        memset(longval, 0xab, sizeof(longval));
        airplay_tlv_put(buf, &at, 3, longval, sizeof(longval));
        check(at == 2 + 255 + 2 + 45, "TLV8 fragments at 255 bytes");
        check(airplay_tlv_get(buf, at, 3, got, sizeof(got)) == 300 &&
                  !memcmp(got, longval, 300),
              "TLV8 reassembles fragments");
        unsigned char small[8];
        unsigned sat = 0;
        airplay_tlv_put(small, &sat, 6, (const unsigned char *)"\x02", 1);
        check(airplay_tlv_get(small, sat, 6, got, sizeof(got)) == 1,
              "TLV8 small item");
    }

    /* /info plist */
    {
        struct bp *info = airplay_build_info_plist();
        unsigned char *enc;
        unsigned n = 0;
        struct bp *back;
        const struct bp *displays, *d, *area, *hids, *touch;
        enc = bp_encode(info, &n);
        back = enc ? bp_decode(enc, n) : 0;
        check(back != 0, "AirPlay /info bplist decodes");
        if (back) {
            displays = bp_get(back, "displays");
            d = displays && displays->n ? displays->items[0] : 0;
            check(d && bp_num_or(d, "widthPixels", 0) == 800 &&
                      bp_num_or(d, "heightPixels", 0) == 480,
                  "/info display is 800x480");
            check(d && bp_num_or(d, "features", 0) == 0x08 &&
                      bp_num_or(d, "primaryInputDevice", 0) == 1,
                  "/info advertises high-fidelity touch screen");
            area = d ? bp_get(d, "viewAreas") : 0;
            check(area && area->n &&
                      bp_num_or(area->items[0], "widthPixels", 0) == 800 &&
                      bp_num_or(area->items[0], "heightPixels", 0) == 480,
                  "/info view area 800x480");
            hids = bp_get(back, "hidDevices");
            touch = 0;
            if (hids && hids->type == BP_ARRAY)
                for (unsigned i = 0; i < hids->n; ++i) {
                    const char *uuid = bp_text(hids->items[i], "uuid");
                    if (uuid && !strcmp(uuid, "2a2a2a2e")) touch = hids->items[i];
                }
            check(touch && bp_get(touch, "hidDescriptor") &&
                      bp_get(touch, "hidDescriptor")->n > 10,
                  "/info declares touch HID descriptor");
            check(bp_num_or(back, "rightHandDrive", -1) == 0 &&
                      bp_text(back, "sourceVersion") &&
                      !strcmp(bp_text(back, "sourceVersion"), "950.7.1"),
                  "/info sourceVersion and drive side");
        }
        bp_free(back);
        free(enc);
        bp_free(info);
    }

    /* CP_PICTURE: a smaller picture, with the touch range to match. */
    {
        const struct cp_options saved = g_opt;
        struct bp *info;
        const struct bp *d, *area, *touch = 0, *hids, *desc;
        setenv("CP_PICTURE", "640x384", 1);
        cpCompatInit();
        info = airplay_build_info_plist();
        d = bp_get(info, "displays")->items[0];
        area = bp_get(d, "viewAreas")->items[0];
        check(bp_num_or(d, "widthPixels", 0) == 640 &&
                  bp_num_or(d, "heightPixels", 0) == 384 &&
                  bp_num_or(d, "widthPhysical", 0) == 135 &&
                  bp_num_or(d, "heightPhysical", 0) == 81 &&
                  bp_num_or(area, "widthPixels", 0) == 640 &&
                  bp_num_or(area, "heightPixels", 0) == 384,
              "CP_PICTURE changes display and view area");
        hids = bp_get(info, "hidDevices");
        for (unsigned i = 0; i < hids->n; ++i) {
            const char *uuid = bp_text(hids->items[i], "uuid");
            if (uuid && !strcmp(uuid, "2a2a2a2e")) touch = hids->items[i];
        }
        desc = touch ? bp_get(touch, "hidDescriptor") : 0;
        {
            static const unsigned char x[] = {0x09, 0x30, 0x15, 0x00, 0x26, 0x80, 0x02},
                                       y[] = {0x09, 0x31, 0x15, 0x00, 0x26, 0x80, 0x01};
            check(desc && desc->n == 62 &&
                      !memcmp(desc->d + 34, x, sizeof(x)) &&
                      !memcmp(desc->d + 47, y, sizeof(y)),
                  "touch range is 640x384");
        }
        bp_free(info);
        g_opt = saved;
        setenv("CP_PICTURE", "100x9999", 1);
        cpCompatInit();
        check(g_opt.width == 800 && g_opt.height == 480,
              "nonsense in CP_PICTURE is ignored");
        unsetenv("CP_PICTURE");
    }

    /* Full loopback /info request through the AirPlay listener. */
    {
        struct net_addr addr;
        unsigned char resp[8192];
        int n, fd;
        unsigned short port = 17321;
        g_opt.state_dir = "/tmp/opencode/cp-test-state";
        g_stop = 0;
        cp_random_init();
        check(airplay_start(port, 0) == 0, "AirPlay loopback listener starts");
        sleep_ms(80);
        memset(&addr, 0, sizeof(addr));
        net_addr_v4(&addr, (const unsigned char *)"\x7f\x00\x00\x01", port);
        fd = net_tcp_connect(&addr, 1000);
        check(fd >= 0, "AirPlay loopback connect");
        if (fd >= 0) {
            static const char get[] =
                "GET /info RTSP/1.0\r\nCSeq: 42\r\n\r\n";
            check(net_send(fd, get, sizeof(get) - 1) == 0,
                  "AirPlay loopback request sent");
            n = net_recv(fd, resp, sizeof(resp) - 1, 2000);
            if (n > 0) {
                resp[n] = 0;
                check(strstr((char *)resp, "200 OK") &&
                          strstr((char *)resp, "CSeq: 42") &&
                          strstr((char *)resp, "application/x-apple-binary-plist"),
                      "AirPlay /info HTTP response");
                {
                    const unsigned char *body =
                        (const unsigned char *)strstr((char *)resp, "\r\n\r\n");
                    struct bp *info = 0;
                    if (body) {
                        body += 4;
                        info = bp_decode(body, (unsigned)(resp + n - body));
                    }
                    check(info && bp_num_or(info, "statusFlags", -1) == 4,
                          "AirPlay /info response plist");
                    bp_free(info);
                }
            } else {
                check(0, "AirPlay loopback response received");
            }
            net_close(fd);
        }
        g_stop = 1;
        airplay_stop();
        sleep_ms(50);
    }
}

int main(void) {
    cpCompatInit();
    g_opt.state_dir = "/tmp/opencode/cp-test-state";
    test_tcp_new_part();
    test_bplist_roundtrip();
    test_iap2();
    test_airplay();
    printf("%s (%d checks)\n",
           g_failed ? "test_protocol: FAILED" : "test_protocol: OK", g_checks);
    return g_failed;
}
