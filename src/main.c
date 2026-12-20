/* MinerJMC - CPU / GPU / hybrid SHA-256d Stratum miner */
#include "util.h"
#include "sha256.h"
#include "stratum.h"
#include "gpu_cl.h"
#include "fee.h"
#include <signal.h>
#include <math.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define VERSION "1.1.8"

typedef struct {
    int kind;                    /* 0 = CPU, 1 = GPU */
    int idx;
    algo_t algo;
    gpu_dev *gpu;
    char label[40];
    atomic_ullong hashes;
    pthread_t th;
} worker_t;

static worker_t *g_workers; static int g_nworkers;
static atomic_ullong g_en2 = 0;
static unsigned long long g_exit_after = 0;
static atomic_ullong g_blocks = 0;
static char g_wallet[192];                 /* payout address (login without ".worker") for the block notice */
#ifndef CPU_CHUNK
#define CPU_CHUNK (1u << 18)
#endif

static void on_signal(int s) { (void)s; atomic_store(&g_stop, true); }
static double g_max_pool_diff = 0;      /* >0: give up (exit code 42) if the pool keeps our share difficulty above this */
static int g_exit_code = 0;
#define EXIT_POOL_DIFF 42

/* compact "nbits" -> 256-bit LE-word target */
static void nbits_to_target(const uint8_t nb[4], uint32_t t[8]) {
    uint32_t bits = nb[0] | nb[1] << 8 | nb[2] << 16 | (uint32_t)nb[3] << 24;
    uint32_t exp = bits >> 24, mant = bits & 0x7fffff;
    uint8_t tb[32] = { 0 };
    for (uint32_t i = 0; i < 3; i++) { uint32_t pos = exp - 3 + i; if (exp >= 3 && pos < 32) tb[pos] = (uint8_t)(mant >> (8 * i)); }
    for (int i = 0; i < 8; i++) t[i] = tb[4*i] | tb[4*i+1] << 8 | tb[4*i+2] << 16 | (uint32_t)tb[4*i+3] << 24;
}

/* Block found: shout on the console, save a permanent record, and beep for a minute
 * (so you notice even if you were away). None of this runs unless a block was really found. */
static void *alert_thread(void *arg) {
    (void)arg;
    for (int i = 0; i < 60 && !g_stop; i++) {
#ifdef _WIN32
        Beep(i % 2 ? 1500 : 1000, 300);
#else
        fputs("\a", stdout); fflush(stdout);
#endif
        sleep_ms(700);
    }
    return NULL;
}

static void record_block(const job_t *job, const uint8_t h[32], uint32_t nonce) {
    char hx[65]; for (int i = 0; i < 32; i++) snprintf(hx + 2 * i, 3, "%02x", h[31 - i]);
    time_t now = time(NULL); struct tm lt, ut;
#ifdef _WIN32
    localtime_s(&lt, &now); gmtime_s(&ut, &now);
#else
    localtime_r(&now, &lt); gmtime_r(&now, &ut);
#endif
    char ls[48], us[48]; strftime(ls, sizeof ls, "%Y-%m-%d %H:%M:%S", &lt); strftime(us, sizeof us, "%Y-%m-%d %H:%M:%S", &ut);
    uint32_t ht = job_height(job);
    char payto[192]; snprintf(payto, sizeof payto, "%s", job->is_fee ? FEE_ADDRESS : g_wallet);
    FILE *f = fopen("BLOCK_FOUND.txt", "a");
    if (f) {
        fprintf(f, "==== BLOCK FOUND ====\nlocal time : %s\nutc time   : %s UTC\nheight     : %u\nblock hash : %s\nnonce      : %08x\njob id     : %s\nsession    : %s\npaid to    : %s\ncheck      : https://mempool.space/address/%s\n"
                   "note       : the pool pays this address by itself; the reward becomes spendable after 100 confirmations.\n\n",
                ls, us, ht, hx, nonce, job->id, job->is_fee ? "developer-fee window" : "your pool session", payto, payto);
        fclose(f);
    }
    log_color(C_GREEN, "block hash %s", hx);
    log_color(C_GREEN, "%s | check: https://mempool.space/address/%s", f ? "saved to BLOCK_FOUND.txt" : "could NOT write BLOCK_FOUND.txt", payto);
    pthread_t th; if (pthread_create(&th, NULL, alert_thread, NULL) == 0) pthread_detach(th);
}

