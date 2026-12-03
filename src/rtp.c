/* ==========================================================================
 * rtp.c — H.264 over RTP/UDP (RFC 3550 + RFC 6184, packetization mode 1)
 * ==========================================================================
 *
 * Input: one access unit (AU) = one encoded frame, in Annex-B format:
 *
 *   00 00 00 01 <NAL> 00 00 00 01 <NAL> ...      (start code + NAL unit)
 *
 * e.g. an IDR frame from our encoder is  [SPS] [PPS] [IDR slice], a normal
 * frame is just [P slice]. Each NAL starts with a 1-byte header:
 *
 *   +---+-----+---------+
 *   | F | NRI |  Type   |   F = 0, NRI = importance (0..3), Type: 7 SPS,
 *   +---+-----+---------+   8 PPS, 5 IDR slice, 1 non-IDR slice, ...
 *    1b   2b     5b
 *
 * Output: RTP packets, each = 12-byte RTP header + payload:
 *
 *   byte 0     V=2, P=0, X=0, CC=0                      -> 0x80
 *   byte 1     M (marker) | PT (payload type, 96)       -> M set on the LAST
 *                                                          packet of a frame
 *   bytes 2-3  sequence number, +1 per packet           (loss detection)
 *   bytes 4-7  timestamp, 90 kHz clock, same for every packet of one frame
 *   bytes 8-11 SSRC, random id of this stream
 *
 * Payload, two cases (RFC 6184 §5.6, §5.8):
 *   - NAL fits in one packet  -> "single NAL unit packet": payload = NAL.
 *   - NAL too big (typical for I/P slices at 720p)
 *     -> "FU-A" fragments. The NAL header is replaced by two bytes:
 *          FU indicator = F|NRI of the NAL, Type = 28 (FU-A)
 *          FU header    = S (first fragment) | E (last) | R=0 | original Type
 *        followed by the next chunk of the NAL body.
 *
 * The receiver (rtph264depay in recv_mac.sh) reverses this and rebuilds the
 * Annex-B stream for the decoder.
 *
 * Copies: none in user space. Each packet is sent with sendmsg() and two
 * iovecs: [our small header] + [pointer into the encoder's bitstream buffer].
 * The kernel assembles the datagram.
 * ========================================================================== */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include "gateway.h"

#define RTP_PT_H264   96     /* dynamic payload type, matches recv_mac.sh   */
#define RTP_CLOCK_HZ  90000  /* RFC 6184: video uses a 90 kHz clock          */
#define NAL_TYPE_FU_A 28

static struct {
    int sock;
    size_t mtu;        /* max RTP payload bytes per packet */
    uint16_t seq;
    uint32_t ssrc;
    rtp_stats_t st;
} R = { .sock = -1 };

static void put_be16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = (uint8_t)v; }
static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24; p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

int rtp_open(const char *host, uint16_t port, size_t mtu_payload)
{
    if (R.sock >= 0 || !host || mtu_payload < 64)
        return -EINVAL;

    char portstr[8];
    snprintf(portstr, sizeof portstr, "%u", port);
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM };
    struct addrinfo *ai = NULL;
    int g = getaddrinfo(host, portstr, &hints, &ai);
    if (g) {
        fprintf(stderr, "rtp: cannot resolve %s: %s\n", host, gai_strerror(g));
        return -EINVAL;
    }

    int s = socket(ai->ai_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s < 0) {
        int e = errno;
        freeaddrinfo(ai);
        return -e;
    }
    /* connect() on UDP sends nothing; it just fixes the destination so we can
     * use sendmsg() without an address every time. */
    if (connect(s, ai->ai_addr, ai->ai_addrlen) < 0) {
        int e = errno;
        fprintf(stderr, "rtp: connect %s:%u failed: %s\n", host, port, strerror(e));
        freeaddrinfo(ai);
        close(s);
        return -e;
    }
    freeaddrinfo(ai);

    /* An IDR frame is ~100+ packets sent back to back; a bigger send buffer
     * absorbs the burst instead of returning EAGAIN. */
    int sndbuf = 1 << 20;
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);

    /* RFC 3550 recommends random initial sequence number and SSRC. */
    if (getrandom(&R.seq, sizeof R.seq, 0) != sizeof R.seq)
        R.seq = (uint16_t)getpid();
    if (getrandom(&R.ssrc, sizeof R.ssrc, 0) != sizeof R.ssrc)
        R.ssrc = (uint32_t)gw_now_ns();

    R.sock = s;
    R.mtu = mtu_payload;
    memset(&R.st, 0, sizeof R.st);
    fprintf(stderr, "rtp: sending H.264 to %s:%u (PT %d, payload <= %zu B, SSRC %08x)\n",
            host, port, RTP_PT_H264, R.mtu, R.ssrc);
    return 0;
}

