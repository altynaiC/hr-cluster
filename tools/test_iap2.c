/*
 * Host unit test for the iAP2 CSM codec, link layer and CarPlay control session.
 * Build & run on macOS (no hardware needed):
 *   cc -std=c11 -Wall -Wextra -Imain tools/test_iap2.c main/iap2_csm.c main/iap2_link.c \
 *      main/iap2_carplay.c -o /tmp/test_iap2 && /tmp/test_iap2
 *
 * Simulates an iPhone over a lossy-chunked loopback byte pipe: link negotiation
 * (marker + SYN/ACK), StartIdentification, MFi challenge/response, then
 * CarPlayAvailability -> expects CarPlayStartSession.
 */
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../main/iap2_carplay.h"
#include "../main/iap2_csm.h"
#include "../main/iap2_link.h"

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

/* ===================== CSM codec tests ===================== */

static int g_frames_seen;
static uint16_t g_last_msg_id;
static size_t g_last_body_len;

static bool on_framer_cb(void *user, uint16_t message_id, const uint8_t *body, size_t body_len)
{
    (void)user;
    (void)body;
    g_frames_seen++;
    g_last_msg_id = message_id;
    g_last_body_len = body_len;
    return true;
}

static void test_csm_codec(void)
{
    uint8_t buf[1024];
    iap2_params_t p;
    iap2_params_init(&p, buf, sizeof(buf));

    iap2_param_u8(&p, 1, 0xAB);
    iap2_param_u16(&p, 2, 0x1234);
    iap2_param_u32(&p, 3, 0x11223344);
    iap2_param_string(&p, 4, "hi");
    iap2_param_void(&p, 5);
    {
        const char *arr[] = {"en", "fr"};
        iap2_param_string_array(&p, 6, arr, 2);
    }
    {
        const uint16_t v[] = {0x4301, 0x1D01};
        iap2_param_u16_array(&p, 7, v, 2);
    }
    {
        uint8_t gbuf[64];
        iap2_params_t g;
        iap2_params_init(&g, gbuf, sizeof(gbuf));
        iap2_param_u8(&g, 0, 7);
        iap2_param_string(&g, 1, "grp");
        iap2_param_raw(&p, 10, g.buf, g.len);
    }

    /* Check u16[] encoding is raw big-endian values (no count prefix). */
    size_t len7 = 0;
    const uint8_t *v7 = iap2_param_find(p.buf, p.len, 7, &len7);
    CHECK(v7 && len7 == 4 && v7[0] == 0x43 && v7[1] == 0x01 && v7[2] == 0x1D && v7[3] == 0x01);

    uint8_t frame[1024];
    size_t flen = iap2_csm_encode(frame, sizeof(frame), 0x4301, p.buf, p.len);
    CHECK(flen == p.len + 6 && frame[0] == 0x40 && frame[1] == 0x40 && frame[4] == 0x43 && frame[5] == 0x01);

    /* Feed framer with garbage + invalid length + byte-by-byte chunking. */
    uint8_t framer_storage[2048];
    iap2_csm_framer_t fr;
    iap2_csm_framer_init(&fr, framer_storage, sizeof(framer_storage));
    iap2_csm_framer_push(&fr, (const uint8_t *)"\x00\x01\xff\x40", 4);  /* contains a lone 0x40 */
    iap2_csm_framer_drain(&fr, on_framer_cb, NULL);
    CHECK(g_frames_seen == 0);

    g_frames_seen = 0;
    for (size_t i = 0; i < flen; i++) {
        iap2_csm_framer_push(&fr, frame + i, 1);
        iap2_csm_framer_drain(&fr, on_framer_cb, NULL);
    }
    CHECK(g_frames_seen == 1 && g_last_msg_id == 0x4301 && g_last_body_len == p.len);

    /* Two frames concatenated in one push. */
    uint8_t two[2048];
    memcpy(two, frame, flen);
    memcpy(two + flen, frame, flen);
    g_frames_seen = 0;
    iap2_csm_framer_push(&fr, two, flen * 2);
    iap2_csm_framer_drain(&fr, on_framer_cb, NULL);
    CHECK(g_frames_seen == 2);

    /* Parameter reader: iteration and malformed tail safety. */
    size_t l3 = 0;
    const uint8_t *v3 = iap2_param_find(p.buf, p.len, 3, &l3);
    uint32_t u = 0;
    CHECK(iap2_val_u32(v3, l3, &u) && u == 0x11223344);
    const uint8_t *g10 = iap2_param_find(p.buf, p.len, 10, &l3);
    size_t gl1 = 0;
    const uint8_t *gv = iap2_param_find(g10, l3, 1, &gl1);
    CHECK(gv && gl1 == 4 && strcmp((const char *)gv, "grp") == 0);

    printf("ok - CSM codec / framer\n");
}

