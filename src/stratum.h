/* MinerJMC - Stratum V1 client and shared job state */
#ifndef STRATUM_H
#define STRATUM_H
#include "util.h"

#define MAX_COINB  2048
#define MAX_BRANCH 64

typedef struct {
    uint64_t gen;                    /* bumps on every new work / invalidation */
    uint32_t session;                /* which connection issued it              */
    bool     is_fee;
    char     id[96];
    uint8_t  prevhash[32];           /* already in header byte order            */
    uint8_t  coinb1[MAX_COINB], coinb2[MAX_COINB];
    size_t   c1, c2;
    uint8_t  branch[MAX_BRANCH][32];
    int      nbranch;
    uint8_t  version[4], nbits[4], ntime[4];   /* header byte order             */
    char     ntime_hex[17];          /* as received, for mining.submit          */
    uint8_t  en1[16]; int en1len; int en2size;
    double   diff;
    uint32_t target[8];
} job_t;

typedef struct {
    char host[256], port[16], user[192], pass[64];
    bool is_fee;
} pool_cfg_t;

typedef struct { atomic_ullong accepted, rejected, submitted; double diff_accepted_x1000; } share_stats_t;
extern share_stats_t g_shares[2];            /* [0] user, [1] developer fee */
extern atomic_ullong g_gen;
extern atomic_ullong g_last_accept_ms;       /* now_ms() of the last accepted user share, 0 = none */
extern double g_suggest_diff;                 /* >0: ask the pool for this share difficulty */

double job_net_difficulty(const job_t *j);   /* from nbits */
uint32_t job_height(const job_t *j);         /* BIP34 height, 0 = unknown */
bool job_get(job_t *out);                    /* false when no valid job */
void job_invalidate(void);
bool build_header(const job_t *j, uint64_t en2, uint8_t hdr[80], char en2hex[40]);
bool share_submit(uint32_t session, const char *job_id, const char *en2hex,
                  const char *ntime_hex, uint32_t nonce, bool is_fee);

/* Runs (and transparently reconnects) a session until deadline_ms (0 = forever)
 * or g_stop. Returns when finished. */
void session_run(const pool_cfg_t *cfg, uint64_t deadline_ms);
bool parse_pool_url(const char *url, char *host, size_t hl, char *port, size_t pl);
#endif
