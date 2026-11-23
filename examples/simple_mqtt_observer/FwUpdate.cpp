#include "FwUpdate.h"

#if defined(OBSERVER_FWUPDATE) && OBSERVER_FWUPDATE

#if !defined(NRF52_PLATFORM)
#error "OBSERVER_FWUPDATE supports the nRF52840 only"
#endif

#include <Arduino.h>
#include <Identity.h>
#include <SHA256.h>
#include <ctype.h>
#include <nrf_sdm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef OBSERVER_FWUPDATE_PUBKEY
#error "OBSERVER_FWUPDATE needs OBSERVER_FWUPDATE_PUBKEY: the public key printed by `observer_fwupdate.py keygen`"
#endif
static_assert(sizeof(OBSERVER_FWUPDATE_PUBKEY) == 65,
              "OBSERVER_FWUPDATE_PUBKEY must be 64 hex characters: set the environment variable "
              "OBSERVER_FWUPDATE_PUBKEY before building the fwupdate env");

#ifndef OBSERVER_FWUPDATE_TARGET
#define OBSERVER_FWUPDATE_TARGET "RAK4631-observer-eth"
#endif

// Application flash of the RAK4631 build: after the S140 6.1.1 SoftDevice,
// below the internal filesystem (0xED000) and the Adafruit bootloader.
#define FWU_APP_START 0x26000u
#define FWU_APP_END 0xED000u
#define FWU_DICT_MIN 4096u
#define FWU_DICT_MAX 65536u

static const uint8_t FWU_MAGIC[8] = {'M', 'C', 'F', 'W', 'U', 1, 0, 0};

extern "C" {
extern uint32_t __etext;
extern uint32_t __data_start__;
extern uint32_t __data_end__;
extern uint32_t __isr_vector[];
}

static const char *const PUBLIC_BROKERS[] = {
    "test.mosquitto.org",      "broker.hivemq.com",       "broker.mqttdashboard.com", "broker.emqx.io",
    "mqtt.eclipseprojects.io", "iot.eclipse.org",         "public.mqtthq.com",        "public.cloud.shiftr.io",
    "broker.mqtt.cool",        "test.mosca.io",           "mqtt.fluux.io",
};
static const char *const ANONYMOUS_USERS[] = {"", "guest", "public", "anonymous"};

static void normalise(char *dst, size_t dst_size, const char *src) {
  while (*src == ' ') src++;
  size_t n = 0;
  while (src[n] && n < dst_size - 1) {
    dst[n] = (char)tolower((unsigned char)src[n]);
    n++;
  }
  while (n > 0 && (dst[n - 1] == '.' || dst[n - 1] == ' ')) n--;
  dst[n] = '\0';
}

bool fwuBrokerAllowed(const char *host, const char *user) {
  char h[128], u[64];
  normalise(h, sizeof(h), host);
  normalise(u, sizeof(u), user);
  for (size_t i = 0; i < sizeof(PUBLIC_BROKERS) / sizeof(PUBLIC_BROKERS[0]); i++) {
    if (strcmp(h, PUBLIC_BROKERS[i]) == 0) return false;
  }
  for (size_t i = 0; i < sizeof(ANONYMOUS_USERS) / sizeof(ANONYMOUS_USERS[0]); i++) {
    if (strcmp(u, ANONYMOUS_USERS[i]) == 0) return false;
  }
  return true;
}

// --- Flash access, from RAM -------------------------------------------------------------
// Direct NVMC access, legal only while the SoftDevice is disabled (it is, unless
// `start ota` enabled BLE). The CPU stalls on flash fetches during an erase, so
// interrupts are merely delayed while staging; during apply they are off.

FWU_RAMFUNC static void nvmcWait() {
  while (NRF_NVMC->READY == NVMC_READY_READY_Busy) {
  }
}

