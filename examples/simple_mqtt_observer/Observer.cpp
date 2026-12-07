/*
 * TODO: ADD BANNER
 */

#include "Observer.h"

#include "BrokerPolicy.h"
#include "IPAddress.h"
#include "Utils.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdio.h>

#if defined(ESP32) || defined(RP2040_PLATFORM)
#include <FS.h>
#define FILESYSTEM fs::FS
#elif defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
#include <Adafruit_LittleFS.h>
#define FILESYSTEM Adafruit_LittleFS

using namespace Adafruit_LittleFS_Namespace;
#endif

// small parsing/formatting helpers (file-local)

static bool isAllZero(const uint8_t *p, size_t n) {
  for (size_t i = 0; i < n; i++) {
    if (p[i] != 0) return false;
  }
  return true;
}

static bool isValidByte(int value) {
  return !(value < 0 || value > 255);
}

// Returns pointer to the argument (spaces skipped) if `cmd` starts with keyword
// `kw` followed by end-of-string or a space; NULL otherwise. Supports
// multi-word keywords like "mqttset host".
static char *matchCmd(char *cmd, const char *kw) {
  size_t n = strlen(kw);
  if (strncmp(cmd, kw, n) != 0) return NULL;
  if (cmd[n] != '\0' && cmd[n] != ' ') return NULL;
  char *p = cmd + n;
  while (*p == ' ')
    p++;
  return p;
}

static void copyArg(char *dst, size_t dstsize, const char *src) {
  size_t len = min(strlen(src), dstsize - 1);
  memcpy(dst, src, len);
  dst[len] = '\0';
}

static bool parseIPv4(const char *s, uint8_t out[4]) {
  int a, b, c, d;
  if (sscanf(s, "%d.%d.%d.%d", &a, &b, &c, &d) != 4) {
    return false;
  }

  if (!isValidByte(a) || !isValidByte(b) || !isValidByte(c) || !isValidByte(d)) {
    // Might be necessary due to sscanf?
    return false;
  }
  out[0] = a;
  out[1] = b;
  out[2] = c;
  out[3] = d;
  return true;
}

