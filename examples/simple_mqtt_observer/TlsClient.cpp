#if defined(OBSERVER_TLS) && OBSERVER_TLS

#include "TlsClient.h"

#include "TlsCrypto.h"

#include <Arduino.h>
#include <IPAddress.h>
#include <picotls.h> // LDF does not follow the headers of examples/
#include <string.h>

// Largest handshake message accepted, the certificate chain in practice (a few KB).
// picotls has no limit of its own and would allocate what the peer announces.
#define TLS_MAX_HANDSHAKE_MESSAGE 16384

// EthernetClient::write() sends at most one W5100S socket buffer (2048 B) and reports the
// whole size as written: never hand it more.
#define TLS_TCP_CHUNK 1024

// Required by picotls, which only dates session tickets with it: unused here.
static uint64_t tlsGetTime(ptls_get_time_t *self) {
  (void)self;
  return millis();
}
static ptls_get_time_t tls_get_time = {tlsGetTime};

static ptls_context_t *tlsContext() {
  // Everything left to zero is off: verify_certificate (no validation), tickets, ECH, ...
  static ptls_context_t ctx;
  ctx.random_bytes = tlsRandomBytes;
  ctx.get_time = &tls_get_time;
  ctx.key_exchanges = tls_key_exchanges;
  ctx.cipher_suites = tls_cipher_suites;
  ctx.max_buffer_size = TLS_MAX_HANDSHAKE_MESSAGE;
  return &ctx;
}

TlsClient::TlsClient(Client &tcp) : tcp(tcp), tls(NULL), plain_off(0), error(0) {
  ptls_buffer_init(&plain, (void *)"", 0);
}

TlsClient::~TlsClient() { release(); }

void TlsClient::release() {
  if (tls != NULL) ptls_free(tls);
  tls = NULL;
  ptls_buffer_dispose(&plain);
  ptls_buffer_init(&plain, (void *)"", 0);
  plain_off = 0;
}

int TlsClient::connect(IPAddress ip, uint16_t port) {
  release();
  error = 0;
  if (!tcp.connect(ip, port)) return 0;
  return handshake(NULL) ? 1 : 0;
}

int TlsClient::connect(const char *host, uint16_t port) {
  release();
  error = 0;
  if (!tcp.connect(host, port)) return 0;
  IPAddress ip;
  return handshake(ip.fromString(host) ? NULL : host) ? 1 : 0; // no SNI for an address
}

bool TlsClient::handshake(const char *server_name) {
  const unsigned long start = millis();
  ptls_buffer_t out;
  const uint8_t *rest = NULL;
  size_t rest_len = 0;

  ptls_buffer_init(&out, tx, sizeof(tx));
  tls_random_failed = false;
  tls = ptls_client_new(tlsContext());
  int ret = tls == NULL ? ERR_MEMORY : 0;
  if (ret == 0 && server_name != NULL) ret = ptls_set_server_name(tls, server_name, 0);
  if (ret == 0) ret = ptls_handshake(tls, &out, NULL, NULL, NULL);

  for (;;) {
    if (tls_random_failed) { // keys drawn from nothing: not a byte goes out
      ret = ERR_RANDOM;
      break;
    }
    // The next flight, or the alert that goes with an error.
    if (out.off != 0) {
      const bool sent = sendRaw(out.base, out.off);
      out.off = 0;
      if (!sent && (ret == 0 || ret == PTLS_ERROR_IN_PROGRESS)) ret = ERR_WRITE; // else keep the cause
    }
    if (ret != PTLS_ERROR_IN_PROGRESS) break;

    int n = tcp.available();
    if (n <= 0) {
      if (!tcp.connected()) {
        ret = ERR_CLOSED;
        break;
      }
      if (millis() - start >= TLS_HANDSHAKE_TIMEOUT_MS) {
        ret = ERR_TIMEOUT;
        break;
      }
      delay(1);
      continue;
    }
    n = tcp.read(rx, n < (int)sizeof(rx) ? n : sizeof(rx));
    if (n <= 0) continue;
    size_t consumed = n;
    ret = ptls_handshake(tls, &out, rx, &consumed, NULL);
    rest = rx + consumed; // past the handshake: already application data
    rest_len = n - consumed;
  }
  ptls_buffer_dispose(&out);

  if (ret != 0) {
    stop();
    error = ret;
    return false;
  }
  decrypt(rest, rest_len);
  return error == 0;
}

bool TlsClient::sendRaw(const uint8_t *buf, size_t size) {
  while (size > 0) {
    const size_t n = size < TLS_TCP_CHUNK ? size : TLS_TCP_CHUNK;
    if (tcp.write(buf, n) != n) return false;
    buf += n;
    size -= n;
  }
  return true;
}

void TlsClient::decrypt(const uint8_t *buf, size_t size) {
  while (size > 0 && error == 0) {
    size_t consumed = size;
    error = ptls_receive(tls, &plain, buf, &consumed); // at most one record of application data
    buf += consumed;
    size -= consumed;
  }
}

size_t TlsClient::write(uint8_t b) { return write(&b, 1); }

size_t TlsClient::write(const uint8_t *buf, size_t size) {
  if (tls == NULL || error != 0 || size == 0) return 0;
  ptls_buffer_t out;
  ptls_buffer_init(&out, tx, sizeof(tx));
  int ret = ptls_send(tls, &out, buf, size);
  // A record that went out in part leaves the stream unusable, hence the error on failure.
  if (ret == 0 && !sendRaw(out.base, out.off)) ret = ERR_WRITE;
  ptls_buffer_dispose(&out);
  if (ret != 0) {
    error = ret;
    return 0;
  }
  return size;
}

int TlsClient::available() {
  while (tls != NULL && error == 0 && pending() == 0) {
    int n = tcp.available();
    if (n <= 0) break;
    n = tcp.read(rx, n < (int)sizeof(rx) ? n : sizeof(rx));
    if (n <= 0) break;
    decrypt(rx, n);
  }
  return (int)pending();
}

int TlsClient::read(uint8_t *buf, size_t size) {
  size_t n = available();
  if (n == 0) return tls != NULL && error == 0 ? 0 : -1;
  if (n > size) n = size;
  memcpy(buf, plain.base + plain_off, n);
  plain_off += n;
  if (pending() == 0) plain.off = plain_off = 0;
  return (int)n;
}

int TlsClient::read() {
  uint8_t b;
  return read(&b, 1) == 1 ? b : -1;
}

int TlsClient::peek() { return available() > 0 ? plain.base[plain_off] : -1; }

// EthernetClient::flush() spins until the peer has acknowledged everything: not on a
// stream that has failed, which PubSubClient flushes before it stops it.
void TlsClient::flush() {
  if (error == 0) tcp.flush();
}

// No close_notify: stop() is also how a connection over a dead link is dropped, and
// writing there would block until the W5100S gives up retransmitting. MQTT marks its own
// end with DISCONNECT.
void TlsClient::stop() {
  release();
  tcp.stop();
}

uint8_t TlsClient::connected() {
  if (tls == NULL) return 0;
  return pending() > 0 || (error == 0 && tcp.connected());
}

TlsClient::operator bool() { return tls != NULL; }

#endif
