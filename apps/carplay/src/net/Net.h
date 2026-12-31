/* cp-app: socket and CDC-NCM interface shared by the CarPlay protocol modules.
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * On the target the sockets live in the process's own lwIP stack behind
 * the iPhone's NCM link; host tests link NetPosix.c instead.  The car's
 * network stack is never touched.
 */
#ifndef CP_APP_NET_H
#define CP_APP_NET_H

#ifdef __cplusplus
extern "C" {
#endif

struct net_addr {
    unsigned char ip[16]; /* IPv6, or IPv4 in the first 4 bytes (v4 = 1) */
    int v4;
    unsigned short port;
};

int net_init(void);
int net_tcp_listen(unsigned short port, unsigned short *bound);
int net_accept(int s, struct net_addr *peer, int timeout_ms);
int net_recv(int s, void *b, int n, int timeout_ms);
int net_recv_all(int s, void *b, int n, int timeout_ms);
int net_pending(int s);
/* Call after reading: lets the sender have at most about max bytes in flight or
 * unread here, instead of the 64 KB of the stack.  The window shrinks as data
 * arrives, so nothing already offered is refused.  Returns the bytes the sender
 * may send now, -1 if unknown. */
int net_limit_window(int s, int max);
int net_send(int s, const void *b, int n);
void net_send_timeout(int s, int ms);
int net_resent(int s);
void net_shutdown(int s);
int net_udp(unsigned short port, unsigned short *bound);
int net_recvfrom(int s, void *b, int n, int timeout_ms, struct net_addr *from);
int net_sendto(int s, const void *b, int n, const struct net_addr *to);
int net_peer(int s, struct net_addr *a);
void net_close(int s);
const char *net_text(const struct net_addr *a, char *buf, unsigned size);
void net_addr_v4(struct net_addr *a, const unsigned char ip[4],
                 unsigned short port);
int net_addr_get_v4(const struct net_addr *a, unsigned char ip[4]);
void net_set_ttl(int s, int ttl);
int net_tcp_connect(const struct net_addr *to, int timeout_ms);

/* CDC-NCM NTB16 framing and its lwIP interface. */
typedef int (*ncm_send_fn)(void *ctx, const unsigned char *block, unsigned n);
int ncm_start(const unsigned char mac[6], unsigned packet, ncm_send_fn send,
              void *ctx);
void ncm_input(const unsigned char *data, unsigned n);
/* ms_now() when the iPhone first took a frame of ours; 0: not yet. */
long long ncm_opened_ms(void);
/* Whether CarPlayStartSession, last sent at sent_ms, should be sent again:
 * the link is open and the iPhone has been silent on it. */
int ncm_start_again(long long now, long long sent_ms);
/* The rule itself, times in ms (0: never). */
int ncm_start_again_due(long long now, long long sent, long long opened,
                        long long last_syn);
const char *ncm_address(void);
void ncm_pcap(const char *path);

#ifdef __cplusplus
}
#endif

#endif
