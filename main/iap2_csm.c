#include "iap2_csm.h"

#include <string.h>

static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static uint32_t rd_u32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void wr_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* ---- Parameter builder ---- */

void iap2_params_init(iap2_params_t *p, uint8_t *buf, size_t cap)
{
    p->buf = buf;
    p->cap = cap;
    p->len = 0;
    p->overflow = false;
}

bool iap2_param_raw(iap2_params_t *p, uint16_t id, const void *data, size_t data_len)
{
    if (data_len > IAP2_CSM_MAX_PARAM - 4) {
        p->overflow = true;
        return false;
    }
    const size_t total = data_len + 4;
    if (p->len + total > p->cap) {
        p->overflow = true;
        return false;
    }
    wr_u16(p->buf + p->len, (uint16_t)total);
    wr_u16(p->buf + p->len + 2, id);
    if (data_len > 0 && data != NULL) {
        memcpy(p->buf + p->len + 4, data, data_len);
    }
    p->len += total;
    return true;
}

bool iap2_param_void(iap2_params_t *p, uint16_t id)
{
    return iap2_param_raw(p, id, NULL, 0);
}

bool iap2_param_u8(iap2_params_t *p, uint16_t id, uint8_t v)
{
    return iap2_param_raw(p, id, &v, 1);
}

bool iap2_param_bool(iap2_params_t *p, uint16_t id, bool v)
{
    return iap2_param_u8(p, id, v ? 1 : 0);
}

bool iap2_param_u16(iap2_params_t *p, uint16_t id, uint16_t v)
{
    uint8_t b[2];
    wr_u16(b, v);
    return iap2_param_raw(p, id, b, sizeof(b));
}

bool iap2_param_u32(iap2_params_t *p, uint16_t id, uint32_t v)
{
    uint8_t b[4];
    wr_u32(b, v);
    return iap2_param_raw(p, id, b, sizeof(b));
}

bool iap2_param_string(iap2_params_t *p, uint16_t id, const char *s)
{
    if (s == NULL) {
        p->overflow = true;
        return false;
    }
    const size_t len = strlen(s);
    if (len + 1 > IAP2_CSM_MAX_PARAM - 4 || p->len + 4 + len + 1 > p->cap) {
        p->overflow = true;
        return false;
    }
    wr_u16(p->buf + p->len, (uint16_t)(len + 5));
    wr_u16(p->buf + p->len + 2, id);
    memcpy(p->buf + p->len + 4, s, len + 1);
    p->len += len + 5;
    return true;
}

bool iap2_param_string_array(iap2_params_t *p, uint16_t id, const char *const *items, size_t count)
{
    /* Concatenate NUL-terminated strings into one parameter. */
    uint8_t tmp[256];
    size_t n = 0;
    if (count == 0) {
        return iap2_param_raw(p, id, NULL, 0);
    }
    for (size_t i = 0; i < count; i++) {
        const size_t l = items[i] ? strlen(items[i]) + 1 : 0;
        if (l == 0 || n + l > sizeof(tmp)) {
            p->overflow = true;
            return false;
        }
        memcpy(tmp + n, items[i], l);
        n += l;
    }
    return iap2_param_raw(p, id, tmp, n);
}

bool iap2_param_u16_array(iap2_params_t *p, uint16_t id, const uint16_t *vals, size_t count)
{
    uint8_t tmp[512];
    if (count == 0) {
        return iap2_param_raw(p, id, NULL, 0);
    }
    if (count * 2 > sizeof(tmp)) {
        p->overflow = true;
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        wr_u16(tmp + 2 * i, vals[i]);
    }
    return iap2_param_raw(p, id, tmp, count * 2);
}

size_t iap2_csm_encode(uint8_t *out, size_t cap, uint16_t message_id, const uint8_t *body, size_t body_len)
{
    if (body_len > IAP2_CSM_MAX_BODY || cap < body_len + IAP2_CSM_HEADER_SIZE) {
        return 0;
    }
    wr_u16(out, IAP2_CSM_START);
    wr_u16(out + 2, (uint16_t)(body_len + IAP2_CSM_HEADER_SIZE));
    wr_u16(out + 4, message_id);
    if (body_len > 0 && body != NULL) {
        memcpy(out + IAP2_CSM_HEADER_SIZE, body, body_len);
    }
    return body_len + IAP2_CSM_HEADER_SIZE;
}

