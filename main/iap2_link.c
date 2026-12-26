#include "iap2_link.h"

#include <stdlib.h>
#include <string.h>

#define LINK_START_HI           0xFF
#define LINK_START_LO           0x5A
#define CTRL_SYNCHRONIZE        0x80
#define CTRL_ACK                0x40
#define CTRL_EXTENDED_ACK       0x20
#define CTRL_RESET              0x10

#define INITIAL_SEQUENCE        99
#define MARKER_RESEND_MS        1000u
#define SYN_RESEND_WIRED_MS     5000u
#define SYN_RESEND_WIRELESS_MS  1000u
#define MAX_SYN_RESENDS         10

struct iap2_link {
    iap2_link_io_t io;
    iap2_link_cfg_t cfg;

    uint8_t *rx;
    size_t rx_cap;
    size_t rx_len;
    uint8_t *tx;

    uint8_t sent_seq;          /* next data packet uses sent_seq + 1 */
    uint8_t last_rx;           /* last in-order sequence number received */
    uint8_t peer_window;       /* peer max outgoing */
    uint8_t peer_acks;         /* peer max cumulative acknowledgements (0 = zero-ack mode) */
    uint16_t peer_max_length;  /* peer max frame length */

    bool wired_initiator;
    bool marker_sent;
    bool marker_seen;          /* saw peer's marker */
    bool synced;               /* peer SYN received */
    bool normal;               /* link NORMAL */
    bool failed;

    uint32_t marker_at;
    uint32_t syn_at;
    unsigned syn_sent;
};

static const uint8_t kMarker[IAP2_LINK_MARKER_LEN] = {0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10};

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint8_t checksum(const uint8_t *b, size_t n)
{
    unsigned s = 0;
    for (size_t i = 0; i < n; i++) {
        s += b[i];
    }
    return (uint8_t)(0x100 - (s & 0xFF));
}

static int link_packet(iap2_link_t *l, uint8_t control, uint8_t seq, uint8_t session,
                       const uint8_t *payload, size_t n)
{
    const size_t len = IAP2_LINK_HEADER_SIZE + (n ? n + 1 : 0);
    if (len > l->rx_cap) {
        return -1;
    }
    uint8_t *f = l->tx;
    f[0] = LINK_START_HI;
    f[1] = LINK_START_LO;
    put16(f + 2, (uint16_t)len);
    f[4] = control;
    f[5] = seq;
    f[6] = l->last_rx;        /* ack: last in-order sequence received */
    f[7] = session;
    f[8] = checksum(f, 8);
    if (n) {
        memcpy(f + IAP2_LINK_HEADER_SIZE, payload, n);
        f[IAP2_LINK_HEADER_SIZE + n] = checksum(payload, n);
    }
    if (l->io.write == NULL || l->io.write(l->io.user, f, len) != 0) {
        l->failed = true;
        if (l->io.on_event) {
            l->io.on_event(l->io.user, IAP2_LINK_EVENT_DEAD);
        }
        return -1;
    }
    return 0;
}

static int send_syn(iap2_link_t *l, uint32_t now_ms)
{
    /* version | maxOutgoing | u16 maxLength | u16 retransMs | u16 ackMs | maxRetrans | maxAcks | sessions */
    uint8_t s[19];
    s[0] = 1;
    s[1] = l->cfg.max_outgoing;
    put16(s + 2, l->cfg.max_length);
    if (l->cfg.zero_acks) {
        s[4] = s[5] = s[6] = s[7] = 0;
        s[8] = 0;
        s[9] = 0;
    } else {
        put16(s + 4, 4000);
        put16(s + 6, 500);
        s[8] = 4;
        s[9] = 3;
    }
    s[10] = IAP2_LINK_SESSION_CTRL;
    s[11] = 0;
    s[12] = l->cfg.control_session_version;
    s[13] = IAP2_LINK_SESSION_EA;
    s[14] = 2;
    s[15] = 1;
    s[16] = IAP2_LINK_SESSION_FILE;
    s[17] = 1;
    s[18] = 2;

    l->syn_sent++;
    l->syn_at = now_ms;
    return link_packet(l, CTRL_SYNCHRONIZE, l->sent_seq, 0, s, sizeof(s));
}