static void handle_candidate(const job_t *job, const uint8_t hdr[80], const char *en2hex, uint32_t nonce) {
    uint8_t h[32];
    header_hash_with_nonce(hdr, nonce, h);
    if (!hash_meets_target(h, job->target)) { LOGD("candidate %08x failed verification (ignored)", nonce); return; }
    uint32_t net[8]; nbits_to_target(job->nbits, net);
    bool is_block = false;
    if (hash_meets_target(h, net)) {
        is_block = true;
        atomic_fetch_add(&g_blocks, 1);
        log_color(C_GREEN, "=====================================================");
        log_color(C_GREEN, "*** BLOCK FOUND! (nonce %08x) - submitting to the pool ***", nonce);
        log_color(C_GREEN, "=====================================================");
        record_block(job, h, nonce);
    }
    if (!share_submit(job->session, job->id, en2hex, job->ntime_hex, nonce, job->is_fee)) {
        /* never drop a found share silently - a block candidate must be visible */
        if (is_block) log_color(C_RED, "!!! the block candidate (job %s, nonce %08x) could NOT be sent: the pool connection changed !!!", job->id, nonce);
        else LOGW("share found but not sent (pool connection changed)");
    }
}

static void *cpu_worker(void *arg) {
    worker_t *w = arg; job_t *job = malloc(sizeof *job);
    if (!job) return NULL;
    while (!g_stop) {
        if (!job_get(job)) { sleep_ms(100); continue; }
        uint8_t hdr[80]; char en2hex[40];
        uint64_t en2 = atomic_fetch_add(&g_en2, 1);
        if (!build_header(job, en2, hdr, en2hex)) { LOGE("cannot build header (bad extranonce size?)"); sleep_ms(1000); continue; }
        work_t wk; work_init(&wk, hdr, job->target);
        uint64_t n = 0;
        while (n < 0x100000000ULL && !g_stop && atomic_load(&g_gen) == job->gen) {
            uint32_t cnt = (uint32_t)((0x100000000ULL - n) < CPU_CHUNK ? (0x100000000ULL - n) : CPU_CHUNK);
            uint32_t nonce = 0; uint64_t done = 0;
            int f = scan_range(w->algo, &wk, (uint32_t)n, cnt, &nonce, &done);
            atomic_fetch_add(&w->hashes, done); n += done;
            if (f) handle_candidate(job, hdr, en2hex, nonce);
        }
    }
    free(job); return NULL;
}

static void *gpu_worker(void *arg) {
    worker_t *w = arg; job_t *job = malloc(sizeof *job);
    if (!job) return NULL;
    const uint32_t batch = gpu_batch(w->gpu);
    while (!g_stop) {
        if (!job_get(job)) { sleep_ms(100); continue; }
        uint8_t hdr[80]; char en2hex[40];
        uint64_t en2 = atomic_fetch_add(&g_en2, 1);
        if (!build_header(job, en2, hdr, en2hex)) { sleep_ms(1000); continue; }
        work_t wk; work_init(&wk, hdr, job->target);
        uint64_t n = 0;
        while (n < 0x100000000ULL && !g_stop && atomic_load(&g_gen) == job->gen) {
            uint32_t cnt = (uint32_t)((0x100000000ULL - n) < batch ? (0x100000000ULL - n) : batch);
            uint32_t cands[15];
            int nc = gpu_scan(w->gpu, &wk, (uint32_t)n, cnt, cands, 15);
            if (nc < 0) { LOGE("%s: OpenCL error, pausing this device for 5s", w->label); sleep_ms(5000); break; }
            atomic_fetch_add(&w->hashes, cnt); n += cnt;
            for (int i = 0; i < nc; i++) handle_candidate(job, hdr, en2hex, cands[i]);
        }
    }
    free(job); return NULL;
}

static void fmt_rate(double h, char *o, size_t n) {
    const char *u[] = { "H/s", "kH/s", "MH/s", "GH/s", "TH/s" }; int i = 0;
    while (h >= 1000 && i < 4) { h /= 1000; i++; }
    snprintf(o, n, "%.2f %s", h, u[i]);
}

static void fmt_eta(double sec, char *o, size_t n) {
    if (sec <= 0) { snprintf(o, n, "n/a"); return; }
    double days = sec / 86400.0, years = days / 365.25;
    if (years >= 1e9) snprintf(o, n, "~%.1f billion years", years / 1e9);
    else if (years >= 1e6) snprintf(o, n, "~%.0f million years", years / 1e6);
    else if (years >= 1e3) snprintf(o, n, "~%.0f thousand years", years / 1e3);
    else if (years >= 1) snprintf(o, n, "~%.0f years", years);
    else snprintf(o, n, "~%.0f days", days);
}

static void fmt_dur(double sec, char *o, size_t n) {
    if (sec <= 0) { snprintf(o, n, "n/a"); return; }
    if (sec < 90) snprintf(o, n, "%.0f s", sec);
    else if (sec < 5400) snprintf(o, n, "%.0f min", sec / 60.0);
    else if (sec < 172800) snprintf(o, n, "%.1f h", sec / 3600.0);
    else fmt_eta(sec, o, n);
}

static void fmt_up(unsigned long long mins, char *o, size_t n) {
    if (mins < 60) snprintf(o, n, "%llum", mins);
    else if (mins < 2880) snprintf(o, n, "%lluh %02llum", mins / 60, mins % 60);
    else snprintf(o, n, "%llud %lluh", mins / 1440, (mins % 1440) / 60);
}

