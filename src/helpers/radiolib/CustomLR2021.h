#pragma once

#include <RadioLib.h>
#include "MeshCore.h"

// Custom RadioLib driver for the Semtech LR2021 (LoRa Plus), as used on the
// Seeed Wio-LR2021 (LR2021 + nRF54L15). Two board/chip quirks are handled here
// (both discovered during hardware bring-up):


#ifndef LR2021_IRQ_DIO
  #define LR2021_IRQ_DIO 8        // Wio-LR2021 wires the LR2021's DIO8 to the host IRQ line
#endif

#ifndef LR2021_RX_BOOST_LEVEL
  #define LR2021_RX_BOOST_LEVEL 7 // matches Semtech usp_zephyr rx-boost-cfg = <7>
#endif

// Multi-SF receive (LR2021 side detectors)

#if defined(LR2021_MULTISF_STEP)
  #if (LR2021_MULTISF_STEP) != 1
    #error "LR2021 multi-SF supports only STEP=1: the radio requires max(SF)-min(SF) <= 4, so STEP=2 (e.g. {6,8,10,12}, span 6) is impossible."
  #endif
  #ifndef LR2021_MULTISF
    #define LR2021_MULTISF 1
  #endif
#endif
#if defined(LR2021_MULTISF) && !defined(LR2021_MULTISF_SIDES)
  #define LR2021_MULTISF_SIDES 3   // full RX window above the floor
#endif
// TX-SF policy (OPT-IN, default off): send adverts at floor+offset.
#if defined(LR2021_MULTISF) && !defined(LR2021_ADVERT_SF_OFFSET)
  #define LR2021_ADVERT_SF_OFFSET 0
#endif
// Tuning knobs: SIDE_BASE places the first side detector at floor+BASE; DETPEAK_ADJ shifts every detection
// threshold from the Table 6-19 values (raise = fewer false grabs, less sensitive).
#if defined(LR2021_MULTISF) && !defined(LR2021_MULTISF_SIDE_BASE)
  #define LR2021_MULTISF_SIDE_BASE 1
#endif
#if defined(LR2021_MULTISF) && !defined(LR2021_MULTISF_DETPEAK_ADJ)
  #define LR2021_MULTISF_DETPEAK_ADJ 0
#endif
// per-packet multi-SF RX log (heavy: extra status read + print on every packet). Zephyr routes it
// to printk (RTT); other platforms to MESH_DEBUG_PRINTLN. OFF unless -DLR2021_MULTISF_DEBUG.
#if defined(LR2021_MULTISF_DEBUG)
  #if defined(__ZEPHYR__)
    #include <zephyr/sys/printk.h>
    #define LR2021_MSF_LOG(...) printk(__VA_ARGS__)
  #else
    #define LR2021_MSF_LOG(...) MESH_DEBUG_PRINTLN(__VA_ARGS__)
  #endif
#else
  #define LR2021_MSF_LOG(...)
#endif
// FLRC diagnostic trace (-DMC_FLRC_DIAG=ON; CMake accepts it only with MC_MOD_FLRC). One printk per radio
// event, prefixed "[uptime_ms] diag" like the BLE frame dump so zephyr-port/07_companion/tools/
// flrc_ack_triage.py can merge both nodes' RTT logs. Without the flag every hook compiles to nothing.
#if defined(MC_FLRC_DIAG) && defined(__ZEPHYR__)
  #include <zephyr/kernel.h>
  #include <zephyr/sys/printk.h>
  #define FLRC_DIAG(fmt, ...) printk("[%8lld] diag " fmt "\n", (long long)k_uptime_get(), ##__VA_ARGS__)
  #define FLRC_DIAG_CSMA(irq, rssi) do { diag_irq = (irq); diag_rssi = (rssi); } while (0)
#else
  #define FLRC_DIAG(...)
  #define FLRC_DIAG_CSMA(irq, rssi)
#endif

