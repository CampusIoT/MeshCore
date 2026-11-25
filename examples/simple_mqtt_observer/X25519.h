#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// RFC 7748 X25519, on the field arithmetic of lib/ed25519.
void x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t u[32]);

#ifdef __cplusplus
}
#endif