/* ---- Parameter reader ---- */

void iap2_param_iter_init(iap2_param_iter_t *it, const uint8_t *body, size_t body_len)
{
    it->p = body;
    it->left = body_len;
}

bool iap2_param_next(iap2_param_iter_t *it, uint16_t *id, const uint8_t **val, size_t *val_len)
{
    if (it->left == 0) {
        return false;
    }
    if (it->left < 4) {
        it->left = 0;  /* malformed tail */
        return false;
    }
    const uint16_t length = rd_u16(it->p);
    if (length < 4 || length > it->left) {
        it->left = 0;
        return false;
    }
    *id = rd_u16(it->p + 2);
    *val = it->p + 4;
    *val_len = length - 4;
    it->p += length;
    it->left -= length;
    return true;
}

const uint8_t *iap2_param_find(const uint8_t *body, size_t body_len, uint16_t id, size_t *val_len)
{
    iap2_param_iter_t it;
    iap2_param_iter_init(&it, body, body_len);
    uint16_t cid = 0;
    const uint8_t *val = NULL;
    size_t n = 0;
    while (iap2_param_next(&it, &cid, &val, &n)) {
        if (cid == id) {
            if (val_len) {
                *val_len = n;
            }
            return val;
        }
    }
    return NULL;
}

bool iap2_val_u16(const uint8_t *val, size_t len, uint16_t *out)
{
    if (val == NULL || len < 2) {
        return false;
    }
    *out = rd_u16(val);
    return true;
}

bool iap2_val_u32(const uint8_t *val, size_t len, uint32_t *out)
{
    if (val == NULL || len < 4) {
        return false;
    }
    *out = rd_u32(val);
    return true;
}

/* ---- Stream framer ---- */

void iap2_csm_framer_init(iap2_csm_framer_t *f, uint8_t *buf, size_t cap)
{
    f->buf = buf;
    f->cap = cap;
    f->head = 0;
    f->tail = 0;
}

static void framer_compact(iap2_csm_framer_t *f)
{
    if (f->head == 0) {
        return;
    }
    const size_t size = f->tail - f->head;
    if (size > 0) {
        memmove(f->buf, f->buf + f->head, size);
    }
    f->head = 0;
    f->tail = size;
}

bool iap2_csm_framer_push(iap2_csm_framer_t *f, const uint8_t *data, size_t len)
{
    if (len == 0) {
        return true;
    }
    if (f->tail + len > f->cap) {
        framer_compact(f);
    }
    if (f->tail + len > f->cap) {
        /* Caller is behind or buffer is too small: drop buffered bytes to make room. */
        f->head = 0;
        f->tail = 0;
        if (len > f->cap) {
            return false;
        }
    }
    memcpy(f->buf + f->tail, data, len);
    f->tail += len;
    return true;
}

void iap2_csm_framer_drain(iap2_csm_framer_t *f, iap2_csm_frame_cb cb, void *user)
{
    for (;;) {
        const size_t size = f->tail - f->head;
        const uint8_t *base = f->buf + f->head;
        /* Find 0x40 0x40 start. */
        size_t skip = 0;
        while (skip + 2 <= size && (base[skip] != 0x40 || base[skip + 1] != 0x40)) {
            skip++;
        }
        if (skip > 0) {
            f->head += skip;
            if (f->head == f->tail) {
                f->head = f->tail = 0;
            }
            continue;
        }
        if (size < IAP2_CSM_HEADER_SIZE) {
            if (size == 0) {
                f->head = f->tail = 0;
            }
            return;
        }
        const uint16_t length = rd_u16(base + 2);
        if (length < IAP2_CSM_HEADER_SIZE || length > f->cap) {
            f->head += 1;  /* invalid length: resync */
            continue;
        }
        if (size < length) {
            if (f->head != 0) {
                framer_compact(f);
            }
            return;
        }
        const uint16_t message_id = rd_u16(base + 4);
        if (cb != NULL) {
            cb(user, message_id, base + IAP2_CSM_HEADER_SIZE, length - IAP2_CSM_HEADER_SIZE);
        }
        f->head += length;
        if (f->head == f->tail) {
            f->head = f->tail = 0;
        }
    }
}

/* ---- Message builders ---- */

