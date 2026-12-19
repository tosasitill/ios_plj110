/* plj110_usb_mux.h - device-side Apple USB multiplexor (usbmux) protocol engine.
 *
 * Pure protocol logic: no kernel, socket or USB dependencies. The kernel
 * glue (plj110_usb_mux.inc) feeds it USB bulk-OUT bytes, transmits the packets
 * it emits as single USB bulk-IN transfers, and bridges each accepted
 * connection to a loopback TCP service (lockdownd:62078 and the ports it
 * hands out via StartService).
 *
 * Wire behaviour is implemented from the libimobiledevice usbmuxd sources
 * (device.c / usb.c), recovered 2026-11-27, which define the de-facto
 * protocol every host implementation (macOS usbmuxd, libusbmuxd, i4Tools)
 * speaks with a stock iPhone:
 *  - Packet framing: {protocol,length} big-endian; at protocol version 2
 *    the header grows {magic=0xfeedface, tx_seq, rx_seq}. The host sends
 *    VERSION first (8-byte header), the device replies VERSION with the
 *    8-byte header; the version payload is struct version_header
 *    {major, minor, padding} = 12 bytes, so a version packet is 20 bytes
 *    in total and the daemon drops shorter ones as "version packet too
 *    small". For major 2 the host then sends SETUP (protocol 2,
 *    payload 0x07) and all later packets use 16-byte headers.
 *  - The host matches VID 0x05AC and an interface of class 0xFF /
 *    subclass 0xFE / protocol 2 with exactly two bulk endpoints.
 *  - Inside, a mini-TCP: the host initiates every connection with SYN
 *    (seq 0). The device must answer exactly SYN|ACK, or RST to refuse.
 *    Data packets carry the ACK flag only; close is RST. The host ACKs
 *    bytes only once its client has consumed them and never retransmits
 *    payload (USB bulk is the reliable layer), so this engine sends each
 *    byte exactly once, in order, paced by the host's window and ACKs.
 *  - Every device->host mux packet must occupy exactly one USB transfer
 *    (short-packet terminated), so packets are capped at one 4096-byte
 *    GPD: 16 (mux) + 20 (TCP) + 4060 payload.
 */
#ifndef PLJ110_USB_MUX_H
#define PLJ110_USB_MUX_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PLJ110_MUX_MAX_PACKET   49168u  /* host USB_MTU is 49152; +16 slack */
#define PLJ110_MUX_CONNS        4
#define PLJ110_MUX_RX_WINDOW    32768u  /* bytes; wire th_win is this >> 8 */
#define PLJ110_MUX_TXBUF        16384u
#define PLJ110_MUX_SEG_PAYLOAD  4060u   /* 4096 - 16 mux - 20 TCP */
#define PLJ110_MUX_STALL_MS     30000u  /* unacked-data stall before RST */

#define PLJ110_MUX_PROTO_VERSION 0u
#define PLJ110_MUX_PROTO_CONTROL 1u
#define PLJ110_MUX_PROTO_SETUP   2u
#define PLJ110_MUX_PROTO_TCP     6u

#define PLJ110_MUX_TH_FIN 0x01u
#define PLJ110_MUX_TH_SYN 0x02u
#define PLJ110_MUX_TH_RST 0x04u
#define PLJ110_MUX_TH_ACK 0x10u

struct plj110_mux_ops {
    /* Transmit one complete mux packet; returns n when queued, <=0 when
     * the transport cannot take it now (engine retries control packets
     * from its pending slot and data from its TX buffer). */
    int (*tx_packet)(void *ctx, const uint8_t *bytes, uint32_t n);
    /* Open a loopback connection to a service port; >=0 handle, <0 refuse. */
    int (*local_open)(void *ctx, uint16_t dport);
    /* Push received bytes into the local connection; returns bytes
     * consumed (0 = would block, <0 = local error). */
    int (*local_send)(void *ctx, int handle, const uint8_t *bytes, uint32_t n);
    void (*local_close)(void *ctx, int handle);
};