class CustomLR2021 : public LR2021 {
  uint8_t _rx_boost_level = 0;
  uint8_t _saved_sf = 0;      // primary SF stashed while a per-TX SF switch is active
  bool    _sf_switched = false;
#ifdef LR2021_MULTISF
  uint8_t _det_sf[4] = { 0 }; // SF per detector index (0=main/floor, 1..3=side detectors)
  uint8_t _last_rx_sf = 0;    // SF the last good packet was demodulated on (per-link ADR)
#endif
#if defined(MC_MOD_FLRC)
  // One GetFlrcPacketStatus read feeding both RSSI accessors. On failure both outputs are left at the
  // caller's initialised sentinel, so a failed status read can never be mistaken for a real 0 dBm.
  void readFlrcRssi(float* avg, float* sync) {
    float a = 0.0f, s = 0.0f;
    if (getFlrcPacketStatus(nullptr, &a, &s, nullptr) == RADIOLIB_ERR_NONE) { *avg = a; *sync = s; }
  }
#endif

public:
  CustomLR2021(Module *mod) : LR2021(mod) { }

#if defined(MC_FLRC_DIAG)
  // Inputs of the last busy verdict from isReceiving(), read by CustomLR2021Wrapper's CSMA trace.
  // A diag_rssi of 0 dBm most likely means GetRssiInst failed: RadioLib still decodes its zeroed
  // buffer (LR2021_cmds_radio.cpp:19-27), and isReceiving() counts a failed read as busy.
  uint32_t diag_irq = 0;
  float    diag_rssi = 0.0f;
  // IRQ status getPacketLength() saw for the packet being serviced; a LEN_ERROR in it on an accepted
  // packet marks one the pre-2026-10-13 code would have dropped.
  uint32_t diag_rx_irq = 0;

  // Every TX-power request (bring-up, MyMesh::begin's saved pref, app changes) with RadioLib's result:
  // a nonzero rc means it was rejected and the previous power stays in force.
  using LR2021::setOutputPower;
  int16_t setOutputPower(int8_t power) override {
    int16_t rc = LR2021::setOutputPower(power);
    FLRC_DIAG("cfg txpower=%d dBm rc=%d", (int)power, (int)rc);
    return rc;
  }
#endif

  // route the host IRQ to the DIO the board actually wires (std_init does this
  // too; callers that do their own begin() sequence use this directly)
  void setIrqDio(uint8_t n) { irqDioNum = n; }

#if defined(ARDUINO)   // Arduino-core bring-up; Zephyr (compat shim, no SPIClass) drives begin() itself
  bool std_init(SPIClass* spi = NULL) {
    // route the host IRQ to the DIO the board actually wires (default DIO8)
    irqDioNum = LR2021_IRQ_DIO;

  #ifdef LORA_CR
    uint8_t cr = LORA_CR;
  #else
    uint8_t cr = 5;
  #endif

  #if defined(P_LORA_SCLK)
    #if defined(ESP32_PLATFORM)
      if (spi) spi->begin(P_LORA_SCLK, P_LORA_MISO, P_LORA_MOSI);
    #elif defined(NRF52_PLATFORM)
      if (spi) { spi->setPins(P_LORA_MISO, P_LORA_SCLK, P_LORA_MOSI); spi->begin(); }
    #else
      if (spi) spi->begin();   // bare-metal nRF54L15 core: SPI pins are fixed (D8/D9/D10)
    #endif
  #else
    if (spi) spi->begin();
  #endif

    // tcxoVoltage = 0 -> skip SetTcxoMode (RadioLib mis-scales its start_time; see note above).
    int status = begin(LORA_FREQ, LORA_BW, LORA_SF, cr,
                       RADIOLIB_LR2021_LORA_SYNC_WORD_PRIVATE, LORA_TX_POWER, 16, 0.0f);
    if (status != RADIOLIB_ERR_NONE) {
      Serial.print("ERROR: LR2021 init failed: ");
      Serial.println(status);
      return false;
    }

    setCRC(2);
    explicitHeader();

  #ifdef RX_BOOSTED_GAIN
    if (RX_BOOSTED_GAIN) setRxBoostedGainMode(LR2021_RX_BOOST_LEVEL);
  #endif

    // arm multi-SF side detectors for the primary SF (no-op unless -DLR2021_MULTISF)
    int16_t ms = applyMultiSF();
    if (ms != RADIOLIB_ERR_NONE) {
      Serial.print("WARN: LR2021 multi-SF config failed: ");
      Serial.println(ms);  // degrade to single-SF; init still succeeds
    }

    return true;  // success
  }
#endif  // ARDUINO