FWU_RAMFUNC static void nvmcErasePage(uint32_t addr) {
  NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Een << NVMC_CONFIG_WEN_Pos;
  nvmcWait();
  NRF_NVMC->ERASEPAGE = addr;
  nvmcWait();
  NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Ren << NVMC_CONFIG_WEN_Pos;
  nvmcWait();
}

// Word writes; a trailing partial word is padded with 0xFF (erased state).
FWU_RAMFUNC static void nvmcWrite(uint32_t addr, const uint8_t *src, uint32_t len) {
  NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Wen << NVMC_CONFIG_WEN_Pos;
  nvmcWait();
  for (uint32_t i = 0; i < len; i += 4) {
    uint32_t w = 0xFFFFFFFFu;
    for (uint32_t k = 0; k < 4 && i + k < len; k++) {
      w &= ~(0xFFu << (8 * k));
      w |= (uint32_t)src[i + k] << (8 * k);
    }
    *(volatile uint32_t *)(addr + i) = w;
    nvmcWait();
  }
  NRF_NVMC->CONFIG = NVMC_CONFIG_WEN_Ren << NVMC_CONFIG_WEN_Pos;
  nvmcWait();
}

// --- Apply: everything below runs from RAM with interrupts off -------------------------

struct FwuApplyCtx {
  FwuLzmaParams params;
  FwuPageWriter *writer;
  uint8_t *first_page;
  uint32_t first_len;
  uint8_t bcj;
};

static FwuApplyCtx apply_ctx;

// Page 0 holds the vector table. It is erased first and written last, so an
// interrupted apply leaves both initial vector words erased: the bootloader then
// reports no valid application and stays in DFU mode rather than jumping into a
// half-written image.
FWU_RAMFUNC static void applyEmit(void *vctx, uint32_t offset, const uint8_t *data, uint32_t len) {
  FwuApplyCtx *c = (FwuApplyCtx *)vctx;
  if (offset == 0) {
    for (uint32_t i = 0; i < len; i++) c->first_page[i] = data[i];
    c->first_len = len;
    return;
  }
  nvmcErasePage(FWU_APP_START + offset);
  nvmcWrite(FWU_APP_START + offset, data, len);
}

FWU_RAMFUNC __attribute__((noreturn)) static void applyFromRam(FwuApplyCtx *c) {
  nvmcErasePage(FWU_APP_START);
  fwuPageWriterInit(c->writer, c->bcj, applyEmit, c);
  if (fwuLzmaDecode(&c->params, fwuPageWriterPut, c->writer) == FWU_LZMA_OK) {
    fwuPageWriterFinish(c->writer);
    if (c->first_len) nvmcWrite(FWU_APP_START, c->first_page, c->first_len);
  }
  __DSB();
  SCB->AIRCR = (0x5FAUL << SCB_AIRCR_VECTKEY_Pos) | SCB_AIRCR_SYSRESETREQ_Msk;
  __DSB();
  for (;;) {
  }
}

// --- Test decode: same decoder, output hashed instead of written -----------------------

struct FwuHashCtx {
  SHA256 sha;
  uint32_t count;
};

static void hashEmit(void *vctx, uint32_t offset, const uint8_t *data, uint32_t len) {
  (void)offset;
  FwuHashCtx *h = (FwuHashCtx *)vctx;
  h->sha.update(data, len);
  h->count += len;
}

// --- Protocol ---------------------------------------------------------------------------

static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t alignUp(uint32_t v) { return (v + FWU_PAGE_SIZE - 1) & ~(FWU_PAGE_SIZE - 1); }

static bool softDeviceEnabled() {
  uint8_t en = 0;
  sd_softdevice_is_enabled(&en);
  return en != 0;
}

static uint32_t runningImageEnd() {
  return (uint32_t)&__etext + ((uint32_t)&__data_end__ - (uint32_t)&__data_start__);
}

FwUpdate::FwUpdate() : state(IDLE), session(0), next(0), staging(0), erased_upto(0) {
  memset(signed_manifest, 0, sizeof(signed_manifest));
  memset(&m, 0, sizeof(m));
}

