/* siphash.h - SipHash keyed hash (Aumasson & Bernstein). */
#ifndef KIVI_SIPHASH_H
#define KIVI_SIPHASH_H

#include <stddef.h>
#include <stdint.h>

/* SipHash-2-4: the reference variant, used to check against published vectors. */
uint64_t siphash24(const void *in, size_t len, const uint8_t key[16]);

/* SipHash-1-3: the faster variant used for the keyspace hash table (as in Redis). */
uint64_t siphash13(const void *in, size_t len, const uint8_t key[16]);

#endif
