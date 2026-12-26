#pragma once
/**
 * Local software MFi identity provider (P-256 AuthV3) for personal experiments.
 * Backed by the embedded public experimental identity in secrets/mfi/.
 */
#include "iap2_carplay.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize key/cert, check key pair match and run a sign+verify self-test. 0 = ready. */
int mfi_local_init(void);

/** Fill ops with get_certificate / sign_challenge callbacks (call after mfi_local_init). */
void mfi_local_ops(iap2_mfi_ops_t *ops_out);

/** Sign a 32-byte SHA-256 digest with the MFi P-256 key; writes 64-byte raw R||S. 0 on success. */
int mfi_local_sign_digest(const uint8_t *digest, size_t digest_len, uint8_t out64[64]);

#ifdef __cplusplus
}
#endif