  size_t getPacketLength(bool update) override {
    size_t len = LR2021::getPacketLength(update);
    uint32_t irq = getIrqFlags();
  #if defined(MC_MOD_FLRC)
    // FLRC has no LoRa header, so LORA_HDR_CRC_ERROR never fires. The host only gets here on RX_DONE,
    // and the one error that belongs to the packet being serviced is a CRC failure. LEN_ERROR must NOT
    // drop it: in FLRC a length error "outputs a LenError IRQ, but remains in Rx mode" (DS Rev 2.1
    // p.210; contrast FSK, where it comes "together with an RxDone IRQ", p.171), so it never wakes the
    // host -- it stays latched in the IRQ status until the next re-arm, and any LEN_ERROR seen here was
    // left by an earlier noise sync. Dropping on it discarded valid packets: in the 2026-10-13 bench
    // capture, 6 of 12 message attempts arrived with a good CRC at -30..-54 dBm, the exact length the
    // peer sent, and a stale LEN_ERROR (irq 0x00840070), and were thrown away; the bit was latched
    // without RX_DONE in ~45% of 2-s IRQ samples. SYNC_FAIL is FSK-only (Table 5-17) and never appeared.
    //
    // The drop below therefore fires on CRC_ERROR only. readData() would reject a CRC failure too, but
    // returning 0 here keeps the FIFO drain in one place (see clearRxFifo). (The LoRa branch below needs
    // no len assignment because it only fires when len is already 0.)
  #if defined(MC_FLRC_DIAG)
    diag_rx_irq = irq;   // logged with the accepted packet by CustomLR2021Wrapper::recvRaw
  #endif
    if (irq & RADIOLIB_LR2021_IRQ_CRC_ERROR) {
      MESH_DEBUG_PRINTLN("LR2021/FLRC: crc err (irq=0x%x len=%u), dropping packet",
                         (unsigned)irq, (unsigned)len);
      FLRC_DIAG("drop len=%u irq=%08lx rssi=%d", (unsigned)len, (unsigned long)irq, (int)getRSSI());
      standby();       // known-good state; recvRaw restarts RX
      clearRxFifo();   // MUST pair with len = 0 below. Returning 0 makes recvRaw skip readData(),
                       // and readData() is the ONLY caller of clearRxFifo() -- standby() does not
                       // touch the FIFO. Without this the dropped bytes stay queued and prepend the
                       // next good packet, which then fails tryParsePacket at a byte offset.
                       // Confirmed on hardware: a valid advert arrived 17 bytes into the buffer.
      len = 0;         // suppress the read: this packet must never reach the mesh
    }
  #else
    if (len == 0 && (irq & RADIOLIB_LR2021_IRQ_LORA_HDR_CRC_ERROR)) {
      // corrupted header: return to a known-good state; recvRaw restarts RX
      MESH_DEBUG_PRINTLN("LR2021: got header CRC err, calling standby()");
      standby();
    }
  #endif
  #if defined(LR2021_MULTISF) && defined(RADIOLIB_GODMODE) && RADIOLIB_GODMODE
    // multi-SF / per-link ADR: record which detector (-> which SF) demodulated this packet
    if (irq & (RADIOLIB_LR2021_IRQ_RX_DONE | RADIOLIB_LR2021_IRQ_CRC_ERROR |
               RADIOLIB_LR2021_IRQ_LORA_HDR_CRC_ERROR)) {
      uint8_t det = readDetectorIndex();   // 1=Main, 2=Side1, 4=Side2, 8=Side3
      uint8_t idx = det == 2 ? 1 : det == 4 ? 2 : det == 8 ? 3 : 0;
      bool crcFail = irq & RADIOLIB_LR2021_IRQ_CRC_ERROR;
      bool hdrErr  = irq & RADIOLIB_LR2021_IRQ_LORA_HDR_CRC_ERROR;
      if (len > 0 && !crcFail && !hdrErr)
        _last_rx_sf = _det_sf[idx];        // SF of the last GOOD reception (reply-SF for ADR)
      LR2021_MSF_LOG("rx-pkt: det=%u sf=%u len=%u rssi=%d crc=%s\n", det, _det_sf[idx],
                     (unsigned)len, (int)getRSSI(), crcFail ? "FAIL" : (hdrErr ? "HDR" : "ok"));
    }
  #endif
    return len;
  }

