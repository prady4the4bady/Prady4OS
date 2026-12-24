/* kernel/crypto/argon2.h: Argon2id (RFC 9106, version 0x13), DDR-1234.
 *
 * Turns a passphrase into a key, slowly and with a lot of memory, so that
 * guessing is expensive. It allocates nothing: the caller supplies the memory,
 * in equal pieces because the page allocator has no piece above 4 MiB. */
#pragma once
#include <stdint.h>
#include "blake2b.h"

typedef struct {
    const uint8_t *pwd;    uint32_t pwdlen;
    const uint8_t *salt;   uint32_t saltlen;    /* at least 8 bytes */
    const uint8_t *secret; uint32_t secretlen;  /* may be empty */
    const uint8_t *ad;     uint32_t adlen;      /* associated data, may be empty */
    uint32_t passes, lanes;                     /* at least 1 each */
    uint32_t kib;                               /* at least 8 for each lane */
    uint64_t *const *piece;                     /* the memory: `pieces` pieces */
    uint32_t pieces, piece_kib;                 /* of `piece_kib` KiB each */
} argon2_in;

/* The working area: about 6 KiB, too much for a kernel stack. */
typedef struct {
    uint64_t r[128], z[128];        /* of the compression function */
    uint64_t in[128], pick[128];    /* which blocks to use, where that is fixed */
    uint8_t  bytes[1024];
    uint8_t  h0[72], v[64], le[8];
    blake2b_ctx h;
} argon2_work;

/* Writes outlen (4 to 64) bytes and returns 0. Returns -1 for settings that are
 * not allowed; nothing has been written then. The memory that was used and the
 * working area are zero afterwards. */
int argon2id(const argon2_in *a, uint8_t *out, uint32_t outlen, argon2_work *w);