struct plj110_mux_conn {
    uint8_t used;
    uint8_t established;
    uint8_t peer_closed;   /* host sent FIN (defensive; protocol uses RST) */
    uint8_t local_eof;     /* local service closed its side */
    int handle;
    uint16_t sport;        /* host ephemeral port */
    uint16_t dport;        /* service port */
    uint32_t isn;          /* our initial sequence number */
    uint32_t rx_base;      /* host_isn + 1: seq of first data byte */
    uint32_t rx_expect;    /* next host seq accepted into pend */
    uint32_t tx_next;      /* next seq we assign (includes SYN's 1) */
    uint32_t tx_ackd;      /* latest cumulative ACK from the host */
    uint32_t host_win;     /* host's latest advertised window, bytes */
    uint32_t last_ack_sent;
    uint64_t last_progress_ms;
    uint8_t pend[PLJ110_MUX_RX_WINDOW];  /* host->local, not yet consumed */
    uint32_t pend_head, pend_len;
    uint8_t txbuf[PLJ110_MUX_TXBUF];     /* local->host, not yet packetized */
    uint32_t tx_head, tx_len;
};

struct plj110_mux_engine {
    struct plj110_mux_ops ops;
    void *ctx;
    uint8_t state;         /* 0 wait-version, 1 wait-setup, 2 active */
    uint8_t version;       /* negotiated major: 1 or 2 */
    uint16_t tx_seq;
    uint16_t last_rx_seq;
    uint32_t isn_counter;
    uint64_t now_ms;
    uint8_t rxbuf[PLJ110_MUX_MAX_PACKET + 16];
    uint32_t rx_len;
    uint8_t pend_pkt[64];  /* one unsent control packet awaiting transport */
    uint32_t pend_pkt_len;
    struct plj110_mux_conn conns[PLJ110_MUX_CONNS];
    uint32_t stat_version, stat_setup, stat_bad_magic, stat_framing;
    uint32_t stat_control, stat_syn, stat_refused, stat_rst_in, stat_rst_out;
    uint64_t stat_bytes_in, stat_bytes_out;
};

static inline uint16_t plj110_mux_rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static inline uint32_t plj110_mux_rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
        ((uint32_t)p[2] << 8) | p[3];
}
static inline void plj110_mux_wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v;
}
static inline void plj110_mux_wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

static inline uint32_t plj110_mux_hdr_size(const struct plj110_mux_engine *e)
{
    return e->version == 2 ? 16u : 8u;
}
static inline uint32_t plj110_mux_ack_value(const struct plj110_mux_conn *c)
{
    /* Bytes the local service has consumed = received minus pending. */
    return c->rx_base + (c->rx_expect - c->rx_base) - c->pend_len;
}

static inline void plj110_mux_init(struct plj110_mux_engine *e,
    const struct plj110_mux_ops *ops, void *ctx, uint32_t isn_seed)
{
    memset(e, 0, sizeof(*e));
    e->ops = *ops;
    e->ctx = ctx;
    e->isn_counter = isn_seed & 0x7fffffff;
}

static inline void plj110_mux_conn_free(struct plj110_mux_engine *e,
    struct plj110_mux_conn *c)
{
    if (c->used && c->handle >= 0)
        e->ops.local_close(e->ctx, c->handle);
    memset(c, 0, sizeof(*c));
    c->handle = -1;
}

/* Drop all protocol state (USB bus reset / cable disconnect). Local
 * connections are closed through the ops callback. */
static inline void plj110_mux_reset(struct plj110_mux_engine *e)
{
    for (unsigned i = 0; i < PLJ110_MUX_CONNS; i++)
        if (e->conns[i].used)
            plj110_mux_conn_free(e, &e->conns[i]);
    e->state = 0;
    e->version = 0;
    e->tx_seq = 0;
    e->last_rx_seq = 0;
    e->rx_len = 0;
    e->pend_pkt_len = 0;
}

