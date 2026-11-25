#pragma once

// Crypto backend of picotls: X25519, AES-128-GCM and SHA-256, the only key exchange
// and cipher suite the observer offers.

#include <picotls.h>
#include <stddef.h>
#include <stdint.h>

// NULL-terminated lists for ptls_context_t.
extern ptls_key_exchange_algorithm_t *tls_key_exchanges[];
extern ptls_cipher_suite_t *tls_cipher_suites[];

// ptls_context_t::random_bytes. picotls gives it no way to report a failure: a failed
// draw sets tls_random_failed, to be checked before anything is sent.
void tlsRandomBytes(void *buf, size_t len);
extern bool tls_random_failed;
