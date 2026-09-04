# FLRC on the LR2021 — design & staged pipeline

Status (2026-09-03): **code landed, hardware-unverified.** The build-time FLRC mode
(`-DMC_MOD_FLRC=ON`) compiles for both bands and is covered by CI. Every stage gate S0–S5 below
is still OPEN: no FLRC packet has been transmitted or received on real hardware. Facts F1–F13
remain "the datasheet/code says so", not measured.

The `variants/xiao_nrf54l15/README.md` TODO for FLRC is deliberately NOT ticked by this task: that
file has uncommitted user changes and is off-limits (see Global Constraints).

Sources, in order of authority:

1. **`62785538.LR20xxDatasheet_V2_1.pdf`** (repo root) — LR2021/22/12 Final Datasheet Rev 2.1,
   §3 electrical spec (Tables 3-12/3-13) and **§18 FLRC Modem** (pp. 203-212). Facts sourced here
   are marked `[DS]`.
2. **`2025-LPWAN-Rennes - Rex FLRC-1.pdf`** (repo root) — Albarel/Donsez/Jean, FLRC field
   campaign on SX1280 @2.4 GHz (27-day NLOS, 4.6 M messages; 3-day LOS). Marked `[REX]`.
3. Code inspection of RadioLib 7.7.1 and this repo. Marked `[CODE]`.

Facts are registered as `F*`; unresolved items as `A*` with a named gate, per the ground rules
inherited from [`multisf_lr2021.md`](multisf_lr2021.md). **No FLRC code has run on this hardware**
— `[DS]`/`[CODE]` facts are "the datasheet/code says so", not the V1–V12 class of evidence.

Design decisions taken in the 2026-09-03 brainstorm:

1. **Build-time PHY preset** (`MC_MOD_FLRC`), not runtime-switchable — no `getPacketType()` SPI
   round-trip added to any hot path.
2. **Both bands** — sub-GHz and ISM2400 presets, composing with the existing `MC_BAND_2G4` switch.
3. **`SET_RADIO_PARAMS` applies frequency only** — bw/sf/cr dropped with a log line.
4. **Zephyr companion first**; the bare-metal Arduino variant stays LoRa-only.
5. **Guarded in place** — `#if MC_MOD_FLRC` inside the existing `CustomLR2021{,Wrapper}.h`.

## Why FLRC is not "another SF"

FLRC is GMSK plus convolutional coding and interleaving — **8 dB better link budget than FSK at
the same bit rate** `[DS §18.1]`. On the LR2021 it is a mutually exclusive `PacketType`: the chip
is in LoRa **or** FLRC, never both. No spreading factor, no independent bandwidth (bandwidth
follows from bitrate), no LoRa header, **no SNR metric**.

Consequence: `LR2021_MULTISF` and `MC_MOD_FLRC` are mutually exclusive — side detectors are a
LoRa-modem feature. The CMake option must hard-error if both are set, which also means
`MESH_MULTISF` is off in an FLRC build and all of L3–L5 compiles out unchanged.

FLRC on sub-GHz is **LR2021-only**: the SX128x supported it at 2.4 GHz only `[REX p4]`.

## The operating-point table `[DS Tables 3-12, 3-13, 18-1, 18-3]`

Sensitivity at 1 % PER, CR 3/4, `rx_boost=7` — which is already this repo's
`LR2021_RX_BOOST_LEVEL`. Sub-GHz measured at 915 MHz; 2.4 GHz at 31-byte packets.

| kbps | BW (kHz) | Sens subGHz | Sens 2G4 | Freq tol | Min preamble |
|---|---|---|---|---|---|
| 260  | 307  | −111 dBm   | −108.5 dBm | ±25 kHz  | 16 bits |
| 325  | 357  | −110       | −108       | ±30 kHz  | 16 bits |
| 520  | 571  | −108.5     | −105       | ±50 kHz  | 16 bits |
| 650  | 740  | −107       | −104       | ±70 kHz  | 16 bits |
| 1040 | 1333 | −105       | −102.5     | ±100 kHz | 16 bits |
| 1300 | 1333 | −104.5     | −101.5     | ±100 kHz | 16 bits |
| 2080 | 2222 | −101.5     | −100       | ±150 kHz | **20 bits** |
| 2600 | 2666 | −100.5     | −99        | ±150 kHz | **24 bits** |

Co-channel rejection is **−2 dB** at 650 kbps CR 3/4 `[DS]` — FLRC tolerates a co-channel
interferer only 2 dB below the wanted signal, so CSMA quality matters.

## Verified-facts register