/* Build one mux packet into out (caller provides 4096 bytes) and return
 * its total length. Stamps sequence fields at protocol version 2. */
static inline uint32_t plj110_mux_build(struct plj110_mux_engine *e, uint32_t proto,
    const uint8_t *payload, uint32_t n, uint8_t *out)
{
    uint32_t hdr = plj110_mux_hdr_size(e);
    plj110_mux_wr32(out + 0, proto);
    plj110_mux_wr32(out + 4, hdr + n);
    if (hdr == 16) {
        plj110_mux_wr32(out + 8, 0xfeedfaceu);
        plj110_mux_wr16(out + 12, e->tx_seq++);
        plj110_mux_wr16(out + 14, e->last_rx_seq);
    }
    if (n)
        memcpy(out + hdr, payload, n);
    return hdr + n;
}

/* Send a small control packet (version reply, SYN/ACK, ACK, RST). If the
 * transport is busy the packet is stashed and retried by plj110_mux_pump();
 * control packets are <= 64 bytes by construction. */
static inline void plj110_mux_send_ctrl(struct plj110_mux_engine *e, uint32_t proto,
    const uint8_t *payload, uint32_t n)
{
    uint8_t pkt[64];
    uint32_t total = plj110_mux_build(e, proto, payload, n, pkt);
    if (total > sizeof(pkt))
        return;
    if (e->pend_pkt_len) {
        if (e->ops.tx_packet(e->ctx, e->pend_pkt, e->pend_pkt_len) > 0)
            e->pend_pkt_len = 0;
        else
            return; /* keep the older packet; drop this one (ACKs coalesce) */
    }
    if (e->ops.tx_packet(e->ctx, pkt, (int)total) <= 0) {
        memcpy(e->pend_pkt, pkt, total);
        e->pend_pkt_len = total;
    }
}

/* Emit one payload-free TCP packet (SYN/ACK, ACK, RST). Data packets are
 * built by plj110_mux_pump(), which must see transport refusals so it can
 * retry from the TX buffer. */
static inline void plj110_mux_send_tcp(struct plj110_mux_engine *e,
    uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack,
    uint8_t flags, uint32_t window, const uint8_t *payload, uint32_t n)
{
    uint8_t tcp[20];
    (void)payload;
    (void)n;
    plj110_mux_wr16(tcp + 0, sport);
    plj110_mux_wr16(tcp + 2, dport);
    plj110_mux_wr32(tcp + 4, seq);
    plj110_mux_wr32(tcp + 8, ack);
    tcp[12] = 5 << 4;
    tcp[13] = flags;
    plj110_mux_wr16(tcp + 14, (uint16_t)(window >> 8));
    plj110_mux_wr16(tcp + 16, 0); /* checksum: unused by the host daemon */
    plj110_mux_wr16(tcp + 18, 0);
    plj110_mux_send_ctrl(e, PLJ110_MUX_PROTO_TCP, tcp, 20);
}

static inline void plj110_mux_send_rst(struct plj110_mux_engine *e,
    uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack)
{
    plj110_mux_send_tcp(e, sport, dport, seq, ack, PLJ110_MUX_TH_RST | PLJ110_MUX_TH_ACK,
        0, NULL, 0);
    e->stat_rst_out++;
}

static inline struct plj110_mux_conn *plj110_mux_find(struct plj110_mux_engine *e,
    uint16_t sport, uint16_t dport)
{
    for (unsigned i = 0; i < PLJ110_MUX_CONNS; i++)
        if (e->conns[i].used && e->conns[i].sport == sport &&
            e->conns[i].dport == dport)
            return &e->conns[i];
    return NULL;
}

static inline struct plj110_mux_conn *plj110_mux_find_handle(
    struct plj110_mux_engine *e, int handle)
{
    for (unsigned i = 0; i < PLJ110_MUX_CONNS; i++)
        if (e->conns[i].used && e->conns[i].handle == handle)
            return &e->conns[i];
    return NULL;
}