/* ===================== Loopback pipe + fake iPhone ===================== */

typedef struct {
    /* byte stream pipes (ring-ish linear buffers) */
    uint8_t a2p[262144]; size_t a2p_len;   /* accessory -> phone */
    uint8_t p2a[262144]; size_t p2a_len;   /* phone -> accessory */
    iap2_carplay_t *cp;

    /* fake phone link state */
    uint8_t sent_seq;
    uint8_t last_rx;
    uint8_t rx_buf[131072]; size_t rx_len;
    uint8_t csm_buf[65536]; size_t csm_len;
    uint16_t peer_max_len;                 /* accessory's advertised maxLength */
    uint16_t peer_max_payload;
    uint8_t peer_acks;
    int peer_syn_count;
    bool phone_normal;
    bool link_ready;
    bool received_marker;

    /* script state */
    int step;
    int ident_info_count, cert_count, resp_count, psu_count, start_count;
    uint8_t sig[128];
    bool start_ok;
} fake_phone_t;

static void pipe_push(uint8_t *buf, size_t *len, const uint8_t *data, size_t n)
{
    assert(*len + n <= 262144);
    memcpy(buf + *len, data, n);
    *len += n;
}

static uint8_t csum8(const uint8_t *b, size_t n)
{
    unsigned s = 0;
    for (size_t i = 0; i < n; i++) s += b[i];
    return (uint8_t)(0x100 - (s & 0xFF));
}

static void phone_send_link(fake_phone_t *ph, uint8_t control, uint8_t seq, uint8_t session,
                            const uint8_t *pl, size_t pn)
{
    uint8_t f[4096];
    assert(pn + 16 <= sizeof(f));
    const size_t len = 9 + (pn ? pn + 1 : 0);
    f[0] = 0xFF; f[1] = 0x5A;
    f[2] = (uint8_t)(len >> 8); f[3] = (uint8_t)len;
    f[4] = control; f[5] = seq; f[6] = ph->last_rx; f[7] = session;
    f[8] = csum8(f, 8);
    if (pn) {
        memcpy(f + 9, pl, pn);
        f[9 + pn] = csum8(pl, pn);
    }
    pipe_push(ph->p2a, &ph->p2a_len, f, len);
}

static void phone_send_csm_frame(fake_phone_t *ph, uint16_t msg_id, const uint8_t *body, size_t blen)
{
    uint8_t csm[4096];
    const size_t n = iap2_csm_encode(csm, sizeof(csm), msg_id, body, blen);
    CHECK(n > 0);
    size_t chunk = ph->peer_max_payload ? ph->peer_max_payload : 1000;
    size_t off = 0;
    while (off < n) {
        size_t k = n - off < chunk ? n - off : chunk;
        ph->sent_seq = (uint8_t)(ph->sent_seq + 1);
        phone_send_link(ph, 0x40, ph->sent_seq, 10, csm + off, k);
        off += k;
    }
}

static void phone_send_syn(fake_phone_t *ph)
{
    uint8_t s[19] = {1, 8, 0xff, 0xff, 0x0f, 0xa0, 0x01, 0xf4, 4, 3, 10, 0, 1, 11, 2, 1, 12, 1, 2};
    phone_send_link(ph, 0x80, ph->sent_seq, 0, s, sizeof(s));
}

