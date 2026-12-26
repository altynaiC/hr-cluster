/* Lockdown over USBMUX: pairing (RSA-2048 certs, PairRecord, "Trust" dialog), StartSession
 * + TLS 1.2, and StartService com.apple.carkit.service (+ TLS) for iAP2.
 *
 * Protocol flow cross-checked against car-tested wired CarPlay probes (PairRecord plist
 * XML, ProtocolVersion 2, ExtendedPairingErrors, UntrustedHostBUID). Pairing materials
 * are stored in NVS namespace "cp_pair"; root and host RSA-2048 keys are written to NVS
 * immediately after generation so an unplug during pairing never forces new keys.
 */
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "mbedtls/base64.h"
#include "mbedtls/error.h"
#include "mbedtls/net_sockets.h"
#include "mbedtls/oid.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/sha1.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#include "cp_lockdown.h"

static const char *TAG = "cp_lockdown";

#define LOCKDOWN_PORT       62078u
#define LOCKDOWN_LABEL      "hr-cluster"
#define NVS_NAMESPACE       "cp_pair"
#define MAX_ANSWER_BYTES    65536u
#define MSG_BUF_BYTES       32768u
#define BODY_BUF_BYTES      24576u
#define PEM_CAP             2048
#define PAIR_TIMEOUT_MS     120000u

static struct {
    char host_id[40];
    char buid[40];
    char root_key[PEM_CAP];
    char root_cert[PEM_CAP];
    char host_key[PEM_CAP];
    char host_cert[PEM_CAP];
    char device_cert[PEM_CAP];
    bool done;
} s_pair;

static char *s_answer;      /* 64 KB + 1 in PSRAM */
static uint8_t *s_msg;      /* 32 KB + 8 in PSRAM */
static char *s_body;        /* 24 KB in PSRAM */
static char *s_val;         /* 8 KB scratch value in PSRAM */

static cp_stream_t g_session;   /* lockdown StartSession stream (kept open) */
static cp_stream_t g_carkit;    /* carkit service stream carrying iAP2 */
static cp_stream_t g_tmp;       /* scratch plain-TCP lockdown connection */
static bool g_streams_inited;

static uint32_t now_ms(void)
{
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static uint32_t get32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Yield periodically while RSA-2048 prime search runs on core 0 so IDLE0 never starves. */
static volatile bool s_keygen_active;
static int rng_cb(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    esp_fill_random(out, len);
    if (s_keygen_active) {
        static unsigned cnt;
        if ((++cnt & 0x3F) == 0) vTaskDelay(pdMS_TO_TICKS(2));
    }
    return 0;
}

static bool ensure_buffers(void)
{
    if (!s_answer) s_answer = heap_caps_malloc(MAX_ANSWER_BYTES + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_msg) s_msg = heap_caps_malloc(MSG_BUF_BYTES + 8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_body) s_body = heap_caps_malloc(BODY_BUF_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_val) s_val = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_answer || !s_msg || !s_body || !s_val) return false;
    if (!g_streams_inited) {
        cp_stream_t *arr[3] = { &g_session, &g_carkit, &g_tmp };
        for (int i = 0; i < 3; i++) {
            memset(arr[i], 0, sizeof(*arr[i]));
            mbedtls_ssl_init(&arr[i]->ssl);
            mbedtls_ssl_config_init(&arr[i]->conf);
            mbedtls_x509_crt_init(&arr[i]->id_cert);
            mbedtls_pk_init(&arr[i]->id_key);
            arr[i]->ssl_init = true;
            arr[i]->recv_timeout_ms = 8000;
        }
        g_streams_inited = true;
    }
    return true;
}

static void free_stream_tls(cp_stream_t *s)
{
    if (!s->ssl_init) return;
    mbedtls_ssl_free(&s->ssl);
    mbedtls_ssl_config_free(&s->conf);
    mbedtls_x509_crt_free(&s->id_cert);
    mbedtls_pk_free(&s->id_key);
    mbedtls_ssl_init(&s->ssl);
    mbedtls_ssl_config_init(&s->conf);
    mbedtls_x509_crt_init(&s->id_cert);
    mbedtls_pk_init(&s->id_key);
    s->ssl_init = true;     /* structs re-initialized above; flag stays true */
    s->tls = false;
}

