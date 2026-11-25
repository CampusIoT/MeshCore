#if defined(OBSERVER_TLS) && OBSERVER_TLS

#include "TlsCrypto.h"

#include "X25519.h"

#include <BlockCipher.h>
#include <GCM.h>
#include <SHA256.h>
#include <picotls.h> // LDF does not follow the headers of examples/
#include <new>
#include <stdlib.h>
#include <string.h>

#ifdef USE_CC310_HW_CRYPTO
#include <Adafruit_nRFCrypto.h>
#include "nrf_cc310/include/ssi_aes.h"
#else
#include <AES.h>
#endif

// --- Random -------------------------------------------------------------------------------

bool tls_random_failed = false;

#ifdef USE_CC310_HW_CRYPTO
void tlsRandomBytes(void *buf, size_t len) {
  // Never getRNG(): it is Arduino's random(), seeded once at boot on 31 bits.
  if (!nRFCrypto.Random.generate((uint8_t *)buf, (uint16_t)len)) {
    memset(buf, 0, len);
    tls_random_failed = true;
  }
}
#endif // else the platform supplies tlsRandomBytes()

// --- X25519 -------------------------------------------------------------------------------

struct X25519Ctx {
  ptls_key_exchange_context_t super;
  uint8_t priv[32];
  uint8_t pub[32];
};

static int x25519Secret(ptls_iovec_t *secret, const uint8_t priv[32], ptls_iovec_t peer) {
  if (peer.len != 32) return PTLS_ALERT_DECRYPT_ERROR;
  uint8_t *out = (uint8_t *)malloc(32); // picotls frees it
  if (out == NULL) return PTLS_ERROR_NO_MEMORY;
  x25519(out, priv, peer.base);
  uint8_t any = 0;
  for (int i = 0; i < 32; i++) any |= out[i];
  if (any == 0) { // low-order point from the peer, RFC 8446 7.4.2
    free(out);
    return PTLS_ERROR_INCOMPATIBLE_KEY;
  }
  *secret = ptls_iovec_init(out, 32);
  return 0;
}

static int x25519OnExchange(ptls_key_exchange_context_t **pctx, int release, ptls_iovec_t *secret,
                            ptls_iovec_t peer) {
  X25519Ctx *c = (X25519Ctx *)*pctx;
  int ret = secret != NULL ? x25519Secret(secret, c->priv, peer) : 0;
  if (release) {
    ptls_clear_memory(c->priv, sizeof(c->priv));
    free(c);
    *pctx = NULL;
  }
  return ret;
}

static int x25519Create(ptls_key_exchange_algorithm_t *algo, ptls_key_exchange_context_t **pctx) {
  static const uint8_t base_point[32] = {9};
  X25519Ctx *c = (X25519Ctx *)malloc(sizeof(X25519Ctx));
  if (c == NULL) return PTLS_ERROR_NO_MEMORY;
  c->super.algo = algo;
  c->super.pubkey = ptls_iovec_init(c->pub, sizeof(c->pub));
  c->super.on_exchange = x25519OnExchange;
  tlsRandomBytes(c->priv, sizeof(c->priv));
  x25519(c->pub, c->priv, base_point);
  *pctx = &c->super;
  return 0;
}

// Server side of the exchange: the observer is only ever a client.
static int x25519Exchange(ptls_key_exchange_algorithm_t *algo, ptls_iovec_t *pubkey, ptls_iovec_t *secret,
                          ptls_iovec_t peer) {
  (void)algo;
  (void)pubkey;
  (void)secret;
  (void)peer;
  return PTLS_ERROR_LIBRARY;
}

static ptls_key_exchange_algorithm_t x25519_algo = {
    PTLS_GROUP_X25519, 0, x25519Create, x25519Exchange, 0, "x25519",
};

// --- AES-128-GCM --------------------------------------------------------------------------

