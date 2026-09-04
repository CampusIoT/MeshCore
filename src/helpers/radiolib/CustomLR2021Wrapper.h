#pragma once

#include "CustomLR2021.h"
#include "RadioLibWrappers.h"

#if defined(MC_MOD_FLRC)
  #include "FlrcMath.h"
#endif

// MeshCore wrapper for the LR2021. Implements the RadioLibWrapper hooks the mesh
// engine needs, using the LR2021's RadioLib API (getRssiInst / getRSSI / getSNR /
// boosted-gain). doResetAGC() is left to the base-class default for now; add an
// LR2021-specific reset only if RX sensitivity degrades over long runs.

class CustomLR2021Wrapper : public RadioLibWrapper {
  uint8_t _man_sf = 0;  // manual override (radio_set_tx_sf): persists until cleared with 0
  uint8_t _pkt_sf = 0;  // per-packet ADR SF from the Dispatcher: consumed by the next send

public:
  CustomLR2021Wrapper(CustomLR2021& radio, mesh::MainBoard& board)
    : RadioLibWrapper(radio, board) { }

#if defined(MC_MOD_FLRC)
  // RadioLibWrapper::begin() derives the preamble from preambleLengthForSF(LORA_SF) -- 32 for the
  // SF8 that FLRC builds still define for the core headers. Under FLRC that is 32 BITS of AGC
  // preamble, which silently overrides MC_FLRC_PREAMBLE_BITS and would leave this node's TX/RX
  // preamble disagreeing with a peer's after the first transmit (onSendFinished restores ours).
  // Re-assert ours after the base class runs. begin() is also re-run by radio_set_params(), so
  // this has to be an override rather than a one-shot fixup at init.
  void begin() override {
    RadioLibWrapper::begin();
    _radio->setPreambleLength(MC_FLRC_PREAMBLE_BITS);
  }
#endif

  void setParams(float freq, float bw, uint8_t sf, uint8_t cr) override {
    // Frequency is the one parameter meaningful to both modems, so it is applied unconditionally.
    // (It was already the first call in each branch, so hoisting does not reorder anything.)
    ((CustomLR2021 *)_radio)->setFrequency(freq);
  #if defined(MC_MOD_FLRC)
    // FLRC has no spreading factor, and its bandwidth is implied by the bitrate (datasheet
    // Table 18-1) -- there is nothing honest to map bw/sf/cr onto, so they are dropped rather
    // than reinterpreted. The app can still retune the channel (including across the 1500 MHz
    // band boundary, which target.cpp handles).
    MESH_DEBUG_PRINTLN("LR2021/FLRC: setParams freq=%d kHz applied; bw/sf/cr ignored (%d/%u/%u)",
                       (int)(freq * 1000.0f), (int)(bw * 1000.0f), (unsigned)sf, (unsigned)cr);
  #else
    ((CustomLR2021 *)_radio)->setSpreadingFactor(sf);
    ((CustomLR2021 *)_radio)->setBandwidth(bw);
    ((CustomLR2021 *)_radio)->setCodingRate(cr);
    ((CustomLR2021 *)_radio)->applyMultiSF();   // any SF/BW change wipes the side detectors: re-arm for the new floor
    updatePreamble(sf);
  #endif
  }

  // Manual TX-SF override on top of the per-packet policy: forces every send to `sf` (should be >
  // the RX floor SF so peers' side detectors catch them); pass 0 to hand control back to the policy.
  void setTxSpreadingFactor(uint8_t sf) { _man_sf = sf; }
  uint8_t getTxSpreadingFactor() const {
    return _man_sf ? _man_sf : ((CustomLR2021 *)_radio)->primarySF();
  }

  // Per-packet TX-SF policy (async-safe, decided at transmit time): adverts go out at
  // floor+LR2021_ADVERT_SF_OFFSET, everything else at the floor. Returns 0 to mean "floor SF".
  uint8_t policyTxSF(const uint8_t* bytes, int len) {
  #if defined(LR2021_MULTISF) && defined(LR2021_ADVERT_SF_OFFSET) && (LR2021_ADVERT_SF_OFFSET > 0)
    if (len >= 1) {
      uint8_t ptype = (bytes[0] >> PH_TYPE_SHIFT) & PH_TYPE_MASK;  // mesh::Packet::getPayloadType()
      if (ptype == PAYLOAD_TYPE_ADVERT) {
        uint8_t sf = ((CustomLR2021 *)_radio)->primarySF() + LR2021_ADVERT_SF_OFFSET;
        return sf > 12 ? 12 : sf;   // clamp to the SF12 ceiling / side-detector window
      }
    }
  #endif
    (void)bytes; (void)len;
    return 0;
  }

  bool startSendRaw(const uint8_t* bytes, int len) override {
  #if defined(MC_MOD_FLRC)
    // No per-packet modulation switching in FLRC: there is no SF, and MESH_MULTISF cannot be set
    // in an FLRC build (CMake FATAL_ERROR), so nothing ever populates _pkt_sf.
    return RadioLibWrapper::startSendRaw(bytes, len);
  #else
    uint8_t sf = _man_sf ? _man_sf : (_pkt_sf ? _pkt_sf : policyTxSF(bytes, len));
    uint8_t floor_sf = ((CustomLR2021 *)_radio)->primarySF();
    LR2021_MSF_LOG("tx-pkt: sf=%u (%s) len=%d\n", sf ? sf : floor_sf,
                   _man_sf ? "man" : (_pkt_sf ? "adr" : "policy"), len);
    if (sf && sf != floor_sf && !((CustomLR2021 *)_radio)->switchTxSF(sf)) {
      // switch rejected (busy/param error): the packet WILL go out at the floor SF --
      // make that visible instead of logging the SF we merely intended
      LR2021_MSF_LOG("tx-pkt: SF switch to %u FAILED -> tx at floor SF%u\n", sf, floor_sf);
    }
    bool ok = RadioLibWrapper::startSendRaw(bytes, len);
    if (!ok) { ((CustomLR2021 *)_radio)->restoreRxSF(); _pkt_sf = 0; }  // failure skips onSendFinished()
    return ok;
  #endif
  }