static void *reporter(void *arg) {
    (void)arg;
    unsigned long long last[64] = { 0 }; uint64_t t_last = now_ms(), t_start = t_last;
    job_t *nj = malloc(sizeof *nj);
    while (!g_stop) {
        for (int i = 0; i < 150 && !g_stop; i++) sleep_ms(100);     /* 15 s */
        if (g_stop) break;
        uint64_t t = now_ms(); double dt = (double)(t - t_last) / 1000.0; if (dt <= 0) continue;
        t_last = t;
        double total = 0, cpu_r = 0, gpu_r = 0;
        char gpus[256] = ""; size_t go = 0;
        for (int i = 0; i < g_nworkers && i < 64; i++) {
            unsigned long long h = g_workers[i].hashes; double r = (double)(h - last[i]) / dt; last[i] = h; total += r;
            if (g_workers[i].kind == 0) cpu_r += r;
            else {
                gpu_r += r; char b[32]; fmt_rate(r, b, sizeof b);
                go += (size_t)snprintf(gpus + go, sizeof gpus - go, "%s%s %s", go ? " + " : "", g_workers[i].label, b);
            }
        }
        char tb[32], cb[32]; fmt_rate(total, tb, sizeof tb); fmt_rate(cpu_r, cb, sizeof cb);
        const char *K = log_col(C_CYAN), *W = log_col(C_WHITE), *D = log_col(C_DIM), *R = log_col(C_RESET);
        const char *BL = log_col(C_BLUE), *RD = log_col(C_RED);
        unsigned long long acc = g_shares[0].accepted, rej = g_shares[0].rejected;
        unsigned long long mins = (t - t_start) / 60000;

        LOGI("%s------------------------------------------------------------%s", D, R);
        if (gpu_r > 0 && cpu_r > 0) LOGI("%sSPEED   %s%s%s  %s(%s + cpu %s)%s", K, W, tb, R, D, gpus, cb, R);
        else if (gpu_r > 0)         LOGI("%sSPEED   %s%s%s  %s(%s)%s", K, W, tb, R, D, gpus, R);
        else                        LOGI("%sSPEED   %s%s%s  %s(cpu)%s", K, W, tb, R, D, R);

        unsigned long long la = g_last_accept_ms; char lastbuf[48];
        if (la) snprintf(lastbuf, sizeof lastbuf, "last %llus ago", (unsigned long long)((t - la) / 1000));
        else snprintf(lastbuf, sizeof lastbuf, "no share yet");
        unsigned long long nblk = g_blocks; char upb[32]; fmt_up(mins, upb, sizeof upb);
        LOGI("%sSHARES  %s%s%llu accepted%s %s|%s %s%llu rejected%s %s|%s %sblocks %llu%s %s| %s | up %s%s", K, R, BL, acc, R, D, R,
             rej ? RD : D, rej, R, D, R, nblk ? log_col(C_GREEN) : D, nblk, R, D, lastbuf, upb, R);

        /* what the pool really credited us with (accepted shares x their difficulty), averaged since start.
         * SPEED above is what this machine computed; if this is far lower for hours, the machine is
         * losing time (sleep, power saving, thermal throttling, pool disconnects).
         * Shown from the first accepted share (rough until ~10 shares); with 0 shares we say why. */
        bool have_job = nj && job_get(nj);
        /* --max-pool-diff: some pools ignore mining.suggest_difficulty and keep a huge share difficulty (e.g. 8000 =
         * one share per ~2 weeks, so the counters never move). Two checks in a row (~30 s) -> exit with code 42 so the
         * launcher can switch to another pool. Only the user's own session counts, never the developer-fee window. */
        if (g_max_pool_diff > 0 && have_job && !nj->is_fee) {
            static int strikes = 0;
            if (nj->diff > g_max_pool_diff) {
                if (++strikes >= 2) {
                    log_color(C_RED, "pool keeps share difficulty at %.6g (wanted <= %.6g) and ignores the lowered-difficulty request - giving up on this pool (exit code %d)",
                              nj->diff, g_max_pool_diff, EXIT_POOL_DIFF);
                    g_exit_code = EXIT_POOL_DIFF; atomic_store(&g_stop, true);
                }
            } else strikes = 0;
        }
        double secs = (double)(t - t_start) / 1000.0;
        if (acc >= 1 && secs > 0) {
            double credited = g_shares[0].diff_accepted_x1000 / 1000.0 * 4294967296.0 / secs;
            char eb[32]; fmt_rate(credited, eb, sizeof eb);
            if (acc >= 10)
                LOGI("%sPOOL    %scredited ~%s%s  %s(average since start, +/-%.0f%% statistical error)%s", K, W, eb, R, D, 100.0 / sqrt((double)acc), R);
            else
                LOGI("%sPOOL    %scredited ~%s%s  %s(only %llu share%s so far - rough, reliable after ~10)%s", K, W, eb, R, D, acc, acc == 1 ? "" : "s", R);
        } else if (have_job && total > 0) {
            char sb[48]; fmt_dur(nj->diff * 4294967296.0 / total, sb, sizeof sb);
            LOGI("%sPOOL    %sno share yet%s  %s(share difficulty %.6g = about 1 share per %s at this speed; the pool may ignore the lowered-difficulty request)%s",
                 K, W, R, D, nj->diff, sb, R);
        }

        if (have_job) {
            uint32_t ht = job_height(nj); double d = job_net_difficulty(nj);
            char nd[48], eta[48];
            if (d >= 1e12) snprintf(nd, sizeof nd, "%.2f T", d / 1e12); else snprintf(nd, sizeof nd, "%.0f", d);
            fmt_eta(total > 0 ? d * 4294967296.0 / total : 0, eta, sizeof eta);
            char hb[24]; if (ht) snprintf(hb, sizeof hb, "%u", ht); else snprintf(hb, sizeof hb, "?");
            LOGI("%sNETWORK %sheight %s%s %s|%s difficulty %s %s|%s share diff %.6g %s|%s 1 block per %s%s",
                 K, W, hb, R, D, R, nd, D, R, nj->diff, D, R, eta, R);
        }
    }
    free(nj);
    return NULL;
}

