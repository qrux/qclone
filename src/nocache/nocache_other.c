/* nocache_other.c: nothing to turn off here. */
#if !defined(__APPLE__) && !defined(__linux__)
#include "nocache/nocache.h"

void nocache_set(int fd) { (void)fd; }
#endif