static void close_stream(cp_stream_t *s)
{
    if (s->conn) {
        usbmux_tcp_close(s->conn);
        s->conn = NULL;
    }
    free_stream_tls(s);
}

static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    cp_stream_t *s = (cp_stream_t *)ctx;
    if (!s->conn) return MBEDTLS_ERR_NET_CONN_RESET;
    size_t n = len > 16000 ? 16000 : len;
    if (usbmux_tcp_write(s->conn, buf, n) != 0) return MBEDTLS_ERR_NET_SEND_FAILED;
    return (int)n;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    cp_stream_t *s = (cp_stream_t *)ctx;
    if (!s->conn) return MBEDTLS_ERR_NET_CONN_RESET;
    int n = usbmux_tcp_read(s->conn, buf, len, s->recv_timeout_ms);
    if (n > 0) return n;
    if (n == 0) return MBEDTLS_ERR_SSL_WANT_READ;
    return MBEDTLS_ERR_NET_CONN_RESET;
}

static int cp_stream_tls_start(cp_stream_t *s, const char *cert_pem, const char *key_pem)
{
    int r = mbedtls_x509_crt_parse(&s->id_cert, (const unsigned char *)cert_pem, strlen(cert_pem) + 1);
    if (r) {
        ESP_LOGE(TAG, "tls: parse root cert failed: -0x%x", (unsigned)-r);
        return -1;
    }
    r = mbedtls_pk_parse_key(&s->id_key, (const unsigned char *)key_pem, strlen(key_pem) + 1, NULL, 0, rng_cb, NULL);
    if (r) {
        ESP_LOGE(TAG, "tls: parse root key failed: -0x%x", (unsigned)-r);
        return -1;
    }
    r = mbedtls_ssl_config_defaults(&s->conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT);
    if (r) { ESP_LOGE(TAG, "tls config defaults: -0x%x", (unsigned)-r); return -1; }
    mbedtls_ssl_conf_authmode(&s->conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&s->conf, rng_cb, NULL);
    mbedtls_ssl_conf_max_tls_version(&s->conf, MBEDTLS_SSL_VERSION_TLS1_2);
    r = mbedtls_ssl_conf_own_cert(&s->conf, &s->id_cert, &s->id_key);
    if (!r) r = mbedtls_ssl_setup(&s->ssl, &s->conf);
    if (r) { ESP_LOGE(TAG, "tls setup: -0x%x", (unsigned)-r); return -1; }
    mbedtls_ssl_set_bio(&s->ssl, s, bio_send, bio_recv, NULL);

    s->recv_timeout_ms = 10000;
    uint32_t start = now_ms();
    while ((r = mbedtls_ssl_handshake(&s->ssl)) != 0) {
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            char eb[120];
            mbedtls_strerror(r, eb, sizeof(eb));
            ESP_LOGE(TAG, "TLS handshake failed: -0x%x %s", (unsigned)-r, eb);
            return -1;
        }
        if (now_ms() - start > 20000) {
            ESP_LOGE(TAG, "TLS handshake timed out");
            return -1;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    s->tls = true;
    ESP_LOGI(TAG, "TLS up: %s, %s", mbedtls_ssl_get_version(&s->ssl), mbedtls_ssl_get_ciphersuite(&s->ssl));
    return 0;
}

static int stream_write_all(cp_stream_t *s, const uint8_t *buf, size_t n)
{
    while (n > 0) {
        if (!s->tls) {
            size_t k = n > 16000 ? 16000 : n;
            if (!s->conn || usbmux_tcp_write(s->conn, buf, k) != 0) return -1;
            buf += k;
            n -= k;
            continue;
        }
        int r = mbedtls_ssl_write(&s->ssl, buf, n);
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        if (r <= 0) return -1;
        buf += r;
        n -= (size_t)r;
    }
    return 0;
}

/* >0 bytes read, 0 timeout, -1 closed/error */
static int stream_read_some(cp_stream_t *s, uint8_t *buf, size_t n, uint32_t timeout_ms)
{
    if (!s->conn) return -1;
    if (!s->tls) return usbmux_tcp_read(s->conn, buf, n, timeout_ms);
    s->recv_timeout_ms = timeout_ms;
    int r = mbedtls_ssl_read(&s->ssl, buf, n);
    s->recv_timeout_ms = 8000;
    if (r == MBEDTLS_ERR_SSL_TIMEOUT || r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) return 0;
    if (r <= 0) return -1;
    return r;
}

static int stream_read_exact(cp_stream_t *s, uint8_t *buf, size_t n, uint32_t timeout_ms)
{
    size_t off = 0;
    uint32_t start = now_ms();
    while (off < n) {
        uint32_t elapsed = now_ms() - start;
        if (elapsed >= timeout_ms) return -1;
        uint32_t left = timeout_ms - elapsed;
        int r = stream_read_some(s, buf + off, n - off, left < 2000 ? left : 2000);
        if (r < 0) return -1;
        if (r > 0) off += (size_t)r;
    }
    return 0;
}

int cp_carkit_read_some(uint8_t *buf, size_t n, uint32_t timeout_ms)
{
    return stream_read_some(&g_carkit, buf, n, timeout_ms);
}

int cp_carkit_write(const uint8_t *buf, size_t n)
{
    return stream_write_all(&g_carkit, buf, n);
}

void cp_lockdown_shutdown(void)
{
    if (!g_streams_inited) return;
    close_stream(&g_carkit);
    close_stream(&g_session);
}

/* ---- tiny XML plist lookup (string / integer / data / boolean) ---- */

static int plist_value(const char *xml, const char *key, char *out, size_t size)
{
    char k[96];
    snprintf(k, sizeof(k), "<key>%.*s</key>", (int)sizeof(k) - 16, key);
    const char *p = strstr(xml, k);
    if (!p) return 0;
    p += strlen(k);
    while (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r') p++;
    if (strncmp(p, "<true/>", 7) == 0 || strncmp(p, "<false/>", 8) == 0) {
        snprintf(out, size, "%s", p[1] == 't' ? "true" : "false");
        return 1;
    }
    p = strchr(p, '>');
    if (!p) return 0;
    p++;
    const char *e = strchr(p, '<');
    if (!e || (size_t)(e - p) >= size) return 0;
    memcpy(out, p, (size_t)(e - p));
    out[e - p] = 0;
    return 1;
}

static bool has_error(char *err_out, size_t size)
{
    if (!plist_value(s_answer, "Error", err_out, size)) return false;
    ESP_LOGW(TAG, "lockdown error: %s", err_out);
    return true;
}

static int lockdown_request(cp_stream_t *s, const char *body)
{
    static const char head[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n<key>Label</key>\n<string>" LOCKDOWN_LABEL "</string>\n";
    int m = snprintf((char *)s_msg + 4, MSG_BUF_BYTES - 4, "%s%s</dict>\n</plist>\n", head, body);
    if (m <= 0 || m >= (int)MSG_BUF_BYTES - 4) {
        ESP_LOGE(TAG, "lockdown request too large (%d)", m);
        return -1;
    }
    put32(s_msg, (uint32_t)m);
    if (stream_write_all(s, s_msg, 4 + (size_t)m) != 0 || stream_read_exact(s, s_msg, 4, 10000) != 0) {
        ESP_LOGE(TAG, "lockdown: no answer");
        return -1;
    }
    uint32_t n = get32(s_msg);
    if (n == 0 || n > MAX_ANSWER_BYTES || stream_read_exact(s, (uint8_t *)s_answer, n, 10000) != 0) {
        ESP_LOGE(TAG, "lockdown: answer of %u bytes not read", (unsigned)n);
        return -1;
    }
    s_answer[n] = 0;
    return 0;
}

static int lockdown_open_plain(cp_stream_t *s)
{
    close_stream(s);
    s->conn = usbmux_tcp_open(LOCKDOWN_PORT, 5000);
    return s->conn ? 0 : -1;
}

/* ---- NVS persistence ---- */

static int nvs_load_str(const char *key, char *out, size_t size)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return -1;
    size_t len = size;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    nvs_close(h);
    return err == ESP_OK ? 0 : -1;
}

static void nvs_save_str(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "NVS open failed for %s", key);
        return;
    }
    esp_err_t err = nvs_set_str(h, key, val);
    if (err == ESP_OK) err = nvs_commit(h);
    if (err != ESP_OK) ESP_LOGE(TAG, "NVS save %s failed: %s", key, esp_err_to_name(err));
    nvs_close(h);
}

