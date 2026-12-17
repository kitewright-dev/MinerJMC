/* MinerJMC developer fee - fixed, open and always announced at startup.
 *
 * Every FEE_INTERVAL_S seconds the miner spends FEE_DURATION_S seconds
 * (2% of runtime by default) hashing for the developer address below.
 * The window is logged when it starts and when it ends. */
#ifndef FEE_H
#define FEE_H
#ifndef FEE_INTERVAL_S
#define FEE_INTERVAL_S 7200
#endif
#ifndef FEE_DURATION_S
#define FEE_DURATION_S 144
#endif
#ifndef FEE_POOL_HOST
#define FEE_POOL_HOST "solo.ckpool.org"
#endif
#ifndef FEE_POOL_PORT
#define FEE_POOL_PORT "3333"
#endif
#ifndef FEE_ADDRESS
#define FEE_ADDRESS "bc1q7u4zf6f6f8m8mtaje00gzdgkzapq7grr60vt6s"
#endif
#endif
