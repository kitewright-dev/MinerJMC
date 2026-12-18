/* MinerJMC - portable helpers */
#ifndef UTIL_H
#define UTIL_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#include <errno.h>
#ifndef _WIN32
#include <fcntl.h>
#endif
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
typedef SOCKET sock_t;
#  define SOCK_BAD INVALID_SOCKET
#else
#  include <unistd.h>
#  include <sys/types.h>
#  include <sys/socket.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
typedef int sock_t;
#  define SOCK_BAD (-1)
#endif

static inline uint32_t bswap32(uint32_t x) { return __builtin_bswap32(x); }

uint64_t now_ms(void);
void     sleep_ms(unsigned ms);
void     log_msg(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* optional ANSI colours (only when stdout is a terminal; --no-color / NO_COLOR disable) */
#define C_RED     "\x1b[91m"
#define C_GREEN   "\x1b[92m"
#define C_YELLOW  "\x1b[93m"
#define C_BLUE    "\x1b[94m"
#define C_MAGENTA "\x1b[95m"
#define C_CYAN    "\x1b[1;96m"
#define C_WHITE   "\x1b[1;97m"
#define C_DIM     "\x1b[90m"
#define C_RESET   "\x1b[0m"
const char *log_col(const char *ansi);   /* ansi code, or "" when colours are off */
void     log_init_color(bool allow);
void     log_color(const char *ansi, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define LOGD(...) log_msg(3, __VA_ARGS__)
#define LOGI(...) log_msg(0, __VA_ARGS__)
#define LOGW(...) log_msg(1, __VA_ARGS__)
#define LOGE(...) log_msg(2, __VA_ARGS__)
extern int         g_verbose;
extern atomic_bool g_stop;

int  hex2bin(const char *hex, uint8_t *out, size_t max);   /* bytes or -1 */
void bin2hex(const uint8_t *in, size_t n, char *out);       /* out needs 2n+1 */

/* networking */
int   net_init(void);
sock_t net_connect(const char *host, const char *port, int timeout_ms);
int   net_wait_readable(sock_t s, int timeout_ms);          /* 1 ready, 0 timeout, -1 error */
int   net_send_all(sock_t s, const char *buf, size_t n);
int   net_recv(sock_t s, char *buf, size_t n);              /* >0 bytes, 0 closed, -1 error */
void  net_close(sock_t s);
#endif