  int16_t startReceive() override {
  #if defined(MC_MOD_FLRC)
    // Re-assert max payload length before every RX. A TX leaves the chip's packet-length param at
    // the last TX size (RadioLib stageMode, LR2021.cpp:1021) and the RX path only restores it for
    // LoRa implicit mode -- so under FLRC a stale short value makes every longer incoming packet
    // raise LEN_ERROR instead of RX_DONE. Same purpose as the LoRa branch below (fact V8), but the
    // failure is harder: FLRC's length lives in the packet header, not an explicit LoRa header.
    //
    // sync_tx=1 and sync_match=0x01 per LR20xx datasheet Rev 2.1 SS18.4.2: 1 selects "use Syncword 1"
    // and 0x01 is MATCH_1 (search only the first sync word).
    setFlrcPacketParams(this->preambleLengthGFSK, this->syncWordLength, 1, 0x01,
                        /*fixedLength=*/false, this->crcLenGFSK,
                        RADIOLIB_LR2021_MAX_PACKET_LENGTH);
  #elif defined(RADIOLIB_GODMODE) && RADIOLIB_GODMODE
    // re-assert max payload length before every RX: a TX leaves the chip's
    // packet-length param at the last TX size, which would clip longer
    // incoming packets. Needs GODMODE (setLoRaPacketParams is private).
    setLoRaPacketParams(this->preambleLengthLoRa, this->headerType,
                        RADIOLIB_LR2021_MAX_PACKET_LENGTH, this->crcTypeLoRa,
                        this->invertIQEnabled);
  #endif
  #if defined(LR2021_MULTISF) && !defined(MC_MOD_FLRC)
    applyMultiSF();   // re-arm side detectors each RX arm (begin/setSpreadingFactor wipe them)
  #endif
    return LR2021::startReceive();
  }

  bool isReceiving() {
    uint32_t irq = getIrqFlags();
    bool detected = (irq & RADIOLIB_LR2021_IRQ_PREAMBLE_DETECTED)
                 || (irq & RADIOLIB_LR2021_IRQ_LORA_HEADER_VALID);
  #if defined(MC_MOD_FLRC)
    // FLRC measured ~96% false syncs at rssiAvg -110 dBm (spec A9). Those kept these IRQ bits set
    // almost permanently, so Dispatcher::checkSend deferred every TX until getCADFailMaxDuration()
    // (4 s) forced it -- two hops of that produced the measured 8440/8544 ms ACK round trips against
    // a correct 532/780 ms estimate. A detection is only real if there is actually a signal present,
    // so require the instantaneous RSSI to clear the configured sensitivity floor by a margin.
    // Real packets in the bench session sat at -37..-47 dBm, ~50 dB above this gate.
    if (detected) {
      float inst = -128.0f;
      if (getRssiInst(&inst) == RADIOLIB_ERR_NONE &&
          inst < (float)(MC_FLRC_RSSI_FLOOR) + (float)(MC_FLRC_CS_MARGIN_DB)) {
        return false;   // preamble/sync bit set at the noise floor: not a packet, channel is free
      }
      FLRC_DIAG_CSMA(irq, inst);   // reached only on a busy verdict
    }
  #endif
    return detected;
  }

