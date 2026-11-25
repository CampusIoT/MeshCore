#pragma once

// Firmware update of the observer over MQTT: receives a signed, LZMA-compressed
// image into the free top of the application flash, checks it, then rewrites
// the application from RAM and resets.
//
// Compiled only with -D OBSERVER_FWUPDATE=1 (env RAK_4631_observer_ethernet_fwupdate),
// nRF52840 with the Adafruit bootloader and S140 v6 only.
//
// Never over a public broker: Observer only subscribes to the fwupdate topics, and
// only acts on them, when fwuBrokerAllowed() accepts the configured broker.

#if defined(OBSERVER_FWUPDATE) && OBSERVER_FWUPDATE

#include "LzmaDecoder.h"

#include <Identity.h>
#include <Utils.h>
#include <stddef.h>
#include <stdint.h>

#define FWU_MANIFEST_SIZE 144
#define FWU_SIG_SIZE 64
#define FWU_CHUNK_MAX 1024

// False for a public broker and for anonymous or guest credentials (BrokerPolicy.h).
// The sender script applies the same rule on its side.
bool fwuBrokerAllowed(const char *host, const char *user);

class FwUpdate {
public:
  enum Action {
    FWU_IGNORED,         // not for us (unknown topic, stray chunk): no reply
    FWU_REPLY,           // publish `reply` on .../fwupdate/status
    FWU_REPLY_THEN_APPLY // publish `reply`, close MQTT, then call apply()
  };

  FwUpdate();

  // `name` is the last topic level (begin, chunk, commit, apply, abort).
  // `signer` is the observer's own identity: an image must be signed with its
  // private key, so it is only good for that observer.
  // Writes a JSON status into `reply` whenever the result is not FWU_IGNORED.
  Action handle(const char *name, const uint8_t *payload, unsigned int len, const mesh::Identity &signer,
                mesh::RNG *rng, char *reply, size_t reply_size);

  // Rewrites the application from the verified staged image and resets. Only
  // after handle() returned FWU_REPLY_THEN_APPLY. Never returns.
  void apply() __attribute__((noreturn));

private:
  enum State : uint8_t { IDLE, RECEIVING, VERIFIED };

  struct Manifest {
    char target[33];
    char label[25];
    uint32_t raw_size;
    uint32_t comp_size;
    uint32_t dict_size;
    uint8_t lc, lp, pb, filter;
    uint8_t raw_sha[32];
    uint8_t comp_sha[32];
  };

  State state;
  uint8_t signed_manifest[FWU_MANIFEST_SIZE + FWU_SIG_SIZE];
  Manifest m;
  uint32_t session;
  uint32_t next;        // bytes of the compressed image received in order
  uint32_t staging;     // flash address of the staged compressed image
  uint32_t erased_upto; // staging pages below this address are erased for this session

  Action onBegin(const uint8_t *payload, unsigned int len, const mesh::Identity &signer, mesh::RNG *rng, char *reply,
                 size_t n);
  Action onChunk(const uint8_t *payload, unsigned int len, char *reply, size_t n);
  Action onCommit(const uint8_t *payload, unsigned int len, char *reply, size_t n);
  Action onApply(const uint8_t *payload, unsigned int len, char *reply, size_t n);

  bool sessionMatches(const uint8_t *payload, unsigned int len) const;
  bool stagedHashMatches() const;
  const char *testDecode();
  const char *prepareApply();

  Action status(char *reply, size_t n, const char *state_name, bool resync = false);
  Action error(char *reply, size_t n, const char *msg);
};

#endif