static void make_uuid(char out[40])
{
    unsigned char r[16];
    esp_fill_random(r, sizeof(r));
    r[6] = (r[6] & 0x0F) | 0x40;
    r[8] = (r[8] & 0x3F) | 0x80;
    sprintf(out, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
            r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7],
            r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

static bool load_or_create_uuid(const char *key, char out[40])
{
    if (nvs_load_str(key, out, 40) == 0 && strlen(out) == 36) return true;
    make_uuid(out);
    nvs_save_str(key, out);
    return true;
}

static bool pair_load_from_nvs(void)
{
    memset(&s_pair, 0, sizeof(s_pair));
    char done[8] = {0}, ver[8] = {0};
    if (nvs_load_str("ver", ver, sizeof(ver)) != 0 || strcmp(ver, "2") != 0) return false;
    if (nvs_load_str("done", done, sizeof(done)) != 0 || strcmp(done, "1") != 0) return false;
    if (nvs_load_str("hid", s_pair.host_id, sizeof(s_pair.host_id)) != 0 ||
        nvs_load_str("buid", s_pair.buid, sizeof(s_pair.buid)) != 0 ||
        nvs_load_str("rk", s_pair.root_key, sizeof(s_pair.root_key)) != 0 ||
        nvs_load_str("hk", s_pair.host_key, sizeof(s_pair.host_key)) != 0 ||
        nvs_load_str("rc", s_pair.root_cert, sizeof(s_pair.root_cert)) != 0) {
        return false;
    }
    s_pair.done = true;
    ESP_LOGI(TAG, "loaded pair record from NVS (HostID %s)", s_pair.host_id);
    return true;
}

/* ---- keys and certificates ---- */

static int tls_err(const char *what, int r)
{
    char eb[120];
    mbedtls_strerror(r, eb, sizeof(eb));
    ESP_LOGE(TAG, "%s: -0x%x %s", what, (unsigned)-r, eb);
    return -1;
}

static int gen_key(mbedtls_pk_context *k, char *pem, size_t size)
{
    uint32_t t0 = now_ms();
    int r = mbedtls_pk_setup(k, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA));
    if (r) return tls_err("pk setup", r);
    ESP_LOGI(TAG, "generating RSA-2048 key (may take a few seconds)...");
    s_keygen_active = true;
    r = mbedtls_rsa_gen_key(mbedtls_pk_rsa(*k), rng_cb, NULL, 2048, 65537);
    s_keygen_active = false;
    if (r) return tls_err("rsa_gen_key", r);
    if (mbedtls_pk_write_key_pem(k, (unsigned char *)pem, size)) return -1;
    ESP_LOGI(TAG, "RSA-2048 key ready in %u ms", (unsigned)(now_ms() - t0));
    return 0;
}

