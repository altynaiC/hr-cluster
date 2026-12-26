#include "iap2_carplay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct iap2_carplay {
    iap2_carplay_config_t cfg;
    iap2_mfi_ops_t mfi;
    iap2_link_write_fn write_fn;
    void *write_user;
    iap2_carplay_event_cb event_cb;
    void *event_user;

    iap2_link_t *link;
    iap2_csm_framer_t framer;
    uint8_t *framer_buf;
    size_t framer_buf_cap;
    uint8_t *out_buf;
    size_t out_cap;

    bool started;
    bool identified;
    bool authenticated;
    bool start_session_sent;
    bool ident_rejected_once;
    int last_csm_id;
    uint32_t last_rx_ms;
};

static void emit(iap2_carplay_t *s, iap2_carplay_event_t ev, const char *detail)
{
    if (s->event_cb) {
        s->event_cb(s->event_user, ev, detail ? detail : "");
    }
}

static void logf_line(iap2_carplay_t *s, const char *line)
{
    emit(s, IAP2_CARPLAY_EVT_LOG, line);
}

static int send_csm(iap2_carplay_t *s, size_t len)
{
    if (len == 0) {
        emit(s, IAP2_CARPLAY_EVT_FAILED, "failed to build CSM message");
        return -1;
    }
    char line[96];
    uint16_t id = (uint16_t)((s->out_buf[4] << 8) | s->out_buf[5]);
    snprintf(line, sizeof(line), "iap2 tx 0x%04x (%u bytes)", id, (unsigned)len);
    logf_line(s, line);
    return iap2_link_send_csm(s->link, s->out_buf, len, s->last_rx_ms);
}

static void send_identification(iap2_carplay_t *s)
{
    iap2_ident_cfg_t ic = {
        .name = s->cfg.name,
        .model_identifier = s->cfg.model_identifier,
        .manufacturer = s->cfg.manufacturer,
        .serial_number = s->cfg.serial_number,
        .firmware_version = s->cfg.firmware_version,
        .hardware_version = s->cfg.hardware_version,
        .language = "en",
        .ea_protocol = s->cfg.ea_protocol ? s->cfg.ea_protocol : "com.hrcluster.carplay",
        .ncm_interface = s->cfg.ncm_interface,
    };
    size_t n = iap2_msg_identification_information(s->out_buf, s->out_cap, &ic);
    send_csm(s, n);
}

static void send_after_authenticated(iap2_carplay_t *s)
{
    /* PowerSourceUpdate, NowPlaying updates, simple start-updates, media playback remote. */
    send_csm(s, iap2_msg_power_source_update(s->out_buf, s->out_cap, s->cfg.available_current_ma));

    send_csm(s, iap2_msg_start_now_playing(s->out_buf, s->out_cap));

    /* StartRouteGuidanceUpdates (empty body, no route-guidance display declared). */
    iap2_params_t empty;
    uint8_t b[16];
    iap2_params_init(&empty, b, sizeof(b));
    size_t n = iap2_csm_encode(s->out_buf, s->out_cap, IAP2_MSG_START_ROUTE_GUIDANCE, NULL, 0);
    send_csm(s, n);

    /* StartPowerUpdates: void 4, 5, 6. */
    iap2_params_init(&empty, b, sizeof(b));
    iap2_param_void(&empty, 4);
    iap2_param_void(&empty, 5);
    iap2_param_void(&empty, 6);
    n = iap2_csm_encode(s->out_buf, s->out_cap, IAP2_MSG_START_POWER_UPDATES, empty.buf, empty.len);
    send_csm(s, n);

    /* StartCommunicationsUpdates: void 0, 4, 5. */
    iap2_params_init(&empty, b, sizeof(b));
    iap2_param_void(&empty, 0);
    iap2_param_void(&empty, 4);
    iap2_param_void(&empty, 5);
    n = iap2_csm_encode(s->out_buf, s->out_cap, IAP2_MSG_START_COMMUNICATIONS, empty.buf, empty.len);
    send_csm(s, n);

    /* StartCallStateUpdates: void 0, 1, 2, 3, 4, 11. */
    iap2_params_init(&empty, b, sizeof(b));
    iap2_param_void(&empty, 0);
    iap2_param_void(&empty, 1);
    iap2_param_void(&empty, 2);
    iap2_param_void(&empty, 3);
    iap2_param_void(&empty, 4);
    iap2_param_void(&empty, 11);
    n = iap2_csm_encode(s->out_buf, s->out_cap, IAP2_MSG_START_CALL_STATE, empty.buf, empty.len);
    send_csm(s, n);

    /* StartHID (media playback remote, vendor 2 product 1 as LIVI/Hplay). */
    send_csm(s, iap2_msg_start_hid_media_remote(s->out_buf, s->out_cap, 2, 1));
}