/* Send one RTP packet: header (+ optional 2-byte FU-A prefix) + payload. */
static void send_packet(uint32_t ts90k, int marker, const uint8_t *prefix, size_t prefix_len,
                        const uint8_t *payload, size_t len)
{
    uint8_t hdr[12 + 2];
    hdr[0] = 0x80;                                         /* V=2 */
    hdr[1] = (uint8_t)((marker ? 0x80 : 0) | RTP_PT_H264); /* M | PT */
    put_be16(hdr + 2, R.seq++);
    put_be32(hdr + 4, ts90k);
    put_be32(hdr + 8, R.ssrc);
    if (prefix_len)
        memcpy(hdr + 12, prefix, prefix_len); /* FU-A indicator + header */

    struct iovec iov[2] = {
        { .iov_base = hdr, .iov_len = 12 + prefix_len },
        { .iov_base = (void *)payload, .iov_len = len },
    };
    struct msghdr msg = { .msg_iov = iov, .msg_iovlen = 2 };
    if (sendmsg(R.sock, &msg, 0) < 0) {
        /* EAGAIN: socket buffer full (Wi-Fi stalled). ECONNREFUSED: the
         * receiver is not running (ICMP port unreachable). Either way we drop
         * the packet and keep going: late video is worse than lost video. */
        R.st.send_errors++;
        return;
    }
    R.st.packets++;
    R.st.bytes += prefix_len + len;
}

static void send_nal(const uint8_t *nal, size_t len, uint32_t ts90k, int last_nal)
{
    if (len == 0)
        return;
    if (len <= R.mtu) {
        /* Single NAL unit packet. */
        send_packet(ts90k, last_nal, NULL, 0, nal, len);
        return;
    }

    /* FU-A: drop the 1-byte NAL header, carry its fields in the FU bytes. */
    const uint8_t nal_hdr = nal[0];
    const uint8_t *p = nal + 1;
    size_t left = len - 1;
    const size_t chunk_max = R.mtu - 2;
    int first = 1;
    while (left > 0) {
        size_t n = left < chunk_max ? left : chunk_max;
        int last = (n == left);
        uint8_t fu[2];
        fu[0] = (uint8_t)((nal_hdr & 0xE0) | NAL_TYPE_FU_A);         /* F|NRI|28  */
        fu[1] = (uint8_t)((first ? 0x80 : 0) | (last ? 0x40 : 0) |   /* S|E|R     */
                          (nal_hdr & 0x1F));                         /* orig type */
        send_packet(ts90k, last_nal && last, fu, 2, p, n);
        R.st.fu_a++;
        p += n;
        left -= n;
        first = 0;
    }
}

/* Find the next Annex-B start code (00 00 01 or 00 00 00 01) at or after p.
 * Returns its position (end if none) and its length in *sc_len. */
static const uint8_t *find_start_code(const uint8_t *p, const uint8_t *end, size_t *sc_len)
{
    for (; p + 3 <= end; p++) {
        if (p[0] == 0 && p[1] == 0) {
            if (p[2] == 1) {
                *sc_len = 3;
                return p;
            }
            if (p + 4 <= end && p[2] == 0 && p[3] == 1) {
                *sc_len = 4;
                return p;
            }
        }
    }
    *sc_len = 0;
    return end;
}

int rtp_send_au(const uint8_t *data, size_t len, uint64_t ts_sensor_ns)
{
    if (R.sock < 0)
        return -EINVAL;

    /* 90 kHz timestamp from the capture time. ns * 9 / 100000 = ns * 90000 / 1e9.
     * Wraps every ~13 h, which RTP handles (32-bit modular arithmetic). */
    const uint32_t ts90k = (uint32_t)((ts_sensor_ns * 9u) / 100000u);
    const uint64_t pkts_before = R.st.packets + R.st.send_errors;

    const uint8_t *end = data + len;
    size_t sc;
    const uint8_t *s = find_start_code(data, end, &sc);
    while (s < end) {
        const uint8_t *nal = s + sc;
        size_t next_sc;
        const uint8_t *next = find_start_code(nal, end, &next_sc);
        send_nal(nal, (size_t)(next - nal), ts90k, next >= end);
        s = next;
        sc = next_sc;
    }
    R.st.aus++;
    return (int)(R.st.packets + R.st.send_errors - pkts_before);
}

void rtp_get_stats(rtp_stats_t *out)
{
    if (out)
        *out = R.st;
}

void rtp_close(void)
{
    if (R.sock >= 0)
        close(R.sock);
    R.sock = -1;
}