#ifdef USE_CC310_HW_CRYPTO
// One AES block at a time on the CC310, the mode and the authentication are GCM's.
class TlsAes128 : public BlockCipher {
  SaSiAesUserContext_t ctx;

public:
  size_t blockSize() const override { return 16; }
  size_t keySize() const override { return 16; }
  bool setKey(const uint8_t *key, size_t len) override {
    SaSiAesUserKeyData_t key_data = {(uint8_t *)key, len};
    return len == 16 &&
           SaSi_AesInit(&ctx, SASI_AES_ENCRYPT, SASI_AES_MODE_ECB, SASI_AES_PADDING_NONE) == SASI_OK &&
           SaSi_AesSetKey(&ctx, SASI_AES_USER_KEY, &key_data, sizeof(key_data)) == SASI_OK;
  }
  void encryptBlock(uint8_t *output, const uint8_t *input) override {
    SaSi_AesBlock(&ctx, (uint8_t *)input, 16, output);
  }
  void decryptBlock(uint8_t *output, const uint8_t *input) override { // GCM never decrypts a block
    (void)output;
    (void)input;
  }
  void clear() override { SaSi_AesFree(&ctx); }
};
#else
typedef AES128 TlsAes128;
#endif

struct GcmCtx {
  ptls_aead_context_t super;
  uint8_t iv[PTLS_AESGCM_IV_SIZE];
  GCM<TlsAes128> gcm;
};

static void gcmStart(GcmCtx *c, uint64_t seq, const void *aad, size_t aadlen) {
  uint8_t iv[PTLS_AESGCM_IV_SIZE];
  ptls_aead__build_iv(c->super.algo, iv, c->iv, seq);
  c->gcm.setIV(iv, sizeof(iv));
  c->gcm.addAuthData(aad, aadlen);
}

static void gcmDispose(ptls_aead_context_t *ctx) {
  GcmCtx *c = (GcmCtx *)ctx;
  c->gcm.clear(); // the key with it: picotls frees the context as it is
  c->gcm.~GCM<TlsAes128>();
  ptls_clear_memory(c->iv, sizeof(c->iv));
}

static void gcmGetIv(ptls_aead_context_t *ctx, void *iv) { memcpy(iv, ((GcmCtx *)ctx)->iv, PTLS_AESGCM_IV_SIZE); }
static void gcmSetIv(ptls_aead_context_t *ctx, const void *iv) { memcpy(((GcmCtx *)ctx)->iv, iv, PTLS_AESGCM_IV_SIZE); }

static void gcmEncryptV(ptls_aead_context_t *ctx, void *output, ptls_iovec_t *input, size_t incnt, uint64_t seq,
                        const void *aad, size_t aadlen) {
  GcmCtx *c = (GcmCtx *)ctx;
  uint8_t *out = (uint8_t *)output;
  gcmStart(c, seq, aad, aadlen);
  for (size_t i = 0; i < incnt; i++) {
    c->gcm.encrypt(out, input[i].base, input[i].len);
    out += input[i].len;
  }
  c->gcm.computeTag(out, PTLS_AESGCM_TAG_SIZE);
}

static void gcmEncrypt(ptls_aead_context_t *ctx, void *output, const void *input, size_t inlen, uint64_t seq,
                       const void *aad, size_t aadlen, ptls_aead_supplementary_encryption_t *supp) {
  (void)supp; // QUIC only
  ptls_iovec_t in = ptls_iovec_init(input, inlen);
  gcmEncryptV(ctx, output, &in, 1, seq, aad, aadlen);
}

static size_t gcmDecrypt(ptls_aead_context_t *ctx, void *output, const void *input, size_t inlen, uint64_t seq,
                         const void *aad, size_t aadlen) {
  if (inlen < PTLS_AESGCM_TAG_SIZE) return SIZE_MAX;
  GcmCtx *c = (GcmCtx *)ctx;
  const size_t len = inlen - PTLS_AESGCM_TAG_SIZE;
  gcmStart(c, seq, aad, aadlen);
  c->gcm.decrypt((uint8_t *)output, (const uint8_t *)input, len);
  if (!c->gcm.checkTag((const uint8_t *)input + len, PTLS_AESGCM_TAG_SIZE)) {
    ptls_clear_memory(output, len);
    return SIZE_MAX;
  }
  return len;
}

