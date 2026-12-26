/* Software MFi authentication (AuthV3, ECDSA P-256) using an embedded identity.
 *
 * Wire behavior cross-checked on ESP32-P4/iPhone:
 * - 0xAA01: param 0 = raw certificate.p7b bytes (PKCS#7 container, iPhone parses it).
 * - 0xAA02: param 0 = challenge (20-byte SHA-1 digest or 32-byte SHA-256 digest; AuthV3 sends 32B).
 *   Signature is computed over that digest via mbedtls_pk_sign() (mbedTLS 3.x pk_sign takes the
 *   precomputed digest; md_type selects SHA1/SHA256 domain params) and encoded as raw r||s
 *   (32 + 32 big-endian bytes = 64 bytes), NOT DER.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_random.h"
#include "mbedtls/asn1.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/private_access.h"
#include "mbedtls/x509_crt.h"

#include "mfi_local.h"

extern const uint8_t mfi_identity_pk8[];
extern const unsigned int mfi_identity_pk8_len;
extern const uint8_t mfi_certificate_p7b[];
extern const unsigned int mfi_certificate_p7b_len;
extern const uint8_t mfi_certificate_der[];
extern const unsigned int mfi_certificate_der_len;

static const char *TAG = "mfi_local";

static mbedtls_pk_context s_pk;
static mbedtls_x509_crt s_cert;
static SemaphoreHandle_t s_lock;
static bool s_ready;

static int rng_cb(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    if (!out && len) return -1;
    esp_fill_random(out, len);
    return 0;
}

static int cert_ext_cb(void *ctx, const mbedtls_x509_crt *crt, const mbedtls_x509_buf *oid,
                       int critical, const unsigned char *value, const unsigned char *end)
{
    (void)ctx; (void)crt;
    /* Apple MFi accessory extension 1.2.840.113635.100.6.36 (critical). */
    static const uint8_t kMfiExtOid[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x63, 0x64, 0x06, 0x24};
    if (!oid || !oid->p || oid->len != sizeof(kMfiExtOid) ||
        memcmp(oid->p, kMfiExtOid, sizeof(kMfiExtOid)) != 0 || !critical || !value) {
        return MBEDTLS_ERR_X509_INVALID_EXTENSIONS;
    }
    if ((size_t)(end - value) != 34 || value[0] != MBEDTLS_ASN1_OCTET_STRING || value[1] != 32) {
        return MBEDTLS_ERR_X509_INVALID_EXTENSIONS;
    }
    return 0;
}

static int der_sig_to_raw64(const unsigned char *der, size_t der_len, uint8_t out[64])
{
    unsigned char *p = (unsigned char *)der;
    const unsigned char *end = der + der_len;
    size_t seq_len = 0;
    int ret = mbedtls_asn1_get_tag(&p, end, &seq_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE);
    if (ret != 0 || seq_len != (size_t)(end - p)) return -1;

    mbedtls_mpi r, s;
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    const unsigned char *seq_end = p + seq_len;
    ret = mbedtls_asn1_get_mpi(&p, seq_end, &r);
    if (ret == 0) ret = mbedtls_asn1_get_mpi(&p, seq_end, &s);
    if (ret == 0 && (p != seq_end || mbedtls_mpi_cmp_int(&r, 0) <= 0 || mbedtls_mpi_cmp_int(&s, 0) <= 0 ||
                     mbedtls_mpi_bitlen(&r) > 256 || mbedtls_mpi_bitlen(&s) > 256)) {
        ret = MBEDTLS_ERR_ASN1_INVALID_DATA;
    }
    if (ret == 0) ret = mbedtls_mpi_write_binary(&r, out, 32);
    if (ret == 0) ret = mbedtls_mpi_write_binary(&s, out + 32, 32);
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    return ret == 0 ? 0 : -1;
}

static int local_get_cert(void *user, const uint8_t **ptr, size_t *len)
{
    (void)user;
    if (!s_ready || !ptr || !len) return -1;
    *ptr = mfi_certificate_p7b;
    *len = mfi_certificate_p7b_len;
    return 0;
}

