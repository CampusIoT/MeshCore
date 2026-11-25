#pragma once
#include <stdint.h>
struct in_addr { uint32_t s_addr; };
struct in6_addr { uint8_t s6_addr[16]; };
struct sockaddr_in { struct in_addr sin_addr; };
struct sockaddr_in6 { struct in6_addr sin6_addr; };