static void phone_handle_csm(fake_phone_t *ph, uint16_t id, const uint8_t *body, size_t blen)
{
    switch (id) {
    case IAP2_MSG_IDENTIFICATION_INFORMATION: {
        ph->ident_info_count++;
        size_t n0 = 0, n16 = 0, n6 = 0;
        const uint8_t *name = iap2_param_find(body, blen, 0, &n0);
        CHECK(name && n0 >= 2 && name[n0 - 1] == 0);
        CHECK(iap2_param_find(body, blen, 6, &n6) != NULL && n6 > 10 && (n6 % 2) == 0);
        const uint8_t *g16 = iap2_param_find(body, blen, 16, &n16);
        CHECK(g16 != NULL);
        size_t ntitle = 0, nifc = 0;
        const uint8_t *tt = iap2_param_find(g16, n16, 1, &ntitle);
        const uint8_t *ifc = iap2_param_find(g16, n16, 3, &nifc);
        CHECK(tt && strcmp((const char *)tt, "USBHostTransport") == 0);
        CHECK(ifc && nifc == 1 && ifc[0] == 7);   /* NCM control interface 7 from config */
        phone_send_csm_frame(ph, IAP2_MSG_IDENTIFICATION_ACCEPTED, NULL, 0);
        break;
    }
    case IAP2_MSG_AUTHENTICATION_CERTIFICATE: {
        ph->cert_count++;
        size_t cn = 0;
        const uint8_t *cert = iap2_param_find(body, blen, 0, &cn);
        CHECK(cert && cn == 908);
        /* Send a 20-byte challenge. */
        uint8_t ch[20];
        for (int i = 0; i < 20; i++) ch[i] = (uint8_t)(i + 1);
        uint8_t cb[32];
        iap2_params_t cp;
        iap2_params_init(&cp, cb, sizeof(cb));
        iap2_param_raw(&cp, 0, ch, sizeof(ch));
        phone_send_csm_frame(ph, IAP2_MSG_REQUEST_AUTHENTICATION_CHALLENGE, cb, cp.len);
        break;
    }
    case IAP2_MSG_AUTHENTICATION_RESPONSE: {
        ph->resp_count++;
        size_t sn = 0;
        const uint8_t *sig = iap2_param_find(body, blen, 0, &sn);
        CHECK(sig && sn == 128);
        phone_send_csm_frame(ph, IAP2_MSG_AUTHENTICATION_SUCCEEDED, NULL, 0);
        break;
    }
    case IAP2_MSG_POWER_SOURCE_UPDATE:
        ph->psu_count++;
        break;
    case IAP2_MSG_CARPLAY_START_SESSION: {
        ph->start_count++;
        size_t glen = 0, portlen = 0, pklen = 0, iplen = 0;
        const uint8_t *g0 = iap2_param_find(body, blen, 0, &glen);
        CHECK(g0 != NULL);
        const uint8_t *ip = iap2_param_find(g0, glen, 0, &iplen);
        CHECK(ip && strcmp((const char *)ip, "fe80::5054:ff:fe12:3456") == 0);
        const uint8_t *port = iap2_param_find(body, blen, 2, &portlen);
        uint32_t pv = 0;
        CHECK(iap2_val_u32(port, portlen, &pv) && pv == 7000);
        const uint8_t *pk = iap2_param_find(body, blen, 4, &pklen);
        CHECK(pk && pklen > 10 && strcmp((const char *)pk, "0123456789abcdef") == 0);
        ph->start_ok = true;
        break;
    }
    default:
        break;
    }
}

static void phone_consume_csm(fake_phone_t *ph)
{
    while (ph->csm_len >= 6) {
        if (ph->csm_buf[0] != 0x40 || ph->csm_buf[1] != 0x40) {
            memmove(ph->csm_buf, ph->csm_buf + 1, --ph->csm_len);
            continue;
        }
        const size_t len = ((size_t)ph->csm_buf[2] << 8) | ph->csm_buf[3];
        if (len < 6) {
            memmove(ph->csm_buf, ph->csm_buf + 1, --ph->csm_len);
            continue;
        }
        if (ph->csm_len < len) return;
        phone_handle_csm(ph, (uint16_t)((ph->csm_buf[4] << 8) | ph->csm_buf[5]),
                         ph->csm_buf + 6, len - 6);
        memmove(ph->csm_buf, ph->csm_buf + len, ph->csm_len - len);
        ph->csm_len -= len;
    }
}

