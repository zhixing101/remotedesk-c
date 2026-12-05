/* RemoteDesk 公共头文件：类型、线程、时间、随机数、UDP 套接字、字节序工具。
 * 支持 Windows 7+（Win32 API）、macOS 10.13+ 和 Linux（POSIX）。 */
#ifndef RD_COMMON_H
#define RD_COMMON_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

#ifdef _WIN32
#  ifndef _WIN32_WINNT
#    define _WIN32_WINNT 0x0601 /* Windows 7 */
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
typedef SOCKET rd_sock;
#  define RD_BADSOCK INVALID_SOCKET
typedef CRITICAL_SECTION rd_mutex;
#else
#  include <pthread.h>
#  include <sys/types.h>
#  include <sys/socket.h>
#  include <sys/select.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <netdb.h>
#  include <unistd.h>
#  include <errno.h>
typedef int rd_sock;
#  define RD_BADSOCK (-1)
typedef pthread_mutex_t rd_mutex;
#endif

#define RD_VERSION_STR "2.0.0"

/* ---------- 线程 / 锁 / 时间 / 随机数 ---------- */
void     rd_mutex_init(rd_mutex *m);
void     rd_mutex_lock(rd_mutex *m);
void     rd_mutex_unlock(rd_mutex *m);
int      rd_thread_start(void (*fn)(void *), void *arg); /* 分离线程，成功返回 0 */
uint64_t rd_now_ms(void);
void     rd_sleep_ms(int ms);
void     rd_random(void *buf, size_t n);                  /* 系统级密码学安全随机数 */
void     rd_log(const char *fmt, ...);

/* ---------- 网络 ---------- */
int      rd_net_init(void);
rd_sock  rd_udp_open(uint16_t port, uint16_t *bound_port); /* 绑定 0.0.0.0:port（0=随机），非阻塞 */
void     rd_sock_close(rd_sock s);
int      rd_sendto(rd_sock s, const void *buf, int len, const struct sockaddr_in *to);
int      rd_recvfrom(rd_sock s, void *buf, int len, struct sockaddr_in *from); /* 无数据返回 -1 */
int      rd_resolve(const char *host_port, uint16_t default_port, struct sockaddr_in *out); /* 0=成功 */
int      rd_local_ipv4s(uint32_t *out, int max);          /* 本机局域网 IPv4（网络字节序） */
const char *rd_addr_str(const struct sockaddr_in *a, char buf[32]);
int      rd_addr_eq(const struct sockaddr_in *a, const struct sockaddr_in *b);

/* ---------- 字节序 ---------- */
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wr32(uint8_t *p, uint32_t v) { wr16(p, (uint16_t)(v >> 16)); wr16(p + 2, (uint16_t)v); }
static inline void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)(v >> 32)); wr32(p + 4, (uint32_t)v); }
static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t rd32(const uint8_t *p) { return ((uint32_t)rd16(p) << 16) | rd16(p + 2); }
static inline uint64_t rd64(const uint8_t *p) { return ((uint64_t)rd32(p) << 32) | rd32(p + 4); }

/* ---------- 可增长缓冲区 ---------- */
typedef struct { uint8_t *p; size_t len, cap; } rd_buf;
int  rd_buf_reserve(rd_buf *b, size_t need);
int  rd_buf_append(rd_buf *b, const void *data, size_t n);
void rd_buf_consume(rd_buf *b, size_t n);
void rd_buf_free(rd_buf *b);

/* ---------- 字符串 ---------- */
void rd_strlcpy(char *dst, const char *src, size_t n);

#endif