static inline void plj110_mux_handle_syn(struct plj110_mux_engine *e,
    uint16_t sport, uint16_t dport, uint32_t seq, uint32_t win)
{
    struct plj110_mux_conn *c = plj110_mux_find(e, sport, dport);
    if (c) {
        /* Retransmitted SYN for a pending connection: resend SYN/ACK. */
        if (!c->established)
            plj110_mux_send_tcp(e, c->dport, c->sport, c->isn, c->rx_base,
                PLJ110_MUX_TH_SYN | PLJ110_MUX_TH_ACK, PLJ110_MUX_RX_WINDOW, NULL, 0);
        return;
    }
    e->stat_syn++;
    int handle = e->ops.local_open(e->ctx, dport);
    if (handle < 0) {
        e->stat_refused++;
        plj110_mux_send_rst(e, dport, sport, 0, seq + 1);
        return;
    }
    struct plj110_mux_conn *slot = NULL;
    for (unsigned i = 0; i < PLJ110_MUX_CONNS; i++)
        if (!e->conns[i].used) { slot = &e->conns[i]; break; }
    if (!slot) {
        e->ops.local_close(e->ctx, handle);
        e->stat_refused++;
        plj110_mux_send_rst(e, dport, sport, 0, seq + 1);
        return;
    }
    memset(slot, 0, sizeof(*slot));
    slot->used = 1;
    slot->handle = handle;
    slot->sport = sport;
    slot->dport = dport;
    slot->isn = e->isn_counter;
    e->isn_counter += 0x10000u;
    slot->rx_base = seq + 1;
    slot->rx_expect = seq + 1;
    slot->tx_next = slot->isn;
    slot->tx_ackd = slot->isn;
    slot->host_win = win;
    slot->last_ack_sent = slot->rx_base;
    slot->last_progress_ms = e->now_ms;
    plj110_mux_send_tcp(e, dport, sport, slot->isn, slot->rx_base,
        PLJ110_MUX_TH_SYN | PLJ110_MUX_TH_ACK, PLJ110_MUX_RX_WINDOW, NULL, 0);
    slot->tx_next = slot->isn + 1;
}

static inline void plj110_mux_handle_tcp(struct plj110_mux_engine *e,
    const uint8_t *p, uint32_t n)
{
    if (n < 20)
        return;
    uint16_t sport = plj110_mux_rd16(p + 0), dport = plj110_mux_rd16(p + 2);
    uint32_t seq = plj110_mux_rd32(p + 4), ack = plj110_mux_rd32(p + 8);
    uint32_t off = (uint32_t)(p[12] >> 4) * 4;
    uint8_t flags = p[13];
    uint32_t win = (uint32_t)plj110_mux_rd16(p + 14) << 8;
    if (off < 20 || off > n)
        return;
    const uint8_t *payload = p + off;
    uint32_t plen = n - off;
    struct plj110_mux_conn *c = plj110_mux_find(e, sport, dport);

    if (flags & PLJ110_MUX_TH_RST) {
        if (c) {
            e->stat_rst_in++;
            plj110_mux_conn_free(e, c);
        }
        return;
    }
    if ((flags & PLJ110_MUX_TH_SYN) && !(flags & PLJ110_MUX_TH_ACK)) {
        plj110_mux_handle_syn(e, sport, dport, seq, win);
        return;
    }
    if (!c) {
        /* Data/ACK for a connection we no longer have: reset it. */
        plj110_mux_send_rst(e, dport, sport, (flags & PLJ110_MUX_TH_ACK) ? ack : 0,
            (flags & PLJ110_MUX_TH_ACK) ? seq + plen : 0);
        return;
    }
    c->host_win = win;
    if ((int32_t)(ack - c->tx_ackd) > 0 && (int32_t)(ack - c->tx_next) <= 0) {
        c->tx_ackd = ack;
        c->last_progress_ms = e->now_ms;
    }
    if (!c->established && (flags & PLJ110_MUX_TH_ACK) && ack == c->isn + 1)
        c->established = 1;
    if (plen) {
        uint32_t skip = 0;
        if ((int32_t)(seq - c->rx_expect) < 0)
            skip = c->rx_expect - seq; /* retransmission overlap */
        if (skip < plen && (int32_t)(seq + skip - c->rx_expect) == 0) {
            uint32_t want = plen - skip;
            if (c->pend_head + c->pend_len + want > PLJ110_MUX_RX_WINDOW) {
                memmove(c->pend, c->pend + c->pend_head, c->pend_len);
                c->pend_head = 0;
            }
            if (c->pend_len + want <= PLJ110_MUX_RX_WINDOW) {
                memcpy(c->pend + c->pend_head + c->pend_len,
                    payload + skip, want);
                c->pend_len += want;
                c->rx_expect += want;
                e->stat_bytes_in += want;
            }
        }
    }
    if (flags & PLJ110_MUX_TH_FIN)
        c->peer_closed = 1;
}

