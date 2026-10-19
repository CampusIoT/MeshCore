# Step 4e — full MeshCore companion (companion_radio MyMesh) on the Zephyr seams.
cmake_minimum_required(VERSION 3.20.0)

# OLED status screen (-DOLED=ON): 128x64 SSD1306 on the XIAO I2C. The devicetree node + display
# Kconfig live in oled.overlay / oled.conf and must be added BEFORE find_package(Zephyr); the C++
# side (DISPLAY_CLASS + ui-tiny UITask) is wired after it. Reuses the common ui-tiny UITask via a
# Zephyr-native DisplayDriver (src/zephyr_ssd1306_display.cpp) — no Arduino Wire/Adafruit.
option(OLED "SSD1306 OLED status screen (ui-tiny UITask)" OFF)
if(OLED)
  list(APPEND EXTRA_DTC_OVERLAY_FILE "${CMAKE_CURRENT_SOURCE_DIR}/oled.overlay")
  list(APPEND EXTRA_CONF_FILE        "${CMAKE_CURRENT_SOURCE_DIR}/oled.conf")
endif()

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mc_zephyr_companion)

# BLE controller done-event pool. Default is EVENT_DONE_MAX = 4 + EVENT_DEFER_MAX (4-5 nodes).
# ull_event_done() returns NULL when that pool is empty, a condition upstream ull.c itself
# comments as "Not fatal ... we will loose the packets in software stack". But its caller
# lll_done() (lll.c:603) escalates it to LL_ASSERT_ERR, which halts the device with an undefined
# instruction. Observed on this board: a USAGE FAULT at lll_done during LoRa RX bursts, when the
# main thread's SPI + per-packet logging keeps ULL from draining the queue in time. Widening the
# pool absorbs that transient instead of muting the assert. 30-40 bytes per node.
# (Same family as the CONFIG_BT_CTLR_ASSERT_OVERHEAD_START workaround in prj.conf.)
zephyr_compile_definitions(VENDOR_EVENT_DONE_MAX=12)