FwUpdate::Action FwUpdate::status(char *reply, size_t n, const char *state_name, bool resync) {
  snprintf(reply, n, "{\"state\":\"%s\",\"session\":\"%08lx\",\"next\":%lu,\"size\":%lu%s}", state_name,
           (unsigned long)session, (unsigned long)next, (unsigned long)m.comp_size,
           resync ? ",\"resync\":true" : "");
  return FWU_REPLY;
}

FwUpdate::Action FwUpdate::error(char *reply, size_t n, const char *msg) {
  Serial.print("FWUPDATE: error: ");
  Serial.println(msg);
  snprintf(reply, n, "{\"state\":\"error\",\"error\":\"%s\"}", msg);
  return FWU_REPLY;
}

bool FwUpdate::sessionMatches(const uint8_t *payload, unsigned int len) const {
  return state != IDLE && len >= 4 && rd32(payload) == session;
}

bool FwUpdate::stagedHashMatches() const {
  uint8_t h[32];
  SHA256 sha;
  sha.update((const uint8_t *)staging, m.comp_size);
  sha.finalize(h, sizeof(h));
  return memcmp(h, m.comp_sha, sizeof(h)) == 0;
}

FwUpdate::Action FwUpdate::handle(const char *name, const uint8_t *payload, unsigned int len,
                                        mesh::RNG *rng, char *reply, size_t reply_size) {
  if (strcmp(name, "begin") == 0) return onBegin(payload, len, rng, reply, reply_size);
  if (strcmp(name, "chunk") == 0) return onChunk(payload, len, reply, reply_size);
  if (strcmp(name, "commit") == 0) return onCommit(payload, len, reply, reply_size);
  if (strcmp(name, "apply") == 0) return onApply(payload, len, reply, reply_size);
  if (strcmp(name, "abort") == 0) {
    state = IDLE;
    Serial.println("FWUPDATE: aborted");
    return status(reply, reply_size, "idle");
  }
  return FWU_IGNORED;
}