  int16_t setRxBoostedGainMode(uint8_t level) {
    _rx_boost_level = level;
    return LR2021::setRxBoostedGainMode(level);
  }

  uint8_t getRxBoostLevel() const { return _rx_boost_level; }

#if defined(MC_MOD_FLRC)
  // LR2021::getRSSI() dispatches on modem type and falls into an `else { return 0; }` for FLRC
  // (LR2021.cpp getRSSI(bool,bool)) -- every packet would report 0 dBm and poison contact metrics and
  // path scoring. GetFlrcPacketStatus carries the real values (DS 18.4.4), so both accessors below read
  // it through one helper: a single SPI round-trip serves either, or both for the same packet.
  //
  // rssi_avg is the mean over the whole packet, the closest analogue to LoRa's packet RSSI, so that is
  // what getRSSI() reports. rssi_sync is latched at sync-word detection and is exposed separately for
  // diagnostics, because "synced then lost the packet" and "never synced" are different failures --
  // the latter is the signature of a crystal outside FLRC's frequency tolerance.
  static constexpr float FLRC_RSSI_UNKNOWN = -128.0f;  // implausible floor, never a plausible 0 dBm

  float getRSSI() override {
    float avg = FLRC_RSSI_UNKNOWN, sync = FLRC_RSSI_UNKNOWN;
    readFlrcRssi(&avg, &sync);
    return avg;
  }

  // rssi_sync of the last packet, for the diagnostics path only.
  float getSyncRSSI() {
    float avg = FLRC_RSSI_UNKNOWN, sync = FLRC_RSSI_UNKNOWN;
    readFlrcRssi(&avg, &sync);
    return sync;
  }
#endif

  uint8_t primarySF() const { return spreadingFactor; }
  float currentBandwidthKhz() const { return bandwidthKhz; }   // for LDRO-vs-BW checks outside the class

#ifdef LR2021_MULTISF
  // SF of the last good reception (0 = none yet) — feeds mesh::Radio::getLastRxSF() / ADR
  uint8_t lastRxSF() const { return _last_rx_sf; }

  // Highest SF this receiver can currently demodulate (floor + armed side detectors).
  // With the floor SF, this is the RX window advertised to peers (polyglot discovery).
  uint8_t topRxSF() const {
    uint8_t top = spreadingFactor;
    for (uint8_t i = 1; i < 4; i++) if (_det_sf[i] > top) top = _det_sf[i];
    return top;
  }

  // True iff `sf` is one of our currently-armed detectors (Main or a side). This is the
  // exact set the chip can demodulate, so it is checked against a candidate TX SF: a node
  // must never transmit at an SF it cannot itself receive.
  bool canRxSF(uint8_t sf) const {
    for (uint8_t i = 0; i < 4; i++) if (_det_sf[i] && _det_sf[i] == sf) return true;
    return false;
  }
#endif

#if defined(RADIOLIB_GODMODE) && RADIOLIB_GODMODE
  // Raw detector field of the last RX: 1=Main, 2=Side1, 4=Side2, 8=Side3 (0=none).
  // GetLoraPacketStatus byte 7 (datasheet Table 9-13) = ps[5] after RadioLib strips
  // the 2 leading stat bytes. Used by multi-SF RX tracking and the A/B test harness.
  uint8_t readDetectorIndex() {
    uint8_t ps[6] = { 0 };
    SPIcommand(RADIOLIB_LR2021_CMD_GET_LORA_PACKET_STATUS, false, ps, sizeof(ps));
    return (ps[5] >> 2) & 0x0F;
  }
#endif