static size_t finish_frame(uint8_t *out, size_t cap, uint16_t msg_id, const iap2_params_t *body)
{
    if (body->overflow || body->len > cap - IAP2_CSM_HEADER_SIZE) {
        return 0;
    }
    wr_u16(out, IAP2_CSM_START);
    wr_u16(out + 2, (uint16_t)(body->len + IAP2_CSM_HEADER_SIZE));
    wr_u16(out + 4, msg_id);
    return body->len + IAP2_CSM_HEADER_SIZE;
}

size_t iap2_msg_identification_information(uint8_t *out, size_t cap, const iap2_ident_cfg_t *cfg)
{
    static const uint16_t kSent[] = {
        0x5000, 0x5002, 0x5200, 0x5203, 0xAE00, 0xAE02, 0x4157, 0x4159,
        0x4154, 0x4156, 0xAE03, 0x4301, 0x6800, 0x6802, 0x6803,
    };
    static const uint16_t kReceived[] = {
        0xEA00, 0xEA01, 0x5001, 0x5201, 0x5202, 0xAE01, 0x4158, 0x4155,
        0x4300, 0x6801,
    };
    uint8_t group[128];
    iap2_params_t p, g;
    if (cap < IAP2_CSM_HEADER_SIZE) return 0;
    iap2_params_init(&p, out + IAP2_CSM_HEADER_SIZE, cap - IAP2_CSM_HEADER_SIZE);

    iap2_param_string(&p, 0, cfg->name);
    iap2_param_string(&p, 1, cfg->model_identifier);
    iap2_param_string(&p, 2, cfg->manufacturer);
    iap2_param_string(&p, 3, cfg->serial_number);
    iap2_param_string(&p, 4, cfg->firmware_version);
    iap2_param_string(&p, 5, cfg->hardware_version);
    iap2_param_u16_array(&p, 6, kSent, sizeof(kSent) / sizeof(kSent[0]));
    iap2_param_u16_array(&p, 7, kReceived, sizeof(kReceived) / sizeof(kReceived[0]));
    iap2_param_u8(&p, 8, 2);    /* power providing capability: provides power */
    iap2_param_u16(&p, 9, 20);  /* max current drawn: 20 mA */

    iap2_params_init(&g, group, sizeof(group));
    iap2_param_u8(&g, 0, 1);
    iap2_param_string(&g, 1, cfg->ea_protocol);
    iap2_param_u8(&g, 2, 0);
    iap2_param_raw(&p, 10, g.buf, g.len);

    iap2_param_string(&p, 12, cfg->language);
    {
        const char *langs[1] = {cfg->language};
        iap2_param_string_array(&p, 13, langs, 1);
    }

    /* USBHostTransport group (16): component 0, interface = NCM control interface */
    iap2_params_init(&g, group, sizeof(group));
    iap2_param_u16(&g, 0, 0);
    iap2_param_string(&g, 1, "USBHostTransport");
    iap2_param_void(&g, 2);
    iap2_param_u8(&g, 3, cfg->ncm_interface);
    iap2_param_void(&g, 4);
    iap2_param_raw(&p, 16, g.buf, g.len);

    /* HID component group (18): Media Playback Remote */
    iap2_params_init(&g, group, sizeof(group));
    iap2_param_u16(&g, 0, 0);
    iap2_param_string(&g, 1, "Media Playback Remote");
    iap2_param_u8(&g, 2, 1);
    iap2_param_raw(&p, 18, g.buf, g.len);

    return finish_frame(out, cap, IAP2_MSG_IDENTIFICATION_INFORMATION, &p);
}

size_t iap2_msg_carplay_start_session_wired(uint8_t *out, size_t cap, const char *ipv6_address,
                                            uint16_t airplay_port, const char *device_identifier,
                                            const char *public_key_hex, const char *source_version)
{
    uint8_t group[128];
    iap2_params_t p, g;
    if (cap < IAP2_CSM_HEADER_SIZE) return 0;
    iap2_params_init(&p, out + IAP2_CSM_HEADER_SIZE, cap - IAP2_CSM_HEADER_SIZE);

    iap2_params_init(&g, group, sizeof(group));
    iap2_param_string(&g, 0, ipv6_address);
    iap2_param_raw(&p, 0, g.buf, g.len);   /* group 0 = wired */
    iap2_param_u32(&p, 2, airplay_port);
    if (device_identifier != NULL) {
        iap2_param_string(&p, 3, device_identifier);
    }
    iap2_param_string(&p, 4, public_key_hex);
    iap2_param_string(&p, 5, source_version);

    return finish_frame(out, cap, IAP2_MSG_CARPLAY_START_SESSION, &p);
}

