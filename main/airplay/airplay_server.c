/* Minimal AirPlay server for wired CarPlay over CDC-NCM IPv6 (milestone 4.5).
 * Protocol details verified against the iPhone and the nbt_carplay / carplay_esp32_p4x references.
 * Personal experiment only: public MFi software identity, not distributed or commercial.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"

#include "cp_bplist.h"
#include "cp_crypto.h"
#include "info_plist_data.h"
#include "annexb.h"
#include "monocypher.h"
#include "monocypher-ed25519.h"

#include "airplay_server.h"
#include "carplay_ncm.h"
#include "mfi_local.h"
#include "carplay_video.h"

static const char *TAG = "airplay";

#define PLIST_TYPE     "application/x-apple-binary-plist"
#define FEATURES       0x615653aee2ULL
#define SOURCE_VERSION "1.0"
#define MAIN_UUID      "e5f7a68d-7b0f-4305-984b-974f677a150b"
#define PIN            "3939"
#define DISP_W         480
#define DISP_H         272
#define DISP_FPS       30
#define MAX_PAIRINGS   8
#define RAW_CAP        (64 * 1024)
#define PLAIN_CAP      (64 * 1024)
#define FRAME_MAX      0x4000
#define TMP_CAP        (8 * 1024)

enum { T_METHOD = 0, T_ID = 1, T_SALT = 2, T_KEY = 3, T_PROOF = 4, T_DATA = 5, T_STATE = 6, T_ERROR = 7, T_SIG = 10 };

typedef struct {
    uint8_t key_read[32], key_write[32];
    uint64_t n_read, n_write;
} ap_cipher_t;

typedef struct {
    int sock;
    uint8_t *raw, *plain, *tmp;   /* PSRAM */
    size_t rn, pn;
    ap_cipher_t ctrl;
    bool encrypted, encrypt_next;
    struct srp srp;
    bool srp_ready, have_K;
    uint8_t K[64];
    uint8_t eph_secret[32], eph_public[32], peer_eph[32], shared[32], verify_key[32];
    bool have_shared, is_current;
    /* event + timing */
    int ev_listen, ev_sock, ntp_sock, keepalive_sock;
    ap_cipher_t ev;
    /* ev.n_write + ev_sock writes are serialised by s_ev_mtx (see below) */
    volatile uint32_t ev_cseq;  /* outgoing POST /command CSeq on the event channel */
    TaskHandle_t ev_task, ntp_task;
    /* screen */
    int screen_listen;
    uint16_t screen_port;
    TaskHandle_t screen_task;
    uint8_t screen_key[32];
    uint64_t screen_counter;
    uint8_t screen_nal_len;
    uint8_t *screen_params;      /* PSRAM, Annex B SPS/PPS */
    size_t screen_params_len;
    volatile bool screen_force_key;
    volatile bool closing;
    uint32_t last_rx_tick;
} ap_session_t;

typedef struct {
    char method[16], path[128], protocol[16];
    unsigned cseq;
    bool has_cseq;
    const uint8_t *body;
    unsigned body_n;
} ap_request_t;

typedef struct {
    int status;
    const char *type;
    uint8_t *body;
    unsigned body_n;
} ap_response_t;

static bool s_inited, s_running;
static uint16_t s_port;
static int s_listen = -1;
static TaskHandle_t s_listen_task;
static ap_session_t *s_current, *s_active;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
/* Serialises ChaCha20 write counter and byte order on the encrypted event
 * socket. Replaces the old non-atomic `ev_busy` spin flag (two cores could
 * both pass the check and interleave sealed frames / nonces). Static plain and
 * sealed buffers avoid malloc/free on every touch point. */
static SemaphoreHandle_t s_ev_mtx;
static uint8_t s_ev_plain[1536];
static uint8_t s_ev_sealed[1800];

