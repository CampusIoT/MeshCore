#if defined(OBSERVER_TLS) && OBSERVER_TLS

#include "X25519.h"

#include <fe.h>

// Montgomery ladder of lib/ed25519/key_exchange.c, on a raw u-coordinate as TLS
// exchanges it rather than on an Ed25519 public key.
void x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t u[32]) {
  uint8_t e[32];
  fe x1, x2, z2, x3, z3, tmp0, tmp1;
  unsigned int swap = 0;

  for (int i = 0; i < 32; i++) e[i] = scalar[i];
  e[0] &= 248;
  e[31] &= 127;
  e[31] |= 64;

  fe_frombytes(x1, u);
  fe_1(x2);
  fe_0(z2);
  fe_copy(x3, x1);
  fe_1(z3);

  for (int pos = 254; pos >= 0; --pos) {
    unsigned int b = (e[pos / 8] >> (pos & 7)) & 1;
    swap ^= b;
    fe_cswap(x2, x3, swap);
    fe_cswap(z2, z3, swap);
    swap = b;

    fe_sub(tmp0, x3, z3);
    fe_sub(tmp1, x2, z2);
    fe_add(x2, x2, z2);
    fe_add(z2, x3, z3);
    fe_mul(z3, tmp0, x2);
    fe_mul(z2, z2, tmp1);
    fe_sq(tmp0, tmp1);
    fe_sq(tmp1, x2);
    fe_add(x3, z3, z2);
    fe_sub(z2, z3, z2);
    fe_mul(x2, tmp1, tmp0);
    fe_sub(tmp1, tmp1, tmp0);
    fe_sq(z2, z2);
    fe_mul121666(z3, tmp1);
    fe_sq(x3, x3);
    fe_add(tmp0, tmp0, z3);
    fe_mul(z3, x1, z2);
    fe_mul(z2, tmp1, tmp0);
  }
  fe_cswap(x2, x3, swap);
  fe_cswap(z2, z3, swap);

  fe_invert(z2, z2);
  fe_mul(x2, x2, z2);
  fe_tobytes(out, x2);
}

#endif