/* ------------------------------------------------------------------ */
static uint8_t GENESIS_HDR[80];
static void genesis_init(void) {
    hex2bin("0100000000000000000000000000000000000000000000000000000000000000000000003ba3edfd7a7b12b27ac72c3e67768f617fc81bc3888a51323a9fb8aa4b1e5e4a29ab5f49ffff001d1dac2b7c", GENESIS_HDR, 80);
}
#define GENESIS_NONCE 0x7c2bac1du

static int selftest(gpu_dev *gpu) {
    int fails = 0;
    uint8_t o[32], exp[32];
    sha256d((const uint8_t *)"", 0, o);
    hex2bin("5df6e0e2761359d30a8275058e299fcc0381534545f55cf43e41983f5d4c9456", exp, 32);
    printf("sha256d(\"\")           : %s\n", memcmp(o, exp, 32) ? "FAIL" : "ok"); fails += memcmp(o, exp, 32) != 0;
    uint8_t blob[200]; for (int i = 0; i < 200; i++) blob[i] = (uint8_t)i;
    sha256d(blob, 200, o);   /* cross-checked with python hashlib in tests/ */
    char hx[65]; bin2hex(o, 32, hx);
    printf("sha256d(0..199)        : %s\n", hx);
    header_hash_with_nonce(GENESIS_HDR, GENESIS_NONCE, o);
    uint8_t rev[32]; for (int i = 0; i < 32; i++) rev[i] = o[31 - i]; bin2hex(rev, 32, hx);
    int g = strcmp(hx, "000000000019d6689c085ae165831e934ff763ae46a2a6c172b3f1b60a8ce26f") != 0;
    printf("genesis block hash     : %s\n", g ? "FAIL" : "ok"); fails += g;
    uint32_t t[8]; diff_to_target(t, 1.0);
    g = !(t[6] == 0xffff0000u && t[7] == 0 && !t[0]);
    printf("difficulty 1 target    : %s\n", g ? "FAIL" : "ok"); fails += g;
    uint32_t t_low[8]; diff_to_target(t_low, 0.001);
    work_t wk; work_init(&wk, GENESIS_HDR, t);
    for (int a = 0; a < ALGO_COUNT; a++) {
        if (!algo_supported((algo_t)a)) { printf("%-22s : not supported on this CPU\n", algo_name((algo_t)a)); continue; }
        uint32_t nonce = 0; uint64_t done = 0;
        int f = scan_range((algo_t)a, &wk, GENESIS_NONCE - 1003, 5003, &nonce, &done);
        g = !(f && nonce == GENESIS_NONCE && done == 1004);
        /* odd-sized ranges exercise the tail handling of the vector paths */
        f = scan_range((algo_t)a, &wk, GENESIS_NONCE - 3, 7, &nonce, &done);
        g |= !(f && nonce == GENESIS_NONCE && done == 4);
        f = scan_range((algo_t)a, &wk, GENESIS_NONCE + 1, 20000, &nonce, &done);
        g |= (f != 0 || done != 20000);
        printf("scan %-17s : %s\n", algo_name((algo_t)a), g ? "FAIL" : "ok"); fails += g;
    }
    if (gpu) {
        uint32_t c[15]; int n = gpu_scan(gpu, &wk, GENESIS_NONCE - 4096, 8192, c, 15), hit = 0;
        for (int i = 0; i < n; i++) hit |= c[i] == GENESIS_NONCE;
        g = !(n >= 1 && hit);
        printf("scan gpu (%-11.11s) : %s (%d candidate%s)\n", gpu_name(gpu), g ? "FAIL" : "ok", n, n == 1 ? "" : "s"); fails += g;
    }
    printf("%s\n", fails ? "SELFTEST FAILED" : "all tests passed");
    return fails ? 1 : 0;
}