static bool parseMAC(const char *s, uint8_t out[6]) {
  int m[6];
  if (sscanf(s, "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) return false;
  for (int i = 0; i < 6; i++) {
    if (!isValidByte(m[i])) {
      return false;
    }
    out[i] = (uint8_t)m[i];
  }
  return true;
}

static void formatIPv4(char *buf, const uint8_t ip[4]) {
  snprintf(buf, 16, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
}

static void stripTrailingSlashes(char *s) {
  size_t n = strlen(s);
  while (n > 0 && s[n - 1] == '/') {
    s[--n] = '\0';
  }
}

// No default broker: until one is set, here or with `mqttset host`, the observer
// does not connect anywhere.
#ifndef MQTT_HOST
#define MQTT_HOST ""
#endif

#ifndef MQTT_PORT
#define MQTT_PORT 1883
#endif

#ifndef MQTT_USERNAME
#define MQTT_USERNAME "guest"
#endif

#ifndef MQTT_PASSWORD
#define MQTT_PASSWORD "guest"
#endif

#ifndef MQTT_TOPIC
// #define MQTT_TOPIC    "meshcore"
#define MQTT_TOPIC "meshcore/EU_868"
#endif

// MQTT over TLS by default, in a build with OBSERVER_TLS. Set at runtime with `mqttset tls on|off`.
#ifndef MQTT_TLS
#define MQTT_TLS 0
#endif

// TODO rename /observer_conf
#ifndef CONFIG_FILE
#define CONFIG_FILE "/observer_conf"
#endif

// NTP server used to set the clock once the network is up. DHCP only provides
// IP/mask/gw/DNS, not the wall-clock time, so we fetch it from here over UDP.
#ifndef NTP_SERVER
#define NTP_SERVER "pool.ntp.org"
#endif
#define NTP_PORT        123
#define NTP_LOCAL_PORT  8888
#define NTP_PACKET_SIZE 48
#define NTP_UNIX_OFFSET 2208988800UL

// A reply is believed only inside this window. The floor rejects a server
// answering with an unset clock; the ceiling rejects a far-future answer that
// would otherwise be stamped on every published packet.
#ifndef NTP_MIN_EPOCH
#define NTP_MIN_EPOCH 1767225600UL // 2026-01-01T00:00:00Z
#endif
#ifndef NTP_MAX_EPOCH
#define NTP_MAX_EPOCH 2082758400UL // 2036-01-01T00:00:00Z, before the 32-bit NTP era rolls over
#endif

// The clock is stepped forward whenever it is behind, but back only when it runs
// ahead by more than this. A step back re-issues timestamps the node has already
// used, so it is kept for a real fault (a node once ran 28 h ahead), not for
// ordinary drift.
#ifndef NTP_STEP_BACK_MIN_S
#define NTP_STEP_BACK_MIN_S 120
#endif

// Resync period once the first sync is done or its window has closed. millis()
// runs off the 32 kHz crystal, typically ~20 ppm off, so the NTP anchor loses
// about 70 ms an hour.
#ifndef NTP_RESYNC_MS
#define NTP_RESYNC_MS 3600000UL
#endif

// An anchor older than this is dropped, and timestamps fall back to the RTC's
// whole seconds rather than carry milliseconds that have drifted by more than a
// second. Also keeps every millis() delta far from its 49-day wrap.
#ifndef NTP_ANCHOR_MAX_AGE_MS
#define NTP_ANCHOR_MAX_AGE_MS 86400000UL
#endif

static uint32_t fracToMs(uint32_t frac) {
  return (uint32_t)(((uint64_t)frac * 1000) >> 32);
}

static bool ntpShouldStep(int32_t offset) {
  return offset > 0 || offset < -(int32_t)NTP_STEP_BACK_MIN_S;
}

static uint32_t readBE32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

#ifndef MAX_RETRIES
#define MAX_RETRIES 5
#endif

// Per-packet serial tracing. Off by default: this fires for every received
// packet, and printing the full JSON costs real time on a deployed node. The
// per-event messages (connect, command, NTP) are always on - they are rare.
#ifndef OBSERVER_DEBUG_LOGGING
#define OBSERVER_DEBUG_LOGGING 0
#endif

Observer::Observer(mesh::MainBoard &board, mesh::Radio &radio, mesh::MillisecondClock &ms, mesh::RNG &rng,
                   mesh::RTCClock &rtc, mesh::MeshTables &tables)
    : MyMesh(board, radio, ms, rng, rtc, tables)
#if defined(OBSERVER_TLS) && OBSERVER_TLS
      ,
      tlsClient(ethClient)
#endif
{

  memset(&config, 0, sizeof(config));
  last_reconnect_attempt = 0;
  reconnect_interval = MQTT_RECONNECT_MIN_MS;
  last_logged_mqtt_state = MQTT_CONNECTED;
  link_up_at = 0;
  last_link_check = 0;
  link_down_at = 0;
  link_seen_down = false;
  cable_ok = true;
  callback_ms = 0;
  // Both are read in loop() before anything writes them. `the_mesh` is a global,
  // so static zero-initialisation covers it today - but that is an accident of
  // where the object lives, not a property of the class.
  last_ntp_attempt = 0;
  ntp_done = false;
  ntp_error[0] = '\0';
  ntp_anchor_secs = 0;
  ntp_anchor_millis = 0;
  ntp_anchor_ms = 0;
  ntp_anchor_valid = false;
  n_publish_errors = 0;
  n_queue_drops = 0;
  _q_head = _q_tail = _q_count = 0;

  Observer::instance = this;

  snprintf(config.mqttServer, sizeof(config.mqttServer), "%s", MQTT_HOST);
  config.serverPort = MQTT_PORT;
  snprintf(config.topic, sizeof(config.topic), "%s", MQTT_TOPIC);
  stripTrailingSlashes(config.topic);
  config.useTLS = MQTT_TLS;

  // Username/password are left empty by default (anonymous connect). Set them at
  // runtime with `mqttset user` / `mqttset pass`.
}

void Observer::begin(FILESYSTEM *fs) {
  MyMesh::begin(fs);
  this->fs = fs;

  loadConfig();
  delay(1000);

  // Configure in place, never by assigning a temporary. PubSubClient owns a
  // malloc'd buffer and frees it in its destructor, but declares neither a copy
  // constructor nor an operator=, so `mqttClient = PubSubClient(...)` copies the
  // temporary's buffer pointer member-wise and then frees it when the temporary
  // dies. mqttClient is left holding a dangling pointer, and the setBufferSize()
  // below realloc()s it - which in newlib-nano frees the same block a second
  // time, closing the free list into a cycle. The next malloc (the MQTT connect
  // path, or xTaskCreate() for the Ethernet task) then spins forever.
  //
  // setServer() stores the pointer without copying, which is safe here:
  // config.mqttServer is a member array and outlives the client.
  mqttClient.setClient(netClient());
  mqttClient.setServer(config.mqttServer, config.serverPort);
  mqttClient.setCallback(notifyAll);

  mqttClient.setBufferSize(2048); // Allow larger JSON payloads
  //  Improve connection robustness
  mqttClient.setKeepAlive(60);     // Increase keepalive to 60s
  // How long PubSubClient waits for each missing byte of a packet, and for the
  // CONNACK. loop() is frozen meanwhile (no radio, no cable check), hence the
  // short MQTT_SOCKET_TIMEOUT_S.
  mqttClient.setSocketTimeout(MQTT_SOCKET_TIMEOUT_S);

  // No connectMQTT() here. setup() calls this before ethernet_start_task(), so
  // neither ETHERNET_SPI_PORT.begin() nor Ethernet.init() has run yet: the
  // W5100S is uninitialised, socketBegin() bails on getChip() == 0, and the
  // connect can only fail. loop() retries every 5 s once the link is up.
}

// Send a 48-byte SNTP request to NTP_SERVER and validate the reply before
// trusting it. On success the RTC agrees with the server: stepped forward when
// behind, stepped back only past NTP_STEP_BACK_MIN_S, left alone inside that
// tolerance. Best-effort: any failure (no socket, link down, DNS, timeout,
// rejected reply) leaves the clock untouched and is kept in ntp_error.
bool Observer::syncTimeFromNTP(int32_t *offset) {
  EthernetUDP udp;
  if (!udp.begin(NTP_LOCAL_PORT)) {
    snprintf(ntp_error, sizeof(ntp_error), "no free UDP socket");
    Serial.printf("WARN: NTP: %s\n", ntp_error);
    return false;
  }

  uint8_t req[NTP_PACKET_SIZE];
  memset(req, 0, sizeof(req));
  req[0] = 0b11100011; // LI=3 (unsynced), VN=4, Mode=3 (client)
  req[1] = 0;          // stratum
  req[2] = 6;          // polling interval
  req[3] = 0xEC;       // peer clock precision
  // Random transmit timestamp. The server echoes it back as the originate
  // timestamp, which tells the answer to this request apart from a late reply to
  // an earlier attempt or any other datagram landing on NTP_LOCAL_PORT.
  getRNG()->random(&req[40], 8);

  IPAddress ip = IPAddress();
  bool connectionSuccess;
  if (ip.fromString(NTP_SERVER)) {
    connectionSuccess = udp.beginPacket(ip, NTP_PORT);
  } else {
    connectionSuccess = udp.beginPacket(NTP_SERVER, NTP_PORT);
  }

  uint32_t sent_at = millis();
  if (!connectionSuccess || udp.write(req, NTP_PACKET_SIZE) != NTP_PACKET_SIZE || !udp.endPacket()) {
    snprintf(ntp_error, sizeof(ntp_error), "send failed (DNS/link?)");
    Serial.printf("WARN: NTP: %s\n", ntp_error);
    udp.stop();
    return false;
  }

  uint8_t rsp[NTP_PACKET_SIZE];
  uint32_t start = millis();
  while (millis() - start < 1500) {
    if (udp.parsePacket() < NTP_PACKET_SIZE) continue;
    uint32_t recv_at = millis();
    udp.read(rsp, NTP_PACKET_SIZE);
    if (memcmp(&rsp[24], &req[40], 8) != 0) continue; // not the answer to this request
    udp.stop();

    uint8_t li = rsp[0] >> 6;
    uint8_t mode = rsp[0] & 0x07;
    uint8_t stratum = rsp[1];
    uint32_t epoch = readBE32(&rsp[40]) - NTP_UNIX_OFFSET; // transmit timestamp
    // Mode 4 is a server reply. LI 3 is a server that is not synchronised itself;
    // stratum 0 is a kiss-o'-death (rate limit, access denied), 16 unsynchronised.
    if (mode != 4 || li == 3 || stratum == 0 || stratum > 15 || epoch < NTP_MIN_EPOCH ||
        epoch > NTP_MAX_EPOCH) {
      snprintf(ntp_error, sizeof(ntp_error), "reply rejected (mode=%u li=%u stratum=%u epoch=%lu)", mode, li,
               stratum, (unsigned long)epoch);
      Serial.printf("WARN: NTP: %s\n", ntp_error);
      return false;
    }

    // Anchor the published clock on this reply, at recv_at. The server stamped
    // T2 on arrival and T3 on departure; the round trip minus that hold time is
    // network delay, half of it spent on the way back.
    uint32_t t3_ms = fracToMs(readBE32(&rsp[44]));
    uint32_t t2_ms = fracToMs(readBE32(&rsp[36]));
    int32_t hold = (int32_t)((readBE32(&rsp[40]) - readBE32(&rsp[32])) * 1000u + t3_ms - t2_ms);
    int32_t rtt = (int32_t)(recv_at - sent_at);
    int32_t delay = rtt - hold;
    if (delay < 0) delay = 0;
    if (delay > rtt) delay = rtt;
    uint32_t at_ms = t3_ms + (uint32_t)delay / 2;
    ntp_anchor_secs = epoch + at_ms / 1000;
    ntp_anchor_ms = (uint16_t)(at_ms % 1000);
    ntp_anchor_millis = recv_at;
    ntp_anchor_valid = true;

    int32_t diff = (int32_t)(epoch - getRTCClock()->getCurrentTime());
    if (offset) *offset = diff;
    if (ntpShouldStep(diff)) {
      getRTCClock()->setCurrentTime(epoch);
      Serial.printf("INFO: NTP: clock stepped by %+ld s, epoch=%lu\n", (long)diff, (unsigned long)epoch);
    } else if (diff < 0) {
      Serial.printf("INFO: NTP: clock %ld s ahead, under the %d s step-back threshold, left as is\n",
                    (long)-diff, (int)NTP_STEP_BACK_MIN_S);
    } else {
      Serial.println("INFO: NTP: clock already in sync");
    }
    ntp_error[0] = '\0';
    return true;
  }

  udp.stop();
  snprintf(ntp_error, sizeof(ntp_error), "no reply (timeout)");
  Serial.printf("WARN: NTP: %s\n", ntp_error);
  return false;
}

void Observer::wallClock(uint32_t &secs, int16_t &ms) {
  if (ntp_anchor_valid) {
    uint32_t at_ms = ntp_anchor_ms + (millis() - ntp_anchor_millis);
    secs = ntp_anchor_secs + at_ms / 1000;
    ms = (int16_t)(at_ms % 1000);
  } else {
    secs = getRTCClock()->getCurrentTime();
    ms = -1;
  }
}

/*
Send message over ethernet logging packet
No decoding is done with this observer, it's up to the client of the broker to do it.
*/
void Observer::logRxRaw(float snr, float rssi, const uint8_t raw[], int len) {
  MyMesh::logRxRaw(snr, rssi, raw, len);
  queueRx(snr, rssi, raw, len, SAMPLE_RX);
}

void Observer::logRxBadCrc(float snr, float rssi, const uint8_t raw[], int len) {
  queueRx(snr, rssi, raw, len, SAMPLE_BADRX);
}

void Observer::logRxNoCrc(float snr, float rssi, const uint8_t raw[], int len) {
  queueRx(snr, rssi, raw, len, SAMPLE_NOCRC);
}

void Observer::logRxHeaderError(float channel_rssi) {
  // Stamped when the failed header is detected, a few symbols into the frame,
  // not at its end like an RX sample. Nothing else to keep: no length, no bytes.
  Sample &s = pushSample();
  wallClock(s.timestamp, s.ms);
  s.kind = SAMPLE_BADHDR;
  s.rssi = channel_rssi;
  s.snr = 0;
  s.len = 0;
}

void Observer::queueRx(float snr, float rssi, const uint8_t raw[], int len, SampleKind kind) {
  if (len <= 0 || len > (int)MAX_TRANS_UNIT) {
    return; // defensive: never index the ring with an out-of-range length
  }

  // Capture only - no JSON, no SPI, no TCP. This runs on the radio path, and a
  // socket send can spin with no timeout on a stalled connection: publishing
  // from here could freeze the node. loop() publishes the queued sample.
  Sample &s = pushSample();
  wallClock(s.timestamp, s.ms); // Unix epoch, not uptime
  s.kind = kind;
  s.rssi = rssi;
  s.snr = snr;
  s.len = (uint16_t)len;
  memcpy(s.raw, raw, len);
}

void Observer::logTx(mesh::Packet *pkt, int len) {
  // Queued before the base hook, which may append to the packet log file: the
  // stamp marks the end of the emission, as an RX sample marks the end of the
  // reception. Same ring, same rule as logRxRaw(): never publish from here.
  //
  // The wire bytes are re-encoded with writeTo(), as the Dispatcher encoded them
  // for the radio. `len` is not used: it leaves out the transport codes of a
  // scoped packet.
  Sample &s = pushSample();
  wallClock(s.timestamp, s.ms);
  s.kind = SAMPLE_TX;
  s.rssi = 0;
  s.snr = 0;
  s.len = pkt->writeTo(s.raw);

  MyMesh::logTx(pkt, len);
}

Observer::Sample &Observer::pushSample() {
  // Queued regardless of connection state, so a short broker outage is covered
  // by the ring rather than losing every packet during it.
  if (_q_count == OBSERVER_QUEUE_LEN) {
    // Full: drop the OLDEST sample so the ring always holds the freshest data.
    _q_tail = (_q_tail + 1) % OBSERVER_QUEUE_LEN;
    _q_count--;
    n_queue_drops++;
  }

  Sample &s = _queue[_q_head];
  _q_head = (_q_head + 1) % OBSERVER_QUEUE_LEN;
  _q_count++;
  return s;
}

// Escape a string for embedding in a JSON string literal: the two characters
// that would break the document, plus anything non-printable. ArduinoJson did
// this implicitly; snprintf does not, and node_name is operator-supplied and
// validated nowhere upstream. The existing "Needs sanitization: control
// caracters make it fail to connect and/or mangles messages" note in
// connectMQTT() is the same problem seen from the other end.
// Buffer size needed to hold node_name once escaped. Worst case is every byte
// expanding to \uXXXX (6 chars), plus the NUL.
static constexpr size_t NAME_ESCAPED_MAX = sizeof(NodePrefs::node_name) * 6 + 1;

static size_t jsonEscape(const char *src, char *dst, size_t dst_size) {
  size_t o = 0;
  for (const char *p = src; *p && o + 7 < dst_size; p++) {
    unsigned char c = (unsigned char)*p;
    if (c == '"' || c == '\\') {
      dst[o++] = '\\';
      dst[o++] = c;
    } else if (c >= 0x20 && c < 0x7F) {
      dst[o++] = c;
    } else {
      o += snprintf(dst + o, dst_size - o, "\\u%04x", c);
    }
  }
  dst[o] = '\0';
  return o;
}

size_t Observer::formatSample(const Sample &s, char *out, size_t out_size) {
  char pub_key_string[33];
  mesh::Utils::toHex(pub_key_string, self_id.pub_key, 16);
  // Full 16-byte public key of the observer node.

  char name_escaped[NAME_ESCAPED_MAX];
  jsonEscape(getNodePrefs()->node_name, name_escaped, sizeof(name_escaped));

  // Fixed 511-byte scratch (MAX_TRANS_UNIT * 2 + 1). Was a variable-length array
  // sized from the packet, which put up to 511 bytes on the stack per call.
  static char hexStr[MAX_TRANS_UNIT * 2 + 1];
  // TODO: base64 is more compact
  mesh::Utils::toHex(hexStr, s.raw, s.len);

  // Epoch seconds with three decimals when the NTP anchor gives milliseconds,
  // the fraction in the timestamp itself as other MeshCore observers publish it;
  // a bare integer says the sub-second part is unknown.
  char ts[16];
  if (s.ms >= 0) {
    snprintf(ts, sizeof(ts), "%lu.%03d", (unsigned long)s.timestamp, (int)s.ms);
  } else {
    snprintf(ts, sizeof(ts), "%lu", (unsigned long)s.timestamp);
  }

  // `direction` as other MeshCore observers publish it. An emission has no
  // RSSI or SNR, so a tx sample leaves both out rather than send zeros. A frame
  // whose payload CRC failed goes out as "direction":"badrx": its length and
  // signal are real, at least one of its bytes is not. A frame whose header
  // says it carries no payload CRC goes out as "nocrc": MeshCore always sends
  // one, so the header itself is likely corrupt (or the frame is not
  // MeshCore's), and its bytes were never checked. A failed header
  // ("badhdr") has no length nor bytes; its RSSI is the channel's, read while
  // the sender was still on air, a different quantity from a packet's RSSI and
  // so under its own key.
  int n;
  if (s.kind == SAMPLE_TX) {
    n = snprintf(out, out_size,
                 "{\"timestamp\":%s,\"gateway\":\"%s\",\"pub_key\":\"%s\","
                 "\"length\":%u,\"data\":\"%s\",\"direction\":\"tx\"}",
                 ts, name_escaped, pub_key_string, (unsigned)s.len, hexStr);
  } else if (s.kind == SAMPLE_BADHDR) {
    n = snprintf(out, out_size,
                 "{\"timestamp\":%s,\"gateway\":\"%s\",\"pub_key\":\"%s\","
                 "\"channel_rssi\":%.1f,\"direction\":\"badhdr\"}",
                 ts, name_escaped, pub_key_string, (double)s.rssi);
  } else {
    n = snprintf(out, out_size,
                 "{\"timestamp\":%s,\"gateway\":\"%s\",\"pub_key\":\"%s\","
                 "\"rssi\":%.1f,\"snr\":%.2f,\"length\":%u,\"data\":\"%s\",\"direction\":\"%s\"}",
                 ts, name_escaped, pub_key_string, (double)s.rssi, (double)s.snr, (unsigned)s.len, hexStr,
                 s.kind == SAMPLE_BADRX ? "badrx" : s.kind == SAMPLE_NOCRC ? "nocrc" : "rx");
  }

  if (n < 0) return 0;
  return (size_t)n >= out_size ? out_size - 1 : (size_t)n; // snprintf truncates, never overruns
}

bool Observer::publishNext() {
  if (_q_count == 0) return false;

  // Capacity gate - deliberately BEFORE any serialisation.
  //
  // socketSend() opens with an UNBOUNDED spin waiting for W5100S TX-buffer
  // space: it only breaks if the socket leaves ESTABLISHED/CLOSE_WAIT, so a peer
  // that stops reading (zero window) holds it there indefinitely.
  // availableForWrite() -> socketSendAvailable() is a single SPI read with no
  // loop, so asking first keeps us out of that spin for free.
  //
  // Checked against the worst-case frame rather than this sample's actual size:
  // knowing the actual size would mean serialising first, and a blocked socket
  // would then burn a full hex-encode plus format pass on every loop() iteration
  // only to discard it. Being slightly conservative costs nothing - the sample
  // stays queued either way.
  if ((size_t)ethClient.availableForWrite() < OBSERVER_MAX_WIRE_LEN) {
    return false; // no room, or socket not writable: retry next pass
  }

  const Sample &s = _queue[_q_tail];

  uint8_t *pub_key = self_id.pub_key;
  uint32_t observer_id;
  memcpy(&observer_id, pub_key, sizeof(observer_id));
  // Observer_id is four first bytes, reversed
  //   key: 00 11 22 33 44 55 66 ...
  //   id: 33 22 11 00

  char topic[128];
  snprintf(topic, sizeof(topic), "%s/%08lx/raw", config.topic, (unsigned long)observer_id);
  // TODO add Band into topic
  // TODO add Datarate into topic

  size_t n = formatSample(s, _json, sizeof(_json));

#if OBSERVER_DEBUG_LOGGING
  Serial.print("[DEBUG] MQTT: publishing: ");
  Serial.println(_json);
#endif

  // Single attempt. The old retry loop re-entered a call that can still block on
  // the SEND_OK wait (bounded by the W5100S retransmission settings), which
  // multiplied the stall instead of avoiding it.
  if (n == 0 || !mqttClient.publish(topic, _json, false)) {
    n_publish_errors++;
#if OBSERVER_DEBUG_LOGGING
    Serial.print("[WARN] MQTT: publish failed, state=");
    Serial.println(mqttClient.state());
#endif
  }

  // Dequeue either way, so one unpublishable sample cannot wedge the queue.
  _q_tail = (_q_tail + 1) % OBSERVER_QUEUE_LEN;
  _q_count--;
  return true;
}

void Observer::loop() {
  MyMesh::loop();

  unsigned long now = millis();

  // Checked before the link test below, which returns early while the link is
  // down: an outage is exactly when the anchor ages out.
  if (ntp_anchor_valid && now - ntp_anchor_millis > NTP_ANCHOR_MAX_AGE_MS) {
    ntp_anchor_valid = false;
    Serial.println("WARN: NTP: no valid reply for 24 h, timestamps back to whole seconds");
  }

  // Nothing below works without an address, and Ethernet bring-up is asynchronous:
  // ethernet_task() is still probing the controller and negotiating DHCP while
  // loop() already runs. After a soft `reboot` that stretch is much longer than
  // after a power-on - chip detection soft-resets the W5100S, so the PHY has to
  // renegotiate from scratch and the first DHCP attempt can time out and wait out
  // its 30 s retry.
  //
  // Treat that as "not started yet", never as a run of failures. Otherwise the
  // pre-link attempts inflate the MQTT backoff - leaving the observer idle for up
  // to another minute after the address finally arrives - and they burn the whole
  // NTP window, so the node ends up online with an unset clock. That is exactly
  // the difference the operator sees between a power cycle and a `reboot`.
  //
  // hardwareStatus() only returns a cached chip id and never touches SPI, so it
  // is safe before the controller is initialised; localIP() is not, hence the
  // order. Polling at the reconnect cadence keeps that SPI read off the hot path.
  if (link_up_at == 0) {
    if (now - last_reconnect_attempt <= MQTT_RECONNECT_MIN_MS) return;
    last_reconnect_attempt = now;
    if (Ethernet.hardwareStatus() == EthernetNoHardware ||
        Ethernet.localIP() == IPAddress(0, 0, 0, 0)) {
      last_ntp_attempt = now;
      reconnect_interval = MQTT_RECONNECT_MIN_MS;
      return;
    }
    link_up_at = now;
  }

  // Cable unplugged or replugged after link-up, read from the PHY. Unplugging
  // does not close the TCP socket: without this, the observer would believe it
  // is connected for a minute or more while the broker has dropped it.
  // A link that comes back within OBSERVER_CABLE_LOSS_MS is left to TCP, which
  // carries the connection over without losing anything. Past that, nothing below
  // can work: drop the connection and skip NTP and MQTT rather than let reconnect
  // attempts time out one after another and grow the backoff to a minute. stop()
  // rather than disconnect(): DISCONNECT would be written into a dead socket and
  // block until the W5100S gives up retransmitting. Whenever the link returns, the
  // backoff is reset so that a connection lost meanwhile comes back at once.
  if (now - last_link_check >= 1000) {
    last_link_check = now;
    if (Ethernet.linkStatus() != LinkOFF) {
      if (link_seen_down) {
        link_seen_down = false;
        reconnect_interval = MQTT_RECONNECT_MIN_MS;
        last_reconnect_attempt = now - MQTT_RECONNECT_MIN_MS - 1;
        if (!cable_ok) {
          cable_ok = true;
          Serial.println("[INFO] ETH: cable back, reconnecting");
        }
      }
    } else if (!link_seen_down) {
      link_seen_down = true;
      link_down_at = now;
    } else if (cable_ok && now - link_down_at >= OBSERVER_CABLE_LOSS_MS) {
      cable_ok = false;
      Serial.println("[INFO] ETH: cable unplugged, MQTT connection dropped");
      if (isConnected()) netClient().stop();
    }
  }
  if (!cable_ok) return;

  // NTP: keep trying for the first 60s after the link came up, every 5s, until
  // it succeeds. Once it works (or the window closes), resync every
  // NTP_RESYNC_MS to keep the anchor fresh; a failed resync waits for the next
  // period, the anchor covering the gap until it ages out.
  if (!ntp_done) {
    if (now - last_ntp_attempt > 5000) {
      last_ntp_attempt = now;
      ntp_done = (now - link_up_at > 60000UL || syncTimeFromNTP());
    }
  } else if (now - last_ntp_attempt > NTP_RESYNC_MS) {
    last_ntp_attempt = now;
    syncTimeFromNTP();
  }

  // Handle MQTT reconnection
  if (!isConnected()) {
    if (now - last_reconnect_attempt > reconnect_interval) {
      // Stamp the attempt unconditionally. Setting this to 0 on failure - as it
      // used to - made `now - 0 > interval` true on the very next pass, so a
      // refusing broker was retried every loop iteration instead of every 5 s.
      last_reconnect_attempt = now;
      if (!connectMQTT() && reconnect_interval < MQTT_RECONNECT_MAX_MS) {
        reconnect_interval *= 2;
        if (reconnect_interval > MQTT_RECONNECT_MAX_MS) reconnect_interval = MQTT_RECONNECT_MAX_MS;
      }
    }
  } else {
    // PubSubClient gives up on a packet whose bytes stop arriving midway (cable
    // pulled during a fwupdate chunk, say) after MQTT_SOCKET_TIMEOUT_S, but leaves
    // the connection open: whatever follows would be parsed from the middle of
    // that packet. A loop() that spent that long outside our own callback means
    // it happened: drop the connection so the next one starts on a packet boundary.
    callback_ms = 0;
    const unsigned long loop_start = millis();
    mqttClient.loop();
    if (millis() - loop_start - callback_ms >= MQTT_SOCKET_TIMEOUT_S * 1000UL && isConnected()) {
      Serial.println("[WARN] MQTT: a packet stopped arriving midway, reconnecting");
      netClient().stop();
    }

    // Drain at most ONE queued sample per pass. socketSend() can block for a
    // long time on a degraded link, so draining the whole ring in one pass
    // would reintroduce exactly the stall this queue exists to avoid.
    publishNext();
  }
}

void Observer::getStatusMessage(bool online, char *out, size_t out_size) {
  char pub_key_string[33];
  mesh::Utils::toHex(pub_key_string, self_id.pub_key, 16);

  char name_escaped[NAME_ESCAPED_MAX];
  jsonEscape(getNodePrefs()->node_name, name_escaped, sizeof(name_escaped));

  snprintf(out, out_size, "{\"timestamp\":%lu,\"node\":\"%s\",\"pub_key\":\"%s\",\"online\":%s}",
           (unsigned long)getRTCClock()->getCurrentTime(), // Unix epoch (set via NTP), not uptime
           name_escaped, pub_key_string, online ? "true" : "false");
}

const char *Observer::brokerRefusal() const {
  if (config.mqttServer[0] == '\0') return "no broker configured";
  if (brokerIsPublic(config.mqttServer)) return "public broker refused";
  return NULL;
}

bool Observer::connectMQTT() {
  if (isConnected()) {
    return true;
  }

  // Checked at every attempt, not only in `mqttset host`: the host may also come
  // from the build or from a configuration saved by an older firmware.
  const char *refusal = brokerRefusal();
  if (refusal != NULL) {
    if (last_logged_mqtt_state != MQTT_STATE_REFUSED) {
      Serial.printf("[ERR] MQTT: %s, set a private one with: mqttset host <hostname>\n", refusal);
      last_logged_mqtt_state = MQTT_STATE_REFUSED;
    }
    return false;
  }

  // Prepare last will message for topic <prefix>/<datarate>/<8lsb>/interruption
  char *name = getNodePrefs()->node_name;
  uint32_t observer_id;
  memcpy(&observer_id, self_id.pub_key, sizeof(observer_id));

  char willTopic[128];
  snprintf(willTopic, sizeof(willTopic), "%s/%08lx/interruption", config.topic, (unsigned long)observer_id);
  // Needs sanitization: control caracters make it fail to connect and/or mangles messages.

  char willPayload[256];
  getStatusMessage(false, willPayload, sizeof(willPayload));

  if (strlen(config.username) > 0) {
    mqttClient.connect(name, config.username, config.password, willTopic, 1, true, willPayload);
  } else {
    mqttClient.connect(name, willTopic, 1, true, willPayload);
  }

  if (isConnected()) {
    Serial.println("[INFO] MQTT: Connection successful");
    // Back to a fast retry, and re-arm failure logging so a later drop is
    // reported instead of being swallowed as a repeat.
    reconnect_interval = MQTT_RECONNECT_MIN_MS;
    last_logged_mqtt_state = MQTT_CONNECTED;
    char onlinePayload[256];
    getStatusMessage(true, onlinePayload, sizeof(onlinePayload));
    mqttClient.publish(willTopic, onlinePayload, true);

#if ENABLE_COMMANDS == 1

    char cmd_topic[128];
    // Per-node command topic: <prefix>/<observer_id>/commands.
    //
    // A shared "<prefix>/commands" is subscribed by EVERY observer under the
    // same prefix, so a single publish there executes an admin CLI command on
    // all of them at once. Including the observer id scopes each node to its
    // own topic, and lets broker ACLs grant publish rights per node.
    //
    // This remains a remote CLI: whoever can publish here controls this node,
    // and can read its private key (`get prv.key`), which signs its firmware updates.
    // Restrict it with broker ACLs, or build without ENABLE_COMMANDS for a
    // strictly read-only observer.
    //
    // TODO add Band into topic
    // TODO add Datarate into topic
    snprintf(cmd_topic, sizeof(cmd_topic), "%s/%08lx/commands", config.topic,
             (unsigned long)observer_id);
    mqttClient.subscribe(cmd_topic);

    Serial.print("[INFO] MQTT: Subscribed to: ");
    Serial.println(cmd_topic);

#endif

#if defined(OBSERVER_FWUPDATE) && OBSERVER_FWUPDATE
    // Firmware update topics, only on a private broker with credentials: on a
    // public or anonymous one the firmware update surface does not exist at all.
    if (fwuBrokerAllowed(config.mqttServer, config.username)) {
      static const char *const fwu_in[] = {"begin", "chunk", "commit", "apply", "abort"};
      char fwu_topic[128];
      for (size_t i = 0; i < sizeof(fwu_in) / sizeof(fwu_in[0]); i++) {
        snprintf(fwu_topic, sizeof(fwu_topic), "%s/%08lx/fwupdate/%s", config.topic, (unsigned long)observer_id,
                 fwu_in[i]);
        mqttClient.subscribe(fwu_topic);
      }
      Serial.println("[INFO] FWUPDATE: listening on <topic>/<id>/fwupdate/{begin,chunk,commit,apply,abort}");
    } else {
      Serial.println("[INFO] FWUPDATE: disabled, no broker account set");
    }
#endif

  } else {
    // Report each distinct failure once. A broker that refuses us keeps
    // returning the same state, and repeating the line every retry buries the
    // CLI output. `mqttget` always shows the live state on demand.
    int state = mqttClient.state();
    if (state != last_logged_mqtt_state) {
      Serial.print("[ERR] MQTT: connection failed, state=");
#if defined(OBSERVER_TLS) && OBSERVER_TLS
      // Negative: TlsClient's own errors. Positive: picotls, a TLS alert sent by us
      // (the alert number) or received from the broker (256 + the alert number).
      if (config.useTLS) {
        Serial.print(state);
        Serial.print(" tls=");
        state = tlsClient.lastError();
      }
#endif
      Serial.println(state);
      last_logged_mqtt_state = mqttClient.state();
    }
  }

  return isConnected();
}

#if defined(OBSERVER_FWUPDATE) && OBSERVER_FWUPDATE
bool Observer::handleFwUpdateMessage(const char *topic, const uint8_t *payload, unsigned int length) {
  uint32_t observer_id;
  memcpy(&observer_id, self_id.pub_key, sizeof(observer_id));
  char prefix[128];
  int plen = snprintf(prefix, sizeof(prefix), "%s/%08lx/fwupdate/", config.topic, (unsigned long)observer_id);
  if (plen <= 0 || strncmp(topic, prefix, plen) != 0) return false;

  // Checked again here, not only at subscribe time: `mqttset` may have changed
  // the broker since.
  if (!fwuBrokerAllowed(config.mqttServer, config.username)) return true;

  // The reply is built before publishing: topic and payload live in
  // PubSubClient's buffer, which publish() reuses.
  char reply[160];
  FwUpdate::Action action = fwupdate.handle(topic + plen, payload, length, self_id, getRNG(), reply, sizeof(reply));
  if (action == FwUpdate::FWU_IGNORED) return true;

  char status_topic[128];
  snprintf(status_topic, sizeof(status_topic), "%s/%08lx/fwupdate/status", config.topic, (unsigned long)observer_id);
  mqttClient.publish(status_topic, reply);

  if (action == FwUpdate::FWU_REPLY_THEN_APPLY) {
    Serial.println("FWUPDATE: rewriting the application, the node reboots into the new firmware");
    Serial.flush();
    mqttClient.disconnect();
    delay(200);
    fwupdate.apply();
  }
  return true;
}
#endif

void Observer::handleMQTTMessage(char *topic, byte *payload, unsigned int length) {

#if defined(OBSERVER_FWUPDATE) && OBSERVER_FWUPDATE
  // Before the log line below: a transfer is a few hundred messages.
  if (handleFwUpdateMessage(topic, payload, length)) return;
#endif

  // TODO use default logger
  Serial.print("[INFO] MQTT: message received on ");
  Serial.println(topic);

#if defined(ENABLE_COMMANDS)
  uint32_t observer_id;
  memcpy(&observer_id, self_id.pub_key, sizeof(observer_id));

  // Require an exact match on THIS node's command topic. The previous test only
  // asked whether "/commands" appeared anywhere in the topic, so any future
  // subscription whose name happened to contain that substring would have been
  // executed as a CLI command - PubSubClient routes every subscription through
  // this one callback.
  char expected_topic[128];
  snprintf(expected_topic, sizeof(expected_topic), "%s/%08lx/commands", config.topic,
           (unsigned long)observer_id);
  if (strcmp(topic, expected_topic) != 0) {
    return;
  }

  // Copy the payload into a bounded, null-terminated command buffer (MQTT
  // payloads are not null-terminated, and may be zero-length).
  char command[160];
  unsigned int n = min(length, sizeof(command) - 1);
  memcpy(command, payload, n);
  command[n] = '\0';

  Serial.print("[INFO] MQTT: executing command: ");
  Serial.print(command);

  char reply[160];
  handleCommand(0, command, reply); // no sender_timestamp available over MQTT

  // Publish the reply on the per-observer ack topic.
  char ack_topic[128];
  snprintf(ack_topic, sizeof(ack_topic), "%s/%08lx/ack", config.topic, (unsigned long)observer_id);
  mqttClient.publish(ack_topic, reply);
#else
  // Command handling not enabled at compile time
  //  log a textual payload for debugging purposes.
  if (length > 0 && payload[length - 1] == '\0') {
    Serial.print("[DEBUG] MQTT: Commands are disabled, payload received: ");
    Serial.println((char *)payload);
  }
#endif
}

void Observer::loadConfig() {
  if (fs->exists(CONFIG_FILE)) {
    File file = fs->open(CONFIG_FILE);

    file.read(config.network.mac, 6);
    file.read(config.network.ip, 4);
    file.read(config.network.dns, 4);
    file.read(config.network.gateway, 4);
    file.read(config.network.netmask, 4);

    file.read((char *)config.mqttServer, 128);

    uint8_t port[2];
    file.read(port, 2);

    config.serverPort = (port[0] << 8) + port[1];

    file.read((char *)config.username, 64);
    file.read((char *)config.password, 64);
    file.read((char *)config.topic, 64);

    // Absent from a file written before TLS existed: the default stays.
    uint8_t tls;
    if (file.read(&tls, 1) == 1) config.useTLS = tls != 0;

    file.close();

    // null-termination and restore defaults for empty fields.
    config.mqttServer[sizeof(config.mqttServer) - 1] = '\0';
    config.username[sizeof(config.username) - 1] = '\0';
    config.password[sizeof(config.password) - 1] = '\0';
    config.topic[sizeof(config.topic) - 1] = '\0';

    if (config.mqttServer[0] == '\0') snprintf(config.mqttServer, sizeof(config.mqttServer), "%s", MQTT_HOST);
    if (config.topic[0] == '\0') snprintf(config.topic, sizeof(config.topic), "%s", MQTT_TOPIC);
    stripTrailingSlashes(config.topic);
    if (config.serverPort == 0) config.serverPort = MQTT_PORT;
  }
}

void Observer::savePrefs() {
  MyMesh::savePrefs();

#if defined(NRF52_PLATFORM) || defined(STM32_PLATFORM)
  fs->remove(CONFIG_FILE);
  File file = fs->open(CONFIG_FILE, FILE_O_WRITE);
#elif defined(RP2040_PLATFORM)
  File file = fs->open(CONFIG_FILE, "w");
#else
  File file = fs->open(CONFIG_FILE, "w", true);
#endif

  file.write(config.network.mac, 6);
  file.write(config.network.ip, 4);
  file.write(config.network.dns, 4);
  file.write(config.network.gateway, 4);
  file.write(config.network.netmask, 4);

  file.write((uint8_t *)config.mqttServer, 128);
  // Probably may be optimised using a null terminated string instead, writing only required bytes

  uint8_t port[2];

  port[0] = (config.serverPort >> 8) & 0xFF;
  port[1] = config.serverPort & 0xFF;

  file.write(port, 2);
  file.write((uint8_t *)config.username, 64);
  file.write((uint8_t *)config.password, 64);

  file.write((uint8_t *)config.topic, 64);

  uint8_t tls = config.useTLS ? 1 : 0;
  file.write(&tls, 1);

  file.close();
}

void Observer::handleCommand(uint32_t sender_timestamp, char *command, char *reply) {

  while (*command == ' ') {
    command++;
  }
  reply[0] = '\0';

  char *arg;

  // MQTT config
  if (matchCmd(command, "mqttget") != NULL) {
    // Includes live state so a deployed node can be diagnosed over the CLI
    // without a debug build. puberr vs qdrop distinguishes "the broker rejected
    // the send" from "the outage outlasted the queue" - different problems.
    // `user` is dropped in favour of auth=yes/no: reply is only 160 bytes and
    // was already at risk of truncation (-Wformat-truncation).
    // host/topic are bounded explicitly: reply is 160 bytes and the fixed text
    // plus counters already takes ~98, so an unbounded host would push the tail
    // out and silently drop puberr/qdrop - the two fields worth reading. Better
    // to abbreviate the host than to lose the counters.
#if defined(OBSERVER_TLS) && OBSERVER_TLS
    const int host_max = 32;
    const char *tls = config.useTLS ? " tls=on" : " tls=off";
#else
    const int host_max = 36;
    const char *tls = "";
#endif
    snprintf(reply, 160,
             "mqtt host=%.*s:%u%s topic=%.24s auth=%s conn=%s state=%d q=%u/%u puberr=%lu qdrop=%lu", host_max,
             config.mqttServer, config.serverPort, tls, config.topic,
             strlen(config.username) > 0 ? "yes" : "no",
             isConnected() ? "up" : (brokerRefusal() != NULL ? "refused" : "down"),
             mqttClient.state(), (unsigned)_q_count, (unsigned)OBSERVER_QUEUE_LEN,
             (unsigned long)n_publish_errors, (unsigned long)n_queue_drops);
    return;
  }
  if ((arg = matchCmd(command, "mqttset host")) != NULL) {
    if (*arg == '\0') {
      snprintf(reply, 160, "ERR usage: mqttset host <hostname>");
      return;
    }
    if (brokerIsPublic(arg)) {
      snprintf(reply, 160, "ERR public broker refused");
      return;
    }
    copyArg(config.mqttServer, sizeof(config.mqttServer), arg);
    snprintf(reply, 160, "OK host=%s", config.mqttServer);
    savePrefs();
    reloadMQTT();
    return;
  }
  if ((arg = matchCmd(command, "mqttset port")) != NULL) {
    int p = atoi(arg);
    if (p <= 0 || p > 65535) {
      snprintf(reply, 160, "ERR invalid port");
      return;
    }
    config.serverPort = (uint16_t)p;
    snprintf(reply, 160, "OK port=%u", config.serverPort);
    savePrefs();
    reloadMQTT();
    return;
  }
#if defined(OBSERVER_TLS) && OBSERVER_TLS
  if ((arg = matchCmd(command, "mqttset tls")) != NULL) {
    const bool on = strcmp(arg, "on") == 0;
    if (!on && strcmp(arg, "off") != 0) {
      snprintf(reply, 160, "ERR usage: mqttset tls on|off");
      return;
    }
    config.useTLS = on;
    snprintf(reply, 160, "OK tls=%s port=%u%s", arg, config.serverPort, on ? " (broker certificate not checked)" : "");
    savePrefs();
    reloadMQTT();
    return;
  }
#endif
  if ((arg = matchCmd(command, "mqttset user")) != NULL) {
    copyArg(config.username, sizeof(config.username), arg); // empty = anonymous
    snprintf(reply, 160, "OK user=%s", config.username);
    savePrefs();
    reloadMQTT();
    return;
  }
  if ((arg = matchCmd(command, "mqttset pass")) != NULL) {
    copyArg(config.password, sizeof(config.password), arg);
    snprintf(reply, 160, "OK password set (%u chars)", (unsigned)strlen(config.password));
    savePrefs();
    reloadMQTT();
    return;
  }
  if ((arg = matchCmd(command, "mqttset topic")) != NULL) {
    if (*arg == '\0') {
      snprintf(reply, 160, "ERR usage: mqttset topic <root>");
      return;
    }
    copyArg(config.topic, sizeof(config.topic), arg);
    stripTrailingSlashes(config.topic);
    snprintf(reply, 160, "OK topic=%s", config.topic);
    savePrefs();
    reloadMQTT();
    return;
  }

  // Network config
  if (matchCmd(command, "netget") != NULL) {
    char ipb[16], maskb[16], gwb[16], dnsb[16];
    formatIPv4(ipb, config.network.ip);
    formatIPv4(maskb, config.network.netmask);
    formatIPv4(gwb, config.network.gateway);
    formatIPv4(dnsb, config.network.dns);
    snprintf(reply, 160, "net mode=%s ip=%s mask=%s gw=%s dns=%s",
             isAllZero(config.network.ip, 4) ? "DHCP" : "STATIC", ipb, maskb, gwb, dnsb);
    return;
  }
  if (matchCmd(command, "netset dhcp") != NULL) {
    memset(config.network.ip, 0, 4);
    memset(config.network.dns, 0, 4);
    memset(config.network.gateway, 0, 4);
    memset(config.network.netmask, 0, 4);
    snprintf(reply, 160, "OK DHCP - applies at next boot");
    savePrefs();
    reloadMQTT();
    return;
  }
  if ((arg = matchCmd(command, "netset ip")) != NULL) {
    if (!parseIPv4(arg, config.network.ip)) {
      snprintf(reply, 160, "ERR usage: netset ip <a.b.c.d>");
      return;
    }
    snprintf(reply, 160, "OK ip set - applies at next boot");
    savePrefs();
    reloadMQTT();
    return;
  }
  if ((arg = matchCmd(command, "netset mask")) != NULL) {
    if (!parseIPv4(arg, config.network.netmask)) {
      snprintf(reply, 160, "ERR usage: netset mask <a.b.c.d>");
      return;
    }
    snprintf(reply, 160, "OK mask set - applies at next boot");
    savePrefs();
    reloadMQTT();
    return;
  }
  if ((arg = matchCmd(command, "netset gw")) != NULL) {
    if (!parseIPv4(arg, config.network.gateway)) {
      snprintf(reply, 160, "ERR usage: netset gw <a.b.c.d>");
      return;
    }
    snprintf(reply, 160, "OK gateway set - applies at next boot");
    savePrefs();
    reloadMQTT();
    return;
  }
  if ((arg = matchCmd(command, "netset dns")) != NULL) {
    if (!parseIPv4(arg, config.network.dns)) {
      snprintf(reply, 160, "ERR usage: netset dns <a.b.c.d>");
      return;
    }
    snprintf(reply, 160, "OK dns set - applies at next boot");
    savePrefs();
    reloadMQTT();
    return;
  }
  if (matchCmd(command, "ntpsync") != NULL) {
    int32_t offset = 0;
    if (!syncTimeFromNTP(&offset)) {
      snprintf(reply, 160, "ERR NTP: %s", ntp_error);
    } else if (ntpShouldStep(offset)) {
      snprintf(reply, 160, "OK clock stepped by %+ld s (epoch=%lu)", (long)offset,
               (unsigned long)getRTCClock()->getCurrentTime());
    } else {
      snprintf(reply, 160, "OK clock within %d s of NTP (offset %+ld s), left as is", (int)NTP_STEP_BACK_MIN_S,
               (long)offset);
    }
    return;
  }
  if ((arg = matchCmd(command, "netset mac")) != NULL) {
    if (!parseMAC(arg, config.network.mac)) {
      snprintf(reply, 160, "ERR usage: netset mac <aa:bb:cc:dd:ee:ff>");
      return;
    }
    snprintf(reply, 160, "OK mac set - applies at next boot");
    savePrefs();
    return;
  }

  MyMesh::handleCommand(sender_timestamp, command, reply);
}

void Observer::reloadMQTT() {
  mqttClient.disconnect(); // on the previous client, plain or TLS

  mqttClient.setClient(netClient());
  mqttClient.setServer(config.mqttServer, config.serverPort);

  // The operator just changed the config, so give it a clean slate: retry fast
  // again, and let the next failure print even if it repeats the previous one.
  reconnect_interval = MQTT_RECONNECT_MIN_MS;
  last_logged_mqtt_state = MQTT_CONNECTED;

  connectMQTT();
}