iap2_link_t *iap2_link_create(const iap2_link_io_t *io, const iap2_link_cfg_t *cfg)
{
    const size_t buf_cap = 65536 + 64;
    iap2_link_t *l = (iap2_link_t *)calloc(1, sizeof(*l));
    if (!l) {
        return NULL;
    }
    uint8_t *rx = (uint8_t *)malloc(buf_cap);
    uint8_t *tx = (uint8_t *)malloc(buf_cap);
    if (!rx || !tx) {
        free(l);
        free(rx);
        free(tx);
        return NULL;
    }
    l->rx = rx;
    l->tx = tx;
    l->rx_cap = buf_cap;
    l->io = *io;
    if (cfg) {
        l->cfg = *cfg;
    } else {
        l->cfg.zero_acks = true;
        l->cfg.max_outgoing = 4;
        l->cfg.max_length = 0xFFFF;
        l->cfg.control_session_version = 2;
    }
    l->sent_seq = INITIAL_SEQUENCE;
    l->peer_window = 1;
    l->peer_max_length = 0xFFFF;
    return l;
}

void iap2_link_destroy(iap2_link_t *l)
{
    if (!l) {
        return;
    }
    free(l->rx);
    free(l->tx);
    free(l);
}

int iap2_link_start(iap2_link_t *l, uint32_t now_ms, bool wired_initiator)
{
    l->wired_initiator = wired_initiator;
    l->marker_sent = true;
    l->marker_at = now_ms;
    if (l->io.write == NULL || l->io.write(l->io.user, kMarker, sizeof(kMarker)) != 0) {
        l->failed = true;
        return -1;
    }
    if (wired_initiator) {
        return send_syn(l, now_ms);
    }
    return 0;
}

int iap2_link_send_csm(iap2_link_t *l, const uint8_t *csm_frame, size_t csm_len, uint32_t now_ms)
{
    (void)now_ms;
    if (l->failed) {
        return -1;
    }
    /* peer_max_length - 10: header (9) + payload checksum (1) */
    size_t chunk = 1000;
    if (l->peer_max_length > 10) {
        chunk = l->peer_max_length - 10;
        if (chunk > 16384) {
            chunk = 16384;  /* keep single packets modest */
        }
    }
    size_t off = 0;
    while (off < csm_len) {
        size_t n = csm_len - off;
        if (n > chunk) {
            n = chunk;
        }
        l->sent_seq = (uint8_t)(l->sent_seq + 1);
        if (link_packet(l, CTRL_ACK, l->sent_seq, IAP2_LINK_SESSION_CTRL, csm_frame + off, n) != 0) {
            return -1;
        }
        off += n;
    }
    return 0;
}

static void handle_frame(iap2_link_t *l, uint8_t control, uint8_t seq, uint8_t session,
                         const uint8_t *pl, size_t pn)
{
    if (control & CTRL_RESET) {
        l->failed = true;
        if (l->io.on_event) {
            l->io.on_event(l->io.user, IAP2_LINK_EVENT_DEAD);
        }
        return;
    }
    if (control & CTRL_SYNCHRONIZE) {
        if (pn >= 10) {
            l->peer_window = pl[1] ? pl[1] : 1;
            l->peer_max_length = get16(pl + 2);
            l->peer_acks = pl[9];
        }
        l->last_rx = seq;
        l->synced = true;
        /* Acknowledge the peer's SYN (empty ACK-only frame, seq = current sent_seq). */
        link_packet(l, CTRL_ACK, l->sent_seq, 0, NULL, 0);
    }
    if (control & CTRL_ACK) {
        if (!l->normal && l->synced) {
            l->normal = true;
            if (l->io.on_event) {
                l->io.on_event(l->io.user, IAP2_LINK_EVENT_READY);
            }
        }
    }
    if ((control & (uint8_t)~CTRL_ACK) == 0 && pn > 0) {
        if (seq == (uint8_t)((l->last_rx + 1) & 0xFF)) {
            l->last_rx = seq;
            if (session == IAP2_LINK_SESSION_CTRL && l->io.on_control) {
                l->io.on_control(l->io.user, pl, pn);
            }
        }
        if (l->peer_acks) {
            link_packet(l, CTRL_ACK, l->sent_seq, 0, NULL, 0);
        }
    }
}