static int stored_key(mbedtls_pk_context *k, const char *nvs_key, char *pem, size_t size)
{
    char *tmp = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!tmp) return -1;
    if (nvs_load_str(nvs_key, tmp, size) == 0 &&
        mbedtls_pk_parse_key(k, (const unsigned char *)tmp, strlen(tmp) + 1, NULL, 0, rng_cb, NULL) == 0) {
        memcpy(pem, tmp, strlen(tmp) + 1);
        heap_caps_free(tmp);
        ESP_LOGI(TAG, "loaded %s from NVS", nvs_key);
        return 0;
    }
    heap_caps_free(tmp);
    if (gen_key(k, pem, size) != 0) return -1;
    nvs_save_str(nvs_key, pem);     /* persist immediately before any network round */
    return 0;
}

static int make_cert(mbedtls_pk_context *subject, mbedtls_pk_context *root, int ca, int ski,
                     char *pem, size_t size)
{
    mbedtls_x509write_cert crt;
    static unsigned char serial[1] = {0};
    static const unsigned char bc_ca[] = {0x30, 0x03, 0x01, 0x01, 0xff}, bc_leaf[] = {0x30, 0x00};
    static const unsigned char ku[] = {0x03, 0x02, 0x05, 0xa0};
    int r = 0;
    mbedtls_x509write_crt_init(&crt);
    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&crt, subject);
    mbedtls_x509write_crt_set_issuer_key(&crt, root);
    if (!r) r = mbedtls_x509write_crt_set_issuer_name(&crt, "CN=HRCluster Root");
    if (!r) r = mbedtls_x509write_crt_set_subject_name(&crt, ca ? "CN=HRCluster Root" :
                                                      (ski ? "CN=HRCluster Device" : "CN=HRCluster Host"));
    r = mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial));
    if (!r) r = mbedtls_x509write_crt_set_validity(&crt, "20260101000000", "20360101000000");
    if (!r) r = mbedtls_x509write_crt_set_extension(&crt, MBEDTLS_OID_BASIC_CONSTRAINTS,
                                                     MBEDTLS_OID_SIZE(MBEDTLS_OID_BASIC_CONSTRAINTS), 1,
                                                     ca ? bc_ca : bc_leaf, ca ? sizeof(bc_ca) : sizeof(bc_leaf));
    if (!r && ski) {
        unsigned char der[600], v[22];
        unsigned char *end = der + sizeof(der);
        int n = mbedtls_pk_write_pubkey(&end, der, subject);
        if (n <= 0) r = -1;
        else {
            v[0] = 0x04; v[1] = 20;
            r = mbedtls_sha1(der + sizeof(der) - n, (size_t)n, v + 2);
            if (!r) r = mbedtls_x509write_crt_set_extension(&crt, MBEDTLS_OID_SUBJECT_KEY_IDENTIFIER,
                                                             MBEDTLS_OID_SIZE(MBEDTLS_OID_SUBJECT_KEY_IDENTIFIER), 0,
                                                             v, sizeof(v));
        }
    }
    if (!r && !ca) {
        r = mbedtls_x509write_crt_set_extension(&crt, MBEDTLS_OID_KEY_USAGE,
                                                MBEDTLS_OID_SIZE(MBEDTLS_OID_KEY_USAGE), 1, ku, sizeof(ku));
    }
    if (!r) r = mbedtls_x509write_crt_pem(&crt, (unsigned char *)pem, size, rng_cb, NULL);
    mbedtls_x509write_crt_free(&crt);
    return r ? tls_err("make_cert", r) : 0;
}