static inline void plj110_mux_process_packet(struct plj110_mux_engine *e,
    const uint8_t *pkt, uint32_t n)
{
    uint32_t proto = plj110_mux_rd32(pkt + 0);
    uint32_t hdr = e->state == 0 ? 8u : plj110_mux_hdr_size(e);
    if (n < hdr)
        return;
    if (e->version == 2) {
        if (plj110_mux_rd32(pkt + 8) != 0xfeedfaceu) {
            e->stat_bad_magic++;
            return;
        }
        e->last_rx_seq = plj110_mux_rd16(pkt + 12);
    }
    const uint8_t *payload = pkt + hdr;
    uint32_t plen = n - hdr;

    if (e->state == 0) {
        if (proto != PLJ110_MUX_PROTO_VERSION || plen < 8)
            return;
        uint32_t major = plj110_mux_rd32(payload + 0);
        /* The version payload is the daemon's struct version_header:
         * {major, minor, padding} = 12 bytes. The daemon enforces a
         * minimum version packet of 8 + 12 = 20 bytes and discards
         * shorter replies as "version packet too small", so the reply
         * must carry the padding word even though it is never read. */
        uint8_t reply[12];
        plj110_mux_wr32(reply + 0, major == 2 ? 2u : 1u);
        plj110_mux_wr32(reply + 4, 0);
        plj110_mux_wr32(reply + 8, 0);
        /* The version reply always uses the 8-byte header: the host is
         * still parsing at version 0 when it reads it. Build it manually
         * instead of plj110_mux_build(). */
        uint8_t pkt20[20];
        plj110_mux_wr32(pkt20 + 0, PLJ110_MUX_PROTO_VERSION);
        plj110_mux_wr32(pkt20 + 4, 20);
        memcpy(pkt20 + 8, reply, 12);
        if (e->ops.tx_packet(e->ctx, pkt20, 20) <= 0) {
            memcpy(e->pend_pkt, pkt20, 20);
            e->pend_pkt_len = 20;
        }
        e->stat_version++;
        if (major == 2) {
            e->version = 2;
            e->state = 1; /* wait for SETUP */
        } else {
            e->version = 1;
            e->state = 2;
        }
        return;
    }
    if (proto == PLJ110_MUX_PROTO_SETUP) {
        if (e->state == 1) {
            e->state = 2;
            e->stat_setup++;
        }
        return;
    }
    if (proto == PLJ110_MUX_PROTO_CONTROL) {
        e->stat_control++;
        return;
    }
    if (proto == PLJ110_MUX_PROTO_TCP && e->state == 2)
        plj110_mux_handle_tcp(e, payload, plen);
    /* Anything else (incl. duplicate VERSION) is dropped. */
}

