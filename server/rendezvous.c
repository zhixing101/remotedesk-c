/* RemoteDesk 配对服务器（P2P 打洞协调器）。
 *
 * 只做两件事：记录“设备码 -> 公网地址”，以及在控制端请求时把双方地址互相告知。
 * 不转发任何画面、键盘数据，也看不到密码（密码认证是双方端到端的 CPace 握手）。
 *
 * 编译：cc -O2 -o rd-server rendezvous.c
 * 运行：./rd-server [-p 21116]       （需放行 UDP 端口）
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#define PVER 2
enum { R_REG = 1, R_REG_OK, R_REG_ERR, R_CONN, R_PEER, R_CONN_ERR };
enum { ROLE_VIEWER = 1, ROLE_HOST = 2 };

#define TABLE_BITS 18                    /* 26 万个设备槽位 */
#define TABLE_SIZE (1u << TABLE_BITS)
#define ONLINE_SECS 60                   /* 60 秒内注册过视为在线 */
#define CLAIM_SECS (30 * 24 * 3600)      /* 设备码离线后保留归属 30 天 */
#define MAX_LOCAL 4
#define RATE_SLOTS 4096
#define RATE_PER_MIN 30

typedef struct {
    char id[10];
    uint8_t token[32];
    struct sockaddr_in pub;
    uint8_t nlocal;
    uint8_t local[MAX_LOCAL * 6];
    time_t last;
} host_t;

static host_t *T;
static struct { uint32_t ip; time_t win; int cnt; } R[RATE_SLOTS];
static unsigned long n_reg, n_conn;

static uint32_t hash_id(const char *id) {
    uint32_t h = 2166136261u;
    int i;
    for (i = 0; i < 9; i++) { h ^= (uint8_t)id[i]; h *= 16777619u; }
    return h;
}

/* 开放寻址查找：返回已存在的槽或可用的空槽 */
static host_t *lookup(const char *id, int create, time_t now) {
    uint32_t i, h = hash_id(id);
    host_t *free_slot = NULL;
    for (i = 0; i < 64; i++) {
        host_t *e = &T[(h + i) & (TABLE_SIZE - 1)];
        if (e->id[0] && memcmp(e->id, id, 9) == 0) return e;
        if (!e->id[0] || now - e->last > CLAIM_SECS) {
            if (!free_slot) free_slot = e;
            if (!e->id[0]) break;
        }
    }
    if (create && free_slot) {
        memset(free_slot, 0, sizeof(*free_slot));
        memcpy(free_slot->id, id, 9);
        return free_slot;
    }
    return NULL;
}

static int rate_ok(uint32_t ip, time_t now) {
    uint32_t k = (ip * 2654435761u) >> 20;
    k &= RATE_SLOTS - 1;
    if (R[k].ip != ip || now - R[k].win >= 60) { R[k].ip = ip; R[k].win = now; R[k].cnt = 0; }
    return ++R[k].cnt <= RATE_PER_MIN;
}

static int valid_id(const uint8_t *p) {
    int i;
    for (i = 0; i < 9; i++) if (p[i] < '0' || p[i] > '9') return 0;
    return 1;
}

static int hdr(uint8_t *p, int type) { p[0] = 'R'; p[1] = 'D'; p[2] = PVER; p[3] = (uint8_t)type; return 4; }

static void put_addr(uint8_t *p, const struct sockaddr_in *a) {
    memcpy(p, &a->sin_addr.s_addr, 4);
    memcpy(p + 4, &a->sin_port, 2);
}

static void log_line(const char *fmt, const char *id, const struct sockaddr_in *a) {
    char ip[32], ts[32];
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tmv);
    inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
    printf("%s ", ts);
    printf(fmt, id, ip, ntohs(a->sin_port));
    printf("\n");
    fflush(stdout);
}