static int gcmSetup(ptls_aead_context_t *ctx, int is_enc, const void *key, const void *iv) {
  (void)is_enc;
  GcmCtx *c = (GcmCtx *)ctx;
  c->super.dispose_crypto = gcmDispose;
  c->super.do_get_iv = gcmGetIv;
  c->super.do_set_iv = gcmSetIv;
  c->super.do_encrypt_init = NULL;
  c->super.do_encrypt_update = NULL;
  c->super.do_encrypt_final = NULL;
  c->super.do_encrypt = gcmEncrypt;
  c->super.do_encrypt_v = gcmEncryptV;
  c->super.do_decrypt = gcmDecrypt;
  memcpy(c->iv, iv, sizeof(c->iv));
  new (&c->gcm) GCM<TlsAes128>();
  // picotls frees the context without calling dispose_crypto when this fails.
  return c->gcm.setKey((const uint8_t *)key, PTLS_AES128_KEY_SIZE) ? 0 : PTLS_ERROR_LIBRARY;
}

static ptls_aead_algorithm_t aes128gcm_algo = {
    "AES128-GCM",
    PTLS_AESGCM_CONFIDENTIALITY_LIMIT,
    PTLS_AESGCM_INTEGRITY_LIMIT,
    NULL, // CTR and ECB ciphers: only for QUIC and server tickets
    NULL,
    PTLS_AES128_KEY_SIZE,
    PTLS_AESGCM_IV_SIZE,
    PTLS_AESGCM_TAG_SIZE,
    {0, 0}, // no TLS 1.2
    0,
    0,
    sizeof(GcmCtx),
    gcmSetup,
};

// --- SHA-256 ------------------------------------------------------------------------------
// In software: the CC310 hash context cannot be copied, which the transcript hash needs,
// and the CC310 cannot read its input from flash.

struct Sha256Ctx {
  ptls_hash_context_t super;
  SHA256 sha;
};

static void shaUpdate(ptls_hash_context_t *ctx, const void *src, size_t len) { ((Sha256Ctx *)ctx)->sha.update(src, len); }

static void shaFinal(ptls_hash_context_t *ctx, void *md, ptls_hash_final_mode_t mode) {
  Sha256Ctx *c = (Sha256Ctx *)ctx;
  if (mode == PTLS_HASH_FINAL_MODE_SNAPSHOT) {
    SHA256 copy(c->sha);
    copy.finalize(md, PTLS_SHA256_DIGEST_SIZE);
    return;
  }
  if (md != NULL) c->sha.finalize(md, PTLS_SHA256_DIGEST_SIZE);
  if (mode == PTLS_HASH_FINAL_MODE_FREE) {
    c->sha.~SHA256();
    free(c);
  } else {
    c->sha.reset();
  }
}

static ptls_hash_context_t *shaClone(ptls_hash_context_t *ctx) {
  Sha256Ctx *dst = (Sha256Ctx *)malloc(sizeof(Sha256Ctx));
  if (dst == NULL) return NULL;
  dst->super = *ctx;
  new (&dst->sha) SHA256(((Sha256Ctx *)ctx)->sha);
  return &dst->super;
}

static ptls_hash_context_t *shaCreate() {
  Sha256Ctx *c = (Sha256Ctx *)malloc(sizeof(Sha256Ctx));
  if (c == NULL) return NULL;
  c->super.update = shaUpdate;
  c->super.final = shaFinal;
  c->super.clone_ = shaClone;
  new (&c->sha) SHA256();
  return &c->super;
}

static ptls_hash_algorithm_t sha256_algo = {
    "sha256", PTLS_SHA256_BLOCK_SIZE, PTLS_SHA256_DIGEST_SIZE, shaCreate, PTLS_ZERO_DIGEST_SHA256,
};

// --- Lists --------------------------------------------------------------------------------

static ptls_cipher_suite_t aes128gcm_sha256_suite = {
    PTLS_CIPHER_SUITE_AES_128_GCM_SHA256, &aes128gcm_algo, &sha256_algo, "TLS_AES_128_GCM_SHA256",
};

ptls_key_exchange_algorithm_t *tls_key_exchanges[] = {&x25519_algo, NULL};
ptls_cipher_suite_t *tls_cipher_suites[] = {&aes128gcm_sha256_suite, NULL};

#endif
