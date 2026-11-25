#pragma once

// Which MQTT brokers an observer may use. No Arduino dependency.

// True for the public brokers this firmware knows of, by name. The observer never
// connects to one: anybody there could publish on its command topic and read what
// it answers. A name list, so an IP address or an alias of such a broker passes.
// The fwupdate sender script holds the same list.
bool brokerIsPublic(const char *host);

// True for the user names that stand for "no account": empty, guest, public, anonymous.
bool brokerUserIsAnonymous(const char *user);