static void phone_handle_link_in(fake_phone_t *ph)
{
    /* Called with accessory->phone stream bytes in ph->rx_buf */
    for (;;) {
        size_t pos = 0;
        while (pos < ph->rx_len) {
            if (ph->rx_buf[pos] != 0xFF) { pos++; continue; }
            if (pos + 1 >= ph->rx_len) break;  /* keep trailing 0xFF for next chunk */
            if (ph->rx_buf[pos + 1] == 0x5A) break;
            if (ph->rx_buf[pos + 1] == 0x55) {
                /* marker (need 6 bytes) */
                if (pos + 6 > ph->rx_len) return;
                pos += 6;
                ph->received_marker = true;
                phone_send_syn(ph);
                ph->peer_syn_count++;
                continue;
            }
            pos++;
        }
        if (pos > 0) {
            memmove(ph->rx_buf, ph->rx_buf + pos, ph->rx_len - pos);
            ph->rx_len -= pos;
        }
        if (ph->rx_len < 9) return;
        if (csum8(ph->rx_buf, 8) != ph->rx_buf[8]) {
            memmove(ph->rx_buf, ph->rx_buf + 1, ph->rx_len - 1);
            ph->rx_len -= 1;
            continue;
        }
        const size_t len = ((size_t)ph->rx_buf[2] << 8) | ph->rx_buf[3];
        if (len < 9) {
            memmove(ph->rx_buf, ph->rx_buf + 1, --ph->rx_len);
            continue;
        }
        if (ph->rx_len < len) return;
        const uint8_t control = ph->rx_buf[4];
        const uint8_t seq = ph->rx_buf[5];
        const uint8_t session = ph->rx_buf[7];
        const size_t pn = len > 9 ? len - 10 : 0;
        const uint8_t *pl = ph->rx_buf + 9;
        bool ok = (pn == 0) || (csum8(pl, pn) == pl[pn]);
        if (ok) {
            if (control & 0x80) {
                if (pn >= 10) {
                    ph->peer_max_len = (uint16_t)((pl[2] << 8) | pl[3]);
                    ph->peer_max_payload = ph->peer_max_len > 10 ? ph->peer_max_len - 10 : 1000;
                    ph->peer_acks = pl[9];
                }
                ph->last_rx = seq;
                phone_send_link(ph, 0x40, ph->sent_seq, 0, NULL, 0);  /* ACK accessory SYN */
            } else if ((control & (uint8_t)~0x40) == 0 && pn > 0) {
                if (seq == (uint8_t)((ph->last_rx + 1) & 0xFF)) {
                    ph->last_rx = seq;
                    if (session == 10) {
                        memcpy(ph->csm_buf + ph->csm_len, pl, pn);
                        ph->csm_len += pn;
                    }
                }
                if (ph->peer_acks) {
                    phone_send_link(ph, 0x40, ph->sent_seq, 0, NULL, 0);
                }
            }
        }
        memmove(ph->rx_buf, ph->rx_buf + len, ph->rx_len - len);
        ph->rx_len -= len;
    }
    phone_consume_csm(ph);
}

static int acc_write_cb(void *user, const uint8_t *data, size_t len)
{
    fake_phone_t *ph = (fake_phone_t *)user;
    pipe_push(ph->a2p, &ph->a2p_len, data, len);
    return 0;
}

static int stub_get_cert(void *user, const uint8_t **ptr, size_t *len)
{
    (void)user;
    static uint8_t cert[908];
    for (size_t i = 0; i < sizeof(cert); i++) cert[i] = (uint8_t)(i & 0xFF);
    *ptr = cert;
    *len = sizeof(cert);
    return 0;
}

static int stub_sign(void *user, const uint8_t *ch, size_t ch_len, uint8_t *sig_out, size_t sig_cap)
{
    (void)user;
    assert(ch_len == 20 && sig_cap >= 128);
    for (int i = 0; i < 128; i++) sig_out[i] = (uint8_t)(ch[i % ch_len] ^ (i * 7));
    return 128;
}

static void on_carplay_event(void *user, iap2_carplay_event_t ev, const char *detail)
{
    fake_phone_t *ph = (fake_phone_t *)user;
    if (ev == IAP2_CARPLAY_EVT_LINK_READY) {
        ph->link_ready = true;
    }
    if (ev == IAP2_CARPLAY_EVT_LOG && detail && strlen(detail) > 0) {
        /* Keep output compact: only errors */
        if (strstr(detail, "reject") || strstr(detail, "FAIL") || strstr(detail, "failed")) {
            printf("   [%s]\n", detail);
        }
    }
    if (ev == IAP2_CARPLAY_EVT_FAILED) {
        printf("   unexpected failure: %s\n", detail);
    }
    (void)ph;
}