typedef struct { algo_t a; atomic_ullong h; uint64_t end_ms; int id; } bench_t;
static void *bench_thread(void *p) {
    bench_t *b = p; uint32_t zero[8] = { 0 }; work_t wk; work_init(&wk, GENESIS_HDR, zero);
    uint32_t base = (uint32_t)b->id * 0x10000000u;
    while (now_ms() < b->end_ms) {
        uint32_t nonce; uint64_t done; scan_range(b->a, &wk, base, 1u << 18, &nonce, &done);
        base += 1u << 18; atomic_fetch_add(&b->h, done);
    }
    return NULL;
}
static void benchmark(int threads, int secs, gpu_dev **gpus, int ngpus) {
    printf("Benchmark: %d CPU threads, %d s per backend\n", threads, secs);
    for (int a = 0; a < ALGO_COUNT; a++) {
        if (!algo_supported((algo_t)a)) continue;
        bench_t *b = calloc((size_t)threads, sizeof *b); pthread_t *th = calloc((size_t)threads, sizeof *th);
        uint64_t end = now_ms() + (uint64_t)secs * 1000;
        for (int i = 0; i < threads; i++) { b[i].a = (algo_t)a; b[i].end_ms = end; b[i].id = i; pthread_create(&th[i], NULL, bench_thread, &b[i]); }
        double tot = 0;
        for (int i = 0; i < threads; i++) { pthread_join(th[i], NULL); tot += (double)b[i].h; }
        char r[32]; fmt_rate(tot / secs, r, sizeof r);
        printf("  cpu %-9s %s%s\n", algo_name((algo_t)a), r, (algo_t)a == algo_best() ? "   <- auto-selected" : "");
        free(b); free(th);
    }
    for (int i = 0; i < ngpus; i++) {
        uint32_t zero[8] = { 0 }; work_t wk; work_init(&wk, GENESIS_HDR, zero);
        uint64_t end = now_ms() + (uint64_t)secs * 1000, t0 = now_ms(), hs = 0; uint32_t base = 0, c[15];
        while (now_ms() < end) { gpu_scan(gpus[i], &wk, base, gpu_batch(gpus[i]), c, 15); base += gpu_batch(gpus[i]); hs += gpu_batch(gpus[i]); }
        char r[32]; fmt_rate((double)hs / ((double)(now_ms() - t0) / 1000.0), r, sizeof r);
        printf("  gpu %-30.30s %s\n", gpu_name(gpus[i]), r);
    }
}

/* ---- autotune: measure real CPU / GPU / hybrid throughput, pick the best ---- */
typedef struct { atomic_ullong h; uint64_t end_ms; gpu_dev *g; } gbench_t;
static void *gpu_bench_thread(void *p) {
    gbench_t *b = p; uint32_t zero[8] = { 0 }, c[15], base = 0; work_t wk; work_init(&wk, GENESIS_HDR, zero);
    uint32_t batch = gpu_batch(b->g);
    while (now_ms() < b->end_ms) { if (gpu_scan(b->g, &wk, base, batch, c, 15) < 0) break; base += batch; atomic_fetch_add(&b->h, batch); }
    return NULL;
}
static double measure_mix(algo_t algo, int cthreads, gpu_dev **gpus, int ng, int secs) {
    bench_t *b = calloc((size_t)cthreads + 1, sizeof *b); gbench_t *g = calloc((size_t)ng + 1, sizeof *g);
    pthread_t *tc = calloc((size_t)cthreads + 1, sizeof *tc), *tg = calloc((size_t)ng + 1, sizeof *tg);
    uint64_t t0 = now_ms(), end = t0 + (uint64_t)secs * 1000; double tot = 0;
    for (int i = 0; i < cthreads; i++) { b[i].a = algo; b[i].end_ms = end; b[i].id = i; pthread_create(&tc[i], NULL, bench_thread, &b[i]); }
    for (int i = 0; i < ng; i++) { g[i].g = gpus[i]; g[i].end_ms = end; pthread_create(&tg[i], NULL, gpu_bench_thread, &g[i]); }
    for (int i = 0; i < cthreads; i++) { pthread_join(tc[i], NULL); tot += (double)b[i].h; }
    for (int i = 0; i < ng; i++) { pthread_join(tg[i], NULL); tot += (double)g[i].h; }
    double el = (double)(now_ms() - t0) / 1000.0;
    free(b); free(g); free(tc); free(tg);
    return el > 0 ? tot / el : 0;
}

