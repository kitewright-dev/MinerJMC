/* MinerJMC - SHA-256d engines (scalar, AVX2 x8, x86 SHA-NI, ARMv8 SHA2) */
#ifndef SHA256_H
#define SHA256_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef enum { ALGO_SCALAR = 0, ALGO_AVX2, ALGO_SHANI, ALGO_ARM_SHA2, ALGO_COUNT } algo_t;

/* Per-job precomputed state for scanning nonces of one 80-byte header. */
typedef struct {
    uint32_t mid[8];      /* SHA-256 midstate after header bytes 0..63            */
    uint32_t tail[3];     /* big-endian words of header bytes 64..75               */
    uint32_t target[8];   /* 256-bit target as little-endian words ([7] = top)     */
} work_t;

void        work_init(work_t *w, const uint8_t hdr[80], const uint32_t target[8]);
bool        algo_supported(algo_t a);
algo_t      algo_best(void);
const char *algo_name(algo_t a);
int         algo_parse(const char *s);                 /* -1 if unknown */

/* Scan [start, start+count). Returns 1 and sets *nonce_out on the first nonce
 * that meets the target; *done_out is the number of hashes performed. */
int  scan_range(algo_t a, const work_t *w, uint32_t start, uint32_t count,
                uint32_t *nonce_out, uint64_t *done_out);

/* Helpers */
void sha256d(const uint8_t *data, size_t len, uint8_t out[32]);
int  hash_meets_target(const uint8_t hash[32], const uint32_t target[8]);
void diff_to_target(uint32_t target[8], double diff);
void header_hash_with_nonce(const uint8_t hdr[80], uint32_t nonce, uint8_t out[32]);
#endif