static void send_carplay_start_session(iap2_carplay_t *s)
{
    size_t n = iap2_msg_carplay_start_session_wired(
        s->out_buf, s->out_cap, s->cfg.ipv6_address ? s->cfg.ipv6_address : "fe80::1",
        s->cfg.airplay_port ? s->cfg.airplay_port : 7000,
        s->cfg.device_identifier, s->cfg.public_key_hex ? s->cfg.public_key_hex : "",
        s->cfg.source_version ? s->cfg.source_version : "1.0");
    if (send_csm(s, n) == 0) {
        s->start_session_sent = true;
        emit(s, IAP2_CARPLAY_EVT_CARPLAY_START_SENT, NULL);
    }
}

static bool on_csm_frame(void *user, uint16_t message_id, const uint8_t *body, size_t body_len)
{
    iap2_carplay_t *s = (iap2_carplay_t *)user;
    s->last_csm_id = message_id;
    char line[128];

    switch (message_id) {
    case IAP2_MSG_START_IDENTIFICATION: {
        snprintf(line, sizeof(line), "iap2 rx 0x1d00 StartIdentification (%u bytes)", (unsigned)body_len);
        logf_line(s, line);
        send_identification(s);
        break;
    }
    case IAP2_MSG_IDENTIFICATION_ACCEPTED:
        s->identified = true;
        logf_line(s, "iap2 rx 0x1d02 identification accepted");
        emit(s, IAP2_CARPLAY_EVT_IDENT_ACCEPTED, NULL);
        break;
    case IAP2_MSG_IDENTIFICATION_REJECTED: {
        /* Log rejected parameter ids so they can be removed. */
        iap2_param_iter_t it;
        iap2_param_iter_init(&it, body, body_len);
        char ids[96] = "";
        uint16_t id;
        const uint8_t *v;
        size_t vl;
        size_t used = 0;
        while (iap2_param_next(&it, &id, &v, &vl)) {
            int r = snprintf(ids + used, sizeof(ids) - used, "%s0x%04x", used ? "," : "", id);
            if (r < 0 || (size_t)r >= sizeof(ids) - used) {
                break;
            }
            used += (size_t)r;
        }
        snprintf(line, sizeof(line), "iap2 rx 0x1d03 identification rejected: %s", ids);
        logf_line(s, line);
        emit(s, IAP2_CARPLAY_EVT_IDENT_REJECTED, line);
        /* nbt_carplay retries once without extra messages; our message is already minimal,
         * so report failure once rejected. */
        (void)s->ident_rejected_once;
        break;
    }
    case IAP2_MSG_REQUEST_AUTHENTICATION_CERTIFICATE: {
        const uint8_t *cert = NULL;
        size_t cert_len = 0;
        if (!s->mfi.get_certificate) {
            emit(s, IAP2_CARPLAY_EVT_FAILED, "no MFi certificate source configured (0xAA00)");
            return false;
        }
        if (s->mfi.get_certificate(s->mfi.user, &cert, &cert_len) != 0 || !cert || cert_len == 0) {
            emit(s, IAP2_CARPLAY_EVT_FAILED, "MFi certificate read failed");
            return false;
        }
        snprintf(line, sizeof(line), "iap2 rx 0xAA00 request-certificate -> sending %u bytes", (unsigned)cert_len);
        logf_line(s, line);
        send_csm(s, iap2_msg_authentication_certificate(s->out_buf, s->out_cap, cert, cert_len));
        break;
    }
    case IAP2_MSG_REQUEST_AUTHENTICATION_CHALLENGE: {
        size_t ch_len = 0;
        const uint8_t *ch = iap2_param_find(body, body_len, 0, &ch_len);
        if (!ch || ch_len == 0 || ch_len > 128 || !s->mfi.sign_challenge) {
            emit(s, IAP2_CARPLAY_EVT_FAILED, "bad challenge or no MFi signer (0xAA02)");
            return false;
        }
        uint8_t sig[512];
        int sig_len = s->mfi.sign_challenge(s->mfi.user, ch, ch_len, sig, sizeof(sig));
        if (sig_len <= 0) {
            emit(s, IAP2_CARPLAY_EVT_FAILED, "MFi challenge signing failed");
            return false;
        }
        snprintf(line, sizeof(line), "iap2 rx 0xAA02 challenge (%uB) -> signature %dB", (unsigned)ch_len, sig_len);
        logf_line(s, line);
        send_csm(s, iap2_msg_authentication_response(s->out_buf, s->out_cap, sig, (size_t)sig_len));
        break;
    }
    case IAP2_MSG_AUTHENTICATION_FAILED:
        logf_line(s, "iap2 rx 0xAA04 authentication FAILED");
        emit(s, IAP2_CARPLAY_EVT_FAILED, "iPhone rejected MFi authentication (0xAA04)");
        return false;
    case IAP2_MSG_AUTHENTICATION_SUCCEEDED:
        s->authenticated = true;
        logf_line(s, "iap2 rx 0xAA05 authentication succeeded");
        send_after_authenticated(s);
        emit(s, IAP2_CARPLAY_EVT_AUTHENTICATED, NULL);
        break;
    case IAP2_MSG_CARPLAY_AVAILABILITY: {
        /* Group 0 (wired) -> param 0 (u8 available) for logging. */
        char avail_str[48] = "wired availability unknown";
        size_t glen = 0;
        const uint8_t *g = iap2_param_find(body, body_len, 0, &glen);
        if (g) {
            size_t alen = 0;
            const uint8_t *a = iap2_param_find(g, glen, 0, &alen);
            if (a && alen >= 1) {
                snprintf(avail_str, sizeof(avail_str), "wired available=%u", a[0]);
            }
        }
        logf_line(s, avail_str);
        send_carplay_start_session(s);   /* answer every 0x4300 (LIVI/nbt behaviour) */
        break;
    }
    default:
        snprintf(line, sizeof(line), "iap2 rx 0x%04x (%u bytes)", message_id, (unsigned)body_len);
        logf_line(s, line);
        break;
    }
    return true;
}