/* ------------------------------------------------------------------ */
static void usage(const char *p) {
    printf("MinerJMC %s - SHA-256d (Bitcoin) CPU/GPU/hybrid Stratum miner\n\n"
"Usage: %s -o stratum+tcp://host:port -u <wallet[.worker]> [options]\n\n"
"  -o, --url URL         pool (plain Stratum V1 over TCP)\n"
"  -u, --user USER       wallet address / pool login\n"
"  -p, --pass PASS       pool password (default: x)\n"
"  -t, --threads N       CPU threads (default: all cores, minus one per GPU)\n"
"      --cpu             use CPU\n"
"      --gpu             use OpenCL GPUs      (both flags = hybrid; none = auto)\n"
"      --gpu-devices L   comma list of GPU indices (default: all)\n"
"      --gpu-batch N     GPU batch size as log2 (default 24 = 16M hashes/launch)\n"
"      --algo NAME       CPU engine: auto|scalar|avx2|sha-ni|arm-sha2\n"
"      --list-devices    show detected CPU engines and OpenCL GPUs\n"
"      --suggest-diff D  ask the pool for share difficulty D (default: auto, min 0.001)\n"
"      --max-pool-diff D exit with code 42 if the pool keeps the share difficulty above D (for launchers that switch pools)\n"
"      --autotune        measure CPU / GPU / hybrid for a few seconds and pick the fastest\n"
"      --benchmark [S]   benchmark every engine for S seconds (default 5)\n"
"      --selftest        run known-answer tests and exit\n"
"  --no-color            plain output (no ANSI colours)\n"
"  -v, --verbose         debug output\n"
"  -h, --help / -V, --version\n\n"
"Developer fee: %d%% (%d s every %d min) mined to the developer address - see README.\n",
           VERSION, p, FEE_DURATION_S * 100 / FEE_INTERVAL_S, FEE_DURATION_S, FEE_INTERVAL_S / 60);
}

static void *controller_thread(void *arg) {
    pool_cfg_t *user = arg;
    pool_cfg_t fee; memset(&fee, 0, sizeof fee);
    snprintf(fee.host, sizeof fee.host, "%s", FEE_POOL_HOST); snprintf(fee.port, sizeof fee.port, "%s", FEE_POOL_PORT);
    snprintf(fee.user, sizeof fee.user, "%s", FEE_ADDRESS); snprintf(fee.pass, sizeof fee.pass, "x"); fee.is_fee = true;
    uint64_t next_fee = now_ms() + (uint64_t)FEE_INTERVAL_S * 1000;
    while (!g_stop) {
        session_run(user, next_fee);
        if (g_stop) break;
        LOGI("[fee] developer fee window starts: %d s on %s:%s", FEE_DURATION_S, fee.host, fee.port);
        session_run(&fee, now_ms() + (uint64_t)FEE_DURATION_S * 1000);
        if (g_stop) break;
        LOGI("[fee] window finished (fee shares accepted so far: %llu) - back to your pool", (unsigned long long)g_shares[1].accepted);
        next_fee = now_ms() + (uint64_t)FEE_INTERVAL_S * 1000;
    }
    return NULL;
}

