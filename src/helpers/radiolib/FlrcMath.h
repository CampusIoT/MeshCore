#pragma once
#include <stdint.h>

/* Pure FLRC arithmetic, deliberately free of RadioLib and Arduino includes so it compiles in
 * the PlatformIO `native` test env (test/test_flrc/). Both functions exist because FLRC breaks
 * an assumption the LoRa path could take for granted -- see docs/flrc_lr2021.md:
 *
 *  flrcAirtimeMs   fact F5: MeshCore's airtime API is integer milliseconds, but FLRC packets are
 *                  0.5-12 ms. Truncating division returns 0 ms for ordinary small packets (ACKs,
 *                  path responses), which zeroes the Dispatcher's TX timeout (Dispatcher.cpp:335)
 *                  and Mesh::getRetransmitDelay's CSMA jitter (Mesh.cpp:18).
 *  flrcPacketScore fact F4: LR2021::getSNR() returns 0 for any non-LoRa modem and FLRC has no SNR
 *                  metric, so the LoRa SNR-threshold table scores every FLRC packet as near-perfect.
 */

namespace mc_flrc {

/* Ceiling-divide microseconds to milliseconds, then apply a floor. Ceiling (not truncation) so we
 * never claim a packet takes less time than it does; the floor keeps consumers that multiply the
 * value (rng(0,5)*airtime for CSMA jitter) from collapsing to a single slot. */
inline uint32_t flrcAirtimeMs(uint32_t us, uint32_t floor_ms) {
  uint32_t ms = (us + 999u) / 1000u;
  return ms < floor_ms ? floor_ms : ms;
}

/* RSSI-based stand-in for packetScore(). 0.0 at or below the configured sensitivity floor, rising
 * linearly to 1.0 at floor+20 dB, scaled by the same collision penalty the LoRa path applies.
 * floor_dbm comes from the spec's operating-point table for the configured bitrate and band. */
inline float flrcPacketScore(float rssi_dbm, float floor_dbm, int packet_len) {
  if (rssi_dbm <= floor_dbm) return 0.0f;

  float q = (rssi_dbm - floor_dbm) / 20.0f;
  if (q > 1.0f) q = 1.0f;

  float penalty = 1.0f - (float)packet_len / 256.0f;
  // Sole negativity guard. The early return above makes q > 0 strictly, so sign(score) follows
  // sign(penalty) -- a second `score < 0` check downstream would be unreachable AND would make this
  // clamp untestable through the public signature, so there deliberately isn't one.
  if (penalty < 0.0f) penalty = 0.0f;

  float score = q * penalty;
  return score > 1.0f ? 1.0f : score;
}

}  // namespace mc_flrc
