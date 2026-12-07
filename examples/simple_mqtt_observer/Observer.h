/*
 * TODO: ADD BANNER
 */

#include "../simple_repeater/MyMesh.h"

#include <EthernetClient.h>
#include <PubSubClient.h>
#include <RAK13800_W5100S.h>
#include <SPI.h>
#include <Utils.h>
#include <stdlib.h>

#include "FwUpdate.h"

#if defined(OBSERVER_TLS) && OBSERVER_TLS
#include "TlsClient.h"
#endif

// Depth of the deferred publish ring (see Sample below), shared by received and
// transmitted packets. Each slot costs sizeof(Sample) (~276 B). 8 slots covers roughly 10-15 s of broker outage at
// SF8/BW62.5 max-packet rates; beyond that the oldest samples are dropped, which
// is the right trade for an observer - fresh data matters more than a backlog.
#ifndef OBSERVER_QUEUE_LEN
#define OBSERVER_QUEUE_LEN 8
#endif

// Worst-case bytes PubSubClient hands the socket in one write():
//   fixed header (<=5) + 2-byte topic length + topic (<=128) + payload.
// Payload worst case is a 255-byte packet: 510 hex chars, plus the 32-char pub
// key, a 31-char node name, timestamp (with milliseconds)/rssi/snr/length/
// direction and JSON punctuation - about 740 B. Over TLS, 22 bytes of record more. The W5100S socket TX buffer is
// 2048 B (SSIZE), so waiting for this much free space is satisfiable rather than a deadlock.
#ifndef OBSERVER_MAX_WIRE_LEN
#define OBSERVER_MAX_WIRE_LEN 1024
#endif

// Max serialised JSON payload, from the same derivation as above (~740 B worst
// case). snprintf() truncates rather than overruns if that estimate is ever off.
#ifndef OBSERVER_JSON_MAX
#define OBSERVER_JSON_MAX 800
#endif

// Reconnect backoff. A broker that refuses us - wrong credentials, an ACL that
// denies the will topic - fails identically every time, so retrying hard buys
// nothing and costs a console line per attempt. Start at 5 s and double up to
// a minute; a transient outage still recovers quickly, a misconfiguration stops
// drowning every other message on the CLI.
#ifndef MQTT_RECONNECT_MIN_MS
#define MQTT_RECONNECT_MIN_MS 5000
#endif
#ifndef MQTT_RECONNECT_MAX_MS
#define MQTT_RECONNECT_MAX_MS 60000
#endif

// Value of last_logged_mqtt_state outside PubSubClient's own range (-4 to 5).
#define MQTT_STATE_REFUSED (-100)

// PubSubClient's socket timeout, in seconds: how long it waits for each missing
// byte of a packet it has started to read, and for the CONNACK. loop() is frozen
// meanwhile, radio and cable check included. It used to be 10 s; on a healthy
// link the bytes of one packet arrive within milliseconds and the CONNACK within
// a round trip. The TLS handshake has its own bound, TLS_HANDSHAKE_TIMEOUT_MS.
#ifndef MQTT_SOCKET_TIMEOUT_S
#define MQTT_SOCKET_TIMEOUT_S 3
#endif

// How long the Ethernet link must stay down before the observer drops its MQTT
// connection. Shorter cuts are left to TCP, which carries the connection over
// without losing anything. The PHY reports the link back only once it has
// renegotiated with the switch, typically 1 to 3 s after the cable is replugged,
// so 5 s lets a 2 s unplug through.
#ifndef OBSERVER_CABLE_LOSS_MS
#define OBSERVER_CABLE_LOSS_MS 5000
#endif

struct MQTTConfig { // TODO : refactor for ObserverConfig
  /*
  Config detailing Ethernet settings. Currently supports IPv4-type addresses.

  For each array, if all bytes are null, default to automatic mode (i.e. guessing/factory default)
   */
  struct NetworkConfig {
    uint8_t mac[6];
    uint8_t ip[4];
    uint8_t dns[4];
    uint8_t gateway[4];
    uint8_t netmask[4];
  };

  NetworkConfig network;

  char mqttServer[128];
  uint16_t serverPort;

  char username[64];
  char password[64];

  char topic[64];

  bool useTLS; // only acted upon in a build with OBSERVER_TLS
};

class Observer : public MyMesh {
  FILESYSTEM *fs;
  EthernetClient ethClient;
#if defined(OBSERVER_TLS) && OBSERVER_TLS
  TlsClient tlsClient; // over ethClient
#endif
  PubSubClient mqttClient;
  unsigned long last_reconnect_attempt;
  unsigned long last_ntp_attempt;