/* Feed host->device USB bytes (arbitrary chunking). */
static inline void plj110_mux_feed(struct plj110_mux_engine *e,
    const uint8_t *bytes, uint32_t n)
{
    while (n) {
        uint32_t room = sizeof(e->rxbuf) - e->rx_len;
        uint32_t take = n < room ? n : room;
        memcpy(e->rxbuf + e->rx_len, bytes, take);
        e->rx_len += take;
        bytes += take;
        n -= take;
        for (;;) {
            if (e->rx_len < 8)
                break;
            uint32_t total = plj110_mux_rd32(e->rxbuf + 4);
            uint32_t hdr = e->state == 0 ? 8u : plj110_mux_hdr_size(e);
            if (total < hdr || total > PLJ110_MUX_MAX_PACKET) {
                /* Unrecoverable framing: drop the buffer. In practice
                 * USB transfers keep packets aligned; this is a guard. */
                e->stat_framing++;
                e->rx_len = 0;
                break;
            }
            if (e->rx_len < total)
                break;
            plj110_mux_process_packet(e, e->rxbuf, total);
            memmove(e->rxbuf, e->rxbuf + total, e->rx_len - total);
            e->rx_len -= total;
        }
        if (take == 0)
            break; /* rxbuf full of one incomplete packet: wait for pump */
    }
}

/* Close a connection toward the host with RST (the protocol's only close)
 * and free it. */
static inline void plj110_mux_close_conn(struct plj110_mux_engine *e,
    struct plj110_mux_conn *c, int send_rst)
{
    if (send_rst)
        plj110_mux_send_rst(e, c->dport, c->sport, c->tx_next,
            plj110_mux_ack_value(c));
    plj110_mux_conn_free(e, c);
}

/* Drive delivery, ACKs, data segmentation and connection teardown.
 * Call on every worker pass with a millisecond clock. */
static inline void plj110_mux_pump(struct plj110_mux_engine *e, uint64_t now_ms)
{
    e->now_ms = now_ms;
    if (e->pend_pkt_len &&
        e->ops.tx_packet(e->ctx, e->pend_pkt, e->pend_pkt_len) > 0)
        e->pend_pkt_len = 0;

    for (unsigned i = 0; i < PLJ110_MUX_CONNS; i++) {
        struct plj110_mux_conn *c = &e->conns[i];
        if (!c->used)
            continue;

        /* Deliver pending host->local bytes; ACK follows consumption. */
        while (c->pend_len) {
            int sent = e->ops.local_send(e->ctx, c->handle,
                c->pend + c->pend_head, c->pend_len);
            if (sent < 0) {
                plj110_mux_close_conn(e, c, 1);
                break;
            }
            if (sent == 0)
                break;
            c->pend_head += (uint32_t)sent;
            c->pend_len -= (uint32_t)sent;
            if (!c->pend_len)
                c->pend_head = 0;
        }
        if (!c->used)
            continue;

        /* Cumulative ACK whenever consumption advanced. */
        uint32_t ack = plj110_mux_ack_value(c);
        if (ack != c->last_ack_sent) {
            plj110_mux_send_tcp(e, c->dport, c->sport, c->tx_next, ack,
                PLJ110_MUX_TH_ACK, PLJ110_MUX_RX_WINDOW - c->pend_len, NULL, 0);
            c->last_ack_sent = ack;
        }

        /* Segment local->host data, paced by the host window and ACKs.
         * Each byte is sent exactly once; nothing is retransmitted. */
        while (c->tx_len) {
            uint32_t unacked = c->tx_next - c->tx_ackd;
            if (unacked >= c->host_win)
                break;
            uint32_t seg = c->tx_len;
            if (seg > PLJ110_MUX_SEG_PAYLOAD)
                seg = PLJ110_MUX_SEG_PAYLOAD;
            if (seg > c->host_win - unacked)
                seg = c->host_win - unacked;
            uint8_t tcp[20 + PLJ110_MUX_SEG_PAYLOAD];
            plj110_mux_wr16(tcp + 0, c->dport);
            plj110_mux_wr16(tcp + 2, c->sport);
            plj110_mux_wr32(tcp + 4, c->tx_next);
            plj110_mux_wr32(tcp + 8, ack);
            tcp[12] = 5 << 4;
            tcp[13] = PLJ110_MUX_TH_ACK; /* host rejects any other data flags */
            plj110_mux_wr16(tcp + 14,
                (uint16_t)((PLJ110_MUX_RX_WINDOW - c->pend_len) >> 8));
            plj110_mux_wr16(tcp + 16, 0);
            plj110_mux_wr16(tcp + 18, 0);
            if (c->tx_head + seg > PLJ110_MUX_TXBUF) {
                memmove(c->txbuf, c->txbuf + c->tx_head, c->tx_len);
                c->tx_head = 0;
            }
            memcpy(tcp + 20, c->txbuf + c->tx_head, seg);
            uint8_t pkt[4096];
            uint32_t total = plj110_mux_build(e, PLJ110_MUX_PROTO_TCP, tcp,
                20 + seg, pkt);
            if (e->ops.tx_packet(e->ctx, pkt, (int)total) <= 0)
                break; /* transport busy; retry next pump */
            c->tx_head += seg;
            c->tx_len -= seg;
            if (!c->tx_len)
                c->tx_head = 0;
            c->tx_next += seg;
            c->last_ack_sent = ack;
            e->stat_bytes_out += seg;
        }

        /* Orderly close: local EOF (or host FIN) with everything flushed
         * and acknowledged ends the connection with RST. */
        int drained = !c->tx_len && c->tx_next == c->tx_ackd;
        if ((c->local_eof || c->peer_closed) && !c->pend_len && drained) {
            plj110_mux_close_conn(e, c, 1);
            continue;
        }
        /* Stall: unacked data and no ACK progress for 30s. */
        if (c->tx_next != c->tx_ackd &&
            now_ms - c->last_progress_ms > PLJ110_MUX_STALL_MS) {
            plj110_mux_close_conn(e, c, 1);
            continue;
        }
    }
}