FwUpdate::Action FwUpdate::onBegin(const uint8_t *payload, unsigned int len, mesh::RNG *rng, char *reply,
                                         size_t n) {
  if (len != sizeof(signed_manifest)) return error(reply, n, "bad manifest size");

  // Same signed manifest while receiving: the sender reconnected, resume.
  if (state != IDLE && memcmp(payload, signed_manifest, sizeof(signed_manifest)) == 0) {
    Serial.printf("FWUPDATE: resuming %s at %lu/%lu\n", m.label, (unsigned long)next, (unsigned long)m.comp_size);
    return status(reply, n, state == VERIFIED ? "verified" : "receiving");
  }

  uint8_t pub[32];
  if (!mesh::Utils::fromHex(pub, sizeof(pub), OBSERVER_FWUPDATE_PUBKEY)) return error(reply, n, "bad built-in key");
  mesh::Identity signer(pub);
  if (!signer.verify(payload + FWU_MANIFEST_SIZE, payload, FWU_MANIFEST_SIZE)) {
    return error(reply, n, "bad signature");
  }

  const uint8_t *p = payload;
  if (memcmp(p, FWU_MAGIC, sizeof(FWU_MAGIC)) != 0) return error(reply, n, "unknown manifest version");
  Manifest mf;
  memcpy(mf.target, p + 8, 32);
  mf.target[32] = '\0';
  mf.raw_size = rd32(p + 40);
  mf.comp_size = rd32(p + 44);
  mf.dict_size = rd32(p + 48);
  mf.lc = p[52];
  mf.lp = p[53];
  mf.pb = p[54];
  mf.filter = p[55];
  memcpy(mf.raw_sha, p + 56, 32);
  memcpy(mf.comp_sha, p + 88, 32);
  memcpy(mf.label, p + 120, 24);
  mf.label[24] = '\0';

  if (strcmp(mf.target, OBSERVER_FWUPDATE_TARGET) != 0) return error(reply, n, "image built for another target");
  if (mf.filter > 1) return error(reply, n, "unknown filter");
  if (mf.lc > 8 || mf.lp > 4 || mf.pb > 4 || mf.lc + mf.lp > 4) return error(reply, n, "unsupported lc/lp/pb");
  if (mf.dict_size < FWU_DICT_MIN || mf.dict_size > FWU_DICT_MAX) return error(reply, n, "unsupported dictionary");
  if (mf.raw_size == 0 || mf.comp_size == 0) return error(reply, n, "empty image");
  // Both bounded before any address arithmetic: FWU_APP_START + raw_size below
  // must not wrap around and pass the overlap check.
  if (mf.comp_size >= FWU_APP_END - FWU_APP_START) return error(reply, n, "image too large");
  if (mf.raw_size >= FWU_APP_END - FWU_APP_START) return error(reply, n, "firmware too large");

  // Staged image at the top of the application flash. It must clear both the
  // running image (still executing while we receive) and the new one (written
  // from FWU_APP_START by apply, while the staged copy is read).
  const uint32_t stage = (FWU_APP_END - mf.comp_size) & ~(FWU_PAGE_SIZE - 1);
  uint32_t low = runningImageEnd();
  if (FWU_APP_START + mf.raw_size > low) low = FWU_APP_START + mf.raw_size;
  low = alignUp(low);
  if (stage < low) {
    char msg[64];
    snprintf(msg, sizeof(msg), "image too large: %lu B short", (unsigned long)(low - stage));
    return error(reply, n, msg);
  }

  if ((uint32_t)__isr_vector != FWU_APP_START) return error(reply, n, "unexpected flash layout");
  if (!fwuRunsFromRam()) return error(reply, n, "decoder not in RAM");
  if (softDeviceEnabled()) return error(reply, n, "SoftDevice enabled (BLE OTA started?), reboot first");

  memcpy(signed_manifest, payload, sizeof(signed_manifest));
  m = mf;
  rng->random((uint8_t *)&session, sizeof(session));
  next = 0;
  staging = stage;
  erased_upto = stage;
  state = RECEIVING;
  Serial.printf("FWUPDATE: receiving %s, %lu B (firmware %lu B) at 0x%05lx\n", m.label, (unsigned long)m.comp_size,
                (unsigned long)m.raw_size, (unsigned long)staging);
  return status(reply, n, "receiving");
}

FwUpdate::Action FwUpdate::onChunk(const uint8_t *payload, unsigned int len, char *reply, size_t n) {
  if (len < 8 || !sessionMatches(payload, len)) return FWU_IGNORED;
  if (state != RECEIVING) return status(reply, n, "verified");
  const uint32_t offset = rd32(payload + 4);
  const uint8_t *data = payload + 8;
  const uint32_t dlen = len - 8;
  if (offset != next) return status(reply, n, "receiving", true);
  if (dlen == 0 || dlen > FWU_CHUNK_MAX || next + dlen > m.comp_size) return error(reply, n, "bad chunk size");
  if ((dlen & 3) && next + dlen != m.comp_size) return error(reply, n, "unaligned chunk");

  const uint32_t addr = staging + offset;
  while (erased_upto < addr + dlen) {
    nvmcErasePage(erased_upto);
    erased_upto += FWU_PAGE_SIZE;
  }
  nvmcWrite(addr, data, dlen);
  next += dlen;
  return status(reply, n, "receiving");
}

