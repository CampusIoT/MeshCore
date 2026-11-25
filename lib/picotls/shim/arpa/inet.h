#pragma once
// Only tells picotls whether a server name is an IP literal. TlsClient never passes one.
static inline int inet_pton(int af, const char *src, void *dst) { (void)af; (void)src; (void)dst; return 0; }