/* Glue: bytes read from the local service. Returns bytes consumed. */
static inline uint32_t plj110_mux_local_data(struct plj110_mux_engine *e,
    int handle, const uint8_t *bytes, uint32_t n)
{
    struct plj110_mux_conn *c = plj110_mux_find_handle(e, handle);
    if (!c)
        return 0;
    if (c->tx_head + c->tx_len + n > PLJ110_MUX_TXBUF) {
        memmove(c->txbuf, c->txbuf + c->tx_head, c->tx_len);
        c->tx_head = 0;
    }
    uint32_t room = PLJ110_MUX_TXBUF - c->tx_len;
    uint32_t take = n < room ? n : room;
    memcpy(c->txbuf + c->tx_head + c->tx_len, bytes, take);
    c->tx_len += take;
    return take;
}

static inline uint32_t plj110_mux_tx_room(struct plj110_mux_engine *e, int handle)
{
    struct plj110_mux_conn *c = plj110_mux_find_handle(e, handle);
    return c ? PLJ110_MUX_TXBUF - c->tx_len : 0;
}

static inline void plj110_mux_local_eof(struct plj110_mux_engine *e, int handle)
{
    struct plj110_mux_conn *c = plj110_mux_find_handle(e, handle);
    if (c)
        c->local_eof = 1;
}

static inline void plj110_mux_local_error(struct plj110_mux_engine *e, int handle)
{
    struct plj110_mux_conn *c = plj110_mux_find_handle(e, handle);
    if (c)
        plj110_mux_close_conn(e, c, 1);
}

static inline unsigned plj110_mux_active_conns(struct plj110_mux_engine *e)
{
    unsigned n = 0;
    for (unsigned i = 0; i < PLJ110_MUX_CONNS; i++)
        n += e->conns[i].used ? 1 : 0;
    return n;
}

#endif /* PLJ110_USB_MUX_H */