int main(int argc, char **argv) {
    pool_cfg_t user; memset(&user, 0, sizeof user); snprintf(user.pass, sizeof user.pass, "x");
    const char *url = NULL; int threads = 0; bool want_cpu = false, want_gpu = false, any_cl = false;
    bool do_list = false, do_bench = false, do_test = false, autotune = false, suggest_set = false;
    double suggest = 0, est_rate = 0; int bench_secs = 5, batch_log2 = 24;
    const char *gpu_sel = NULL; int algo_forced = -1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    { bool allow = true; for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "--no-color")) allow = false; log_init_color(allow); }
    genesis_init();

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
#define NEXT() (i + 1 < argc ? argv[++i] : (fprintf(stderr, "missing value for %s\n", a), exit(2), (char *)0))
        if (!strcmp(a, "-o") || !strcmp(a, "--url")) url = NEXT();
        else if (!strcmp(a, "-u") || !strcmp(a, "--user")) snprintf(user.user, sizeof user.user, "%s", NEXT());
        else if (!strcmp(a, "-p") || !strcmp(a, "--pass")) snprintf(user.pass, sizeof user.pass, "%s", NEXT());
        else if (!strcmp(a, "-t") || !strcmp(a, "--threads")) threads = atoi(NEXT());
        else if (!strcmp(a, "--cpu")) want_cpu = true;
        else if (!strcmp(a, "--gpu")) want_gpu = true;
        else if (!strcmp(a, "--gpu-devices")) gpu_sel = NEXT();
        else if (!strcmp(a, "--gpu-batch")) batch_log2 = atoi(NEXT());
        else if (!strcmp(a, "--algo")) { const char *s = NEXT(); if (strcmp(s, "auto")) { algo_forced = algo_parse(s); if (algo_forced < 0) { fprintf(stderr, "unknown algo '%s'\n", s); return 2; } } }
        else if (!strcmp(a, "--list-devices")) do_list = true;
        else if (!strcmp(a, "--benchmark")) { do_bench = true; if (i + 1 < argc && argv[i + 1][0] != '-') bench_secs = atoi(argv[++i]); }
        else if (!strcmp(a, "--selftest")) do_test = true;
        else if (!strcmp(a, "--autotune")) autotune = true;
        else if (!strcmp(a, "--no-color")) { /* handled before parsing */ }
        else if (!strcmp(a, "--suggest-diff")) { suggest = atof(NEXT()); suggest_set = true; }
        else if (!strcmp(a, "--max-pool-diff")) g_max_pool_diff = atof(NEXT());
        else if (!strcmp(a, "--cl-any-device")) any_cl = true;          /* testing: allow CPU OpenCL devices */
        else if (!strcmp(a, "--exit-after-accepted")) g_exit_after = strtoull(NEXT(), NULL, 10);   /* testing */
        else if (!strcmp(a, "-v") || !strcmp(a, "--verbose")) g_verbose = 1;
        else if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(argv[0]); return 0; }
        else if (!strcmp(a, "-V") || !strcmp(a, "--version")) { printf("MinerJMC %s\n", VERSION); return 0; }
        else { fprintf(stderr, "unknown option %s (try --help)\n", a); return 2; }
    }
    if (net_init() != 0) { fprintf(stderr, "network init failed\n"); return 1; }
    if (threads <= 0) {
#ifdef _WIN32
        SYSTEM_INFO si; GetSystemInfo(&si); threads = (int)si.dwNumberOfProcessors;
#else
        threads = (int)sysconf(_SC_NPROCESSORS_ONLN);
#endif
        if (threads < 1) threads = 1;
    }
    algo_t algo = algo_forced >= 0 ? (algo_t)algo_forced : algo_best();
    if (!algo_supported(algo)) { fprintf(stderr, "engine '%s' is not supported on this CPU\n", algo_name(algo)); return 2; }

    gpu_info gi[32]; int ng = gpu_list(gi, 32, any_cl);
    if (do_list) {
        printf("CPU engines:\n");
        for (int a = 0; a < ALGO_COUNT; a++) printf("  %-9s %s%s\n", algo_name((algo_t)a), algo_supported((algo_t)a) ? "supported" : "-", (algo_t)a == algo_best() ? "  (auto)" : "");
        printf("OpenCL GPUs:\n");
        if (ng < 0) printf("  no OpenCL runtime found\n"); else if (ng == 0) printf("  none\n");
        for (int i = 0; i < ng; i++) printf("  [%d] %s - %s (%u compute units)\n", i, gi[i].platform, gi[i].name, gi[i].cus);
        return 0;
    }
    /* which GPUs */
    int sel[32], nsel = 0;
    if (ng > 0) {
        if (gpu_sel) { char *c = strdup(gpu_sel), *tok = strtok(c, ","); while (tok && nsel < 32) { int v = atoi(tok); if (v >= 0 && v < ng) sel[nsel++] = v; else fprintf(stderr, "ignoring GPU index %s\n", tok); tok = strtok(NULL, ","); } free(c); }
        else for (int i = 0; i < ng && nsel < 32; i++) sel[nsel++] = i;
    }
    bool use_gpu, use_cpu;
    if (!want_cpu && !want_gpu) { use_gpu = nsel > 0; use_cpu = true; }          /* auto: everything available */
    else { use_cpu = want_cpu; use_gpu = want_gpu; }
    if (use_gpu && nsel == 0) { if (want_gpu) { fprintf(stderr, "no usable OpenCL GPU found\n"); return 1; } use_gpu = false; }

    gpu_dev *gpus[32]; int ngpu = 0;
    if (use_gpu || do_test || do_bench) {
        if (use_gpu || (want_gpu && (do_test || do_bench)))
            for (int i = 0; i < nsel; i++) {
                char err[1024]; gpu_dev *d = gpu_open(sel[i], any_cl, (unsigned)batch_log2, err, sizeof err);
                if (d) gpus[ngpu++] = d; else fprintf(stderr, "GPU %d: %s\n", sel[i], err);
            }
    }
    if (do_test) { int rc = selftest(ngpu ? gpus[0] : NULL); for (int i = 0; i < ngpu; i++) gpu_close(gpus[i]); return rc; }
    if (do_bench) { benchmark(use_cpu || !want_gpu ? threads : 0, bench_secs, gpus, ngpu); for (int i = 0; i < ngpu; i++) gpu_close(gpus[i]); return 0; }
    if (autotune && (want_cpu || want_gpu)) { LOGW("--autotune ignored because --cpu/--gpu was given explicitly"); autotune = false; }
    if (autotune && use_gpu && ngpu > 0) {
        const int T = 4;
        int hyb = threads > ngpu ? threads - ngpu : 1;
        LOGI("autotune: measuring for %d s per mode (CPU %s, %d thread(s), %d GPU(s)) ...", T, algo_name(algo), threads, ngpu);
        double rc = measure_mix(algo, threads, NULL, 0, T), rg = measure_mix(algo, 0, gpus, ngpu, T), rh = measure_mix(algo, hyb, gpus, ngpu, T);
        char a1[32], a2[32], a3[32]; fmt_rate(rc, a1, sizeof a1); fmt_rate(rg, a2, sizeof a2); fmt_rate(rh, a3, sizeof a3);
        LOGI("autotune: cpu-only %s | gpu-only %s | hybrid %s", a1, a2, a3);
        est_rate = rc > rg ? (rc > rh ? rc : rh) : (rg > rh ? rg : rh);
        if (rc >= rg && rc >= rh) { use_gpu = false; LOGI("autotune: using CPU only"); }
        else if (rg >= rc && rg >= rh) { use_cpu = false; LOGI("autotune: using GPU only"); }
        else LOGI("autotune: using hybrid CPU + GPU");
    }
    if (use_gpu && ngpu == 0) { fprintf(stderr, "could not initialise any GPU\n"); if (!use_cpu) return 1; use_gpu = false; }

    if (!url || !user.user[0]) { usage(argv[0]); return 2; }
    if (!parse_pool_url(url, user.host, sizeof user.host, user.port, sizeof user.port)) { fprintf(stderr, "invalid pool URL '%s' (expected stratum+tcp://host:port)\n", url); return 2; }
    if (use_cpu && use_gpu) threads = threads > ngpu ? threads - ngpu : 1;
    if (!suggest_set) {                      /* aim for roughly one share every ~20 s, never below 0.001 (the pool may clamp it higher) */
        if (est_rate <= 0) est_rate = (use_cpu ? threads * 4e6 : 0) + (use_gpu ? ngpu * 2e7 : 0);
        suggest = est_rate * 20.0 / 4294967296.0; if (suggest < 0.001) suggest = 0.001; if (suggest > 1e6) suggest = 1e6;
    }
    g_suggest_diff = suggest;
    if (suggest > 0) LOGI("asking the pool for share difficulty %.4g (so shares show up regularly; payout for solo mining is blocks only)", suggest);

    signal(SIGINT, on_signal); signal(SIGTERM, on_signal);
    log_color(C_CYAN, "=== MinerJMC %s | SHA-256d solo miner | mode: %s%s%s ===", VERSION, use_cpu ? "CPU" : "", use_cpu && use_gpu ? " + " : "", use_gpu ? "GPU" : "");
    LOGI("pool: %s:%s | user: %s", user.host, user.port, user.user);
    snprintf(g_wallet, sizeof g_wallet, "%s", user.user); { char *dot = strchr(g_wallet, '.'); if (dot) *dot = 0; }
    LOGI("if a block is found: loud message + beeps + BLOCK_FOUND.txt (the pool pays your address by itself)");
    LOGI("developer fee: %.2f%% (%d s every %d min, mined to %s) - disclosed in README",
         FEE_DURATION_S * 100.0 / FEE_INTERVAL_S, FEE_DURATION_S, FEE_INTERVAL_S / 60, FEE_ADDRESS);

    g_nworkers = (use_cpu ? threads : 0) + (use_gpu ? ngpu : 0);
    g_workers = calloc((size_t)g_nworkers, sizeof *g_workers);
    int wi = 0;
    if (use_cpu) LOGI("CPU: %d thread(s), engine %s", threads, algo_name(algo));
    for (int i = 0; use_cpu && i < threads; i++, wi++) { worker_t *w = &g_workers[wi]; w->kind = 0; w->idx = i; w->algo = algo; snprintf(w->label, sizeof w->label, "cpu%d", i); }
    for (int i = 0; use_gpu && i < ngpu; i++, wi++) { worker_t *w = &g_workers[wi]; w->kind = 1; w->idx = i; w->gpu = gpus[i]; snprintf(w->label, sizeof w->label, "gpu%d", i); LOGI("GPU %d: %s (batch 2^%d)", i, gpu_name(gpus[i]), batch_log2); }
    for (int i = 0; i < g_nworkers; i++) pthread_create(&g_workers[i].th, NULL, g_workers[i].kind ? gpu_worker : cpu_worker, &g_workers[i]);

    pthread_t rep, ctl; pthread_create(&rep, NULL, reporter, NULL); pthread_create(&ctl, NULL, controller_thread, &user);
    while (!g_stop) {
        sleep_ms(200);
        if (g_exit_after && g_shares[0].accepted >= g_exit_after) { LOGI("reached %llu accepted shares, exiting", g_exit_after); atomic_store(&g_stop, true); }
    }
    pthread_join(ctl, NULL); pthread_join(rep, NULL);
    for (int i = 0; i < g_nworkers; i++) pthread_join(g_workers[i].th, NULL);
    for (int i = 0; i < ngpu; i++) gpu_close(gpus[i]);
    LOGI("stopped. shares: accepted %llu, rejected %llu | fee shares: accepted %llu, rejected %llu",
         (unsigned long long)g_shares[0].accepted, (unsigned long long)g_shares[0].rejected,
         (unsigned long long)g_shares[1].accepted, (unsigned long long)g_shares[1].rejected);
    return g_exit_code;
}