static char *b64_alloc_or_buf(const char *pem, char *out, size_t out_size)
{
    size_t n = 0;
    if (mbedtls_base64_encode((unsigned char *)out, out_size, &n, (const unsigned char *)pem, strlen(pem)) != 0) {
        out[0] = 0;
        return out;
    }
    out[n] = 0;
    return out;
}

static void strip_space(char *s)
{
    char *d = s;
    for (; *s; s++) if (!isspace((unsigned char)*s)) *d++ = *s;
    *d = 0;
}

static int pair_make(const char *device_pem)
{
    mbedtls_pk_context root, host, device;
    mbedtls_pk_init(&root);
    mbedtls_pk_init(&host);
    mbedtls_pk_init(&device);
    int r = -1;
    if (mbedtls_pk_parse_public_key(&device, (const unsigned char *)device_pem, strlen(device_pem) + 1)) {
        ESP_LOGE(TAG, "pair: cannot parse DevicePublicKey");
        goto out;
    }
    if (stored_key(&root, "rk", s_pair.root_key, sizeof(s_pair.root_key)) != 0 ||
        stored_key(&host, "hk", s_pair.host_key, sizeof(s_pair.host_key)) != 0) {
        goto out;
    }
    if (make_cert(&root, &root, 1, 0, s_pair.root_cert, sizeof(s_pair.root_cert)) != 0 ||
        make_cert(&host, &root, 0, 0, s_pair.host_cert, sizeof(s_pair.host_cert)) != 0 ||
        make_cert(&device, &root, 0, 1, s_pair.device_cert, sizeof(s_pair.device_cert)) != 0) {
        goto out;
    }
    if (strlen(s_pair.host_id) != 36) {
        load_or_create_uuid("hid", s_pair.host_id);
    }
    /* Persist root cert too (used as TLS client identity in StartSession/carkit). */
    nvs_save_str("rc", s_pair.root_cert);
    r = 0;
out:
    mbedtls_pk_free(&root);
    mbedtls_pk_free(&host);
    mbedtls_pk_free(&device);
    return r;
}

