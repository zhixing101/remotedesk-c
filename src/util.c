/* 跨平台基础设施实现。 */
#include "common.h"

#ifdef _WIN32
#  include <mstcpip.h>
#  ifndef SIO_UDP_CONNRESET
#    define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#  endif
/* RtlGenRandom（advapi32 导出名 SystemFunction036），Windows XP 起可用 */
BOOLEAN NTAPI SystemFunction036(PVOID buf, ULONG len);
#else
#  include <fcntl.h>
#  include <time.h>
#  include <ifaddrs.h>
#  include <net/if.h>
#endif

/* ================================================================ 线程 */
#ifdef _WIN32
void rd_mutex_init(rd_mutex *m) { InitializeCriticalSection(m); }
void rd_mutex_lock(rd_mutex *m) { EnterCriticalSection(m); }
void rd_mutex_unlock(rd_mutex *m) { LeaveCriticalSection(m); }

typedef struct { void (*fn)(void *); void *arg; } thr_start;
static DWORD WINAPI thr_tramp(LPVOID p) {
    thr_start s = *(thr_start *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}
int rd_thread_start(void (*fn)(void *), void *arg) {
    thr_start *s = (thr_start *)malloc(sizeof(*s));
    HANDLE h;
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    h = CreateThread(NULL, 0, thr_tramp, s, 0, NULL);
    if (!h) { free(s); return -1; }
    CloseHandle(h);
    return 0;
}
uint64_t rd_now_ms(void) { return (uint64_t)GetTickCount64(); }
void rd_sleep_ms(int ms) { Sleep((DWORD)ms); }
void rd_random(void *buf, size_t n) {
    if (!SystemFunction036(buf, (ULONG)n)) { fprintf(stderr, "RtlGenRandom failed\n"); abort(); }
}
#else
void rd_mutex_init(rd_mutex *m) { pthread_mutex_init(m, NULL); }
void rd_mutex_lock(rd_mutex *m) { pthread_mutex_lock(m); }
void rd_mutex_unlock(rd_mutex *m) { pthread_mutex_unlock(m); }

typedef struct { void (*fn)(void *); void *arg; } thr_start;
static void *thr_tramp(void *p) {
    thr_start s = *(thr_start *)p;
    free(p);
    s.fn(s.arg);
    return NULL;
}
int rd_thread_start(void (*fn)(void *), void *arg) {
    pthread_t t;
    thr_start *s = (thr_start *)malloc(sizeof(*s));
    if (!s) return -1;
    s->fn = fn; s->arg = arg;
    if (pthread_create(&t, NULL, thr_tramp, s) != 0) { free(s); return -1; }
    pthread_detach(t);
    return 0;
}
uint64_t rd_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}
void rd_sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}
void rd_random(void *buf, size_t n) {
#  if defined(__APPLE__)
    arc4random_buf(buf, n);
#  else
    static int fd = -1;
    size_t got = 0;
    if (fd < 0) fd = open("/dev/urandom", O_RDONLY);
    while (fd >= 0 && got < n) {
        ssize_t k = read(fd, (uint8_t *)buf + got, n - got);
        if (k <= 0) break;
        got += (size_t)k;
    }
    if (got != n) { fprintf(stderr, "random source failed\n"); abort(); }
#  endif
}
#endif

void rd_log(const char *fmt, ...) {
    va_list ap;
    if (!getenv("RD_DEBUG")) return;
    va_start(ap, fmt);
    fprintf(stderr, "[%llu] ", (unsigned long long)(rd_now_ms() % 100000000ull));
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ================================================================ 网络 */
int rd_net_init(void) {
#ifdef _WIN32
    WSADATA w;
    return WSAStartup(MAKEWORD(2, 2), &w) == 0 ? 0 : -1;
#else
    return 0;
#endif
}

rd_sock rd_udp_open(uint16_t port, uint16_t *bound_port) {
    struct sockaddr_in a;
    socklen_t al = sizeof(a);
    int bufsz = 4 * 1024 * 1024;
    rd_sock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == RD_BADSOCK) return RD_BADSOCK;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) { rd_sock_close(s); return RD_BADSOCK; }
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&bufsz, sizeof(bufsz));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&bufsz, sizeof(bufsz));
#ifdef _WIN32
    {
        u_long nb = 1;
        BOOL off = FALSE;
        DWORD ret = 0;
        ioctlsocket(s, FIONBIO, &nb);
        /* 否则收到 ICMP 端口不可达后 recvfrom 会报 WSAECONNRESET（打洞时很常见） */
        WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof(off), NULL, 0, &ret, NULL, NULL);
    }
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
    if (bound_port) {
        if (getsockname(s, (struct sockaddr *)&a, &al) == 0) *bound_port = ntohs(a.sin_port);
        else *bound_port = port;
    }
    return s;
}