int iap2_link_feed(iap2_link_t *l, const uint8_t *data, size_t len, uint32_t now_ms)
{
    if (l->failed) {
        return -1;
    }
    if (l->rx_len + len > l->rx_cap) {
        /* Overflow: drop oldest bytes to stay alive. */
        const size_t excess = l->rx_len + len - l->rx_cap;
        if (excess >= l->rx_len) {
            l->rx_len = 0;
        } else {
            memmove(l->rx, l->rx + excess, l->rx_len - excess);
            l->rx_len -= excess;
        }
    }
    memcpy(l->rx + l->rx_len, data, len);
    l->rx_len += len;

    for (;;) {
        if (l->failed) {
            return -1;
        }
        /* Resync to a frame start, skipping markers and garbage. */
        size_t pos = 0;
        while (pos < l->rx_len) {
            if (l->rx[pos] != 0xFF) {
                pos++;
                continue;
            }
            if (pos + 1 >= l->rx_len) {
                break;  /* need the next byte */
            }
            if (l->rx[pos + 1] == LINK_START_LO) {
                break;
            }
            if (l->rx[pos + 1] == 0x55 && pos + 6 <= l->rx_len) {
                pos += IAP2_LINK_MARKER_LEN;  /* peer's iAP2 marker */
                l->marker_seen = true;
                if (!l->wired_initiator && !l->synced && l->syn_sent == 0) {
                    send_syn(l, now_ms);
                }
                continue;
            }
            pos++;
        }
        if (pos > 0) {
            memmove(l->rx, l->rx + pos, l->rx_len - pos);
            l->rx_len -= pos;
        }
        if (l->rx_len < IAP2_LINK_HEADER_SIZE) {
            return 0;
        }
        if (checksum(l->rx, 8) != l->rx[8]) {
            memmove(l->rx, l->rx + 1, l->rx_len - 1);
            l->rx_len -= 1;
            continue;
        }
        const uint16_t length = get16(l->rx + 2);
        if (length < IAP2_LINK_HEADER_SIZE) {
            memmove(l->rx, l->rx + 1, l->rx_len - 1);
            l->rx_len -= 1;
            continue;
        }
        if (l->rx_len < length) {
            return 0;  /* incomplete frame */
        }
        const uint8_t control = l->rx[4];
        const uint8_t seq = l->rx[5];
        const uint8_t session = l->rx[7];
        const size_t pn = length > IAP2_LINK_HEADER_SIZE ? (size_t)length - 10 : 0;
        const uint8_t *pl = l->rx + IAP2_LINK_HEADER_SIZE;

        bool ok = true;
        if (length > IAP2_LINK_HEADER_SIZE && pn > 0 && checksum(pl, pn) != pl[pn]) {
            ok = false;  /* bad payload checksum: drop frame */
        }
        if (ok) {
            /* Process a copy because on_control may re-enter the link (write only). */
            handle_frame(l, control, seq, session, pl, pn);
        }
        memmove(l->rx, l->rx + length, l->rx_len - length);
        l->rx_len -= length;
    }
}

void iap2_link_tick(iap2_link_t *l, uint32_t now_ms)
{
    if (l->failed) {
        return;
    }
    if (!l->marker_sent) {
        return;
    }
    if (!l->wired_initiator && !l->marker_seen) {
        if ((uint32_t)(now_ms - l->marker_at) >= MARKER_RESEND_MS) {
            l->marker_at = now_ms;
            l->io.write(l->io.user, kMarker, sizeof(kMarker));
        }
        return;
    }
    if (!l->synced && l->syn_sent > 0 && l->syn_sent < MAX_SYN_RESENDS) {
        const uint32_t interval = l->wired_initiator ? SYN_RESEND_WIRED_MS : SYN_RESEND_WIRELESS_MS;
        if ((uint32_t)(now_ms - l->syn_at) >= interval) {
            send_syn(l, now_ms);
        }
    }
}

bool iap2_link_is_normal(const iap2_link_t *l)
{
    return l && l->normal && !l->failed;
}

bool iap2_link_is_failed(const iap2_link_t *l)
{
    return l ? l->failed : true;
}

uint16_t iap2_link_peer_max_payload(const iap2_link_t *l)
{
    if (!l || l->peer_max_length <= 10) {
        return 1000;
    }
    return l->peer_max_length - 10;
}

void iap2_link_get_peer_sync(const iap2_link_t *l, uint16_t *max_length, uint8_t *max_outgoing, uint8_t *max_acks)
{
    if (max_length) {
        *max_length = l->peer_max_length;
    }
    if (max_outgoing) {
        *max_outgoing = l->peer_window;
    }
    if (max_acks) {
        *max_acks = l->peer_acks;
    }
}
