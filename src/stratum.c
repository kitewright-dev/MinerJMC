#include "stratum.h"
#include "sha256.h"
#include "json.h"
#include <math.h>

share_stats_t g_shares[2];
atomic_ullong g_gen = 0;
atomic_ullong g_last_accept_ms = 0;
double g_suggest_diff = 0;

static pthread_mutex_t g_job_mu = PTHREAD_MUTEX_INITIALIZER;
static job_t  g_job;
static bool   g_job_valid = false;
static atomic_uint g_session_ctr = 0;

typedef struct {
    sock_t s; uint32_t sid; bool is_fee;
    const pool_cfg_t *cfg;
    uint8_t en1[16]; int en1len; int en2size;
    bool subscribed, authorized;
    double diff;
    uint8_t last_prev[32]; bool have_prev;
    job_t cur; bool have_cur;
    atomic_uint next_id;
} conn_t;

static pthread_mutex_t g_conn_mu = PTHREAD_MUTEX_INITIALIZER;
static conn_t *g_conn = NULL;

/* network difficulty from compact nbits (header byte order) */
double job_net_difficulty(const job_t *j) {
    uint32_t bits = j->nbits[0] | j->nbits[1] << 8 | j->nbits[2] << 16 | (uint32_t)j->nbits[3] << 24;
    uint32_t exp = bits >> 24, mant = bits & 0x7fffff;
    if (!mant) return 0;
    return (65535.0 / (double)mant) * pow(256.0, (double)29 - (double)exp);
}

/* block height from the BIP34 push at the start of the coinbase scriptSig; 0 = unknown */
uint32_t job_height(const job_t *j) {
    /* coinb1: version(4) vin_count(1) prevout(36) scriptlen(1) push_len(1) height(LE) */
    if (j->c1 < 44) return 0;
    if (j->coinb1[4] != 1 || j->coinb1[41] >= 0xfd) return 0;
    unsigned n = j->coinb1[42];
    if (n < 1 || n > 4 || (size_t)43 + n > j->c1) return 0;
    uint32_t h = 0; for (unsigned i = 0; i < n; i++) h |= (uint32_t)j->coinb1[43 + i] << (8 * i);
    return h;
}

bool job_get(job_t *out) {
    pthread_mutex_lock(&g_job_mu);
    bool ok = g_job_valid;
    if (ok) memcpy(out, &g_job, sizeof *out);
    pthread_mutex_unlock(&g_job_mu);
    return ok;
}
static void job_publish(job_t *j) {
    pthread_mutex_lock(&g_job_mu);
    j->gen = atomic_fetch_add(&g_gen, 1) + 1;
    memcpy(&g_job, j, sizeof g_job); g_job_valid = true;
    pthread_mutex_unlock(&g_job_mu);
}
void job_invalidate(void) {
    pthread_mutex_lock(&g_job_mu);
    g_job_valid = false; atomic_fetch_add(&g_gen, 1);
    pthread_mutex_unlock(&g_job_mu);
}

bool build_header(const job_t *j, uint64_t en2, uint8_t hdr[80], char en2hex[40]) {
    if (j->en2size <= 0 || j->en2size > 16 || j->en1len > 16) return false;
    static __thread uint8_t cb[2 * MAX_COINB + 64];
    size_t n = 0;
    memcpy(cb, j->coinb1, j->c1); n += j->c1;
    memcpy(cb + n, j->en1, (size_t)j->en1len); n += (size_t)j->en1len;
    uint8_t e2[16] = { 0 };
    for (int i = 0; i < j->en2size && i < 8; i++) e2[i] = (uint8_t)(en2 >> (8 * i));
    memcpy(cb + n, e2, (size_t)j->en2size); n += (size_t)j->en2size;
    memcpy(cb + n, j->coinb2, j->c2); n += j->c2;
    uint8_t root[32]; sha256d(cb, n, root);
    for (int i = 0; i < j->nbranch; i++) {
        uint8_t t[64]; memcpy(t, root, 32); memcpy(t + 32, j->branch[i], 32); sha256d(t, 64, root);
    }
    memcpy(hdr, j->version, 4); memcpy(hdr + 4, j->prevhash, 32); memcpy(hdr + 36, root, 32);
    memcpy(hdr + 68, j->ntime, 4); memcpy(hdr + 72, j->nbits, 4); memset(hdr + 76, 0, 4);
    bin2hex(e2, (size_t)j->en2size, en2hex);
    return true;
}

