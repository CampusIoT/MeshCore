#pragma once
// picotls.c includes the POSIX headers of this folder for its logging facility, compiled
// out here (PTLS_HAVE_LOG=0). Single-threaded use: the mutex does nothing.
#include <sys/types.h> // newlib declares pthread_mutex_t
#ifndef PTHREAD_MUTEX_INITIALIZER
#define PTHREAD_MUTEX_INITIALIZER 0
#endif
static inline int pthread_mutex_lock(pthread_mutex_t *m) { (void)m; return 0; }
static inline int pthread_mutex_unlock(pthread_mutex_t *m) { (void)m; return 0; }