  // (Re)configure the side detectors for the CURRENT primary SF/BW. Call after
  // begin() and after any runtime SF/BW change (see radio_set_params). No-op
  // unless -DLR2021_MULTISF is set; returns the driver status of the config.
  int16_t applyMultiSF() {
  #ifdef LR2021_MULTISF
    const uint8_t floorSf = spreadingFactor;   // primary detector is the floor
    const float   bw      = bandwidthKhz;

    // hardware caps on the number of side detectors
    uint8_t want = LR2021_MULTISF_SIDES;
    const uint8_t maxSides = (floorSf >= 10 || bw > 500.0f) ? 2 : 3;
    if (want > maxSides) want = maxSides;

    LR2021LoRaSideDetector_t sides[3];
    uint8_t n = 0;
    // side SFs start at floor+SIDE_BASE, within a span of 4 and <= SF12
    for (uint8_t sf = floorSf + LR2021_MULTISF_SIDE_BASE; sf <= 12 && (sf - floorSf) <= 4 && n < want; sf++) {
      sides[n].sf       = sf;
      // LDRO must MATCH the transmitter's auto-LDRO for this SF/BW (RadioLib: symbol time
      // >= 16 ms), else the detector syncs but every decode fails CRC.
      sides[n].ldro     = ((float)(1UL << sf) / bw) >= 16.0f;
      sides[n].invertIQ = false;
      sides[n].syncWord = RADIOLIB_LR2021_LORA_SYNC_WORD_PRIVATE;
      n++;
    }

    // map detector index -> SF (0=main/floor, 1..3=side detectors) for lastRxSF()
    _det_sf[0] = floorSf;
    for (uint8_t i = 0; i < 3; i++) _det_sf[i + 1] = (i < n) ? sides[i].sf : 0;

    if (n == 0) {
      // floor SF too high for any side (e.g. SF12): nothing to detect above it
    #if defined(RADIOLIB_GODMODE) && RADIOLIB_GODMODE
      return setLoRaSideDetConfig(nullptr, 0);  // clear any stale detectors
    #else
      return RADIOLIB_ERR_NONE;  // no public disable without GODMODE; avoid SF12 floor here
    #endif
    }

    int16_t st = setSideDetector(sides, n);
    // Detection thresholds: the chip's post-reset defaults are correct and sufficient .
  #if defined(RADIOLIB_GODMODE) && RADIOLIB_GODMODE && (LR2021_MULTISF_DETPEAK_ADJ != 0)
    if (st == RADIOLIB_ERR_NONE) {
      static const uint8_t detPeakBySf[8] = { 51, 51, 52, 54, 56, 60, 60, 65 };
      uint8_t pnrDelta[3], detPeak[3];
      for (uint8_t i = 0; i < n; i++) {
        pnrDelta[i] = RADIOLIB_LR2021_LORA_CAD_PNR_DELTA_STANDARD;
        int dp = (int)detPeakBySf[sides[i].sf - 5] + (LR2021_MULTISF_DETPEAK_ADJ);
        detPeak[i]  = dp < 0 ? 0 : (dp > 127 ? 127 : dp);
      }
      st = setLoRaSideDetCad(pnrDelta, detPeak, n);
    }
  #endif
    return st;
  #else
    return RADIOLIB_ERR_NONE;
  #endif
  }

  // Switch to `sf` for an upcoming transmit (no-op if sf==0 or already there).
  // Returns true if a switch happened, so the caller knows to restore afterwards.
  bool switchTxSF(uint8_t sf) {
    if (sf == 0 || sf == spreadingFactor) return false;
    standby();                        // change SF from standby, not continuous RX (avoids CMD_PERR)
    // Only capture the floor on the FIRST switch. A second switch while still switched (send
    // failure that skipped onSendFinished, or two queued packets at different SFs.
    if (!_sf_switched) _saved_sf = spreadingFactor;
    if (setSpreadingFactor(sf) == RADIOLIB_ERR_NONE) { _sf_switched = true; return true; }
    return false;                     // SF unchanged on failure; nothing to restore
  }

  // Restore the RX floor SF and re-arm side detectors (no-op unless a TX switch is active).
  void restoreRxSF() {
    if (!_sf_switched) return;
    standby();
    setSpreadingFactor(_saved_sf);
    applyMultiSF();                   // side detectors are validated against the restored floor
    _sf_switched = false;
  }
};