  // Current backoff between reconnect attempts, in ms. Grows on failure, resets
  // on a successful connect or on a config change via `mqttset`.
  unsigned long reconnect_interval;

  // millis() when an address first appeared, 0 while the link is still coming
  // up. Anchors the NTP window to link-up rather than to boot.
  unsigned long link_up_at;

  // Cable state from the PHY, polled once a second by loop() after link-up.
  // Unplugging the cable does not close the TCP socket: the observer keeps
  // believing it is connected until a keepalive or a publish times out, a minute
  // or more, while the broker has dropped it. Watching the PHY lets loop() drop
  // the connection once the link has been down for OBSERVER_CABLE_LOSS_MS, and
  // reconnect within seconds of the cable coming back.
  unsigned long last_link_check;
  unsigned long link_down_at; // when the PHY first reported no link, valid while link_seen_down
  bool link_seen_down;
  bool cable_ok; // false once the link has been down for OBSERVER_CABLE_LOSS_MS

  // Time spent in our MQTT callback during the current mqttClient.loop() call, so
  // loop() can tell a slow callback (a fwupdate commit decodes the whole image)
  // from PubSubClient waiting on a packet that stopped arriving.
  unsigned long callback_ms;

  // Last connection-failure state already printed, so an unchanged failure is
  // reported once rather than on every retry. Seeded to MQTT_CONNECTED so the
  // first real failure always prints. MQTT_STATE_REFUSED when the broker itself
  // is refused and no connection is attempted.
  int last_logged_mqtt_state;

  bool ntp_done;

  // Why the last NTP attempt failed, for the `ntpsync` reply: over the MQTT CLI
  // the serial log that says it is out of reach.
  char ntp_error[64];

  // Wall clock for the published timestamps, anchored on the last valid NTP
  // reply: UTC was ntp_anchor_secs + ntp_anchor_ms/1000 when millis() read
  // ntp_anchor_millis. The RTC has whole seconds only and is not stepped back
  // for small offsets, so it cannot carry milliseconds; the anchor can, until
  // it ages out (NTP_ANCHOR_MAX_AGE_MS).
  uint32_t ntp_anchor_secs;
  uint32_t ntp_anchor_millis;
  uint16_t ntp_anchor_ms;
  bool ntp_anchor_valid;

  // Packets dropped because publish() failed (broker unreachable at send time).
  uint32_t n_publish_errors;
  // Packets dropped because the ring was full (outage longer than it covers).
  uint32_t n_queue_drops;

  // --- Deferred publish queue -------------------------------------------------
  // logRxRaw(), logRxBadCrc(), logRxNoCrc() and logRxHeaderError() are called from Dispatcher::checkRecv(), logTx()
  // from Dispatcher::loop() when a send completes. Publishing from any is unsafe: EthernetClass::socketSend() spins with NO timeout, first waiting for
  // W5100S TX-buffer space and then for SEND_OK. A hung broker or a stalled TCP
  // connection therefore freezes the whole mesh node - no packet reception, no
  // TX servicing, no watchdog petting - until TCP tears the socket down, which
  // is seconds under RTO backoff. yield() does not run the MeshCore loop.
  //
  // So the hooks only copy the sample into this fixed ring, and loop() does
  // the blocking work. Statically sized: no allocation on the radio path.
  // What a sample is, published as its `direction`.
  enum SampleKind : uint8_t {
    SAMPLE_RX,     // received frame
    SAMPLE_BADRX,  // payload CRC failed: length and signal real, raw holds corrupt bytes
    SAMPLE_NOCRC,  // header says no payload CRC: length and signal real, raw never checked
    SAMPLE_BADHDR, // header CRC failed: no length nor raw, rssi is the channel RSSI
    SAMPLE_TX,     // transmitted by this node: rssi and snr are meaningless
  };

  struct Sample {
    uint32_t timestamp;
    int16_t ms; // milliseconds past `timestamp`, -1 when there is no NTP anchor
    SampleKind kind;
    float rssi;
    float snr;
    uint16_t len;
    uint8_t raw[MAX_TRANS_UNIT];
  };

  Sample _queue[OBSERVER_QUEUE_LEN];
  uint8_t _q_head, _q_tail, _q_count;

  // Scratch buffer for the serialised payload. Single-threaded, reused per
  // publish, so the send path allocates nothing.
  char _json[OBSERVER_JSON_MAX];