size_t iap2_msg_authentication_certificate(uint8_t *out, size_t cap, const uint8_t *cert, size_t cert_len)
{
    iap2_params_t p;
    if (cap < IAP2_CSM_HEADER_SIZE) return 0;
    iap2_params_init(&p, out + IAP2_CSM_HEADER_SIZE, cap - IAP2_CSM_HEADER_SIZE);
    iap2_param_raw(&p, 0, cert, cert_len);
    return finish_frame(out, cap, IAP2_MSG_AUTHENTICATION_CERTIFICATE, &p);
}

size_t iap2_msg_authentication_response(uint8_t *out, size_t cap, const uint8_t *sig, size_t sig_len)
{
    iap2_params_t p;
    if (cap < IAP2_CSM_HEADER_SIZE) return 0;
    iap2_params_init(&p, out + IAP2_CSM_HEADER_SIZE, cap - IAP2_CSM_HEADER_SIZE);
    iap2_param_raw(&p, 0, sig, sig_len);
    return finish_frame(out, cap, IAP2_MSG_AUTHENTICATION_RESPONSE, &p);
}

size_t iap2_msg_power_source_update(uint8_t *out, size_t cap, uint16_t available_ma)
{
    iap2_params_t p;
    if (cap < IAP2_CSM_HEADER_SIZE) return 0;
    iap2_params_init(&p, out + IAP2_CSM_HEADER_SIZE, cap - IAP2_CSM_HEADER_SIZE);
    iap2_param_u16(&p, 0, available_ma);
    iap2_param_u8(&p, 1, 1);  /* charging */
    return finish_frame(out, cap, IAP2_MSG_POWER_SOURCE_UPDATE, &p);
}

size_t iap2_msg_start_now_playing(uint8_t *out, size_t cap)
{
    /* Media item properties {title 1, album 4, artist 6, duration 12} and
     * playback properties {status 0, elapsed 1, queue index 2, queue count 3, app name 7}.
     * Artwork (param 26) needs the file-transfer session (session 12), omitted for now. */
    uint8_t group[64];
    iap2_params_t p, g;
    if (cap < IAP2_CSM_HEADER_SIZE) return 0;
    iap2_params_init(&p, out + IAP2_CSM_HEADER_SIZE, cap - IAP2_CSM_HEADER_SIZE);

    iap2_params_init(&g, group, sizeof(group));
    iap2_param_void(&g, 1);
    iap2_param_void(&g, 4);
    iap2_param_void(&g, 6);
    iap2_param_void(&g, 12);
    iap2_param_raw(&p, 0, g.buf, g.len);

    iap2_params_init(&g, group, sizeof(group));
    iap2_param_void(&g, 0);
    iap2_param_void(&g, 1);
    iap2_param_void(&g, 2);
    iap2_param_void(&g, 3);
    iap2_param_void(&g, 7);
    iap2_param_raw(&p, 1, g.buf, g.len);

    return finish_frame(out, cap, IAP2_MSG_START_NOW_PLAYING_UPDATES, &p);
}

size_t iap2_msg_start_hid_media_remote(uint8_t *out, size_t cap, uint16_t vendor_id, uint16_t product_id)
{
    static const uint8_t kMediaRemoteDescriptor[] = {
        0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,
        0x95, 0x04, 0x09, 0xb0, 0x09, 0xb1, 0x09, 0xb5, 0x09, 0xb6, 0x81, 0x02,
        0x75, 0x04, 0x95, 0x01, 0x81, 0x03, 0xc0,
    };
    iap2_params_t p;
    if (cap < IAP2_CSM_HEADER_SIZE) return 0;
    iap2_params_init(&p, out + IAP2_CSM_HEADER_SIZE, cap - IAP2_CSM_HEADER_SIZE);
    iap2_param_u16(&p, 0, 0);   /* media playback component identifier */
    iap2_param_u16(&p, 1, vendor_id);
    iap2_param_u16(&p, 2, product_id);
    iap2_param_raw(&p, 4, kMediaRemoteDescriptor, sizeof(kMediaRemoteDescriptor));
    return finish_frame(out, cap, IAP2_MSG_START_HID, &p);
}