  // SF-aware airtime: the Dispatcher's send timeout and duty-cycle accounting must reflect the
  // SF this packet will ACTUALLY use (~2x airtime per SF step above the floor). Without this a
  // floor-based estimate set a timeout shorter than the real transmission and truncated it.
  uint32_t getEstAirtimeFor(int len_bytes) override {
  #if defined(MC_MOD_FLRC)
    // RadioLibWrapper::getEstAirtimeFor truncates getTimeOnAir()'s microseconds to milliseconds,
    // which returns 0 for ordinary small FLRC packets (a 16-byte packet is 611 us at 650 kbps).
    // Zero airtime zeroes the Dispatcher's TX timeout and the CSMA retransmit jitter. Ceiling-
    // divide and floor instead -- docs/flrc_lr2021.md fact F5.
    return mc_flrc::flrcAirtimeMs((uint32_t)_radio->getTimeOnAir(len_bytes),
                                  MC_FLRC_AIRTIME_FLOOR_MS);
  #else
    uint32_t t = RadioLibWrapper::getEstAirtimeFor(len_bytes);   // at the floor modulation
    uint8_t sf = _man_sf ? _man_sf : _pkt_sf;
    uint8_t floor_sf = ((CustomLR2021 *)_radio)->primarySF();
    if (sf > floor_sf) t <<= (sf - floor_sf);
    else if (sf && sf < floor_sf) t >>= (floor_sf - sf);
    return t;
  #endif
  }

#if defined(MC_MOD_FLRC)
  // FLRC reports no SNR (LR2021::getSNR() returns 0 for every non-LoRa modem), so the base
  // class's per-SF SNR-threshold table would rate every FLRC packet as near-perfect regardless
  // of link quality. Score on RSSI margin above the configured sensitivity floor instead. The
  // `snr` argument is ignored -- it is always 0 here.
  float packetScore(float snr, int packet_len) override {
    (void)snr;
    return mc_flrc::flrcPacketScore(getLastRSSI(), MC_FLRC_RSSI_FLOOR, packet_len);
  }
#endif

#ifdef LR2021_MULTISF
  // per-link ADR hooks (mesh::Radio): the Dispatcher stamps each outbound packet's
  // TX-SF right before startSendRaw, and reads the SF the last packet arrived on.
  uint8_t getLastRxSF() const override { return ((CustomLR2021 *)_radio)->lastRxSF(); }
  void setTxSF(uint8_t sf) override { _pkt_sf = sf; }
  // RX window (floor..top) this node currently demodulates — advertised to peers (polyglot)
  uint8_t getFloorRxSF() const override { return ((CustomLR2021 *)_radio)->primarySF(); }
  uint8_t getTopRxSF() const override { return ((CustomLR2021 *)_radio)->topRxSF(); }
  // whether `sf` is one of our armed detectors — gates TX-SF so we never transmit off-window
  bool canRxSF(uint8_t sf) const override { return ((CustomLR2021 *)_radio)->canRxSF(sf); }
#endif

  bool isReceivingPacket() override {
    return ((CustomLR2021 *)_radio)->isReceiving();
  }

  void onBeforeStartRecv() override {
    // re-arming (setRxPath) while still in continuous RX -> CMD_PERR (-706)
    // and a wedged receiver; drop to standby before every startReceive()
    _radio->standby();
  }

  float getCurrentRSSI() override {
    float rssi = -110;
    ((CustomLR2021 *)_radio)->getRssiInst(&rssi);
    return rssi;
  }

  void onSendFinished() override {
    RadioLibWrapper::onSendFinished();                 // finishTransmit() -> standby
  #if defined(MC_MOD_FLRC)
    // FLRC preamble is measured in BITS and must be a multiple of 4 (datasheet 18.4.2 encodes
    // 4*(n+1) bits); the LoRa branch's bare 16 happens to be legal but means something different.
    _radio->setPreambleLength(MC_FLRC_PREAMBLE_BITS);
  #else
    ((CustomLR2021 *)_radio)->restoreRxSF();           // restore floor SF + side detectors before RX resumes
    _pkt_sf = 0;                                       // per-packet SF is consumed by this send
    _radio->setPreambleLength(16);  // overcomes weird issues with small and big pkts
  #endif
  }

  float getLastRSSI() const override { return ((CustomLR2021 *)_radio)->getRSSI(); }
  float getLastSNR() const override { return ((CustomLR2021 *)_radio)->getSNR(); }

  void setRxBoostedGainMode(bool en) override {
    ((CustomLR2021 *)_radio)->setRxBoostedGainMode(en ? LR2021_RX_BOOST_LEVEL : 0);
  }
  bool getRxBoostedGainMode() const override {
    return ((CustomLR2021 *)_radio)->getRxBoostLevel() != 0;
  }
};