get_filename_component(MC_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(CR       "${MC_ROOT}/examples/companion_radio")
set(ALFS     "${MC_ROOT}/arch/stm32/Adafruit_LittleFS_stm32/src")
set(RADIOLIB "$ENV{HOME}/Arduino/libraries/RadioLib/src")
set(CRYPTO   "$ENV{HOME}/Arduino/libraries/Crypto/src")
set(CAYENNE  "$ENV{HOME}/Arduino/libraries/CayenneLPP/src")
set(BASE64   "$ENV{HOME}/Arduino/libraries/base64/src")
set(RTCLIB   "$ENV{HOME}/Arduino/libraries/RTClib/src")
set(AJSON    "$ENV{HOME}/Arduino/libraries/ArduinoJson/src")
set(ED25519  "${MC_ROOT}/lib/ed25519")

# MeshCore core + helper set (mirrors the Arduino companion curation)
file(GLOB MC_CORE ${MC_ROOT}/src/*.cpp)
set(MC_HELPERS
  ${MC_ROOT}/src/helpers/BaseChatMesh.cpp
  ${MC_ROOT}/src/helpers/TransportKeyStore.cpp
  ${MC_ROOT}/src/helpers/IdentityStore.cpp
  ${MC_ROOT}/src/helpers/RegionMap.cpp
  ${MC_ROOT}/src/helpers/ClientACL.cpp
  ${MC_ROOT}/src/helpers/CommonCLI.cpp
  ${MC_ROOT}/src/helpers/AdvertDataHelpers.cpp
  ${MC_ROOT}/src/helpers/TxtDataHelpers.cpp
  ${MC_ROOT}/src/helpers/StaticPoolPacketManager.cpp
  ${MC_ROOT}/src/helpers/radiolib/RadioLibWrappers.cpp)

# companion firmware
set(MC_APP ${CR}/MyMesh.cpp ${CR}/DataStore.cpp)

# third-party (generic/non-Arduino mode for RadioLib)
file(GLOB_RECURSE RL_SOURCES ${RADIOLIB}/*.cpp)
list(FILTER RL_SOURCES EXCLUDE REGEX "/hal/Arduino/")
file(GLOB CRYPTO_SRC ${CRYPTO}/*.cpp ${CRYPTO}/*.c)
file(GLOB BASE64_SRC ${BASE64}/*.cpp)
# CayenneLPP + RTClib are shimmed in compat/ (header-only) — real libs pull STL/I2C.
file(GLOB ED_SRC ${ED25519}/*.c)
set(ALFS_SRC ${ALFS}/Adafruit_LittleFS.cpp ${ALFS}/Adafruit_LittleFS_File.cpp
             ${ALFS}/littlefs/lfs.c ${ALFS}/littlefs/lfs_util.c)

target_sources(app PRIVATE
  src/main.cpp src/target.cpp src/zephyr_internal_fs.cpp src/serial_ble_interface.cpp
  ${MC_CORE} ${MC_HELPERS} ${MC_APP}
  ${RL_SOURCES} ${CRYPTO_SRC} ${BASE64_SRC} ${ED_SRC} ${ALFS_SRC})

target_include_directories(app PRIVATE
  compat src ${MC_ROOT}/src ${CR} ${ALFS}
  ${RADIOLIB} ${CRYPTO} ${BASE64} ${ED25519})

target_compile_definitions(app PRIVATE
  NRF54_PLATFORM=1 RADIOLIB_GODMODE=1 MAX_GROUP_CHANNELS=8 MAX_CONTACTS=100 BLE_PIN_CODE=123456
  LFS_NO_ASSERT   # mount failure -> format instead of abort()
  # app TX-power slider ceiling; the per-band limit is enforced by clamp_tx_for_band() in target.cpp
  MAX_LORA_TX_POWER=22)

# 2.4 GHz band preset (-DMC_BAND_2G4=ON): 2450 MHz / 500 kHz / SF8 / CR5, TX clamped to +12 dBm.
option(MC_BAND_2G4 "Boot on the 2.4 GHz preset instead of sub-GHz" OFF)
# FLRC modem instead of LoRa CSS (-DMC_MOD_FLRC=ON); composes with MC_BAND_2G4.
# Design, datasheet facts and the bitrate rationale: docs/flrc_lr2021.md
option(MC_MOD_FLRC "Use FLRC modulation instead of LoRa CSS (LR2021)" OFF)

# Boot params are global -D flags (core headers expand LORA_SF in TUs that never see target.h).
# FLRC builds still define LORA_BW/SF/CR because RadioLibWrappers.h expands LORA_SF; the FLRC code
# paths ignore them. Every FLRC RF number below is from docs/flrc_lr2021.md's operating-point table
# (LR20xx datasheet Rev 2.1, Tables 3-12 / 3-13 / 18-1 / 18-3) -- do not tune these by guesswork.

# Per-band LoRa-macro values shared by the LoRa and FLRC builds. LORA_FREQ is deliberately NOT here:
# it is the one value that differs between them at 2.4 GHz (LoRa boots 2450, FLRC 2425 -- a DC-100%
# ISM2400 channel), so each branch sets its own. Hoisting these four keeps the four branches from
# drifting apart; hoisting the frequency would silently retune FLRC to the LoRa centre.
if(MC_BAND_2G4)
  set(_MC_LORA_MACROS LORA_BW=500.0f LORA_SF=8 LORA_CR=5 LORA_TX_POWER=12)
else()
  set(_MC_LORA_MACROS LORA_BW=62.5f LORA_SF=8 LORA_CR=5 LORA_TX_POWER=22)
endif()

if(MC_MOD_FLRC)
  if(LR2021_MULTISF)
    message(FATAL_ERROR
      "MC_MOD_FLRC and LR2021_MULTISF are mutually exclusive: LoRa side detectors do not exist "
      "in the FLRC modem. Build one or the other.")
  endif()

  # Tunables, each overridable on the west command line.
  if(NOT DEFINED MC_FLRC_CR)
    # NOTE: unlike its numeric MC_FLRC_* siblings this is a RadioLib enum TOKEN, resolved at C++
    # preprocess time -- so any consumer must include RadioLib before expanding MC_FLRC_CR. Today the
    # only consumer is target.cpp, which gets it via CustomLR2021Wrapper.h -> CustomLR2021.h.
    set(MC_FLRC_CR RADIOLIB_FLRC_CR_1_2)  # most robust; CR=1 is "not recommended" (DS 18.1.2)
  endif()
  if(NOT DEFINED MC_FLRC_PREAMBLE_BITS)
    set(MC_FLRC_PREAMBLE_BITS 16)         # BITS, multiple of 4 (DS 18.4.2 encodes 4*(n+1) bits)
  endif()
  if(NOT DEFINED MC_FLRC_SYNCWORD)
    set(MC_FLRC_SYNCWORD 0x4D435246UL)    # "MCRF" -- FLRC analogue of the private LoRa sync word
  endif()
  if(NOT DEFINED MC_FLRC_AIRTIME_FLOOR_MS)
    set(MC_FLRC_AIRTIME_FLOOR_MS 2)       # see docs/flrc_lr2021.md assumption A5
  endif()
  if(NOT DEFINED MC_FLRC_CS_MARGIN_DB)
    set(MC_FLRC_CS_MARGIN_DB 10)          # dB above MC_FLRC_RSSI_FLOOR for carrier sense; see A9
  endif()
  if(NOT DEFINED MC_FLRC_RX_BOOST)
    set(MC_FLRC_RX_BOOST 7)               # LR2021 rx_boost 0..7, applied regardless of the saved pref;
  endif()                                 # 7 = DS FLRC sensitivity condition (+0.4 mA RX on HF)
  if(MC_FLRC_RX_BOOST LESS 0 OR MC_FLRC_RX_BOOST GREATER 7)
    message(FATAL_ERROR "MC_FLRC_RX_BOOST (${MC_FLRC_RX_BOOST}) must be 0..7 (LR2021 rx_boost field).")
  endif()

  # ACK/response pacing, FLRC-scaled. Stock values are tuned for ~1 s LoRa packets; an FLRC packet is
  # ~5 ms, so the stock additive floors were 94-96% of every ACK timeout. TXT_ACK_DELAY is also a
  # deliberate stagger against simultaneous ACKs -- raise it again if a dense mesh shows collisions.
  if(NOT DEFINED MC_FLRC_SEND_TIMEOUT_BASE_MS)
    set(MC_FLRC_SEND_TIMEOUT_BASE_MS 60)   # must exceed MC_FLRC_TXT_ACK_DELAY_MS + processing
  endif()
  if(NOT DEFINED MC_FLRC_PERHOP_EXTRA_MS)
    set(MC_FLRC_PERHOP_EXTRA_MS 25)
  endif()
  if(NOT DEFINED MC_FLRC_TXT_ACK_DELAY_MS)
    set(MC_FLRC_TXT_ACK_DELAY_MS 20)
  endif()
  if(NOT DEFINED MC_FLRC_SERVER_RESPONSE_DELAY_MS)
    set(MC_FLRC_SERVER_RESPONSE_DELAY_MS 30)
  endif()
  if(NOT DEFINED MC_FLRC_MULTI_ACK_GAP_MS)
    set(MC_FLRC_MULTI_ACK_GAP_MS 30)   # must leave the real ACK inside the sender's direct timeout
  endif()

  if(MC_BAND_2G4)
    if(NOT DEFINED MC_FLRC_BR)
      set(MC_FLRC_BR 650)                 # kbps; BW 740 kHz; sens -104 dBm; freq tol +/-70 kHz
    endif()
    if(NOT DEFINED MC_FLRC_RSSI_FLOOR)
      set(MC_FLRC_RSSI_FLOOR -104.0f)     # 650 kbps @2.4 GHz, 1% PER (DS Table 3-13)
    endif()
    target_compile_definitions(app PRIVATE MC_BAND_2G4=1
      LORA_FREQ=2425.0f ${_MC_LORA_MACROS})
    message(STATUS "MeshCore: FLRC on 2.4 GHz (2425 MHz / ${MC_FLRC_BR} kbps)")
  else()
    if(NOT DEFINED MC_FLRC_BR)
      set(MC_FLRC_BR 260)                 # kbps; BW 307 kHz; sens -111 dBm; freq tol +/-25 kHz
    endif()
    if(NOT DEFINED MC_FLRC_RSSI_FLOOR)
      set(MC_FLRC_RSSI_FLOOR -111.0f)     # 260 kbps sub-GHz, 1% PER (DS Table 3-12)
    endif()
    target_compile_definitions(app PRIVATE
      LORA_FREQ=869.618f ${_MC_LORA_MACROS})
    message(STATUS "MeshCore: FLRC on sub-GHz (869.618 MHz / ${MC_FLRC_BR} kbps)")
    # A3 (docs/flrc_lr2021.md): 307 kHz is FLRC's NARROWEST occupied bandwidth and still exceeds a
    # 250 kHz EU 863-870 channel. This preset is what plain -DMC_MOD_FLRC=ON selects, and it is a CI
    # matrix entry, so it builds green and looks finished. CMake cannot settle a regulatory question
    # -- it can refuse to be silent about it.
    message(WARNING
      "FLRC sub-GHz preset selected: 869.618 MHz, ${MC_FLRC_BR} kbps, ~307 kHz occupied bandwidth. "
      "docs/flrc_lr2021.md assumption A3 is UNRESOLVED -- 307 kHz exceeds a 250 kHz EU 863-870 "
      "channel. Confirm your regulatory sub-band before transmitting. Add -DMC_BAND_2G4=ON for the "
      "ISM2400 preset, which carries no such question.")
  endif()

  # Datasheet packet-format rules enforced at CONFIGURE time, so a bad -D combination fails the
  # build instead of silently violating the spec on air (DS Tables 3-12/3-13 minimum preamble).
  math(EXPR _flrc_pre_mod4 "${MC_FLRC_PREAMBLE_BITS} % 4")
  if(NOT _flrc_pre_mod4 EQUAL 0)
    message(FATAL_ERROR
      "MC_FLRC_PREAMBLE_BITS (${MC_FLRC_PREAMBLE_BITS}) must be a multiple of 4 -- the datasheet "
      "field encodes 4*(n+1) bits (DS 18.4.2).")
  endif()
  if(MC_FLRC_BR GREATER_EQUAL 2600 AND MC_FLRC_PREAMBLE_BITS LESS 24)
    message(FATAL_ERROR
      "FLRC at ${MC_FLRC_BR} kbps requires MC_FLRC_PREAMBLE_BITS >= 24 (DS Table 3-12/3-13).")
  elseif(MC_FLRC_BR GREATER_EQUAL 2080 AND MC_FLRC_PREAMBLE_BITS LESS 20)
    message(FATAL_ERROR
      "FLRC at ${MC_FLRC_BR} kbps requires MC_FLRC_PREAMBLE_BITS >= 20 (DS Table 3-12/3-13).")
  endif()

  target_compile_definitions(app PRIVATE MC_MOD_FLRC=1
    MC_FLRC_BR=${MC_FLRC_BR}
    MC_FLRC_CR=${MC_FLRC_CR}
    MC_FLRC_PREAMBLE_BITS=${MC_FLRC_PREAMBLE_BITS}
    MC_FLRC_SYNCWORD=${MC_FLRC_SYNCWORD}
    MC_FLRC_AIRTIME_FLOOR_MS=${MC_FLRC_AIRTIME_FLOOR_MS}
    MC_FLRC_RSSI_FLOOR=${MC_FLRC_RSSI_FLOOR}
    MC_FLRC_CS_MARGIN_DB=${MC_FLRC_CS_MARGIN_DB}
    MC_FLRC_RX_BOOST=${MC_FLRC_RX_BOOST}
    SEND_TIMEOUT_BASE_MILLIS=${MC_FLRC_SEND_TIMEOUT_BASE_MS}
    DIRECT_SEND_PERHOP_EXTRA_MILLIS=${MC_FLRC_PERHOP_EXTRA_MS}
    TXT_ACK_DELAY=${MC_FLRC_TXT_ACK_DELAY_MS}
    SERVER_RESPONSE_DELAY=${MC_FLRC_SERVER_RESPONSE_DELAY_MS}
    MULTI_ACK_GAP_MILLIS=${MC_FLRC_MULTI_ACK_GAP_MS})

  # ACK-window investigation trace: RTT "diag" lines read by tools/flrc_ack_triage.py. Off by
  # default, and every hook sits behind #if MC_FLRC_DIAG, so a build without it is unchanged.
  if(MC_FLRC_DIAG)
    target_compile_definitions(app PRIVATE MC_FLRC_DIAG=1)
    message(STATUS "MeshCore: FLRC diagnostic trace ON (RTT 'diag' lines)")
  endif()
elseif(MC_BAND_2G4)
  target_compile_definitions(app PRIVATE MC_BAND_2G4=1
    LORA_FREQ=2450.0f ${_MC_LORA_MACROS})
  message(STATUS "MeshCore: building for 2.4 GHz band (2450 MHz / 500 kHz / SF8 / CR5)")
else()
  target_compile_definitions(app PRIVATE
    LORA_FREQ=869.618f ${_MC_LORA_MACROS})
endif()
if(MC_FLRC_DIAG AND NOT MC_MOD_FLRC)
  message(FATAL_ERROR "MC_FLRC_DIAG traces the FLRC radio path; it needs -DMC_MOD_FLRC=ON.")
endif()

# Multi-SF receive: LR2021 side detectors above the floor SF decode packets across an SF window
# (RX-only; the floor stays the TX default). Defaults: SIDES=3 (SF8 floor -> SF9/10/11).
option(LR2021_MULTISF "Enable LR2021 multi-SF receive (side detectors above the primary SF)" OFF)
if(LR2021_MULTISF)
  target_compile_definitions(app PRIVATE LR2021_MULTISF=1)
  # MESH_MULTISF: the radio-agnostic per-link SF layer (ContactInfo metrics, Packet._tx_sf, SF selection)
  target_compile_definitions(app PRIVATE MESH_MULTISF=1)
  if(LR2021_MULTISF_SIDES)
    target_compile_definitions(app PRIVATE LR2021_MULTISF_SIDES=${LR2021_MULTISF_SIDES})
  endif()
  # experiment knob (default off in code): transmit adverts at floor+offset
  if(DEFINED LR2021_ADVERT_SF_OFFSET)
    target_compile_definitions(app PRIVATE LR2021_ADVERT_SF_OFFSET=${LR2021_ADVERT_SF_OFFSET})
  endif()
  # SIDE_BASE: first side detector at floor+BASE. DETPEAK_ADJ!=0: shift detection thresholds by ADJ.
  if(DEFINED LR2021_MULTISF_SIDE_BASE)
    target_compile_definitions(app PRIVATE LR2021_MULTISF_SIDE_BASE=${LR2021_MULTISF_SIDE_BASE})
  endif()
  if(DEFINED LR2021_MULTISF_DETPEAK_ADJ)
    target_compile_definitions(app PRIVATE LR2021_MULTISF_DETPEAK_ADJ=${LR2021_MULTISF_DETPEAK_ADJ})
  endif()
  # per-packet rx-pkt logging (heavy: printk per RX) -> off by default
  if(LR2021_MULTISF_DEBUG)
    target_compile_definitions(app PRIVATE LR2021_MULTISF_DEBUG=1)
    # MESH_MULTISF_DEBUG: the radio-agnostic half, traces the per-contact SF/ADR decisions in
    # BaseChatMesh (advertised RX window, cross-SF clone emitted vs skipped and why). Separate
    # from MESH_DEBUG, which is too verbose to leave on while measuring radio timing.
    target_compile_definitions(app PRIVATE MESH_MULTISF_DEBUG=1)
  endif()
  message(STATUS "MeshCore: LR2021 multi-SF receive enabled")
endif()

# OLED status screen (see the option() above for the DT/Kconfig half). Reuse the common ui-tiny
# UITask, backed by the Zephyr-native SSD1306 DisplayDriver. DISPLAY_CLASS also switches on the
# _ui hooks already present in MyMesh (notify/newMsg/msgRead/setHasConnection).
if(OLED)
  # The full common ui-tiny UITask, drawing to the Zephyr-native SSD1306 DisplayDriver.
  target_compile_definitions(app PRIVATE DISPLAY_CLASS=ZephyrSSD1306Display AUTO_OFF_MILLIS=0)
  target_sources(app PRIVATE
    src/zephyr_ssd1306_display.cpp src/cfb_font_0608.c ${CR}/ui-tiny/UITask.cpp)
  target_include_directories(app PRIVATE ${CR}/ui-tiny)
  message(STATUS "MeshCore: SSD1306 OLED status screen enabled (ui-tiny + 6x8 CFB font)")
endif()

# Standalone side-detector A/B + diagnostic harness (bypasses the mesh). See ABTEST.md.
#   west build -d build_abtx -- -DMULTISF_ABTEST_ROLE=tx
#   west build -d build_abrx -- -DMULTISF_ABTEST_ROLE=rx   (add -DMULTISF_ABTEST_FIX=ON for the FIX arm)
# Run on the sub-GHz preset (62.5 kHz), not -DMC_BAND_2G4.
if(DEFINED MULTISF_ABTEST_ROLE)
  target_compile_definitions(app PRIVATE MULTISF_ABTEST=1)
  if(MULTISF_ABTEST_ROLE STREQUAL "tx")
    target_compile_definitions(app PRIVATE MULTISF_ABTEST_TX=1)
  endif()
  if(MULTISF_ABTEST_FIX)
    target_compile_definitions(app PRIVATE MULTISF_ABTEST_FIX=1)
  endif()
  if(DEFINED MULTISF_ABTEST_PRIMARY_SF)
    target_compile_definitions(app PRIVATE MULTISF_ABTEST_PRIMARY_SF=${MULTISF_ABTEST_PRIMARY_SF})
  endif()
  message(STATUS "MeshCore: multi-SF A/B test ROLE=${MULTISF_ABTEST_ROLE} FIX=${MULTISF_ABTEST_FIX}")
endif()