static int local_sign_challenge(void *user, const uint8_t *ch, size_t ch_len,
                                uint8_t *sig_out, size_t sig_cap)
{
    (void)user;
    if (!s_ready || !ch || !sig_out || (ch_len != 20 && ch_len != 32) || sig_cap < 64) return -1;
    uint8_t der_sig[256];
    size_t der_len = 0;
    mbedtls_md_type_t md = ch_len == 20 ? MBEDTLS_MD_SHA1 : MBEDTLS_MD_SHA256;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int ret = mbedtls_pk_sign(&s_pk, md, ch, ch_len, der_sig, sizeof(der_sig), &der_len, rng_cb, NULL);
    xSemaphoreGive(s_lock);
    if (ret != 0 || der_sig_to_raw64(der_sig, der_len, sig_out) != 0) {
        ESP_LOGE(TAG, "P-256 sign failed: mbedtls=%d", ret);
        memset(sig_out, 0, 64);
        return -1;
    }
    return 64;
}

int mfi_local_init(void)
{
    if (s_ready) return 0;
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return -1;
    mbedtls_pk_init(&s_pk);
    mbedtls_x509_crt_init(&s_cert);

    int r = mbedtls_pk_parse_key(&s_pk, mfi_identity_pk8, mfi_identity_pk8_len, NULL, 0, rng_cb, NULL);
    if (r != 0 || !mbedtls_pk_can_do(&s_pk, MBEDTLS_PK_ECDSA) || mbedtls_pk_get_bitlen(&s_pk) != 256) {
        ESP_LOGE(TAG, "pk8 parse failed (ret=%d, expect P-256 key)", r);
        return -1;
    }
    r = mbedtls_x509_crt_parse_der_with_ext_cb(&s_cert, mfi_certificate_der, mfi_certificate_der_len,
                                               1, cert_ext_cb, NULL);
    if (r != 0 || s_cert.next != NULL) {
        ESP_LOGE(TAG, "certificate.der parse failed: -0x%x", (unsigned)-r);
        return -1;
    }
    if (mbedtls_pk_check_pair(&s_cert.pk, &s_pk, rng_cb, NULL) != 0) {
        ESP_LOGE(TAG, "private key does not match certificate public key");
        return -1;
    }

    /* Sign + verify self-test before going live. */
    s_ready = true;     /* required by local_sign_challenge; cleared again on failure */
    uint8_t test_hash[32], sig[64];
    for (int i = 0; i < 32; i++) test_hash[i] = (uint8_t)(i * 3 + 1);
    int slen = local_sign_challenge(NULL, test_hash, 32, sig, sizeof(sig));
    int ok = -1;
    if (slen == 64) {
        mbedtls_mpi r, s;
        mbedtls_mpi_init(&r);
        mbedtls_mpi_init(&s);
        mbedtls_ecp_keypair *ec = mbedtls_pk_ec(s_cert.pk);
        if (mbedtls_mpi_read_binary(&r, sig, 32) == 0 && mbedtls_mpi_read_binary(&s, sig + 32, 32) == 0) {
            ok = mbedtls_ecdsa_verify(&ec->MBEDTLS_PRIVATE(grp), test_hash, 32, &ec->MBEDTLS_PRIVATE(Q), &r, &s);
        }
        mbedtls_mpi_free(&r);
        mbedtls_mpi_free(&s);
    }
    if (ok != 0) {
        ESP_LOGE(TAG, "self-test signature verification failed");
        return -1;
    }
    s_ready = true;
    ESP_LOGI(TAG, "MFi software provider ready (P-256, p7b=%u bytes, sign+verify self-test OK, protocol v3)",
             mfi_certificate_p7b_len);
    return 0;
}

int mfi_local_sign_digest(const uint8_t *digest, size_t digest_len, uint8_t out64[64])
{
    return local_sign_challenge(NULL, digest, digest_len, out64, 64) == 64 ? 0 : -1;
}

void mfi_local_ops(iap2_mfi_ops_t *ops_out)
{
    if (!ops_out) return;
    ops_out->get_certificate = local_get_cert;
    ops_out->sign_challenge = local_sign_challenge;
    ops_out->user = NULL;
}
