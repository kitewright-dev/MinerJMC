#include "util.h"

int g_verbose = 0;
atomic_bool g_stop = false;
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;

uint64_t now_ms(void) {
#ifdef _WIN32
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
#endif
}

void sleep_ms(unsigned ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

static bool g_color = false;

void log_init_color(bool allow) {
    g_color = false;
    if (!allow || getenv("NO_COLOR")) return;
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE); DWORD mode = 0;
    if (h == INVALID_HANDLE_VALUE || !GetConsoleMode(h, &mode)) return;      /* redirected to a file/pipe */
    if (!(mode & 0x0004) && !SetConsoleMode(h, mode | 0x0004)) return;       /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */
    g_color = true;
#else
    g_color = isatty(1) != 0;
#endif
}

const char *log_col(const char *ansi) { return g_color ? ansi : ""; }

void log_color(const char *ansi, const char *fmt, ...) {
    char ts[32]; time_t t = time(NULL); struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    strftime(ts, sizeof ts, "%H:%M:%S", &tmv);
    pthread_mutex_lock(&g_log_mu);
    fprintf(stdout, "[%s] %s", ts, g_color ? ansi : "");
    va_list ap; va_start(ap, fmt); vfprintf(stdout, fmt, ap); va_end(ap);
    fputs(g_color ? "\x1b[0m\n" : "\n", stdout); fflush(stdout);
    pthread_mutex_unlock(&g_log_mu);
}

void log_msg(int level, const char *fmt, ...) {
    if (level == 3 && !g_verbose) return;
    static const char *tag[] = { "", "WARN ", "ERROR ", "debug " };
    char ts[32]; time_t t = time(NULL); struct tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    strftime(ts, sizeof ts, "%H:%M:%S", &tmv);
    pthread_mutex_lock(&g_log_mu);
    FILE *o = level == 2 ? stderr : stdout;
    fprintf(o, "[%s] %s", ts, tag[level & 3]);
    va_list ap; va_start(ap, fmt); vfprintf(o, fmt, ap); va_end(ap);
    fputc('\n', o); fflush(o);
    pthread_mutex_unlock(&g_log_mu);
}

static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
int hex2bin(const char *hex, uint8_t *out, size_t max) {
    size_t n = strlen(hex);
    if (n % 2 || n / 2 > max) return -1;
    for (size_t i = 0; i < n / 2; i++) {
        int a = hexval(hex[2 * i]), b = hexval(hex[2 * i + 1]);
        if (a < 0 || b < 0) return -1;
        out[i] = (uint8_t)(a << 4 | b);
    }
    return (int)(n / 2);
}
void bin2hex(const uint8_t *in, size_t n, char *out) {
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = d[in[i] >> 4]; out[2 * i + 1] = d[in[i] & 15]; }
    out[2 * n] = 0;
}

/* ---- networking ---- */
int net_init(void) {
#ifdef _WIN32
    WSADATA w; return WSAStartup(MAKEWORD(2, 2), &w) == 0 ? 0 : -1;
#else
    return 0;
#endif
}
static void set_nonblock(sock_t s, int on) {
#ifdef _WIN32
    u_long m = on; ioctlsocket(s, FIONBIO, &m);
#else
    int f = fcntl(s, F_GETFL, 0); fcntl(s, F_SETFL, on ? (f | O_NONBLOCK) : (f & ~O_NONBLOCK));
#endif
}
int net_wait_readable(sock_t s, int timeout_ms) {
    fd_set rf; FD_ZERO(&rf); FD_SET(s, &rf);
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    int r = select((int)s + 1, &rf, NULL, NULL, &tv);
    return r < 0 ? -1 : (r > 0 ? 1 : 0);
}
sock_t net_connect(const char *host, const char *port, int timeout_ms) {
    struct addrinfo hints, *res = NULL, *p;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0) return SOCK_BAD;
    sock_t s = SOCK_BAD;
    for (p = res; p; p = p->ai_next) {
        s = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (s == SOCK_BAD) continue;
        set_nonblock(s, 1);
        int r = connect(s, p->ai_addr, (int)p->ai_addrlen);
        int ok = (r == 0);
        if (!ok) {
            fd_set wf, ef; FD_ZERO(&wf); FD_ZERO(&ef); FD_SET(s, &wf); FD_SET(s, &ef);
            struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
            if (select((int)s + 1, NULL, &wf, &ef, &tv) > 0 && FD_ISSET(s, &wf)) {
                int err = 0; socklen_t l = sizeof err;
                getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &l);
                ok = (err == 0);
            }
        }
        if (ok) { set_nonblock(s, 0); break; }
        net_close(s); s = SOCK_BAD;
    }
    freeaddrinfo(res);
    if (s != SOCK_BAD) {
        int one = 1; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
        setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (const char *)&one, sizeof one);
#ifdef _WIN32
        DWORD to = 15000; setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&to, sizeof to);
#else
        struct timeval to = { 15, 0 }; setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &to, sizeof to);
#endif
    }
    return s;
}
int net_send_all(sock_t s, const char *buf, size_t n) {
    while (n) {
        int w = (int)send(s, buf, (int)n, 0);
        if (w <= 0) return -1;
        buf += w; n -= (size_t)w;
    }
    return 0;
}
int net_recv(sock_t s, char *buf, size_t n) { return (int)recv(s, buf, (int)n, 0); }
void net_close(sock_t s) {
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}