/* ---------- sending ---------- */
static bool send_line(conn_t *c, const char *line) {
    size_t n = strlen(line);
    char *buf = malloc(n + 2); if (!buf) return false;
    memcpy(buf, line, n); buf[n] = '\n'; buf[n + 1] = 0;
    int r = net_send_all(c->s, buf, n + 1);
    free(buf); return r == 0;
}

static void json_escape(const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (; *in && o + 7 < cap; in++) {
        unsigned char ch = (unsigned char)*in;
        if (ch == '"' || ch == '\\') { out[o++] = '\\'; out[o++] = (char)ch; }
        else if (ch < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", ch);
        else out[o++] = (char)ch;
    }
    out[o] = 0;
}

bool share_submit(uint32_t session, const char *job_id, const char *en2hex,
                  const char *ntime_hex, uint32_t nonce, bool is_fee) {
    bool ok = false;
    pthread_mutex_lock(&g_conn_mu);
    conn_t *c = g_conn;
    if (c && c->sid == session && c->authorized) {
        char u[400], j[200], line[1024];
        json_escape(c->cfg->user, u, sizeof u); json_escape(job_id, j, sizeof j);
        snprintf(line, sizeof line,
                 "{\"id\":%u,\"method\":\"mining.submit\",\"params\":[\"%s\",\"%s\",\"%s\",\"%s\",\"%08x\"]}",
                 100 + atomic_fetch_add(&c->next_id, 1), u, j, en2hex, ntime_hex, nonce);
        /* log first: the pool's answer can be processed before this thread returns */
        log_color(C_YELLOW, "%ssubmit share (job %s, nonce %08x)", is_fee ? "fee " : "", job_id, nonce);
        ok = send_line(c, line);
        if (ok) atomic_fetch_add(&g_shares[is_fee ? 1 : 0].submitted, 1);
    }
    pthread_mutex_unlock(&g_conn_mu);
    return ok;
}

/* ---------- message handling ---------- */
/* 8 hex chars (big-endian value) -> 4 bytes in little-endian header order */
static bool hex_rev4(const char *hex, uint8_t out[4]) {
    uint8_t t[4];
    if (hex2bin(hex, t, 4) != 4) return false;
    for (int k = 0; k < 4; k++) out[k] = t[3 - k];
    return true;
}

static bool handle_notify(conn_t *c, const jv *p) {
    if (!c->subscribed || !p || p->t != J_ARR || p->n < 9) return false;
    const char *id = json_str(json_at(p, 0)), *prev = json_str(json_at(p, 1)),
               *c1 = json_str(json_at(p, 2)), *c2 = json_str(json_at(p, 3)),
               *ver = json_str(json_at(p, 5)), *nb = json_str(json_at(p, 6)), *nt = json_str(json_at(p, 7));
    const jv *br = json_at(p, 4), *cl = json_at(p, 8);
    if (!id || !prev || !c1 || !c2 || !ver || !nb || !nt || !br || br->t != J_ARR) return false;
    job_t *j = calloc(1, sizeof *j); if (!j) return false;
    bool ok = false;
    uint8_t tmp[32];
    if (strlen(id) >= sizeof j->id || strlen(nt) > 16) goto out;
    strcpy(j->id, id); strcpy(j->ntime_hex, nt);
    if (hex2bin(prev, tmp, 32) != 32) goto out;
    for (int i = 0; i < 8; i++) for (int k = 0; k < 4; k++) j->prevhash[4 * i + k] = tmp[4 * i + 3 - k];
    int l1 = hex2bin(c1, j->coinb1, MAX_COINB), l2 = hex2bin(c2, j->coinb2, MAX_COINB);
    if (l1 < 0 || l2 < 0) goto out;
    j->c1 = (size_t)l1; j->c2 = (size_t)l2;
    if (br->n > MAX_BRANCH) goto out;
    for (size_t i = 0; i < br->n; i++) {
        const char *b = json_str(br->items[i]);
        if (!b || hex2bin(b, j->branch[i], 32) != 32) goto out;
    }
    j->nbranch = (int)br->n;
    if (!hex_rev4(ver, j->version) || !hex_rev4(nb, j->nbits) || !hex_rev4(nt, j->ntime)) goto out;
    memcpy(j->en1, c->en1, 16); j->en1len = c->en1len; j->en2size = c->en2size;
    j->session = c->sid; j->is_fee = c->is_fee;
    j->diff = c->diff; diff_to_target(j->target, c->diff);
    if (!c->is_fee) {
        if (c->have_prev && memcmp(c->last_prev, j->prevhash, 32) != 0) {
            uint32_t ht = job_height(j);
            if (ht) log_color(C_MAGENTA, "======== NEW BLOCK on the network | now mining height %u ========", ht);
            else    log_color(C_MAGENTA, "======== NEW BLOCK on the network ========");
        }
        memcpy(c->last_prev, j->prevhash, 32); c->have_prev = true;
    }
    memcpy(&c->cur, j, sizeof *j); c->have_cur = true;
    job_publish(j);
    LOGD("[%s] new job %s (clean=%d, diff %.6g, %d merkle branches)", c->is_fee ? "fee" : "pool",
         j->id, cl && cl->t == J_BOOL && cl->b, c->diff, j->nbranch);
    ok = true;
out:
    free(j); return ok;
}

static void handle_submit_result(conn_t *c, const jv *res, const jv *err) {
    int idx = c->is_fee ? 1 : 0;
    const char *who = c->is_fee ? "fee " : "";
    if (res && res->t == J_BOOL && res->b) {
        atomic_fetch_add(&g_shares[idx].accepted, 1);
        g_shares[idx].diff_accepted_x1000 += c->diff * 1000.0;     /* only this thread writes it */
        if (!c->is_fee) atomic_store(&g_last_accept_ms, now_ms());
        log_color(C_BLUE, "%sshare accepted (%llu/%llu)", who, (unsigned long long)g_shares[idx].accepted,
                  (unsigned long long)(g_shares[idx].accepted + g_shares[idx].rejected));
    } else {
        atomic_fetch_add(&g_shares[idx].rejected, 1);
        const jv *m = json_at(err, 1);
        log_color(C_RED, "%sshare rejected: %s", who, json_str(m) ? json_str(m) : "unknown reason");
    }
}

static bool handle_line(conn_t *c, const char *line) {
    jv *m = json_parse(line);
    if (!m || m->t != J_OBJ) { json_free(m); LOGD("unparsable line from pool"); return true; }
    const jv *method = json_get(m, "method"), *id = json_get(m, "id");
    const char *meth = json_str(method);
    bool keep = true;
    if (meth) {
        const jv *p = json_get(m, "params");
        if (!strcmp(meth, "mining.notify")) handle_notify(c, p);
        else if (!strcmp(meth, "mining.set_difficulty")) {
            const jv *d = json_at(p, 0);
            if (d && d->t == J_NUM && d->num > 0) {
                c->diff = d->num;
                LOGI("[%s] pool difficulty set to %.6g", c->is_fee ? "fee" : "pool", d->num);
                if (c->have_cur) { diff_to_target(c->cur.target, c->diff); c->cur.diff = c->diff; job_t *j = malloc(sizeof *j); if (j) { memcpy(j, &c->cur, sizeof *j); job_publish(j); free(j); } }
            }
        } else if (!strcmp(meth, "mining.set_extranonce")) {
            const char *e1 = json_str(json_at(p, 0)); const jv *sz = json_at(p, 1);
            uint8_t t[16]; int n = e1 ? hex2bin(e1, t, 16) : -1;
            if (n >= 0 && sz && sz->t == J_NUM) { memcpy(c->en1, t, 16); c->en1len = n; c->en2size = (int)sz->num; }
        } else if (!strcmp(meth, "client.reconnect")) { LOGW("pool requested reconnect"); keep = false; }
        else if (!strcmp(meth, "client.get_version") && id && id->t == J_NUM) {
            char r[128]; snprintf(r, sizeof r, "{\"id\":%d,\"result\":\"MinerJMC/1.0\",\"error\":null}", (int)id->num);
            pthread_mutex_lock(&g_conn_mu); send_line(c, r); pthread_mutex_unlock(&g_conn_mu);
        } else if (!strcmp(meth, "client.show_message")) {
            const char *t = json_str(json_at(p, 0)); if (t) LOGI("pool message: %s", t);
        }
    } else if (id && id->t == J_NUM) {
        int n = (int)id->num;
        const jv *res = json_get(m, "result"), *err = json_get(m, "error");
        if (n == 1) {
            const char *e1 = json_str(json_at(res, 1)); const jv *sz = json_at(res, 2);
            int l = e1 ? hex2bin(e1, c->en1, 16) : -1;
            if (l < 0 || !sz || sz->t != J_NUM || sz->num < 1 || sz->num > 16) {
                LOGE("subscribe failed or malformed response"); keep = false;
            } else { c->en1len = l; c->en2size = (int)sz->num; c->subscribed = true; }
        } else if (n == 2) {
            if (res && res->t == J_BOOL && res->b) {
                pthread_mutex_lock(&g_conn_mu); c->authorized = true; pthread_mutex_unlock(&g_conn_mu);
                LOGI("[%s] authorized on %s:%s", c->is_fee ? "fee" : "pool", c->cfg->host, c->cfg->port);
                if (g_suggest_diff > 0) {
                    char sl[160];
                    snprintf(sl, sizeof sl, "{\"id\":3,\"method\":\"mining.suggest_difficulty\",\"params\":[%.8g]}", g_suggest_diff);
                    pthread_mutex_lock(&g_conn_mu); send_line(c, sl); pthread_mutex_unlock(&g_conn_mu);
                    LOGI("[%s] suggested share difficulty %.6g", c->is_fee ? "fee" : "pool", g_suggest_diff);
                }
            } else { const jv *em = json_at(err, 1); LOGE("authorization rejected: %s", json_str(em) ? json_str(em) : "unknown"); keep = false; }
        } else if (n >= 100) handle_submit_result(c, res, err);
    }
    json_free(m);
    return keep;
}

/* ---------- connection lifecycle ---------- */
static void interruptible_sleep(unsigned ms, uint64_t deadline) {
    uint64_t end = now_ms() + ms;
    while (!g_stop && now_ms() < end && (!deadline || now_ms() < deadline)) sleep_ms(100);
}

static void run_connection(const pool_cfg_t *cfg, sock_t s, uint64_t deadline) {
    conn_t *c = calloc(1, sizeof *c); if (!c) return;
    c->s = s; c->cfg = cfg; c->is_fee = cfg->is_fee; c->diff = 1.0;
    c->sid = atomic_fetch_add(&g_session_ctr, 1) + 1;
    pthread_mutex_lock(&g_conn_mu); g_conn = c; pthread_mutex_unlock(&g_conn_mu);

    char u[400], p[160], line[1024];
    json_escape(cfg->user, u, sizeof u); json_escape(cfg->pass, p, sizeof p);
    snprintf(line, sizeof line, "{\"id\":1,\"method\":\"mining.subscribe\",\"params\":[\"MinerJMC/1.0\"]}");
    bool ok = send_line(c, line);
    /* NOTE: mining.suggest_difficulty is sent AFTER the pool accepted our authorize
     * (see handle_line, id 2). ckpool ignores it when it arrives before authorization. */
    snprintf(line, sizeof line, "{\"id\":2,\"method\":\"mining.authorize\",\"params\":[\"%s\",\"%s\"]}", u, p);
    ok = ok && send_line(c, line);

    size_t cap = 1 << 17, len = 0; char *buf = malloc(cap);
    uint64_t last_rx = now_ms();
    while (ok && buf && !g_stop) {
        if (deadline && now_ms() >= deadline) break;
        int w = net_wait_readable(s, 250);
        if (w < 0) break;
        if (w == 0) { if (now_ms() - last_rx > 300000) { LOGW("no data from pool for 5 minutes, reconnecting"); break; } continue; }
        int r = net_recv(s, buf + len, cap - len - 1);
        if (r <= 0) { LOGW("connection to %s:%s closed", cfg->host, cfg->port); break; }
        last_rx = now_ms(); len += (size_t)r; buf[len] = 0;
        char *start = buf, *nl;
        while ((nl = memchr(start, '\n', len - (size_t)(start - buf)))) {
            *nl = 0;
            if (*start && !handle_line(c, start)) { ok = false; break; }
            start = nl + 1;
        }
        len -= (size_t)(start - buf); memmove(buf, start, len);
        if (len >= cap - 1) { LOGE("oversized line from pool"); break; }
    }
    pthread_mutex_lock(&g_conn_mu); g_conn = NULL; pthread_mutex_unlock(&g_conn_mu);
    job_invalidate();
    free(buf); free(c);
}

void session_run(const pool_cfg_t *cfg, uint64_t deadline) {
    unsigned backoff = 2000;
    while (!g_stop && (!deadline || now_ms() < deadline)) {
        LOGI("[%s] connecting to %s:%s ...", cfg->is_fee ? "fee" : "pool", cfg->host, cfg->port);
        sock_t s = net_connect(cfg->host, cfg->port, 10000);
        if (s == SOCK_BAD) {
            LOGW("cannot connect to %s:%s, retrying in %us", cfg->host, cfg->port, backoff / 1000);
            interruptible_sleep(backoff, deadline); if (backoff < 30000) backoff *= 2; continue;
        }
        uint64_t t0 = now_ms();
        run_connection(cfg, s, deadline);
        net_close(s);
        if (now_ms() - t0 > 60000) backoff = 2000;
        if (!g_stop && (!deadline || now_ms() < deadline)) { interruptible_sleep(backoff, deadline); if (backoff < 30000) backoff *= 2; }
    }
}

bool parse_pool_url(const char *url, char *host, size_t hl, char *port, size_t pl) {
    const char *p = strstr(url, "://"); p = p ? p + 3 : url;
    if (!strncmp(url, "stratum+ssl", 11) || !strncmp(url, "stratum+tls", 11) || !strncmp(url, "ssl://", 6)) {
        LOGE("TLS pools are not supported yet; use a plain stratum+tcp:// endpoint"); return false;
    }
    const char *colon = strrchr(p, ':'); const char *slash = strchr(p, '/');
    if (!colon || (slash && colon > slash)) return false;
    size_t n = (size_t)(colon - p);
    if (n == 0 || n >= hl || strlen(colon + 1) == 0 || strlen(colon + 1) >= pl) return false;
    memcpy(host, p, n); host[n] = 0;
    size_t m = strcspn(colon + 1, "/"); if (m >= pl) return false;
    memcpy(port, colon + 1, m); port[m] = 0;
    return true;
}