static bool ev_lock(int timeout_ms)
{
    SemaphoreHandle_t m = s_ev_mtx;
    if (!m) {
        taskENTER_CRITICAL(&s_lock);
        if (!s_ev_mtx) s_ev_mtx = xSemaphoreCreateMutex();
        m = s_ev_mtx;
        taskEXIT_CRITICAL(&s_lock);
        if (!m) return false;
    }
    return xSemaphoreTake(m, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

static void ev_unlock(void)
{
    if (s_ev_mtx) xSemaphoreGive(s_ev_mtx);
}

static uint8_t s_seed[32], s_public[32], s_secret[64];
static char s_pub_hex[65], s_device_id[40];
static char s_pair_ids[MAX_PAIRINGS][64];
static uint8_t s_pair_ltpk[MAX_PAIRINGS][32];
static int s_npairings;

static airplay_video_cb_t s_video_cb;
static void *s_video_ctx;

static const uint8_t KNOB_DESCRIPTOR[] = {
    0x05, 0x01, 0x09, 0x08, 0xa1, 0x01, 0x05, 0x09, 0x09, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81,
    0x02, 0x05, 0x0c, 0x0a, 0x23, 0x02, 0x0a, 0x24, 0x02, 0x95, 0x02, 0x81, 0x02, 0x95, 0x05, 0x81, 0x01, 0x05, 0x01,
    0x09, 0x01, 0xa1, 0x00, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02, 0xc0,
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06, 0xc0};

extern const uint8_t mfi_certificate_p7b[];
extern const size_t mfi_certificate_p7b_len;

/* ---------------- helpers ---------------- */

static void put16le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static uint16_t get16le(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t get32le(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void put16be(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32be(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static int tlv_get(const uint8_t *b, unsigned n, unsigned type, uint8_t *out, unsigned cap)
{
    unsigned at = 0, got = 0;
    while (at + 2 <= n) {
        unsigned t = b[at], len = b[at + 1];
        at += 2;
        if (len > n - at) break;
        /* iPhone splits 384-byte keys into 255+129 TLV chunks: append, never overwrite. */
        if (t == type && len <= cap - got) { memcpy(out + got, b + at, len); got += len; }
        at += len;
    }
    return (int)got;
}

static void tlv_put(uint8_t *b, unsigned *at, unsigned type, const uint8_t *v, unsigned n)
{
    do {
        unsigned k = n > 255 ? 255 : n;
        b[(*at)++] = (uint8_t)type;
        b[(*at)++] = (uint8_t)k;
        memcpy(b + *at, v, k);
        *at += k;
        v += k;
        n -= k;
    } while (n);
}

static void tlv_byte(uint8_t *b, unsigned *at, unsigned type, unsigned v)
{
    uint8_t x = (uint8_t)v;
    tlv_put(b, at, type, &x, 1);
}

static void tlv_error(ap_response_t *a, unsigned state)
{
    uint8_t *b = (uint8_t *)malloc(6);
    if (!b) { a->status = 500; return; }
    unsigned at = 0;
    tlv_byte(b, &at, T_STATE, state);
    tlv_byte(b, &at, T_ERROR, 2);
    a->body = b;
    a->body_n = at;
    a->type = "application/pairing+tlv8";
}

static int recv_timeout(int fd, uint8_t *buf, size_t len, int ms)
{
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv = { .tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000 };
    int r = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (r < 0 && errno == EINTR) return 0;
    if (r <= 0) return r;   /* 0 = timeout, -1 = error */
    r = (int)recv(fd, buf, len, 0);
    if (r < 0 && errno == EINTR) return 0;
    return r;
}

static int accept_timeout(int fd, int ms)
{
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv = { .tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000 };
    int r = select(fd + 1, &rfds, NULL, NULL, &tv);
    /* 0 is a valid stdin fd, never a "retry" sentinel: all callers use <0 for
     * timeout/EINTR. Returning 0 here previously created a session on fd=0 and
     * closed the console fd, hanging the whole VFS select state machine. */
    if (r <= 0) return -1;
    return (int)accept(fd, NULL, NULL);
}

static int send_all(int fd, const uint8_t *buf, size_t n)
{
    size_t off = 0;
    while (off < n) {
        int k = (int)send(fd, buf + off, n - off, 0);
        if (k <= 0) return -1;
        off += (size_t)k;
    }
    return 0;
}

static int recv_all(int fd, uint8_t *buf, size_t n, int timeout_ms)
{
    size_t off = 0;
    while (off < n) {
        int k = recv_timeout(fd, buf + off, n - off, timeout_ms);
        if (k <= 0) return -1;
        off += (size_t)k;
    }
    return 0;
}

/* ---------------- encrypted control frames ---------------- */

static uint8_t *seal_frames(ap_cipher_t *c, const uint8_t *in, unsigned n, unsigned *out_n)
{
    unsigned frames = n ? (n + FRAME_MAX - 1) / FRAME_MAX : 1;
    uint8_t *out = (uint8_t *)malloc(n + frames * 18);
    if (!out) return NULL;
    unsigned off = 0, at = 0;
    do {
        uint8_t nonce[12];
        unsigned k = n - off > FRAME_MAX ? FRAME_MAX : n - off;
        put16le(out + at, (uint16_t)k);
        nonce_counter(nonce, c->n_write++);
        aead_seal(c->key_write, nonce, out + at, 2, in + off, k, out + at + 2);
        at += 2 + k + 16;
        off += k;
    } while (off < n);
    *out_n = at;
    return out;
}

static uint8_t *seal_frames_into(ap_cipher_t *c, const uint8_t *in, unsigned n,
                                 uint8_t *out, unsigned out_cap, unsigned *out_n)
{
    unsigned frames = n ? (n + FRAME_MAX - 1) / FRAME_MAX : 1;
    if ((size_t)n + (size_t)frames * 18 > out_cap) return NULL;
    unsigned off = 0, at = 0;
    do {
        uint8_t nonce[12];
        unsigned k = n - off > FRAME_MAX ? FRAME_MAX : n - off;
        put16le(out + at, (uint16_t)k);
        nonce_counter(nonce, c->n_write++);
        aead_seal(c->key_write, nonce, out + at, 2, in + off, k, out + at + 2);
        at += 2 + k + 16;
        off += k;
    } while (off < n);
    *out_n = at;
    return out;
}

static int open_frames(ap_cipher_t *c, uint8_t *buf, unsigned *bufn,
                       uint8_t *plain, unsigned *plainn, unsigned plain_size)
{
    unsigned at = 0;
    while (*bufn - at >= 2) {
        unsigned k = get16le(buf + at);
        uint8_t nonce[12];
        if (*bufn - at < 2 + k + 16) break;
        if (*plainn + k > plain_size) return -1;
        nonce_counter(nonce, c->n_read++);
        if (aead_open(c->key_read, nonce, buf + at, 2, buf + at + 2, k + 16, plain + *plainn)) return -1;
        *plainn += k;
        at += 2 + k + 16;
    }
    memmove(buf, buf + at, *bufn - at);
    *bufn -= at;
    return 0;
}

/* ---------------- HTTP / RTSP parsing ---------------- */

static int parse_request(const uint8_t *buf, unsigned n, ap_request_t *r)
{
    const char *end = NULL;
    unsigned i, head, clen = 0;
    char line[512];
    for (i = 0; i + 3 < n; ++i) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            end = (const char *)buf + i;
            break;
        }
    }
    if (!end) return n > 16384 ? -1 : 0;
    head = (unsigned)(end - (const char *)buf) + 4;
    memset(r, 0, sizeof(*r));
    const char *p = (const char *)buf;
    while (p < end) {
        const char *e = p;
        while (e < end && *e != '\r') ++e;
        unsigned k = (unsigned)(e - p) < sizeof(line) - 1 ? (unsigned)(e - p) : sizeof(line) - 1;
        memcpy(line, p, k);
        line[k] = 0;
        if (p == (const char *)buf) {
            if (sscanf(line, "%15s %127s %15s", r->method, r->path, r->protocol) < 2) return -1;
            if (!r->protocol[0]) strcpy(r->protocol, "RTSP/1.0");
        } else if (!strncasecmp(line, "content-length:", 15)) {
            clen = (unsigned)strtoul(line + 15, NULL, 10);
        } else if (!strncasecmp(line, "cseq:", 5)) {
            r->cseq = (unsigned)strtoul(line + 5, NULL, 10);
            r->has_cseq = true;
        }
        p = e + 2;
    }
    if (clen > 512 * 1024) return -1;
    if (n < head + clen) return 0;
    r->body = buf + head;
    r->body_n = clen;
    return (int)(head + clen);
}

static uint8_t *build_response(const ap_request_t *q, const ap_response_t *a, unsigned *n)
{
    char head[512];
    int k = snprintf(head, sizeof(head), "%s %d %s\r\n", q->protocol, a->status,
                     a->status == 200 ? "OK" : a->status == 400 ? "Bad Request" :
                     a->status == 403 ? "Forbidden" : a->status == 404 ? "Not Found" :
                     "Internal Server Error");
    if (a->type) k += snprintf(head + k, sizeof(head) - k, "Content-Type: %s\r\n", a->type);
    if (q->has_cseq) k += snprintf(head + k, sizeof(head) - k, "CSeq: %u\r\n", q->cseq);
    k += snprintf(head + k, sizeof(head) - k, "Content-Length: %u\r\n\r\n", a->body_n);
    uint8_t *out = (uint8_t *)malloc((unsigned)k + a->body_n);
    if (!out) return NULL;
    memcpy(out, head, (unsigned)k);
    if (a->body_n) memcpy(out + k, a->body, a->body_n);
    *n = (unsigned)k + a->body_n;
    return out;
}

static void plist_answer(ap_response_t *a, struct bp *v)
{
    a->body = bp_encode(v, &a->body_n);
    a->type = PLIST_TYPE;
    if (!a->body) a->status = 500;
    bp_free(v);
}

static int send_answer(ap_session_t *s, const ap_request_t *q, ap_response_t *a)
{
    unsigned n = 0;
    uint8_t *wire = build_response(q, a, &n);
    free(a->body);
    a->body = NULL;
    if (!wire) return -1;
    int r;
    if (s->encrypted) {
        unsigned wn = 0;
        uint8_t *sealed = seal_frames(&s->ctrl, wire, n, &wn);
        r = sealed ? send_all(s->sock, sealed, wn) : -1;
        free(sealed);
    } else {
        r = send_all(s->sock, wire, n);
    }
    free(wire);
    if (s->encrypt_next) { s->encrypt_next = false; s->encrypted = true; }
    return r;
}

/* ---------------- NVS identity / pairings ---------------- */

static void hex_of(const uint8_t *b, unsigned n, char *out)
{
    static const char h[] = "0123456789abcdef";
    for (unsigned i = 0; i < n; i++) { out[2 * i] = h[b[i] >> 4]; out[2 * i + 1] = h[b[i] & 15]; }
    out[2 * n] = 0;
}

static void make_device_id(void)
{
    uint8_t rnd[6];
    esp_fill_random(rnd, sizeof(rnd));
    const uint8_t *mac = carplay_ncm_mac();
    if (mac) memcpy(rnd, mac, 6);
    snprintf(s_device_id, sizeof(s_device_id), "%02x:%02x:%02x:%02x:%02x:%02x",
             rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5]);
}

static void load_pairings(nvs_handle_t h)
{
    s_npairings = 0;
    for (int i = 0; i < MAX_PAIRINGS; i++) {
        char pk[16], kk[16];
        snprintf(pk, sizeof(pk), "p%d", i);
        snprintf(kk, sizeof(kk), "k%d", i);
        size_t len = sizeof(s_pair_ids[i]);
        if (nvs_get_str(h, pk, s_pair_ids[i], &len) == ESP_OK && len > 1) {
            size_t klen = 32;
            if (nvs_get_blob(h, kk, s_pair_ltpk[i], &klen) == ESP_OK && klen == 32) {
                s_npairings = i + 1;
            }
        }
    }
}

static void save_pairing(const char *id, const uint8_t ltpk[32])
{
    int slot = -1;
    for (int i = 0; i < s_npairings; i++) {
        if (!strcmp(s_pair_ids[i], id)) { slot = i; break; }
    }
    if (slot < 0) {
        if (s_npairings < MAX_PAIRINGS) slot = s_npairings++;
        else { slot = 0; memmove(s_pair_ids, s_pair_ids + 1, sizeof(s_pair_ids[0]) * (MAX_PAIRINGS - 1));
               memmove(s_pair_ltpk, s_pair_ltpk + 1, sizeof(s_pair_ltpk[0]) * (MAX_PAIRINGS - 1));
               slot = MAX_PAIRINGS - 1; }
    }
    snprintf(s_pair_ids[slot], sizeof(s_pair_ids[slot]), "%s", id);
    memcpy(s_pair_ltpk[slot], ltpk, 32);
    nvs_handle_t h;
    if (nvs_open("ap_airplay", NVS_READWRITE, &h) == ESP_OK) {
        char pk[16], kk[16];
        snprintf(pk, sizeof(pk), "p%d", slot);
        snprintf(kk, sizeof(kk), "k%d", slot);
        nvs_set_str(h, pk, s_pair_ids[slot]);
        nvs_set_blob(h, kk, s_pair_ltpk[slot], 32);
        nvs_commit(h);
        nvs_close(h);
    }
}

static const uint8_t *pairing_key(const char *id)
{
    for (int i = 0; i < s_npairings; i++)
        if (!strcmp(s_pair_ids[i], id)) return s_pair_ltpk[i];
    return NULL;
}

esp_err_t airplay_server_init(void)
{
    if (s_inited) return ESP_OK;
    nvs_handle_t h;
    esp_err_t err = nvs_open("ap_airplay", NVS_READWRITE, &h);
    if (err != ESP_OK) return err;

    size_t len = sizeof(s_seed);
    if (nvs_get_blob(h, "seed", s_seed, &len) != ESP_OK || len != 32) {
        esp_fill_random(s_seed, 32);
        nvs_set_blob(h, "seed", s_seed, 32);
        nvs_commit(h);
        ESP_LOGI(TAG, "generated new Ed25519 identity");
    }
    nvs_close(h);
    ed25519_keys(s_seed, s_secret, s_public);
    hex_of(s_public, 32, s_pub_hex);
    make_device_id();
    if (nvs_open("ap_airplay", NVS_READONLY, &h) == ESP_OK) {
        load_pairings(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "identity %s (paired iPhones: %d)", s_device_id, s_npairings);
    s_inited = true;
    return ESP_OK;
}

const char *airplay_server_public_key_hex(void)
{
    return s_inited ? s_pub_hex : NULL;
}

void airplay_server_set_video_cb(airplay_video_cb_t cb, void *ctx)
{
    s_video_cb = cb;
    s_video_ctx = ctx;
}

/* ---------------- /info ---------------- */

/* LPCM format bits (CarPlay wired, from the xcertplay/nbt reference). */
#define F_ASSISTANT 0x4540ULL
#define F_NAVIGATION 0xcc00ULL
#define F_PHONE     0x54ULL
#define F_MEDIA     0x8800ULL
#define F_MIC       0x14ULL

static struct bp *info_resource(int id)
{
    struct bp *r = bp_dict();
    bp_set(r, "resourceID", bp_int(id));
    bp_set(r, "transferType", bp_int(1));
    bp_set(r, "transferPriority", bp_int(100));
    bp_set(r, "takeConstraint", bp_int(100));
    bp_set(r, "borrowConstraint", bp_int(100));
    bp_set(r, "unborrowConstraint", bp_int(100));
    return r;
}

static struct bp *info_app_state(int id, const char *key, long long v, int boolean)
{
    struct bp *a = bp_dict();
    bp_set(a, "appStateID", bp_int(id));
    bp_set(a, key, boolean ? bp_bool((int)v) : bp_int(v));
    return a;
}

static void info_latency(struct bp *list, int type, const char *audio_type)
{
    struct bp *e = bp_add(list, bp_dict());
    bp_set(e, "type", bp_int(type));
    if (audio_type) bp_set(e, "audioType", bp_str(audio_type));
    bp_set(e, "inputLatencyMicros", bp_int(0));
    bp_set(e, "outputLatencyMicros", bp_int(0));
}

static void info_format(struct bp *list, int type, const char *audio_type,
                        unsigned long long out, unsigned long long in)
{
    struct bp *e = bp_add(list, bp_dict());
    bp_set(e, "type", bp_int(type));
    bp_set(e, "audioType", bp_str(audio_type));
    bp_set(e, "audioOutputFormats", bp_uint(out));
    if (in) bp_set(e, "audioInputFormats", bp_uint(in));
}

static struct bp *hid_device(unsigned uid, const char *name)
{
    struct bp *d = bp_dict();
    char id[16];
    snprintf(id, sizeof(id), "%x", uid);
    bp_set(d, "hidProductID", bp_int(1));
    bp_set(d, "hidVendorID", bp_int(2));
    bp_set(d, "hidCountryCode", bp_int(0));
    bp_set(d, "uuid", bp_str(id));
    bp_set(d, "name", bp_str(name));
    bp_set(d, "displayUUID", bp_str(MAIN_UUID));
    bp_set(d, "hidDescriptor", bp_data(KNOB_DESCRIPTOR, sizeof(KNOB_DESCRIPTOR)));
    return d;
}

__attribute__((unused))
static struct bp *info_plist(void)
{
    struct bp *d = bp_dict();
    bp_set(d, "sourceVersion", bp_str(SOURCE_VERSION));
    bp_set(d, "features", bp_uint(FEATURES));
    bp_set(d, "statusFlags", bp_int(4));
    bp_set(d, "model", bp_str("HRCluster"));
    bp_set(d, "manufacturer", bp_str("HRCluster"));
    bp_set(d, "deviceID", bp_str(s_device_id));
    struct bp *bt = bp_set(d, "bluetoothIDs", bp_array());
    bp_add(bt, bp_str("02:00:00:00:00:01"));
    bp_set(d, "name", bp_str("HR Cluster"));
    bp_set(d, "rightHandDrive", bp_bool(0));
    bp_set(d, "keepAliveLowPower", bp_bool(0));
    bp_set(d, "keepAliveSendStatsAsBody", bp_bool(0));
    struct bp *modes = bp_set(d, "modes", bp_dict());
    struct bp *list = bp_set(modes, "resources", bp_array());
    bp_add(list, info_resource(1));
    bp_add(list, info_resource(2));
    list = bp_set(modes, "appStates", bp_array());
    bp_add(list, info_app_state(2, "state", 0, 1));
    bp_add(list, info_app_state(1, "speechMode", -1, 0));
    bp_add(list, info_app_state(3, "state", 0, 1));
    list = bp_set(d, "audioLatencies", bp_array());
    info_latency(list, 100, 0);
    info_latency(list, 100, "default");
    info_latency(list, 100, "media");
    info_latency(list, 100, "telephony");
    info_latency(list, 100, "speechRecognition");
    info_latency(list, 100, "alert");
    info_latency(list, 101, 0);
    info_latency(list, 101, "default");
    list = bp_set(d, "audioFormats", bp_array());
    info_format(list, 100, "compatibility", F_ASSISTANT, F_MIC);
    info_format(list, 101, "compatibility", F_NAVIGATION, 0);
    info_format(list, 100, "default", F_ASSISTANT, F_MIC);
    info_format(list, 100, "alert", F_NAVIGATION, 0);
    info_format(list, 100, "media", F_MEDIA, 0);
    info_format(list, 100, "telephony", F_PHONE, F_MIC);
    info_format(list, 100, "speechRecognition", F_ASSISTANT, F_MIC);
    info_format(list, 101, "default", F_NAVIGATION, 0);
    list = bp_set(d, "extendedFeatures", bp_array());
    bp_add(list, bp_str("vocoderInfo"));
    bp_add(list, bp_str("enhancedRequestCarUI"));
    list = bp_set(d, "displays", bp_array());
    struct bp *disp = bp_add(list, bp_dict());
    bp_set(disp, "uuid", bp_str(MAIN_UUID));
    bp_set(disp, "type", bp_int(110));
    bp_set(disp, "maxFPS", bp_int(DISP_FPS));
    bp_set(disp, "widthPixels", bp_int(DISP_W));
    bp_set(disp, "heightPixels", bp_int(DISP_H));
    bp_set(disp, "widthPixelsMax", bp_int(DISP_W));
    bp_set(disp, "heightPixelsMax", bp_int(DISP_H));
    bp_set(disp, "widthPhysical", bp_int(110));
    bp_set(disp, "heightPhysical", bp_int(62));
    bp_set(disp, "features", bp_int(0x02));    /* knobs */
    bp_set(disp, "primaryInputDevice", bp_int(3));
    bp_set(disp, "uiAppearanceMode", bp_int(0));
    bp_set(disp, "uiAppearanceSetting", bp_int(0));
    bp_set(disp, "mapAppearanceMode", bp_int(0));
    bp_set(disp, "mapAppearanceSetting", bp_int(0));
    struct bp *areas = bp_set(disp, "viewAreas", bp_array());
    struct bp *area = bp_add(areas, bp_dict());
    bp_set(area, "viewAreaIndex", bp_int(0));
    bp_set(area, "widthPixels", bp_int(DISP_W));
    bp_set(area, "heightPixels", bp_int(DISP_H));
    bp_set(area, "originXPixels", bp_int(0));
    bp_set(area, "originYPixels", bp_int(0));
    bp_set(area, "viewAreaTransitionControl", bp_int(0));
    bp_set(area, "viewAreaStatusBarEdge", bp_int(0));
    bp_set(area, "viewAreaSupportsFocusTransfer", bp_bool(0));
    bp_set(disp, "initialViewArea", bp_int(0));
    bp_set(disp, "adjacentViewAreas", bp_array());
    bp_set(disp, "cornerMasks", bp_bool(1));
    list = bp_set(d, "hidDevices", bp_array());
    bp_add(list, hid_device(0x2a2a2a2bu, "HR Cluster Rotary Knob"));
    return d;
}

/* ---------------- pairing ---------------- */

static void pair_setup(ap_session_t *s, const ap_request_t *q, ap_response_t *a)
{
    uint8_t st[1], *A = s->tmp + 4200, *proof = s->tmp + 4800, *data = s->tmp + 1800;
    uint8_t *plain = s->tmp + 3000, *sub = s->tmp + 1200, *out = s->tmp;
    uint8_t *M2 = s->tmp + 4870, *msg = s->tmp + 4930, *sig = s->tmp + 5200;
    unsigned at = 0;
    if (tlv_get(q->body, q->body_n, T_STATE, st, 1) != 1) { tlv_error(a, 0); return; }
    a->type = "application/pairing+tlv8";
    if (st[0] == 1) {
        if (srp_start(&s->srp, "Pair-Setup", PIN)) { tlv_error(a, 2); return; }
        s->srp_ready = true;
        ESP_LOGI(TAG, "pair-setup M1 -> M2 (SRP)");
        tlv_byte(out, &at, T_STATE, 2);
        /* iPhone expects the fixed 384-byte padded B; stripping leading zeros
         * changes the u = H(pad(A) | B) hash and breaks M3 proof verification. */
        tlv_put(out, &at, T_KEY, s->srp.B, sizeof(s->srp.B));
        tlv_put(out, &at, T_SALT, s->srp.salt, sizeof(s->srp.salt));
    } else if (st[0] == 3) {
        int an = tlv_get(q->body, q->body_n, T_KEY, A, 400);
        int pn = tlv_get(q->body, q->body_n, T_PROOF, proof, 64);
        {
            char tlv_info[128] = {0};
            size_t ti = 0;
            for (unsigned off = 0; off + 2 <= q->body_n; ) {
                unsigned t = q->body[off], l = q->body[off + 1];
                off += 2 + l;
                if (off > q->body_n) break;
                ti += (size_t)snprintf(tlv_info + ti, sizeof(tlv_info) - ti, " %u:%u", t, l);
                if (ti >= sizeof(tlv_info) - 12) break;
            }
            ESP_LOGI(TAG, "pair-setup M3 tlvs:%s (A=%d proof=%d)", tlv_info, an, pn);
        }
        if (!s->srp_ready || an <= 0 || pn != 64 ||
            srp_verify(&s->srp, A, (unsigned)an, proof, (unsigned)pn, s->K, M2)) {
            ESP_LOGW(TAG, "pair-setup M3: wrong proof");
            tlv_error(a, 4);
            return;
        }
        s->have_K = true;
        ESP_LOGI(TAG, "pair-setup M3 -> M4");
        tlv_byte(out, &at, T_STATE, 4);
        tlv_put(out, &at, T_PROOF, M2, 64);
    } else if (st[0] == 5) {
        uint8_t key[32], nonce[12], sign_key[32], ltpk[32], id[64];
        int k = tlv_get(q->body, q->body_n, T_DATA, data, 1024);
        if (!s->have_K || k < 16) { tlv_error(a, 6); return; }
        hkdf512(s->K, 64, "Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info", key, 32);
        nonce_label(nonce, "PS-Msg05");
        if (aead_open(key, nonce, NULL, 0, data, (unsigned)k, plain)) {
            ESP_LOGW(TAG, "pair-setup M5 not authentic");
            tlv_error(a, 6);
            return;
        }
        unsigned m = (unsigned)k - 16;
        int idn = tlv_get(plain, m, T_ID, (uint8_t *)id, sizeof(id) - 1);
        if (idn <= 0 || tlv_get(plain, m, T_KEY, ltpk, 32) != 32 ||
            tlv_get(plain, m, T_SIG, sig, 64) != 64) { tlv_error(a, 6); return; }
        id[idn] = 0;
        hkdf512(s->K, 64, "Pair-Setup-Controller-Sign-Salt", "Pair-Setup-Controller-Sign-Info", sign_key, 32);
        memcpy(msg, sign_key, 32);
        memcpy(msg + 32, id, (unsigned)idn);
        memcpy(msg + 32 + idn, ltpk, 32);
        if (ed25519_verify(sig, ltpk, msg, 64 + (unsigned)idn)) {
            ESP_LOGW(TAG, "pair-setup M5: iPhone signature invalid");
            tlv_error(a, 6);
            return;
        }
        save_pairing((const char *)id, ltpk);
        ESP_LOGI(TAG, "pair-setup M5 -> M6: iPhone %s paired", id);
        hkdf512(s->K, 64, "Pair-Setup-Accessory-Sign-Salt", "Pair-Setup-Accessory-Sign-Info", sign_key, 32);
        memcpy(msg, sign_key, 32);
        memcpy(msg + 32, s_pub_hex, strlen(s_pub_hex));
        memcpy(msg + 32 + strlen(s_pub_hex), s_public, 32);
        ed25519_sign(sig, s_secret, msg, 64 + (unsigned)strlen(s_pub_hex));
        unsigned sn = 0;
        tlv_put(sub, &sn, T_ID, (const uint8_t *)s_pub_hex, (unsigned)strlen(s_pub_hex));
        tlv_put(sub, &sn, T_KEY, s_public, 32);
        tlv_put(sub, &sn, T_SIG, sig, 64);
        nonce_label(nonce, "PS-Msg06");
        aead_seal(key, nonce, NULL, 0, sub, sn, data);
        tlv_byte(out, &at, T_STATE, 6);
        tlv_put(out, &at, T_DATA, data, sn + 16);
    } else {
        tlv_error(a, st[0] + 1u);
        return;
    }
    a->body = (uint8_t *)malloc(at);
    if (!a->body) { a->status = 500; return; }
    memcpy(a->body, out, at);
    a->body_n = at;
}

static void pair_verify(ap_session_t *s, const ap_request_t *q, ap_response_t *a)
{
    uint8_t st[1], *out = s->tmp, *sub = s->tmp + 1200, *data = s->tmp + 1800;
    uint8_t nonce[12], sig[64], *msg = s->tmp + 4930;
    unsigned at = 0, sn = 0;
    if (tlv_get(q->body, q->body_n, T_STATE, st, 1) != 1) { tlv_error(a, 0); return; }
    a->type = "application/pairing+tlv8";
    if (st[0] == 1) {
        unsigned idn = (unsigned)strlen(s_pub_hex);
        if (tlv_get(q->body, q->body_n, T_KEY, s->peer_eph, 32) != 32) { tlv_error(a, 2); return; }
        x25519_keys(s->eph_secret, s->eph_public);
        x25519_shared(s->shared, s->eph_secret, s->peer_eph);
        hkdf512(s->shared, 32, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info", s->verify_key, 32);
        memcpy(msg, s->eph_public, 32);
        memcpy(msg + 32, s_pub_hex, idn);
        memcpy(msg + 32 + idn, s->peer_eph, 32);
        ed25519_sign(sig, s_secret, msg, 64 + idn);
        tlv_put(sub, &sn, T_ID, (const uint8_t *)s_pub_hex, idn);
        tlv_put(sub, &sn, T_SIG, sig, 64);
        nonce_label(nonce, "PV-Msg02");
        aead_seal(s->verify_key, nonce, NULL, 0, sub, sn, data);
        tlv_byte(out, &at, T_STATE, 2);
        tlv_put(out, &at, T_KEY, s->eph_public, 32);
        tlv_put(out, &at, T_DATA, data, sn + 16);
        ESP_LOGI(TAG, "pair-verify M1 -> M2");
    } else if (st[0] == 3) {
        char id[64];
        int k = tlv_get(q->body, q->body_n, T_DATA, data, 300);
        nonce_label(nonce, "PV-Msg03");
        if (k < 16 || (unsigned)k - 16 > 256 ||
            aead_open(s->verify_key, nonce, NULL, 0, data, (unsigned)k, sub)) {
            ESP_LOGW(TAG, "pair-verify M3 not authentic");
            tlv_error(a, 4);
            return;
        }
        unsigned m = (unsigned)k - 16;
        int idn = tlv_get(sub, m, T_ID, (uint8_t *)id, sizeof(id) - 1);
        if (idn <= 0 || tlv_get(sub, m, T_SIG, sig, 64) != 64) { tlv_error(a, 4); return; }
        id[idn] = 0;
        const uint8_t *ltpk = pairing_key(id);
        if (!ltpk) { ESP_LOGW(TAG, "pair-verify: iPhone %s not paired", id); tlv_error(a, 4); return; }
        memcpy(msg, s->peer_eph, 32);
        memcpy(msg + 32, id, (unsigned)idn);
        memcpy(msg + 32 + idn, s->eph_public, 32);
        if (ed25519_verify(sig, ltpk, msg, 64 + (unsigned)idn)) {
            ESP_LOGW(TAG, "pair-verify: iPhone signature invalid");
            tlv_error(a, 4);
            return;
        }
        hkdf512(s->shared, 32, "Control-Salt", "Control-Write-Encryption-Key", s->ctrl.key_read, 32);
        hkdf512(s->shared, 32, "Control-Salt", "Control-Read-Encryption-Key", s->ctrl.key_write, 32);
        s->ctrl.n_read = s->ctrl.n_write = 0;
        s->have_shared = true;
        s->encrypt_next = true;
        taskENTER_CRITICAL(&s_lock);
        s_current = s;
        s->is_current = true;
        taskEXIT_CRITICAL(&s_lock);
        ESP_LOGI(TAG, "pair-verify done: iPhone %s, control channel encrypted", id);
        tlv_byte(out, &at, T_STATE, 4);
    } else {
        tlv_error(a, st[0] + 1u);
        return;
    }
    a->body = (uint8_t *)malloc(at);
    if (!a->body) { a->status = 500; return; }
    memcpy(a->body, out, at);
    a->body_n = at;
}

/* /auth-setup: MFi AuthV3 (P-256) over X25519 + AES-128-CTR */
static void auth_setup(const ap_request_t *q, ap_response_t *a)
{
    uint8_t eph_secret[32], pub[32], shared[32], key[20], iv[20], digest[32], sig[64], enc[64];
    if (q->body_n != 33 || q->body[0] != 1) { a->status = 400; return; }
    x25519_keys(eph_secret, pub);
    x25519_shared(shared, eph_secret, q->body + 1);
    uint8_t nz = 0;
    for (int i = 0; i < 32; i++) nz |= shared[i];
    if (!nz) { a->status = 400; return; }
    sha1_of(key, (const uint8_t *)"AES-KEY", 7, shared, 32);
    sha1_of(iv, (const uint8_t *)"AES-IV", 6, shared, 32);
    sha256_of(digest, pub, 32, q->body + 1, 32);
    if (mfi_local_sign_digest(digest, 32, sig) != 0) {
        ESP_LOGE(TAG, "auth-setup: MFi P-256 sign failed");
        a->status = 500;
        return;
    }
    if (aes128_ctr(key, iv, sig, 64, enc) != 0) { a->status = 500; return; }
    size_t certn = mfi_certificate_p7b_len;
    a->body = (uint8_t *)malloc(32 + 4 + certn + 4 + 64);
    if (!a->body) { a->status = 500; return; }
    unsigned off = 0;
    memcpy(a->body + off, pub, 32); off += 32;
    put32be(a->body + off, (uint32_t)certn); off += 4;
    memcpy(a->body + off, mfi_certificate_p7b, certn); off += certn;
    put32be(a->body + off, 64); off += 4;
    memcpy(a->body + off, enc, 64); off += 64;
    a->body_n = off;
    a->type = "application/octet-stream";
    ESP_LOGI(TAG, "/auth-setup: P-256 AuthV3 cert=%uB sig=64B sent", (unsigned)certn);
}

/* ---------------- screen stream (type 110) ---------------- */

static void screen_config(ap_session_t *s, const uint8_t *b, unsigned n)
{
    const uint8_t *c = NULL;
    unsigned cn = 0;
    for (unsigned i = 0; i + 4 <= n; i++) {
        if (!memcmp(b + i, "avcC", 4)) { c = b + i + 4; cn = n - i - 4; break; }
    }
    if (!c) { c = b; cn = n; }
    if (cn < 7 || c[0] != 1) {
        ESP_LOGW(TAG, "screen: no avcC record (%u bytes)", n);
        return;
    }
    s->screen_nal_len = (c[4] & 3) + 1u;
    if (!s->screen_params) s->screen_params = (uint8_t *)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s->screen_params) return;
    unsigned at = 5, out = 0;
    for (unsigned k = 0; k < 2 && at < cn; k++) {
        unsigned count = k == 0 ? (c[at] & 0x1f) : c[at];
        at++;
        for (unsigned i = 0; i < count && at + 2 <= cn; i++) {
            unsigned len = ((unsigned)c[at] << 8) | c[at + 1];
            at += 2;
            if (at + len > cn || out + 4 + len > 4096) break;
            memcpy(s->screen_params + out, "\0\0\0\1", 4);
            memcpy(s->screen_params + out + 4, c + at, len);
            out += 4 + len;
            at += len;
        }
    }
    s->screen_params_len = out;
    ESP_LOGI(TAG, "screen: H.264 profile %u level %u, nal_len=%u, SPS/PPS=%uB",
             c[1], c[3], s->screen_nal_len, out);
}

static void screen_task(void *arg)
{
    ap_session_t *s = (ap_session_t *)arg;
    int c = accept_timeout(s->screen_listen, 1000);
    while (c < 0 && s_running && !s->closing) c = accept_timeout(s->screen_listen, 1000);
    if (c < 0) { ESP_LOGW(TAG, "screen: no connection"); vTaskDelete(NULL); return; }
    ESP_LOGI(TAG, "screen: iPhone connected on port %u", s->screen_port);
    uint8_t *head = (uint8_t *)heap_caps_malloc(128, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *body = (uint8_t *)heap_caps_malloc(256 * 1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *plain = (uint8_t *)heap_caps_malloc(256 * 1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *annexb = (uint8_t *)heap_caps_malloc(512 * 1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    static const uint8_t aud[6] = {0, 0, 0, 1, 0x09, 0xf0};
    unsigned frames = 0;
    if (!head || !body || !plain || !annexb) {
        ESP_LOGE(TAG, "screen: PSRAM alloc failed");
        vTaskDelete(NULL);
        return;
    }
    while (s_running && !s->closing) {
        if (recv_all(c, head, 128, 5000) != 0) break;
        unsigned size = get32le(head), op = head[4];
        if (size > 256 * 1024) { ESP_LOGW(TAG, "screen: oversized message %u", size); break; }
        if (size && recv_all(c, body, size, 5000) != 0) break;
        if (op == 1) { screen_config(s, body, size); continue; }
        if (op != 0) continue;   /* opcode 2: 1 Hz heartbeat */
        if (s->screen_force_key) { s->screen_force_key = false; /* keyframe requested via event channel */ }
        const uint8_t *frame = body;
        unsigned fn = size;
        if (size >= 16) {
            uint8_t nonce[12];
            nonce_counter(nonce, s->screen_counter++);
            if (aead_open(s->screen_key, nonce, head, 128, body, size, plain) != 0) {
                ESP_LOGW(TAG, "screen: frame %llu not authentic", (unsigned long long)(s->screen_counter - 1));
                break;
            }
            frame = plain;
            fn = size - 16;
        }
        /* Feed one complete access unit per call: [SPS/PPS on IDR] + slice NALs
         * + AUD. Feeding SPS/PPS, slice and AUD as three separate packets made
         * OpenH264 see parameter-set-only / AUD-only decode calls and lose its
         * reference chain (dsRefLost / dsNoParamSets) within ~1s. */
        const unsigned headroom = 256;
        int key = 0;
        unsigned on = annexb_convert(frame, fn, s->screen_nal_len ? s->screen_nal_len : 4,
                                     annexb + headroom, 512 * 1024 - headroom - sizeof(aud), &key);
        if (!on) continue;
        unsigned prep = 0;
        if (key && s->screen_params_len && s->screen_params_len <= headroom) {
            prep = s->screen_params_len;
            memcpy(annexb + headroom - prep, s->screen_params, prep);
        }
        memcpy(annexb + headroom + on, aud, sizeof(aud));
        if (s_video_cb) s_video_cb(annexb + headroom - prep, prep + on + sizeof(aud), s_video_ctx);
        if (key) ESP_LOGI(TAG, "screen: IDR frame #%u (%uB)", frames + 1, fn);
        if (++frames == 1 || (frames % 100) == 0) {
            ESP_LOGI(TAG, "screen: frames=%u (%uB, key=%d)", frames, fn, key);
        }
    }
    close(c);
    free(head); free(body); free(plain); free(annexb);
    ESP_LOGI(TAG, "screen: task exiting");
    vTaskDelete(NULL);
}

/* ---------------- event + timing connections ---------------- */

static ap_session_t *current_session(void);

/* Send one POST /command on the encrypted event channel. Serialised by
 * s_ev_mtx (never ev_busy spin): nonce order == TCP byte order. Buffers are
 * static so touch reports cost zero heap allocations and zero bplist encode. */
static bool ev_send_body(ap_session_t *s, const uint8_t *body, unsigned body_n, int lock_timeout_ms)
{
    if (!s || !body || !body_n || s->closing) return false;
    uint32_t cseq = __atomic_add_fetch(&s->ev_cseq, 1, __ATOMIC_RELAXED);
    char hdr[160];
    int hn = snprintf(hdr, sizeof(hdr),
                      "POST /command RTSP/1.0\r\n"
                      "Content-Type: application/x-apple-binary-plist\r\n"
                      "Content-Length: %u\r\n"
                      "CSeq: %u\r\n\r\n", body_n, (unsigned)cseq);
    if (hn <= 0 || (unsigned)hn + body_n > sizeof(s_ev_plain)) return false;
    if (!ev_lock(lock_timeout_ms)) return false;
    bool ok = false;
    if (s->ev_sock >= 0 && !s->closing) {
        memcpy(s_ev_plain, hdr, (size_t)hn);
        memcpy(s_ev_plain + hn, body, body_n);
        unsigned sn = 0;
        uint8_t *sealed = seal_frames_into(&s->ev, s_ev_plain, (unsigned)hn + body_n,
                                           s_ev_sealed, sizeof(s_ev_sealed), &sn);
        if (sealed) ok = (send_all(s->ev_sock, sealed, sn) == 0);
    }
    ev_unlock();
    return ok;
}

static bool event_command(ap_session_t *s, const uint8_t *body, unsigned body_n)
{
    return ev_send_body(s, body, body_n, 40);
}

/* Pre-encoded bplist template for hidSendReport(uuid="2a2a2a2a") with a fixed
 * 12-byte hidReport. Only the 12 report bytes are patched per touch point,
 * eliminating ~10 small mallocs and bplist tree construction per report. */
static uint8_t s_touch_tpl[256];
static unsigned s_touch_tpl_len, s_touch_tpl_off;
static bool s_touch_tpl_ready;

static void touch_tpl_init_once(void)
{
    if (s_touch_tpl_ready) return;
    static const uint8_t marker[12] = {0xD0, 0x5A, 0xC3, 0x5A, 0x11, 0x22,
                                       0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    struct bp *d = bp_dict();
    if (!d) return;
    bp_set(d, "type", bp_str("hidSendReport"));
    bp_set(d, "uuid", bp_str("2a2a2a2a"));
    bp_set(d, "hidReport", bp_data(marker, sizeof(marker)));
    unsigned bn = 0;
    uint8_t *body = bp_encode(d, &bn);
    bp_free(d);
    if (body && bn <= sizeof(s_touch_tpl)) {
        for (unsigned i = 0; i + sizeof(marker) <= bn; i++) {
            if (memcmp(body + i, marker, sizeof(marker)) == 0) {
                memcpy(s_touch_tpl, body, bn);
                s_touch_tpl_len = bn;
                s_touch_tpl_off = i;
                s_touch_tpl_ready = true;
                break;
            }
        }
    }
    free(body);
}

static bool send_touch_report(const uint8_t *report, size_t rlen)
{
    ap_session_t *s = current_session();
    if (!s || s->closing || s->ev_sock < 0) return false;
    touch_tpl_init_once();
    if (s_touch_tpl_ready && rlen == AIRPLAY_TOUCH_SLOTS * 6) {
        uint8_t body[256];
        if (s_touch_tpl_len <= sizeof(body)) {
            memcpy(body, s_touch_tpl, s_touch_tpl_len);
            memcpy(body + s_touch_tpl_off, report, rlen);
            return ev_send_body(s, body, s_touch_tpl_len, 25);
        }
    }
    return airplay_server_send_hid("2a2a2a2a", report, rlen);
}

static ap_session_t *current_session(void)
{
    taskENTER_CRITICAL(&s_lock);
    ap_session_t *s = s_current;
    taskEXIT_CRITICAL(&s_lock);
    return s;
}

bool airplay_server_send_hid(const char *uuid, const uint8_t *report, size_t len)
{
    if (!uuid || !report || !len || len > 1024) return false;
    ap_session_t *s = current_session();
    if (!s || s->closing || s->ev_sock < 0) return false;
    struct bp *d = bp_dict();
    bp_set(d, "type", bp_str("hidSendReport"));
    bp_set(d, "uuid", bp_str(uuid));
    bp_set(d, "hidReport", bp_data(report, (unsigned)len));
    unsigned bn = 0;
    uint8_t *body = bp_encode(d, &bn);
    bp_free(d);
    if (!body) return false;
    bool ok = event_command(s, body, bn);
    free(body);
    return ok;
}

bool airplay_server_send_touch(uint8_t id, const uint16_t *x, const uint16_t *y, int slots)
{
    if (!x || !y || slots < 0) return false;
    uint8_t report[AIRPLAY_TOUCH_SLOTS * 6];
    memset(report, 0, sizeof(report));
    report[0] = id;
    report[6] = (id == 1) ? 2 : 1;
    for (int i = 0; i < slots && i < AIRPLAY_TOUCH_SLOTS; i++) {
        uint8_t *r = report + i * 6;
        r[0] = (i == 0) ? id : ((id == 1) ? 2 : 1);
        r[1] = 1;
        r[2] = (uint8_t)(x[i] & 0xff);
        r[3] = (uint8_t)(x[i] >> 8);
        r[4] = (uint8_t)(y[i] & 0xff);
        r[5] = (uint8_t)(y[i] >> 8);
    }
    return send_touch_report(report, sizeof(report));
}

bool airplay_server_send_touch_up(uint8_t id, uint16_t x, uint16_t y)
{
    uint8_t report[AIRPLAY_TOUCH_SLOTS * 6];
    memset(report, 0, sizeof(report));
    report[6] = (id == 1) ? 2 : 1;  /* idle second slot, distinct id, tip=0 */
    report[0] = id;                 /* same contact id being released */
    report[1] = 0;                  /* tip switch: no contact */
    report[2] = (uint8_t)(x & 0xff);
    report[3] = (uint8_t)(x >> 8);
    report[4] = (uint8_t)(y & 0xff);
    report[5] = (uint8_t)(y >> 8);
    return send_touch_report(report, sizeof(report));
}

static void event_task(void *arg)
{
    ap_session_t *s = (ap_session_t *)arg;
    int c = accept_timeout(s->ev_listen, 1000);
    while (c < 0 && s_running && !s->closing) c = accept_timeout(s->ev_listen, 1000);
    if (c < 0) { vTaskDelete(NULL); return; }
    {
        int one = 1;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct timeval snd_tv = { .tv_sec = 0, .tv_usec = 20000 };  /* 20 ms max send block */
        setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));
    }
    s->ev_sock = c;
    hkdf512(s->shared, 32, "Events-Salt", "Events-Write-Encryption-Key", s->ev.key_write, 32);
    hkdf512(s->shared, 32, "Events-Salt", "Events-Read-Encryption-Key", s->ev.key_read, 32);
    s->ev.n_read = s->ev.n_write = 0;
    s->ev_cseq = 0;
    ESP_LOGI(TAG, "event connection up");
    uint8_t *raw = (uint8_t *)heap_caps_malloc(32 * 1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    uint8_t *plain = (uint8_t *)heap_caps_malloc(32 * 1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    unsigned rn = 0, pn = 0;
    if (!raw || !plain) { vTaskDelete(NULL); return; }
    while (s_running && !s->closing) {
        int r = recv_timeout(c, raw + rn, 32 * 1024 - rn, 1000);
        /* recv_timeout() returns 0 on select() timeout / EINTR: keep the event
         * channel open, only <0 is a real socket error. Closing on timeout made
         * the iPhone tear down the whole AirPlay session ~1s after SETUP. */
        if (r == 0) continue;
        if (r < 0) { ESP_LOGW(TAG, "event recv error errno=%d", errno); break; }
        rn += (unsigned)r;
        if (open_frames(&s->ev, raw, &rn, plain, &pn, 32 * 1024) != 0) {
            ESP_LOGW(TAG, "event: frame not authentic");
            break;
        }
        ap_request_t q;
        int used;
        while ((used = parse_request(plain, pn, &q)) > 0) {
            /* Skip RTSP/HTTP status lines (responses from the iPhone), reply to requests. */
            if (strncmp(q.method, "RTSP/", 5) && strncmp(q.method, "HTTP/", 5)) {
                ESP_LOGI(TAG, "event <- %s %s (%u bytes) cseq=%u", q.method, q.path, q.body_n, q.cseq);
                if (!strcmp(q.method, "POST") && strstr(q.path, "/command")) {
                    struct bp *cmd = bp_decode(q.body, q.body_n);
                    const struct bp *req = cmd ? bp_get(cmd, "command") : NULL;
                    const struct bp *fk = cmd ? bp_get(cmd, "forceKeyFrame") : NULL;
                    if ((req && req->type == BP_STR && strstr(req->s, "KeyFrame")) || fk) {
                        s->screen_force_key = true;
                        ESP_LOGI(TAG, "event: forceKeyFrame requested");
                    }
                    bp_free(cmd);
                }
                ap_response_t a = {0};
                a.status = 200;
                unsigned wn = 0;
                uint8_t *wire = build_response(&q, &a, &wn);
                if (wire) {
                    if (ev_lock(50)) {
                        if (s->ev_sock >= 0 && !s->closing) {
                            unsigned sn = 0;
                            uint8_t *sealed = seal_frames_into(&s->ev, wire, wn,
                                                               s_ev_sealed, sizeof(s_ev_sealed), &sn);
                            if (sealed) send_all(c, sealed, sn);
                        }
                        ev_unlock();
                    }
                    free(wire);
                }
            } else {
                ESP_LOGI(TAG, "event <- response %s %s cseq=%u body=%u: %.*s", q.method, q.path, q.cseq,
                         q.body_n, q.body_n > 200 ? 200 : (int)q.body_n, (const char *)q.body);
            }
            memmove(plain, plain + used, pn - (unsigned)used);
            pn -= (unsigned)used;
        }
        if (used < 0) break;
    }
    free(raw); free(plain);
    close(c);
    s->ev_sock = -1;
    vTaskDelete(NULL);
}

static uint64_t ntp_now(void)
{
    return ((uint64_t)time(NULL) + 2208988800ULL) << 32;
}

static void timing_task(void *arg)
{
    ap_session_t *s = (ap_session_t *)arg;
    uint8_t m[128], a[32];
    while (s_running && !s->closing) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s->ntp_sock, &rfds);
        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        if (select(s->ntp_sock + 1, &rfds, NULL, NULL, &tv) <= 0) continue;
        struct sockaddr_in6 from;
        socklen_t flen = sizeof(from);
        int n = (int)recvfrom(s->ntp_sock, m, sizeof(m), 0, (struct sockaddr *)&from, &flen);
        if (n < 32) continue;
        if (m[1] == 211 || m[1] == 210) {
            memset(a, 0, sizeof(a));
            a[0] = 0x80;
            a[1] = (uint8_t)(m[1] == 210 ? 211 : 212);
            put16be(a + 2, 7);
            memcpy(a + 8, m + 24, 8);
            uint64_t t = ntp_now();
            for (int i = 0; i < 8; i++) a[16 + i] = (uint8_t)(t >> (56 - 8 * i));
            t = ntp_now();
            for (int i = 0; i < 8; i++) a[24 + i] = (uint8_t)(t >> (56 - 8 * i));
            sendto(s->ntp_sock, a, sizeof(a), 0, (struct sockaddr *)&from, flen);
        }
    }
    vTaskDelete(NULL);
}

/* ---------------- SETUP / dispatch ---------------- */

static void stream_key(const ap_session_t *s, uint64_t connection, uint8_t key[32])
{
    char salt[64];
    snprintf(salt, sizeof(salt), "DataStream-Salt%llu", (unsigned long long)connection);
    hkdf512(s->shared, 32, salt, "DataStream-Output-Encryption-Key", key, 32);
}

static void setup_session(ap_session_t *s, const struct bp *d, ap_response_t *a)
{
    struct bp *answer = bp_dict();
    char name[16];
    uint16_t ev_port = 0, ntp_port = 0;
    struct sockaddr_in6 addr;
    socklen_t alen = sizeof(addr);

    /* UDP timing socket */
    s->ntp_sock = socket(AF_INET6, SOCK_DGRAM, 0);
    if (s->ntp_sock >= 0) {
        memset(&addr, 0, sizeof(addr));
        addr.sin6_family = AF_INET6;
        addr.sin6_addr = in6addr_any;
        addr.sin6_port = 0;
        if (bind(s->ntp_sock, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
            getsockname(s->ntp_sock, (struct sockaddr *)&addr, &alen) == 0) {
            ntp_port = ntohs(addr.sin6_port);
            xTaskCreatePinnedToCore(timing_task, "ap_ntp", 3072, s, 5, &s->ntp_task, 0);
        }
    }
    /* TCP event listener */
    s->ev_listen = socket(AF_INET6, SOCK_STREAM, 0);
    if (s->ev_listen >= 0) {
        int one = 1;
        setsockopt(s->ev_listen, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
        memset(&addr, 0, sizeof(addr));
        addr.sin6_family = AF_INET6;
        addr.sin6_addr = in6addr_any;
        addr.sin6_port = 0;
        alen = sizeof(addr);
        if (bind(s->ev_listen, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
            getsockname(s->ev_listen, (struct sockaddr *)&addr, &alen) == 0 &&
            listen(s->ev_listen, 2) == 0) {
            ev_port = ntohs(addr.sin6_port);
            xTaskCreatePinnedToCore(event_task, "ap_event", 5120, s, 5, &s->ev_task, 0);
        }
    }
    bp_set(answer, "timingPort", bp_int(ntp_port));
    bp_set(answer, "eventPort", bp_int(ev_port));
    if (bp_num_or(d, "keepAliveLowPower", 0)) {
        s->keepalive_sock = socket(AF_INET6, SOCK_DGRAM, 0);
        if (s->keepalive_sock >= 0) {
            memset(&addr, 0, sizeof(addr));
            addr.sin6_family = AF_INET6;
            addr.sin6_addr = in6addr_any;
            addr.sin6_port = 0;
            alen = sizeof(addr);
            if (bind(s->keepalive_sock, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
                getsockname(s->keepalive_sock, (struct sockaddr *)&addr, &alen) == 0) {
                bp_set(answer, "keepAlivePort", bp_int(ntohs(addr.sin6_port)));
            }
        }
    }
    struct bp *features = bp_set(answer, "enabledFeatures", bp_array());
    const struct bp *asked = bp_get(d, "features");
    if (asked && asked->type == BP_ARRAY) {
        for (unsigned i = 0; i < asked->n; i++) {
            if (asked->items[i]->type == BP_STR && !strcmp(asked->items[i]->s, "viewAreas"))
                bp_add(features, bp_str("viewAreas"));
        }
    }
    snprintf(name, sizeof(name), "%04x", ev_port);
    ESP_LOGI(TAG, "SETUP session: eventPort=%u timingPort=%u", ev_port, ntp_port);
    plist_answer(a, answer);
}

static void setup_streams(ap_session_t *s, const struct bp *list, ap_response_t *a)
{
    struct bp *answer = bp_dict(), *streams = bp_set(answer, "streams", bp_array());
    if (!s->is_current) { a->status = 403; bp_free(answer); return; }
    if (!s->have_shared) { bp_free(answer); a->status = 400; return; }
    for (unsigned i = 0; i < list->n; i++) {
        const struct bp *st = list->items[i];
        long long type = bp_num_or(st, "type", -1);
        const struct bp *idv = bp_get(st, "streamConnectionID");
        uint64_t connection = idv && idv->type == BP_INT ? (uint64_t)idv->u : 0;
        if (type == 110) {
            if (s->screen_listen < 0) {
                stream_key(s, connection, s->screen_key);
                s->screen_counter = 0;
                s->screen_listen = socket(AF_INET6, SOCK_STREAM, 0);
                int one = 1;
                setsockopt(s->screen_listen, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
                struct sockaddr_in6 addr;
                memset(&addr, 0, sizeof(addr));
                addr.sin6_family = AF_INET6;
                addr.sin6_addr = in6addr_any;
                addr.sin6_port = 0;
                socklen_t alen = sizeof(addr);
                if (bind(s->screen_listen, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
                    getsockname(s->screen_listen, (struct sockaddr *)&addr, &alen) == 0 &&
                    listen(s->screen_listen, 2) == 0) {
                    s->screen_port = ntohs(addr.sin6_port);
                    xTaskCreatePinnedToCore(screen_task, "ap_screen", 8192, s, 5, &s->screen_task, 0);
                    struct bp *e = bp_add(streams, bp_dict());
                    bp_set(e, "type", bp_int(110));
                    bp_set(e, "dataPort", bp_int(s->screen_port));
                    ESP_LOGI(TAG, "SETUP screen stream on port %u", s->screen_port);
                } else {
                    close(s->screen_listen);
                    s->screen_listen = -1;
                }
            }
        } else {
            ESP_LOGI(TAG, "SETUP stream type %lld skipped (video-only)", type);
        }
    }
    plist_answer(a, answer);
}

static void handle(ap_session_t *s, const ap_request_t *q, ap_response_t *a)
{
    a->status = 200;
    if (!strcmp(q->method, "SETUP")) {
        struct bp *d = bp_decode(q->body, q->body_n);
        if (!d) { a->status = 400; return; }
        const struct bp *streams = bp_get(d, "streams");
        if (streams && streams->type == BP_ARRAY) setup_streams(s, streams, a);
        else setup_session(s, d, a);
        bp_free(d);
        return;
    }
    if (!strcmp(q->method, "RECORD")) {
        ESP_LOGI(TAG, "RECORD received");
        return;
    }
    if (!strcmp(q->method, "TEARDOWN")) {
        ESP_LOGI(TAG, "TEARDOWN received");
        return;
    }
    if (strstr(q->path, "/pair-setup")) { pair_setup(s, q, a); return; }
    if (strstr(q->path, "/pair-verify")) { pair_verify(s, q, a); return; }
    if (strstr(q->path, "/auth-setup")) { auth_setup(q, a); return; }
    if (strstr(q->path, "/info")) {
        a->body = (uint8_t *)malloc(INFO_PLIST_LEN);
        if (a->body) { memcpy(a->body, INFO_PLIST_DATA, INFO_PLIST_LEN); a->body_n = INFO_PLIST_LEN; a->type = PLIST_TYPE; }
        else a->status = 500;
        return;
    }
    if (!strcmp(q->method, "POST") && strstr(q->path, "/command")) {
        struct bp *c = bp_decode(q->body, q->body_n);
        if (c) {
            const struct bp *t = bp_get(c, "type");
            const struct bp *v = bp_get(c, "value");
            ESP_LOGI(TAG, "command: type=%s value=%s", t && t->type == BP_STR ? t->s : "?",
                     v && v->type == BP_STR ? v->s : "?");
            bp_free(c);
        }
        return;
    }
    if (!strcmp(q->method, "POST") && strstr(q->path, "/feedback")) return;
    ESP_LOGI(TAG, "<- %s %s (%u bytes): 200", q->method, q->path, q->body_n);
}

static void session_end(ap_session_t *s)
{
    taskENTER_CRITICAL(&s_lock);
    if (s_current == s) s_current = NULL;
    taskEXIT_CRITICAL(&s_lock);
    s->closing = true;
    if (s->screen_task) { close(s->screen_listen); s->screen_listen = -1; }
    if (s->ev_task) { close(s->ev_listen); s->ev_listen = -1; }
    if (s->ntp_task) { close(s->ntp_sock); s->ntp_sock = -1; }
    close(s->keepalive_sock); s->keepalive_sock = -1;
    close(s->sock); s->sock = -1;
    vTaskDelay(pdMS_TO_TICKS(100));   /* let child tasks notice closing */
    if (s->screen_listen >= 0) { close(s->screen_listen); s->screen_listen = -1; }
    if (s->ev_listen >= 0) { close(s->ev_listen); s->ev_listen = -1; }
    if (s->ev_sock >= 0) { close(s->ev_sock); s->ev_sock = -1; }
    if (s->ntp_sock >= 0) { close(s->ntp_sock); s->ntp_sock = -1; }
    free(s->raw); free(s->plain); free(s->tmp); free(s->screen_params);
    free(s);
}

/* Request an IDR from the iPhone over the encrypted control channel. The
 * screen stream is lossy at USB/NCM level; once OpenH264 loses a reference
 * frame (dsRefLost) it cannot recover from P slices alone because the iPhone
 * emits only one IDR per session unless asked. */
static void request_keyframe(ap_session_t *s, uint32_t *cseq)
{
    (void)cseq;
    static const uint8_t kf_plist[65] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd1, 0x01, 0x02, 0x54, 0x74, 0x79, 0x70, 0x65,
        0x5d, 0x66, 0x6f, 0x72, 0x63, 0x65, 0x4b, 0x65, 0x79, 0x46, 0x72, 0x61, 0x6d, 0x65, 0x08, 0x0b,
        0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x1e
    };
    if (ev_send_body(s, kf_plist, sizeof(kf_plist), 30)) {
        ESP_LOGI(TAG, "requested keyframe from iPhone");
    }
}

static void session_task(void *arg)
{
    ap_session_t *s = (ap_session_t *)arg;
    ESP_LOGI(TAG, "control connection accepted");
    s->last_rx_tick = (uint32_t)xTaskGetTickCount();
    uint32_t cseq = 1;
    uint32_t last_kf_tick = 0;
    while (s_running && !s->closing) {
        if (!s->encrypted && (uint32_t)(xTaskGetTickCount() - s->last_rx_tick) > pdMS_TO_TICKS(10000)) {
            ESP_LOGW(TAG, "unpaired control session idle timeout");
            break;
        }
        unsigned cap = s->encrypted ? RAW_CAP : PLAIN_CAP;
        uint8_t *dst = s->encrypted ? s->raw + s->rn : s->plain + s->pn;
        /* 100 ms recv timeout (was 1000 ms): s_need_idr raised by a stream-queue
         * catch-up or decode error is serviced within ~100 ms instead of waiting
         * up to 1-2 s for a feedback interval to elapse. */
        int r = recv_timeout(s->sock, dst, cap - (s->encrypted ? s->rn : s->pn), 100);
        if (r == 0) {
            /* Only ask for a keyframe when the decoder actually needs one (it
             * drops P-frames until the next IDR). A long slow fallback (60 s,
             * was 10 s) is only a safety net if the stream is stuck without the
             * decoder noticing: on an idle CarPlay screen forcing an IDR every
             * 10 s makes iPhone dump a 27-frame burst and an expensive IDR for
             * no visual change. */
            if (s->encrypted && s->screen_task) {
                uint32_t now = (uint32_t)xTaskGetTickCount();
                bool need = carplay_video_needs_keyframe();
                bool fallback = last_kf_tick &&
                    (uint32_t)(now - last_kf_tick) > pdMS_TO_TICKS(60000);
                /* Space repeated keyframe requests >=350 ms apart so a decoder
                 * still waiting for an IDR does not trigger an IDR burst storm. */
                bool spacing_ok = !last_kf_tick ||
                    (uint32_t)(now - last_kf_tick) >= pdMS_TO_TICKS(350);
                if ((need || !last_kf_tick || fallback) && spacing_ok) {
                    last_kf_tick = now;
                    request_keyframe(s, &cseq);
                }
            }
            continue;
        }
        if (r < 0) { ESP_LOGW(TAG, "control recv error: errno=%d", errno); break; }
        s->last_rx_tick = (uint32_t)xTaskGetTickCount();
        if (s->encrypted) {
            s->rn += (unsigned)r;
            if (open_frames(&s->ctrl, s->raw, &s->rn, s->plain, &s->pn, PLAIN_CAP) != 0) {
                ESP_LOGW(TAG, "control frame not authentic");
                break;
            }
        } else {
            s->pn += (unsigned)r;
        }
        ap_request_t q;
        int used;
        while ((used = parse_request(s->plain, s->pn, &q)) > 0) {
            /* Responses from the iPhone (RTSP/1.0 200 OK ...) are not requests:
             * replying to them would desync the control channel. */
            if (strncmp(q.method, "RTSP/", 5) && strncmp(q.method, "HTTP/", 5)) {
                ap_response_t a = {0};
                ESP_LOGI(TAG, "<- %s %s (%u bytes) cseq=%u", q.method, q.path, q.body_n, q.cseq);
                handle(s, &q, &a);
                if (send_answer(s, &q, &a) != 0) break;
            } else {
                ESP_LOGI(TAG, "<- response %s %s cseq=%u", q.method, q.path, q.cseq);
            }
            memmove(s->plain, s->plain + used, s->pn - (unsigned)used);
            s->pn -= (unsigned)used;
        }
        if (used < 0) { ESP_LOGW(TAG, "unreadable RTSP request"); break; }
    }
    ESP_LOGI(TAG, "control session over");
    taskENTER_CRITICAL(&s_lock);
    if (s_active == s) s_active = NULL;
    taskEXIT_CRITICAL(&s_lock);
    session_end(s);
    vTaskDelete(NULL);
}

static void listen_task(void *arg)
{
    (void)arg;
    while (s_running) {
        int c = accept_timeout(s_listen, 1000);
        if (c < 0) continue;
        taskENTER_CRITICAL(&s_lock);
        ap_session_t *prev = s_active;
        taskEXIT_CRITICAL(&s_lock);
        if (prev && !prev->closing) {
            prev->closing = true;
            close(prev->sock);
            prev->sock = -1;
        }
        ap_session_t *s = (ap_session_t *)heap_caps_calloc(1, sizeof(ap_session_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s) { close(c); continue; }
        {
            int one = 1;
            setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        }
        s->sock = c;
        s->ev_listen = s->ev_sock = s->ntp_sock = s->keepalive_sock = s->screen_listen = -1;
        s->raw = (uint8_t *)heap_caps_malloc(RAW_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s->plain = (uint8_t *)heap_caps_malloc(PLAIN_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        s->tmp = (uint8_t *)heap_caps_malloc(TMP_CAP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s->raw || !s->plain || !s->tmp) {
            ESP_LOGE(TAG, "session PSRAM alloc failed");
            session_end(s);
            continue;
        }
        taskENTER_CRITICAL(&s_lock);
        s_active = s;
        taskEXIT_CRITICAL(&s_lock);
        if (xTaskCreatePinnedToCore(session_task, "ap_ctrl", 8192, s, 5, NULL, 0) != pdPASS) {
            taskENTER_CRITICAL(&s_lock);
            s_active = NULL;
            taskEXIT_CRITICAL(&s_lock);
            ESP_LOGE(TAG, "session task create failed");
            session_end(s);
        }
    }
    ESP_LOGI(TAG, "listener task exiting");
    vTaskDelete(NULL);
}

esp_err_t airplay_server_start(uint16_t port)
{
    if (!s_inited) return ESP_ERR_INVALID_STATE;
    if (s_running) return ESP_OK;
    s_listen = socket(AF_INET6, SOCK_STREAM, 0);
    if (s_listen < 0) { ESP_LOGE(TAG, "socket failed"); return ESP_FAIL; }
    int one = 1;
    setsockopt(s_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(s_listen, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
    struct sockaddr_in6 addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_any;
    addr.sin6_port = htons(port);
    if (bind(s_listen, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(s_listen, 4) != 0) {
        ESP_LOGE(TAG, "bind/listen port %u failed (errno=%d)", port, errno);
        close(s_listen);
        s_listen = -1;
        return ESP_FAIL;
    }
    socklen_t alen = sizeof(addr);
    getsockname(s_listen, (struct sockaddr *)&addr, &alen);
    s_port = ntohs(addr.sin6_port);
    s_running = true;
    xTaskCreatePinnedToCore(listen_task, "ap_listen", 6144, NULL, 5, &s_listen_task, 0);
    ESP_LOGI(TAG, "AirPlay listening on IPv6 port %u (pubkey %.16s...)", s_port, s_pub_hex);
    return ESP_OK;
}

void airplay_server_stop(void)
{
    if (!s_running) return;
    s_running = false;
    if (s_listen >= 0) { close(s_listen); s_listen = -1; }
    ap_session_t *cur = s_current;
    if (cur) cur->closing = true;
    vTaskDelay(pdMS_TO_TICKS(200));
}

bool airplay_server_is_running(void)
{
    return s_running;
}
