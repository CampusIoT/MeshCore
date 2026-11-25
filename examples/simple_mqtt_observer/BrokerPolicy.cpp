#include "BrokerPolicy.h"

#include <ctype.h>
#include <stddef.h>
#include <string.h>

static const char *const PUBLIC_BROKERS[] = {
    "test.mosquitto.org",      "broker.hivemq.com",       "broker.mqttdashboard.com", "broker.emqx.io",
    "mqtt.eclipseprojects.io", "iot.eclipse.org",         "public.mqtthq.com",        "public.cloud.shiftr.io",
    "broker.mqtt.cool",        "test.mosca.io",           "mqtt.fluux.io",
};
static const char *const ANONYMOUS_USERS[] = {"", "guest", "public", "anonymous"};

static void normalise(char *dst, size_t dst_size, const char *src) {
  while (*src == ' ') src++;
  size_t n = 0;
  while (src[n] && n < dst_size - 1) {
    dst[n] = (char)tolower((unsigned char)src[n]);
    n++;
  }
  while (n > 0 && (dst[n - 1] == '.' || dst[n - 1] == ' ')) n--;
  dst[n] = '\0';
}

bool brokerIsPublic(const char *host) {
  char h[128];
  normalise(h, sizeof(h), host);
  for (size_t i = 0; i < sizeof(PUBLIC_BROKERS) / sizeof(PUBLIC_BROKERS[0]); i++) {
    if (strcmp(h, PUBLIC_BROKERS[i]) == 0) return true;
  }
  return false;
}

bool brokerUserIsAnonymous(const char *user) {
  char u[64];
  normalise(u, sizeof(u), user);
  for (size_t i = 0; i < sizeof(ANONYMOUS_USERS) / sizeof(ANONYMOUS_USERS[0]); i++) {
    if (strcmp(u, ANONYMOUS_USERS[i]) == 0) return true;
  }
  return false;
}