const char *FwUpdate::testDecode() {
  uint8_t *window = (uint8_t *)malloc(m.dict_size);
  uint16_t *probs = (uint16_t *)malloc(fwuLzmaProbCount(m.lc, m.lp) * sizeof(uint16_t));
  FwuPageWriter *writer = (FwuPageWriter *)malloc(sizeof(FwuPageWriter));
  const char *err = NULL;
  if (!window || !probs || !writer) {
    err = "out of memory";
  } else {
    FwuHashCtx h;
    h.count = 0;
    FwuLzmaParams prm = {(const uint8_t *)staging, m.comp_size, m.raw_size, m.dict_size,
                         m.lc,                     m.lp,        m.pb,       window,
                         probs};
    fwuPageWriterInit(writer, m.filter, hashEmit, &h);
    const uint32_t t0 = millis();
    const int rc = fwuLzmaDecode(&prm, fwuPageWriterPut, writer);
    if (rc == FWU_LZMA_OK) fwuPageWriterFinish(writer);
    uint8_t digest[32];
    h.sha.finalize(digest, sizeof(digest));
    Serial.printf("FWUPDATE: test decode rc=%d, %lu B in %lu ms\n", rc, (unsigned long)h.count,
                  (unsigned long)(millis() - t0));
    if (rc != FWU_LZMA_OK) {
      err = "decompression failed";
    } else if (h.count != m.raw_size || memcmp(digest, m.raw_sha, sizeof(digest)) != 0) {
      err = "decompressed image does not match";
    }
  }
  free(writer);
  free(probs);
  free(window);
  return err;
}

FwUpdate::Action FwUpdate::onCommit(const uint8_t *payload, unsigned int len, char *reply, size_t n) {
  if (!sessionMatches(payload, len)) return FWU_IGNORED;
  if (state == VERIFIED) return status(reply, n, "verified");
  if (next != m.comp_size) return error(reply, n, "image incomplete");
  if (!stagedHashMatches()) {
    state = IDLE;
    return error(reply, n, "staged image hash mismatch");
  }
  const char *err = testDecode();
  if (err) {
    state = IDLE;
    return error(reply, n, err);
  }
  state = VERIFIED;
  Serial.printf("FWUPDATE: %s verified, ready to apply\n", m.label);
  return status(reply, n, "verified");
}

const char *FwUpdate::prepareApply() {
  if (softDeviceEnabled()) return "SoftDevice enabled (BLE OTA started?), reboot first";
  if (!fwuRunsFromRam()) return "decoder not in RAM";
  if (!stagedHashMatches()) return "staged image hash mismatch";
  FwuApplyCtx &c = apply_ctx;
  c.params.in = (const uint8_t *)staging;
  c.params.in_len = m.comp_size;
  c.params.out_len = m.raw_size;
  c.params.dict_size = m.dict_size;
  c.params.lc = m.lc;
  c.params.lp = m.lp;
  c.params.pb = m.pb;
  c.params.window = (uint8_t *)malloc(m.dict_size);
  c.params.probs = (uint16_t *)malloc(fwuLzmaProbCount(m.lc, m.lp) * sizeof(uint16_t));
  c.writer = (FwuPageWriter *)malloc(sizeof(FwuPageWriter));
  c.first_page = (uint8_t *)malloc(FWU_PAGE_SIZE);
  c.first_len = 0;
  c.bcj = m.filter;
  if (!c.params.window || !c.params.probs || !c.writer || !c.first_page) {
    free(c.first_page);
    free(c.writer);
    free(c.params.probs);
    free(c.params.window);
    return "out of memory";
  }
  return NULL;
}

FwUpdate::Action FwUpdate::onApply(const uint8_t *payload, unsigned int len, char *reply, size_t n) {
  if (!sessionMatches(payload, len)) return FWU_IGNORED;
  if (state != VERIFIED) return error(reply, n, "not verified");
  const char *err = prepareApply();
  if (err) return error(reply, n, err);
  Serial.printf("FWUPDATE: applying %s\n", m.label);
  status(reply, n, "applying");
  return FWU_REPLY_THEN_APPLY;
}

void FwUpdate::apply() {
  __disable_irq();
  void (*volatile entry)(FwuApplyCtx *) = applyFromRam;
  entry(&apply_ctx);
  for (;;) {
  }
}

#endif
