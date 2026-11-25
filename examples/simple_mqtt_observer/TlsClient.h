#pragma once

// TLS 1.3 over another Arduino Client, for PubSubClient. One key exchange and one cipher
// suite (TlsCrypto.h), on the picotls protocol core (lib/picotls).
//
// NO CERTIFICATE VALIDATION: the broker's certificate is skipped, so this only protects
// against passive listening. Whoever can sit between the observer and the broker can
// impersonate the broker and read the MQTT password.

#include <Client.h>
#include <picotls.h>

// Bounds the whole handshake. loop() is frozen meanwhile, like for the TCP connect and
// the CONNACK wait.
#ifndef TLS_HANDSHAKE_TIMEOUT_MS
#define TLS_HANDSHAKE_TIMEOUT_MS 5000
#endif

class TlsClient : public Client {
public:
  // Own error codes, next to those of picotls (positive).
  enum { ERR_TIMEOUT = -1, ERR_CLOSED = -2, ERR_RANDOM = -3, ERR_WRITE = -4, ERR_MEMORY = -5 };

  explicit TlsClient(Client &tcp);
  ~TlsClient();

  int connect(IPAddress ip, uint16_t port) override;
  int connect(const char *host, uint16_t port) override;
  size_t write(uint8_t b) override;
  size_t write(const uint8_t *buf, size_t size) override;
  int available() override;
  int read() override;
  int read(uint8_t *buf, size_t size) override;
  int peek() override;
  void flush() override;
  void stop() override;
  uint8_t connected() override;
  operator bool() override;

  // Why the last connection failed or ended, 0 when it did not.
  int lastError() const { return error; }

private:
  Client &tcp;
  ptls_t *tls;
  ptls_buffer_t plain; // decrypted and not read yet, from plain_off
  size_t plain_off;
  int error;
  uint8_t rx[256];
  uint8_t tx[1100]; // one MQTT publish and its record overhead; picotls allocates beyond

  bool handshake(const char *server_name);
  bool sendRaw(const uint8_t *buf, size_t size);
  void decrypt(const uint8_t *buf, size_t size);
  void release();
  size_t pending() const { return plain.off - plain_off; }
};