int main(int argc, char **argv) {
    int port = 21116, s, i;
    struct sockaddr_in a;
    uint8_t buf[1600], out[256];
    time_t last_stat = time(NULL);
    for (i = 1; i < argc; i++) {
        if ((!strcmp(argv[i], "-p") || !strcmp(argv[i], "--port")) && i + 1 < argc) port = atoi(argv[++i]);
        else { fprintf(stderr, "用法：%s [-p 端口]\n", argv[0]); return 1; }
    }
    signal(SIGPIPE, SIG_IGN);
    T = (host_t *)calloc(TABLE_SIZE, sizeof(host_t));
    if (!T) { perror("calloc"); return 1; }
    s = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof(a)) != 0) { perror("bind"); return 1; }
    printf("RemoteDesk 配对服务器已启动，UDP 端口 %d（只交换地址，不转发数据）\n", port);
    fflush(stdout);

    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = (int)recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fl);
        time_t now = time(NULL);
        if (n < 4) continue;
        if (buf[0] != 'R' || buf[1] != 'D' || buf[2] != PVER) continue;

        if (buf[3] == R_REG && n >= 4 + 9 + 32 + 1) {
            char id[10];
            host_t *h;
            int nl = buf[45] > MAX_LOCAL ? MAX_LOCAL : buf[45];
            if (!valid_id(buf + 4) || n < 46 + nl * 6) continue;
            memcpy(id, buf + 4, 9);
            id[9] = 0;
            h = lookup(id, 0, now);
            if (h && memcmp(h->token, buf + 13, 32) != 0 && now - h->last < CLAIM_SECS) {
                int o = hdr(out, R_REG_ERR);
                out[o++] = 1; /* 设备码已被其他设备占用 */
                sendto(s, out, o, 0, (struct sockaddr *)&from, fl);
                continue;
            }
            if (!h) h = lookup(id, 1, now);
            if (!h) continue; /* 表满 */
            if (now - h->last > ONLINE_SECS || h->pub.sin_addr.s_addr != from.sin_addr.s_addr ||
                h->pub.sin_port != from.sin_port)
                log_line("设备上线 %s  %s:%u", id, &from);
            memcpy(h->token, buf + 13, 32);
            h->pub = from;
            h->nlocal = (uint8_t)nl;
            memcpy(h->local, buf + 46, (size_t)nl * 6);
            h->last = now;
            n_reg++;
            {
                int o = hdr(out, R_REG_OK);
                put_addr(out + o, &from);
                o += 6;
                sendto(s, out, o, 0, (struct sockaddr *)&from, fl);
            }
        } else if (buf[3] == R_CONN && n >= 4 + 9 + 16 + 1) {
            char id[10];
            host_t *h;
            int nl = buf[29] > MAX_LOCAL ? MAX_LOCAL : buf[29], o;
            if (!valid_id(buf + 4) || n < 30 + nl * 6) continue;
            memcpy(id, buf + 4, 9);
            id[9] = 0;
            if (!rate_ok(from.sin_addr.s_addr, now)) {
                o = hdr(out, R_CONN_ERR);
                memcpy(out + o, buf + 13, 16);
                o += 16;
                out[o++] = 2;
                sendto(s, out, o, 0, (struct sockaddr *)&from, fl);
                continue;
            }
            h = lookup(id, 0, now);
            if (!h || now - h->last > ONLINE_SECS) {
                o = hdr(out, R_CONN_ERR);
                memcpy(out + o, buf + 13, 16);
                o += 16;
                out[o++] = 1;
                sendto(s, out, o, 0, (struct sockaddr *)&from, fl);
                continue;
            }
            n_conn++;
            log_line("连接请求 -> %s  来自 %s:%u", id, &from);
            /* 告诉被控端：控制端的地址 */
            o = hdr(out, R_PEER);
            memcpy(out + o, buf + 13, 16);
            o += 16;
            out[o++] = ROLE_VIEWER;
            put_addr(out + o, &from);
            o += 6;
            out[o++] = (uint8_t)nl;
            memcpy(out + o, buf + 30, (size_t)nl * 6);
            o += nl * 6;
            sendto(s, out, o, 0, (struct sockaddr *)&h->pub, sizeof(h->pub));
            /* 告诉控制端：被控端的地址 */
            o = hdr(out, R_PEER);
            memcpy(out + o, buf + 13, 16);
            o += 16;
            out[o++] = ROLE_HOST;
            put_addr(out + o, &h->pub);
            o += 6;
            out[o++] = h->nlocal;
            memcpy(out + o, h->local, (size_t)h->nlocal * 6);
            o += h->nlocal * 6;
            sendto(s, out, o, 0, (struct sockaddr *)&from, fl);
        }

        if (now - last_stat >= 3600) {
            printf("统计：注册包 %lu，连接请求 %lu\n", n_reg, n_conn);
            fflush(stdout);
            last_stat = now;
        }
    }
    return 0;
}