| # | Fact | Evidence |
|---|------|----------|
| F1 | FLRC TX overwrites the chip's `payloadLen` with the TX size, and the RX path never restores it (it restores params only for LoRa *implicit* mode) | `[CODE]` `LR2021::stageMode`, LR2021.cpp:1021 (TX) vs :985 (RX) |
| F2 | FLRC's variable-length header carries the length, but the programmed `payloadLen` still bounds acceptance — a stale short value raises `LEN_ERROR`. FLRC analogue of fact **V8** | `[CODE]` F1 + `[DS §18.4.2]` |
| F3 | `LR2021::getRSSI()` returns literal **0** under FLRC — modem dispatch has LoRa/GFSK/OOK branches and an `else { return 0; }` | `[CODE]` LR2021.cpp `getRSSI(bool,bool)` |
| F4 | `LR2021::getSNR()` returns **0** for any non-LoRa modem; FLRC has no SNR metric | `[CODE]` LR2021.cpp `getSNR()` |
| F5 | `getEstAirtimeFor()` truncates µs→ms, so **ordinary small FLRC packets estimate to 0 ms** | `[CODE]` arithmetic below |
| F6 | `isReceiving()` needs no change: `SYNCWORD_VALID` and `LORA_HEADER_VALID` are the **same bit** (bit 6) | `[CODE]` LR2021_commands.h:155-156 |
| F7 | **Max FLRC payload is 511 bytes**; variable-length mode has a **6-byte minimum**. MeshCore's 184 B `MAX_PACKET_PAYLOAD` fits comfortably (RadioLib caps at 255 anyway) | `[DS §18.2.1/18.2.2]` |
| F8 | FLRC sync word is 0/16/**32** bits, and the modem can search **up to 3 sync words simultaneously** | `[DS §18.2.1, §18.4.5]` |
| F9 | CRC may be 0, 2, 3 or 4 bytes — matches RadioLib's `setCRC` rejecting `len==1` and `len>4` | `[DS §18.2.1]` + `[CODE]` |
| F10 | `agc_pbl_len` is encoded in 4-bit steps (0x00=4 bits … 0x07=32 bits), exactly RadioLib's `(bits/4)-1`. Hence the %4 rule | `[DS §18.4.2]` + `[CODE]` |
| F11 | Bitrates 2080/2600 require a **longer minimum preamble** (20/24 bits) than RadioLib's `beginFLRC` default of 16 | `[DS Table 3-12/3-13]` |
| F12 | `rssi_avg` and `rssi_sync` are returned as `-value/2` dBm | `[DS §18.4.4]` |
| F13 | Sub-GHz FLRC is supported on the LR2021 (the SX128x was 2.4 GHz only) | `[DS Table 3-12]`, `[REX p4-5]` |

### F5 in numbers

FLRC ToA at CR 1/2, `setCRC(2)`, 32-bit sync word, 16-bit preamble, variable length — and what
[`RadioLibWrappers.cpp:151`](../src/helpers/radiolib/RadioLibWrappers.cpp#L151) (`/1000`) returns:

| payload | @260 kbps | @650 kbps | ms returned @650 |
|---|---|---|---|
| 184 B | 11865 µs | 4746 µs | 4 |
| 64 B  | 4481 µs  | 1792 µs | 1 |
| 16 B  | 1527 µs  | 611 µs  | **0** |

Computed by replicating RadioLib's FLRC branch of `LR2021::getTimeOnAir` (LR2021.cpp:895-923);
re-derive if preamble, sync-word length or CRC config change, since all three feed the
uncoded-bits term.

Three consumers degenerate on a zero: [`Dispatcher.cpp:335`](../src/Dispatcher.cpp#L335) sets
`outbound_expiry` to `airtime*3/2` → a 0 ms TX timeout that expires instantly;
[`Mesh.cpp:18`](../src/Mesh.cpp#L18) `getRetransmitDelay` collapses to zero jitter → synchronised
retransmit collisions; [`Dispatcher.cpp:284`](../src/Dispatcher.cpp#L284) disables duty-cycle
throttling. **ACKs and path-responses are the packets that hit this** — the common path, not an
edge case.

## RadioLib discrepancies found while reading the datasheet

Neither is a functional bug for us, but both would mislead the next reader:

- **The bandwidth comments in `LR2021_commands.h` are wrong for the four low bitrates.** RadioLib
  says 260/325 → 444 kHz, 520 → 769 kHz, 650 → 888 kHz; the datasheet says **307, 357, 571,
  740 kHz** `[DS Table 18-1]`. Only the comments are wrong — the enum values programmed to the
  chip are correct. This materially changes A3: the narrowest FLRC channel is **307 kHz, not
  444 kHz**.
- **`getTimeOnAir` double-counts the 6-bit FEC tail** for CR 1/2 and 3/4: once in
  `if(codingRateFlrc <= CR_3_4) n_coded_bits += 6`, then again inside the `switch`. `[DS §18.3]`
  specifies `n_tail` once. The error is 6–12 bits (≈10–18 µs @650 kbps) in the **safe**
  direction (overestimate), so we inherit it rather than patch it.

## Open assumptions — NOT facts, each needs a gate

| # | Assumption | Why unresolved | Gate |
|---|---|---|---|
| A3 | 307 kHz occupied bandwidth is permissible in the target EU 863–870 sub-band | Regulatory. 307 kHz is the narrowest FLRC option and still exceeds a 250 kHz channel | **Owner's call before S4.** Not a question this document answers |
| A5 | `MC_FLRC_AIRTIME_FLOOR_MS = 2` | Derived from consumer need, not the radio: `getRetransmitDelay` does `rng(0,5) * airtime`, so 2 ms yields 0–10 ms of jitter across 5 distinguishable CSMA slots for 0.5–5 ms packets. Plausible, unmeasured | **S3** collision-rate soak |
| A6 | Sub-GHz FLRC centre = 869.618 MHz | Matches the tree's existing LoRa default ([`target.h:51`](../zephyr-port/07_companion/src/target.h#L51)); `RegionMap.cpp` has no 86x entries. Depends on A3 | **S4** |
| A7 | The board meets FLRC's frequency tolerance without a TCXO | **See the risk below — this is now the top RF risk** | **S0** frequency-offset check |
| A8 | No MeshCore packet is ever shorter than FLRC's 6-byte variable-mode minimum | `Packet::getRawLength() = 2 + pathByteLen + payload_len (+4)`, so a 0-hop 4-byte ACK is **exactly 6** — at the boundary, not over it | **S1** minimum-size probe |

## Top RF risk: frequency tolerance vs. no TCXO

`[DS Table 18-3]` gives a **total-link** frequency-error budget; halve it for a per-radio figure
(both ends drift). Against this repo's presets:

| Preset | Tolerance | Total-link ppm | **Per-radio ppm** |
|---|---|---|---|
| 869.618 MHz @ 260 kbps | ±25 kHz | ±28.7 | **±14.4** |
| 2425 MHz @ 650 kbps | ±70 kHz | ±28.9 | **±14.4** |
| 2425 MHz @ 260 kbps | ±25 kHz | ±10.3 | **±5.2** |
| 2425 MHz @ 2600 kbps | ±150 kHz | ±61.9 | ±30.9 |

Both proposed presets land on the same ±14.4 ppm/radio budget — workable, but **this repo does
not configure a TCXO**: both bring-up paths pass `tcxoVoltage = 0.0f`
([`CustomLR2021.h:96`](../src/helpers/radiolib/CustomLR2021.h#L96),
[`target.cpp:51`](../zephyr-port/07_companion/src/target.cpp#L51)), and neither `app.overlay` nor
the DTS mentions one. A plain XO over temperature is typically ±10–30 ppm, so ±14.4 ppm is **not
comfortably met**, and the 2.4 GHz low-bitrate corner (±5.2 ppm) is out of reach without one.
`[REX p12]` used SX1280 modules **with TCXO** for exactly this reason, and `[REX p5]` calls out
the tolerance explicitly.

This does not block bring-up; it predicts a specific failure signature — preamble detected,
sync word never matches, `pkt_rx` flat — that S0 must be able to distinguish from a config error.

## Configuration surface

| Define | Default | Notes |
|---|---|---|
| `MC_MOD_FLRC` | off | hard CMake error if `LR2021_MULTISF` is also set |
| `MC_FLRC_BR` | 260 (sub-GHz) / 650 (2G4) | both = ±14.4 ppm/radio; 650@2G4 buys 4.5 dB less sensitivity than 260 but 2.8× the frequency-error headroom |
| `MC_FLRC_CR` | `FLRC_CR_1_2` | most robust; CR=1 is "not recommended" `[DS §18.1.2]` |
| `MC_FLRC_PREAMBLE_BITS` | 16 | must be ≥20 at 2080 kbps and ≥24 at 2600 kbps (**F11**), and %4 (**F10**) |
| `MC_FLRC_SYNCWORD` | `0x4D435246` ("MCRF") | 32-bit; replaces RadioLib's Semtech default |
| `MC_FLRC_AIRTIME_FLOOR_MS` | 2 | A5 |
| `MC_FLRC_RSSI_FLOOR` | −107 (subGHz@260 → −111) / −104 (2G4@650) | from the operating-point table; **must track `MC_FLRC_BR`** |

TX power reuses the existing `clamp_tx_for_band()` unchanged (+22 dBm LF / +12 dBm HF).

## Planned changes

### L1 — `CustomLR2021.h` (4 touch points, all `#if MC_MOD_FLRC`)

- **`startReceive()`** — replace `setLoRaPacketParams(...)` with
  `setFlrcPacketParams(preambleLengthGFSK, syncWordLength, 1, 0x01, false, crcLenGFSK, 255)`.
  Same purpose as the existing V8 re-assert; **F1/F2**.
- **`getPacketLength(bool)`** — LoRa header-CRC recovery becomes
  `LEN_ERROR | CRC_ERROR | SYNC_FAIL` → `standby()`.
- **`getRSSI()`** — new override returning `rssiAvg` from `getFlrcPacketStatus()` (**F3**). It is
  virtual in `PhysicalLayer`, so the override dispatches everywhere.
- **multi-SF members** — already behind `LR2021_MULTISF`, inert by construction.

### L2 — `CustomLR2021Wrapper.h`

- **`getEstAirtimeFor()`** — ceiling-divide with a floor (fixes **F5**):
  `max(MC_FLRC_AIRTIME_FLOOR_MS, (getTimeOnAir(len) + 999) / 1000)`.
- **`packetScore()`** — RSSI-based, since **F4** makes the LoRa SNR table score every FLRC packet
  as near-perfect: `q = (rssi - MC_FLRC_RSSI_FLOOR) / 20`, clamped, times the existing collision
  penalty `(1 - len/256)`.
- **`setParams()`** — frequency only; log that bw/sf/cr were dropped.
- **`onSendFinished()`** — `MC_FLRC_PREAMBLE_BITS` instead of the bare `16`.

### L1b — `target.cpp` bring-up

`radio_bringup()` gains an FLRC branch calling `beginFLRC(cfg)` in place of `begin(...)`, keeping
the 8-attempt retry loop, RX-boost (**the sensitivity table assumes `rx_boost=7`**), and the
`startReceive()` probe. Drops `explicitHeader()`. Applies `MC_FLRC_SYNCWORD`.
`radio_log_rx_stats()` switches to `getFlrcRxStats(&rx, &crcErr, &lenErr)`. `radio_set_tx_sf()`
becomes a no-op.

## Staged roadmap — each stage gated before the next lands

**S0 — bring-up + frequency-offset check (resolves A7).** `beginFLRC` returns
`RADIOLIB_ERR_NONE`, `getPacketType()` reads back `0x05`, `startReceive()` arms. Then a two-node
carrier check: sweep one node's centre frequency in ±5 kHz steps and record where sync stops
matching, giving the *actual* combined offset against the Table 18-3 budget.
*Gate: measured offset inside budget with margin, or a TCXO decision taken before S2.*

**S1 — payload bounds (resolves A8).** Round-trip 6/32/64/128/184 B watching `lenError`.
*Gate: zero `lenError` across the range; the 6-byte boundary case explicitly exercised.*

**S2 — the F1/F2 regression gate.** Alternate TX and RX continuously: a long packet **after** a
short TX must still be received. The failure mode most likely to have killed earlier attempts.
*Gate: N≥50 alternating exchanges, zero `lenError`.*

**S3 — airtime, score and CSMA (resolves A5).** Two-node soak capturing RSSI vs CRC outcome;
check the measured sensitivity knee against the −107/−104 dBm table entry.
*Gate: no zero-airtime packets in logs; collision rate stable given the −2 dB co-channel
rejection.*

**S4 — sub-GHz preset (blocked on A3).** Only after the regulatory question is settled.
`[REX p20]` lists "New tests FLRC @ 868 MHz (LR2021)" as future work — no field data exists yet.

**S5 — Arduino variant parity.** `std_init()` FLRC branch + `build.sh` `MOD=flrc` preset.

## Diagnostics

| Layer | Tool |
|---|---|
| L0/L1 | `getFlrcRxStats` (rx / crcError / **lenError**) — `lenError` is the F1/F2 tell |
| L1 | `getFlrcPacketStatus` (rssiAvg, rssiSync, syncWordNum) — `rssi_sync` vs `rssi_avg` also separates "sync then lost" from "never synced" (the A7 signature) |
| L2 | airtime trace: log `getTimeOnAir()` µs alongside the returned ms during S3 |