int main(void)
{
    test_csm_codec();

    iap2_carplay_config_t cfg = {
        .name = "HR CarPlay",
        .model_identifier = "HR-CarPlay-1",
        .manufacturer = "DIY",
        .serial_number = "HR0001",
        .firmware_version = "0.1",
        .hardware_version = "1.0",
        .ea_protocol = "com.hrcluster.carplay",
        .ncm_interface = 7,
        .ipv6_address = "fe80::5054:ff:fe12:3456",
        .airplay_port = 7000,
        .device_identifier = NULL,
        .public_key_hex = "0123456789abcdef",
        .source_version = "1.0",
        .available_current_ma = 1000,
    };
    iap2_mfi_ops_t mfi = { .get_certificate = stub_get_cert, .sign_challenge = stub_sign, .user = NULL };

    fake_phone_t ph;
    memset(&ph, 0, sizeof(ph));
    ph.sent_seq = 50;
    ph.peer_max_payload = 1000;

    iap2_carplay_t *cp = iap2_carplay_create(&cfg, &mfi, acc_write_cb, &ph, on_carplay_event, &ph);
    CHECK(cp != NULL);

    CHECK(iap2_carplay_start(cp, 0) == 0);

    /* Drive 1 s of negotiation + protocol with small (sometimes 1-byte) pipe chunks. */
    uint32_t now = 0;
    int phase = 0;
    for (int iter = 0; iter < 5000 && !ph.start_ok; iter++) {
        now += 5;
        /* deliver accessory->phone in chunks of varying sizes */
        if (ph.a2p_len > 0) {
            size_t chunk = (size_t)((iter % 7) + 1);
            if (chunk > ph.a2p_len) chunk = ph.a2p_len;
            /* Feed into phone's link buffer via phone_handle_link_in */
            memmove(ph.rx_buf + ph.rx_len, ph.a2p, chunk);
            ph.rx_len += chunk;
            memmove(ph.a2p, ph.a2p + chunk, ph.a2p_len - chunk);
            ph.a2p_len -= chunk;
            phone_handle_link_in(&ph);
            phone_consume_csm(&ph);
        }
        if (ph.p2a_len > 0) {
            size_t chunk = (size_t)((iter % 13) + 1);
            if (chunk > ph.p2a_len) chunk = ph.p2a_len;
            iap2_carplay_feed(cp, ph.p2a, chunk, now);
            memmove(ph.p2a, ph.p2a + chunk, ph.p2a_len - chunk);
            ph.p2a_len -= chunk;
        }
        iap2_carplay_tick(cp, now);

        /* Script driver on the fake phone once link is normal. */
        if (ph.phone_normal == false && ph.peer_syn_count > 0 && ph.peer_max_payload > 0) {
            /* Phone link is normal once it received accessory's SYN and our ACK went out. */
            ph.phone_normal = true;
        }
        if (phase == 0 && ph.phone_normal && ph.link_ready) {
            /* Phone starts identification after link up. */
            phone_send_csm_frame(&ph, IAP2_MSG_START_IDENTIFICATION, NULL, 0);
            phase = 1;
        } else if (phase == 1 && ph.ident_info_count > 0) {
            /* IdentificationInformation was answered by phone_handle_csm already with 1D02;
             * now start MFi by requesting certificate. */
            phone_send_csm_frame(&ph, IAP2_MSG_REQUEST_AUTHENTICATION_CERTIFICATE, NULL, 0);
            phase = 2;
        } else if (phase == 2 && ph.psu_count == 1) {
            /* Authenticated (0xAA05 processed -> PSU + subscriptions sent) -> CarPlayAvailability */
            uint8_t body[16], g[8];
            iap2_params_t b, gb;
            iap2_params_init(&b, body, sizeof(body));
            iap2_params_init(&gb, g, sizeof(g));
            iap2_param_u8(&gb, 0, 1);          /* available = 1 */
            iap2_param_raw(&b, 0, gb.buf, gb.len);
            phone_send_csm_frame(&ph, IAP2_MSG_CARPLAY_AVAILABILITY, b.buf, b.len);
            phase = 3;
        }
    }

    CHECK(ph.received_marker);
    CHECK(ph.ident_info_count >= 1);
    CHECK(iap2_carplay_is_running(cp));
    CHECK(ph.psu_count == 1);
    CHECK(ph.start_ok);
    CHECK(iap2_carplay_has_start_session(cp));
    printf("ok - full wired CarPlay iAP2 control flow (link -> identification -> MFi -> CarPlayStartSession)\n");

    iap2_carplay_destroy(cp);
    return 0;
}