  // PubSubClient takes a plain C function pointer for its callback, so we keep a single static pointer to
  // the live instance to route messages back to it.
  static Observer *instance;

  struct MQTTConfig config;

#if defined(OBSERVER_FWUPDATE) && OBSERVER_FWUPDATE
  FwUpdate fwupdate;

  // Routes <topic>/<id>/fwupdate/<name> to `fwupdate` and publishes its status reply.
  // Returns true when the topic was a fwupdate one, handled or deliberately ignored.
  bool handleFwUpdateMessage(const char *topic, const uint8_t *payload, unsigned int length);
#endif

public:
  void logRxRaw(float snr, float rssi, const uint8_t raw[], int len);
  // logRx can be used for MeshCore's packets with a valid header but by default, listens to any packet.
  void logRxBadCrc(float snr, float rssi, const uint8_t raw[], int len);
  void logRxNoCrc(float snr, float rssi, const uint8_t raw[], int len);
  void logRxHeaderError(float channel_rssi);
  void logTx(mesh::Packet *pkt, int len);

  void begin(FILESYSTEM *fs);

  Observer(mesh::MainBoard &board, mesh::Radio &radio, mesh::MillisecondClock &ms, mesh::RNG &rng,
           mesh::RTCClock &rtc, mesh::MeshTables &tables);

  void loop();
  void savePrefs();
  void handleCommand(uint32_t sender_timestamp, char *command, char *reply);

  /* The persisted network settings, for setup() to hand to the Ethernet task before it
   * starts. Bring-up is owned by ethernet_task() alone; this class only stores the config.
   * The Ethernet helpers define file-scope statics and must stay included by the sketch's
   * translation unit only, so the wiring cannot live here. */
  const MQTTConfig::NetworkConfig &getNetworkConfig() const { return config.network; }

private:
  void handleMQTTMessage(char *topic, uint8_t *payload, unsigned int length);

  inline bool isConnected() { return mqttClient.connected(); }

  // What MQTT runs over: ethClient, or TLS on top of it.
  Client &netClient() {
#if defined(OBSERVER_TLS) && OBSERVER_TLS
    if (config.useTLS) return tlsClient;
#endif
    return ethClient;
  }

  bool connectMQTT();
  // Why the configured broker must not be used, or NULL when it may.
  const char *brokerRefusal() const;


  // Query an NTP server over UDP and bring the RTC in line with a validated reply. Called automatically once
  // the network is up (DHCP/static), and via the `ntpsync` command. Returns true when a valid reply arrived,
  // whether or not the clock had to be stepped; `offset` gets server time minus clock time, in seconds.
  bool syncTimeFromNTP(int32_t *offset = nullptr);

  // Current UTC for a published sample: from the NTP anchor with milliseconds when there is one, else the
  // RTC's whole seconds and ms = -1.
  void wallClock(uint32_t &secs, int16_t &ms);

  static void notifyAll(char *topic, uint8_t *payload, unsigned int length) {
    if (Observer::instance != nullptr) {
      const unsigned long start = millis();
      Observer::instance->handleMQTTMessage(topic, payload, length);
      Observer::instance->callback_ms += millis() - start;
    }
  }

  /*
   Attempts to load existing MQTT config from filesystem. In case of failure, use default values when possible
   instead
  */
  void loadConfig();

  /* Called when changing some settings of the MQTT client. Disconnects properly current session and
   * reconnects with new parameters*/
  void reloadMQTT();

  /* Creates JSON status messages, containing last successful connection timestamp, node name and current
   * availability. Writes into a caller-supplied buffer - no Arduino String, so no heap. */
  void getStatusMessage(bool online, char *out, size_t out_size);

  /* Serialise one queued sample as JSON into `out`. Built with snprintf rather than a JSON
   * document: the payload is a fixed flat shape, so a DOM buys nothing and costs the heap.
   * Returns bytes written, excluding the NUL. */
  size_t formatSample(const Sample &s, char *out, size_t out_size);

  /* Claim the ring slot for a new sample, dropping the oldest one when the ring is full. */
  Sample &pushSample();

  /* Queue a received frame: good (SAMPLE_RX), with a failed payload CRC (SAMPLE_BADRX) or with none (SAMPLE_NOCRC). */
  void queueRx(float snr, float rssi, const uint8_t raw[], int len, SampleKind kind);

  /* Serialise and publish at most one queued sample. Called from loop(), where blocking on the
   * socket is acceptable. Returns true if a sample was dequeued (whether or not it published). */
  bool publishNext();
};