void rd_sock_close(rd_sock s) {
    if (s == RD_BADSOCK) return;
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

/* 测试用：RD_TEST_LOSS=百分比 模拟丢包 */
static int test_loss_pct = -1;

int rd_sendto(rd_sock s, const void *buf, int len, const struct sockaddr_in *to) {
    if (test_loss_pct < 0) {
        const char *e = getenv("RD_TEST_LOSS");
        test_loss_pct = e ? atoi(e) : 0;
    }
    if (test_loss_pct > 0) {
        uint8_t r;
        rd_random(&r, 1);
        if ((r % 100) < test_loss_pct) return len;
    }
    return (int)sendto(s, (const char *)buf, len, 0, (const struct sockaddr *)to, sizeof(*to));
}

int rd_recvfrom(rd_sock s, void *buf, int len, struct sockaddr_in *from) {
    socklen_t fl = sizeof(*from);
    int n;
    for (;;) {
        n = (int)recvfrom(s, (char *)buf, len, 0, (struct sockaddr *)from, &fl);
        if (n >= 0) return n;
#ifdef _WIN32
        {
            int e = WSAGetLastError();
            if (e == WSAECONNRESET || e == WSAEMSGSIZE) continue; /* 忽略，继续读 */
        }
#endif
        return -1;
    }
}

int rd_resolve(const char *host_port, uint16_t default_port, struct sockaddr_in *out) {
    char host[256], portstr[16];
    const char *colon;
    struct addrinfo hints, *res = NULL;
    size_t hl;
    if (!host_port || !*host_port) return -1;
    colon = strrchr(host_port, ':');
    if (colon && strchr(host_port, ':') == colon) {
        hl = (size_t)(colon - host_port);
        if (hl == 0 || hl >= sizeof(host)) return -1;
        memcpy(host, host_port, hl);
        host[hl] = 0;
        rd_strlcpy(portstr, colon + 1, sizeof(portstr));
        if (atoi(portstr) <= 0 || atoi(portstr) > 65535) return -1;
    } else {
        rd_strlcpy(host, host_port, sizeof(host));
        snprintf(portstr, sizeof(portstr), "%u", default_port);
    }
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0 || !res) return -1;
    memcpy(out, res->ai_addr, sizeof(*out));
    freeaddrinfo(res);
    return 0;
}

static int ip_usable(uint32_t ip_n) {
    uint32_t ip = ntohl(ip_n);
    if ((ip >> 24) == 127 || (ip >> 16) == 0xA9FE || ip == 0) return 0; /* 回环、169.254 */
    return 1;
}

int rd_local_ipv4s(uint32_t *out, int max) {
    int n = 0, i;
#ifdef _WIN32
    char name[256];
    struct addrinfo hints, *res = NULL, *p;
    if (gethostname(name, sizeof(name)) != 0) return 0;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    if (getaddrinfo(name, NULL, &hints, &res) != 0) return 0;
    for (p = res; p && n < max; p = p->ai_next) {
        uint32_t ip = ((struct sockaddr_in *)p->ai_addr)->sin_addr.s_addr;
        int dup = 0;
        for (i = 0; i < n; i++) if (out[i] == ip) dup = 1;
        if (!dup && ip_usable(ip)) out[n++] = ip;
    }
    freeaddrinfo(res);
#else
    struct ifaddrs *ifa = NULL, *p;
    if (getifaddrs(&ifa) != 0) return 0;
    for (p = ifa; p && n < max; p = p->ifa_next) {
        uint32_t ip;
        int dup = 0;
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        if (!(p->ifa_flags & IFF_UP)) continue;
        ip = ((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr;
        for (i = 0; i < n; i++) if (out[i] == ip) dup = 1;
        if (!dup && ip_usable(ip)) out[n++] = ip;
    }
    freeifaddrs(ifa);
#endif
    return n;
}

const char *rd_addr_str(const struct sockaddr_in *a, char buf[32]) {
    uint32_t ip = ntohl(a->sin_addr.s_addr);
    snprintf(buf, 32, "%u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255,
             ntohs(a->sin_port));
    return buf;
}

int rd_addr_eq(const struct sockaddr_in *a, const struct sockaddr_in *b) {
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

/* ================================================================ 缓冲区 */
int rd_buf_reserve(rd_buf *b, size_t need) {
    size_t cap;
    uint8_t *p;
    if (b->cap >= need) return 0;
    cap = b->cap ? b->cap : 4096;
    while (cap < need) cap *= 2;
    p = (uint8_t *)realloc(b->p, cap);
    if (!p) return -1;
    b->p = p;
    b->cap = cap;
    return 0;
}
int rd_buf_append(rd_buf *b, const void *data, size_t n) {
    if (rd_buf_reserve(b, b->len + n) != 0) return -1;
    memcpy(b->p + b->len, data, n);
    b->len += n;
    return 0;
}
void rd_buf_consume(rd_buf *b, size_t n) {
    if (n >= b->len) { b->len = 0; return; }
    memmove(b->p, b->p + n, b->len - n);
    b->len -= n;
}
void rd_buf_free(rd_buf *b) { free(b->p); b->p = NULL; b->len = b->cap = 0; }

void rd_strlcpy(char *dst, const char *src, size_t n) {
    size_t l;
    if (!n) return;
    l = strlen(src);
    if (l >= n) l = n - 1;
    memcpy(dst, src, l);
    dst[l] = 0;
}