static int run_pair(void)
{
    load_or_create_uuid("buid", s_pair.buid);
    if (s_pair.host_id[0] == 0) load_or_create_uuid("hid", s_pair.host_id);

    /* Fetch iPhone's public key on a plain lockdown connection. */
    if (lockdown_open_plain(&g_tmp) != 0) return -1;
    snprintf(s_body, BODY_BUF_BYTES,
             "<key>Request</key>\n<string>SetValue</string>\n<key>Key</key>\n<string>UntrustedHostBUID</string>\n"
             "<key>Value</key>\n<string>%s</string>\n", s_pair.buid);
    if (lockdown_request(&g_tmp, s_body) != 0 ||
        lockdown_request(&g_tmp, "<key>Request</key>\n<string>GetValue</string>\n<key>Key</key>\n"
                                 "<string>DevicePublicKey</string>\n") != 0 ||
        !plist_value(s_answer, "Value", s_val, 8192)) {
        ESP_LOGE(TAG, "pair: no DevicePublicKey");
        close_stream(&g_tmp);
        return -1;
    }
    close_stream(&g_tmp);

    static char *device_pem;
    device_pem = heap_caps_malloc(8192, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!device_pem) return -1;
    strip_space(s_val);
    size_t dlen = 0;
    int rc = mbedtls_base64_decode((unsigned char *)device_pem, 8191, &dlen,
                                   (const unsigned char *)s_val, strlen(s_val));
    if (rc != 0) {
        ESP_LOGE(TAG, "pair: DevicePublicKey base64 decode failed (-0x%x)", (unsigned)-rc);
        free(device_pem);
        device_pem = NULL;
        return -1;
    }
    device_pem[dlen] = 0;

    ESP_LOGI(TAG, "pair: preparing root/host/device certificates...");
    if (pair_make(device_pem) != 0) {
        free(device_pem);
        device_pem = NULL;
        return -1;
    }
    free(device_pem);
    device_pem = NULL;

    char *dev64 = s_val;             /* reuse s_val (8KB) sequentially? Need 3 base64 strings at once */
    (void)dev64;
    /* Base64 of ~1KB PEM is ~1.5KB each; store the three into separate heap blocks or pack into s_answer? */
    static char *dev_b64, *host_b64, *root_b64;
    if (!dev_b64) dev_b64 = heap_caps_malloc(3072, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!host_b64) host_b64 = heap_caps_malloc(3072, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!root_b64) root_b64 = heap_caps_malloc(3072, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!dev_b64 || !host_b64 || !root_b64) return -1;
    b64_alloc_or_buf(s_pair.device_cert, dev_b64, 3072);
    b64_alloc_or_buf(s_pair.host_cert, host_b64, 3072);
    b64_alloc_or_buf(s_pair.root_cert, root_b64, 3072);

    snprintf(s_body, BODY_BUF_BYTES,
             "<key>PairRecord</key>\n<dict>\n<key>DeviceCertificate</key>\n<data>%s</data>\n"
             "<key>HostCertificate</key>\n<data>%s</data>\n<key>HostID</key>\n<string>%s</string>\n"
             "<key>RootCertificate</key>\n<data>%s</data>\n<key>SystemBUID</key>\n<string>%s</string>\n</dict>\n"
             "<key>Request</key>\n<string>Pair</string>\n<key>ProtocolVersion</key>\n<string>2</string>\n"
             "<key>PairingOptions</key>\n<dict>\n<key>ExtendedPairingErrors</key>\n<true/>\n</dict>\n",
             dev_b64, host_b64, s_pair.host_id, root_b64, s_pair.buid);

    ESP_LOGW(TAG, "pair: 请在 iPhone 上点击“信任”(Trust This Computer?)，如需密码请输入 —— 最长等待 120 秒");
    uint32_t start = now_ms();
    uint32_t next_log = 0;
    while (now_ms() - start < PAIR_TIMEOUT_MS) {
        if (!usbmux_stream_is_up()) return -1;
        if (lockdown_open_plain(&g_tmp) != 0) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        if (lockdown_request(&g_tmp, s_body) != 0) {
            close_stream(&g_tmp);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        close_stream(&g_tmp);

        char err[128];
        if (!plist_value(s_answer, "Error", err, sizeof(err))) {
            ESP_LOGI(TAG, "pair: PAIRED successfully!");
            nvs_save_str("hid", s_pair.host_id);
            nvs_save_str("buid", s_pair.buid);
            nvs_save_str("done", "1");
            nvs_save_str("ver", "2");
            s_pair.done = true;
            return 0;
        }
        if (strcmp(err, "PairingDialogResponsePending") != 0) {
            ESP_LOGE(TAG, "pair: refused by iPhone: %s", err);
            return -1;
        }
        uint32_t el = now_ms() - start;
        if (el >= next_log) {
            ESP_LOGI(TAG, "pair: waiting for user to tap Trust on iPhone (%u s elapsed)...", (unsigned)(el / 1000));
            next_log = el + 10000;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    ESP_LOGE(TAG, "pair: timed out after 120s waiting for Trust");
    return -1;
}

/* ---- StartSession + TLS + carkit service ---- */

static int start_session_once(void)
{
    if (lockdown_open_plain(&g_session) != 0) return -1;
    snprintf(s_body, BODY_BUF_BYTES,
             "<key>Request</key>\n<string>StartSession</string>\n<key>HostID</key>\n<string>%s</string>\n"
             "<key>SystemBUID</key>\n<string>%s</string>\n", s_pair.host_id, s_pair.buid);
    if (lockdown_request(&g_session, s_body) != 0) return -1;

    char value[128];
    if (has_error(value, sizeof(value))) {
        close_stream(&g_session);
        return strcmp(value, "InvalidHostID") == 0 ? -2 : -1;
    }
    if (plist_value(s_answer, "EnableSessionSSL", value, sizeof(value)) && strcmp(value, "true") == 0) {
        if (cp_stream_tls_start(&g_session, s_pair.root_cert, s_pair.root_key) != 0) return -1;
    } else {
        ESP_LOGI(TAG, "lockdown: session without TLS");
    }
    return 0;
}

int cp_lockdown_bring_up(uint16_t *carkit_port, bool *carkit_ssl)
{
    if (!ensure_buffers()) return -1;
    if (!usbmux_stream_is_up()) return -1;
    if (!pair_load_from_nvs()) {
        ESP_LOGI(TAG, "no completed pair record in NVS: starting pairing");
        if (run_pair() != 0) return -1;
    }

    int r = start_session_once();
    if (r == -2) {
        ESP_LOGW(TAG, "iPhone forgot our HostID (InvalidHostID): pairing again");
        s_pair.done = false;
        nvs_save_str("done", "0");
        make_uuid(s_pair.host_id);
        make_uuid(s_pair.buid);
        nvs_save_str("hid", s_pair.host_id);
        nvs_save_str("buid", s_pair.buid);
        close_stream(&g_tmp);
        if (run_pair() != 0) return -1;
        r = start_session_once();
    }
    if (r != 0) {
        ESP_LOGE(TAG, "StartSession failed (%d)", r);
        close_stream(&g_session);
        return -1;
    }
    ESP_LOGI(TAG, "lockdown StartSession OK");

    if (lockdown_request(&g_session,
                         "<key>Request</key>\n<string>StartService</string>\n<key>Service</key>\n"
                         "<string>com.apple.carkit.service</string>\n") != 0) {
        cp_lockdown_shutdown();
        return -1;
    }
    char value[128];
    if (has_error(value, sizeof(value)) || !plist_value(s_answer, "Port", value, sizeof(value))) {
        ESP_LOGE(TAG, "StartService com.apple.carkit.service failed");
        cp_lockdown_shutdown();
        return -1;
    }
    unsigned port = (unsigned)strtoul(value, NULL, 10);
    bool ssl = plist_value(s_answer, "EnableServiceSSL", value, sizeof(value)) && strcmp(value, "true") == 0;
    ESP_LOGI(TAG, "carkit service: port %u, EnableServiceSSL=%d", port, (int)ssl);
    if (port == 0 || port > 65535) {
        cp_lockdown_shutdown();
        return -1;
    }

    close_stream(&g_carkit);
    g_carkit.conn = usbmux_tcp_open((uint16_t)port, 5000);
    if (!g_carkit.conn) {
        cp_lockdown_shutdown();
        return -1;
    }
    if (ssl && cp_stream_tls_start(&g_carkit, s_pair.root_cert, s_pair.root_key) != 0) {
        cp_lockdown_shutdown();
        return -1;
    }
    ESP_LOGI(TAG, "carkit service connected: milestone 4.2 reached (ready for iAP2 on this stream)");
    if (carkit_port) *carkit_port = (uint16_t)port;
    if (carkit_ssl) *carkit_ssl = ssl;
    return 0;
}
