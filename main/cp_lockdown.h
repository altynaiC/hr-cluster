#pragma once
/**
 * Lockdown over USBMUX (milestone 4.2): PairRecord pairing with "Trust" prompt,
 * NVS-persisted RSA-2048 host/root keys, StartSession + TLS 1.2 and
 * StartService com.apple.carkit.service (+ service TLS) for iAP2.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "usbmux_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    usbmux_conn_t *conn;
    bool tls;
    bool ssl_init;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt id_cert;
    mbedtls_pk_context id_key;
    uint32_t recv_timeout_ms;
} cp_stream_t;

/**
 * Runs pairing (if not already paired in NVS), StartSession, TLS and
 * StartService com.apple.carkit.service. Keeps the lockdown session open.
 * Returns 0 on success and writes carkit port / SSL flag (either pointer may be NULL).
 */
int cp_lockdown_bring_up(uint16_t *carkit_port, bool *carkit_ssl);

/** Byte-stream access to the carkit service connection (for iAP2). */
int cp_carkit_read_some(uint8_t *buf, size_t n, uint32_t timeout_ms);  /* >0 read, 0 timeout, -1 closed */
int cp_carkit_write(const uint8_t *buf, size_t n);

/** Close carkit + lockdown session streams and release their TLS state. */
void cp_lockdown_shutdown(void);

#ifdef __cplusplus
}
#endif