static void link_on_control(void *user, const uint8_t *data, size_t len)
{
    iap2_carplay_t *s = (iap2_carplay_t *)user;
    if (iap2_csm_framer_push(&s->framer, data, len)) {
        iap2_csm_framer_drain(&s->framer, on_csm_frame, s);
    } else {
        emit(s, IAP2_CARPLAY_EVT_FAILED, "CSM framer overflow");
    }
}

static void link_on_event(void *user, int event)
{
    iap2_carplay_t *s = (iap2_carplay_t *)user;
    if (event == IAP2_LINK_EVENT_READY) {
        emit(s, IAP2_CARPLAY_EVT_LINK_READY, NULL);
    } else if (event == IAP2_LINK_EVENT_DEAD) {
        emit(s, IAP2_CARPLAY_EVT_FAILED, "iAP2 link reset by peer or write error");
    }
}

static int link_write_trampoline(void *user, const uint8_t *data, size_t len)
{
    iap2_carplay_t *s = (iap2_carplay_t *)user;
    if (!s->write_fn) {
        return -1;
    }
    return s->write_fn(s->write_user, data, len);
}

iap2_carplay_t *iap2_carplay_create(const iap2_carplay_config_t *cfg, const iap2_mfi_ops_t *mfi,
                                    iap2_link_write_fn write_fn, void *write_user,
                                    iap2_carplay_event_cb event_cb, void *event_user)
{
    iap2_carplay_t *s = (iap2_carplay_t *)calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->cfg = *cfg;
    if (mfi) {
        s->mfi = *mfi;
    }
    s->write_fn = write_fn;
    s->write_user = write_user;
    s->event_cb = event_cb;
    s->event_user = event_user;
    s->last_csm_id = -1;

    s->out_cap = 8192;
    s->out_buf = (uint8_t *)malloc(s->out_cap);
    s->framer_buf_cap = 65536;
    s->framer_buf = (uint8_t *)malloc(s->framer_buf_cap);
    if (!s->out_buf || !s->framer_buf) {
        free(s->out_buf);
        free(s->framer_buf);
        free(s);
        return NULL;
    }
    iap2_csm_framer_init(&s->framer, s->framer_buf, s->framer_buf_cap);

    iap2_link_io_t lio = {
        .write = link_write_trampoline,
        .on_control = link_on_control,
        .on_event = link_on_event,
        .user = s,
    };
    iap2_link_cfg_t lcfg = {
        .zero_acks = true,
        .max_outgoing = 4,
        .max_length = 0xFFFF,
        .control_session_version = 2,
    };
    s->link = iap2_link_create(&lio, &lcfg);
    if (!s->link) {
        free(s->out_buf);
        free(s->framer_buf);
        free(s);
        return NULL;
    }
    return s;
}

void iap2_carplay_destroy(iap2_carplay_t *s)
{
    if (!s) {
        return;
    }
    iap2_link_destroy(s->link);
    free(s->out_buf);
    free(s->framer_buf);
    free(s);
}

int iap2_carplay_start(iap2_carplay_t *s, uint32_t now_ms)
{
    s->started = true;
    s->last_rx_ms = now_ms;
    return iap2_link_start(s->link, now_ms, true);
}

void iap2_carplay_feed(iap2_carplay_t *s, const uint8_t *data, size_t len, uint32_t now_ms)
{
    s->last_rx_ms = now_ms;
    iap2_link_feed(s->link, data, len, now_ms);
}

void iap2_carplay_tick(iap2_carplay_t *s, uint32_t now_ms)
{
    s->last_rx_ms = now_ms;
    iap2_link_tick(s->link, now_ms);
}

bool iap2_carplay_is_running(const iap2_carplay_t *s)
{
    return s ? s->authenticated : false;
}

bool iap2_carplay_has_start_session(const iap2_carplay_t *s)
{
    return s ? s->start_session_sent : false;
}

int iap2_carplay_last_csm_message_id(const iap2_carplay_t *s)
{
    return s ? s->last_csm_id : -1;
}
