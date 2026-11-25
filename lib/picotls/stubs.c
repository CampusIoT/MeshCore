// What picotls.c links against and this client never reaches.
#include "picotls.h"

#include <errno.h>
#include <stdlib.h>

// Encrypted ClientHello (hpke.c): off, ptls_context_t::ech is zero.
int ptls_hpke_setup_base_s(ptls_hpke_kem_t *kem, ptls_hpke_cipher_suite_t *cipher, ptls_iovec_t *pk_s,
                           ptls_aead_context_t **ctx, ptls_iovec_t pk_r, ptls_iovec_t info) {
  return PTLS_ERROR_LIBRARY;
}

// Aligned buffers: only for ciphers with align_bits, which this one does not set.
int posix_memalign(void **p, size_t alignment, size_t size) { return ENOMEM; }
