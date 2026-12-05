/* RemoteDesk 引擎实现。
 *
 * 连接流程（通过设备码）：
 *   控制端 --R_CONN--> 服务器 --R_PEER--> 双方得到对方的公网/局域网地址
 *   双方互发 P_PUNCH 打洞 -> 被控端回 P_PUNCH_ACK -> 控制端锁定一条直连路径
 *   P_HS1/HS2/HS3：CPace 口令认证密钥交换（密码错误时无法得到密钥）
 *   之后全部是 P_DATA：XChaCha20-Poly1305 加密的 KCP 报文，直接点对点传输，不经过服务器。
 * 直连（IP:端口）：跳过服务器，直接从打洞开始。 */
#include "common.h"
#include "engine.h"
#include "proto.h"
#include "crypto.h"
#include "platform.h"
#include "media.h"
#include "ikcp.h"
#ifndef _WIN32
#  include <fcntl.h>
#  include <sys/stat.h>
#endif

#define MAX_SESS 12
#define MAX_HOST_EST 3
#define MAX_HOST_PENDING 4
#define MAX_CAND (2 + RD_MAX_LOCAL)
#define MAX_FRAME_INFLIGHT 2

enum { ST_FREE = 0, ST_RESOLVE, ST_WAIT_PEER, ST_PUNCH, ST_HS, ST_EST, ST_DEAD };

static const struct { int max_w, q, fps; } PRESET[3] = {
    { 1280, 45, 15 }, { 1600, 60, 20 }, { 2560, 80, 25 }
};

typedef struct sess {
    int state, id, role;           /* role：本机在该会话中的角色 ROLE_VIEWER / ROLE_HOST */
    rd_sock sock;                  /* 控制端：自己的套接字；被控端：使用 E.hsock */
    uint8_t vnonce[16], hnonce[16], sid[32];
    struct sockaddr_in cand[MAX_CAND];
    int ncand;
    struct sockaddr_in peer, server;
    uint64_t t_state, t_next, t_last_recv, t_ping;
    char password[64];
    /* CPace */
    uint8_t sec[2][32], pub[2][32], ya[32], isk[2][64];
    int npub;
    uint8_t hs2[4 + 16 + 1 + 2 * 48];
    int hs2_len;
    /* 加密传输 */
    uint8_t krx[32], rxdir;
    rd_sealer tx;
    ikcpcb *kcp;
    rd_buf rx;
    /* 设置 */
    int quality, monitor, swap, clip;
    /* 被控端 */
    volatile int force_full, capture_stop;
    int capture_alive, inflight, frame_ready;
    rd_buf frame;
    uint8_t keys_down[256], btn_down[3];
    char peer_name[64];
    int peer_os;
    uint32_t clip_hash;
    /* 控制端 */
    rd_mutex *fb_lock;
    char target_id[10];
    int fb_w, fb_h;
    uint8_t *fb;
    char host_name[64];
    int host_os, nmon, mon[16][2], released, was_est;
    uint32_t st_frames, st_bytes;
    uint64_t st_t;
    int fps, kbps;
} sess;

static struct {
    rd_mutex lock;
    int started;
    rd_config cfg;
    rd_callbacks cb;
    char temp_pw[16], fixed_pw[64];
    int allow;
    rd_sock hsock, wsock;
    uint16_t hport;
    struct sockaddr_in waddr, srv;
    int srv_resolved, srv_resolving;
    unsigned srv_gen;
    uint64_t srv_retry_t, t_next_reg, t_last_reg_ok, t_reg_first;
    int srv_status;
    sess S[MAX_SESS];
    rd_mutex fbl[MAX_SESS];
    int next_id;
    uint64_t fails[8];
    int nfail;
} E;

static void wake(void) {
    uint8_t b = 0;
    if (E.wsock != RD_BADSOCK) sendto(E.wsock, (const char *)&b, 1, 0, (struct sockaddr *)&E.waddr, sizeof(E.waddr));
}

static uint32_t hash_str(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; }
    return h;
}

static int hdr(uint8_t *p, int type) {
    p[0] = 'R'; p[1] = 'D'; p[2] = RD_PVER; p[3] = (uint8_t)type;
    return 4;
}

static void get_addr(const uint8_t *p, struct sockaddr_in *a) {
    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    memcpy(&a->sin_addr.s_addr, p, 4);
    memcpy(&a->sin_port, p + 4, 2);
}

static int put_locals(uint8_t *p, uint16_t port) {
    uint32_t ips[RD_MAX_LOCAL];
    int n = rd_local_ipv4s(ips, RD_MAX_LOCAL), i;
    p[0] = (uint8_t)n;
    for (i = 0; i < n; i++) {
        uint16_t pn = htons(port);
        memcpy(p + 1 + i * 6, &ips[i], 4);
        memcpy(p + 1 + i * 6 + 4, &pn, 2);
    }
    return 1 + n * 6;
}

static rd_sock sess_sock(sess *s) { return s->role == ROLE_HOST ? E.hsock : s->sock; }

static sess *sess_by_id(int vid) {
    int i;
    if (vid <= 0) return NULL;
    for (i = 0; i < MAX_SESS; i++)
        if (E.S[i].state != ST_FREE && E.S[i].id == vid) return &E.S[i];
    return NULL;
}

static sess *sess_alloc(int role) {
    int i;
    for (i = 0; i < MAX_SESS; i++) {
        sess *s = &E.S[i];
        if (s->state == ST_FREE) {
            memset(s, 0, sizeof(*s));
            s->fb_lock = &E.fbl[i];
            s->role = role;
            s->id = ++E.next_id;
            s->sock = RD_BADSOCK;
            s->quality = 1;
            s->clip = 1;
            s->t_state = rd_now_ms();
            return s;
        }
    }
    return NULL;
}

static int count_host(int est_only) {
    int i, n = 0;
    for (i = 0; i < MAX_SESS; i++) {
        sess *s = &E.S[i];
        if (s->role != ROLE_HOST) continue;
        if (est_only ? s->state == ST_EST : (s->state == ST_PUNCH || s->state == ST_HS)) n++;
    }
    return n;
}

static void notify_host_sessions(int is_new) {
    char desc[512];
    int i, n = 0;
    desc[0] = 0;
    for (i = 0; i < MAX_SESS; i++) {
        sess *s = &E.S[i];
        if (s->role == ROLE_HOST && s->state == ST_EST) {
            char one[128];
            char a[32];
            snprintf(one, sizeof(one), "%s%s (%s)", n ? "、" : "", s->peer_name[0] ? s->peer_name : "?",
                     rd_addr_str(&s->peer, a));
            if (strlen(desc) + strlen(one) < sizeof(desc)) strcat(desc, one);
            n++;
        }
    }
    if (E.cb.host_sessions) E.cb.host_sessions(n, desc, is_new);
}

static void viewer_state(sess *s, int st, const char *text) {
    if (E.cb.viewer_state) E.cb.viewer_state(s->id, st, text);
}

static void record_fail(void) {
    memmove(E.fails + 1, E.fails, sizeof(E.fails) - sizeof(E.fails[0]));
    E.fails[0] = rd_now_ms();
    if (E.nfail < 8) E.nfail++;
}

static int host_gate(void) {
    uint64_t now = rd_now_ms();
    int i, recent = 0;
    if (!E.allow) return HSF_DISABLED;
    for (i = 0; i < E.nfail; i++)
        if (now - E.fails[i] < 300000) recent++;
    if (recent >= 5 && now - E.fails[0] < 60000) return HSF_LOCKED;
    if (count_host(1) >= MAX_HOST_EST) return HSF_FULL;
    return 0;
}

/* 结束会话。被控端会话：松开按键、停止截屏线程；控制端会话：通知界面 */
static void sess_end(sess *s, const char *text) {
    int i;
    if (s->state == ST_FREE || s->state == ST_DEAD) return;
    if (s->role == ROLE_HOST) {
        int was_est = s->state == ST_EST;
        if (s->state == ST_HS) record_fail(); /* 握手未完成，按一次失败尝试计 */
        for (i = 0; i < 256; i++) if (s->keys_down[i]) plat_key(i, 0);
        for (i = 0; i < 3; i++) if (s->btn_down[i]) {
            int x, y;
            if (plat_cursor_pos(&x, &y) == 0) plat_mouse_button(x, y, i, 0);
        }
        s->capture_stop = 1;
        s->state = ST_DEAD;
        if (was_est) notify_host_sessions(0);
        rd_log("host session %d ended: %s", s->id, text ? text : "");
    } else {
        int was_est = s->state == ST_EST;
        s->state = ST_DEAD;
        viewer_state(s, was_est ? RD_VS_CLOSED : RD_VS_FAILED, text ? text : "连接已断开");
    }
}

static void sess_reap(void) {
    int i;
    for (i = 0; i < MAX_SESS; i++) {
        sess *s = &E.S[i];
        if (s->state != ST_DEAD) continue;
        if (s->role == ROLE_HOST && s->capture_alive) continue;
        if (s->role == ROLE_VIEWER && !s->released) continue;
        if (s->kcp) ikcp_release(s->kcp);
        rd_buf_free(&s->rx);
        rd_buf_free(&s->frame);
        if (s->sock != RD_BADSOCK) rd_sock_close(s->sock);
        rd_mutex_lock(s->fb_lock);
        free(s->fb);
        s->fb = NULL;
        rd_mutex_unlock(s->fb_lock);
        rd_wipe(s->sec, sizeof(s->sec));
        rd_wipe(s->isk, sizeof(s->isk));
        rd_wipe(s->password, sizeof(s->password));
        s->state = ST_FREE;
    }
}

/* ================================================================ KCP 与消息 */
static int kcp_output(const char *buf, int len, ikcpcb *kcp, void *user) {
    sess *s = (sess *)user;
    uint8_t pkt[RD_MAX_PKT + 64];
    int m;
    (void)kcp;
    if (len > RD_MAX_PKT) return -1;
    hdr(pkt, P_DATA);
    m = rd_seal(&s->tx, pkt + 4, pkt, 4, (const uint8_t *)buf, (size_t)len);
    rd_sendto(sess_sock(s), pkt, 4 + m, &s->peer);
    return 0;
}

static void msg_send(sess *s, int type, const uint8_t *body, size_t n) {
    uint8_t h[5];
    size_t off = 0;
    if (!s->kcp || s->state != ST_EST) return;
    wr32(h, (uint32_t)(n + 1));
    h[4] = (uint8_t)type;
    ikcp_send(s->kcp, (const char *)h, 5);
    while (off < n) {
        size_t c = n - off > 16384 ? 16384 : n - off;
        ikcp_send(s->kcp, (const char *)body + off, (int)c);
        off += c;
    }
}

static void send_settings(sess *s) {
    uint8_t b[4];
    b[0] = (uint8_t)s->quality; b[1] = (uint8_t)s->monitor; b[2] = (uint8_t)s->swap; b[3] = (uint8_t)s->clip;
    msg_send(s, M_SETTINGS, b, 4);
}

static void send_info(sess *s) {
    uint8_t b[2 + 16 * 4 + 1 + 64];
    char name[64];
    int n = plat_monitor_count(), i, off, nl;
    if (n > 16) n = 16;
    b[0] = (uint8_t)plat_os();
    b[1] = (uint8_t)n;
    off = 2;
    for (i = 0; i < n; i++) {
        int w = 0, h = 0;
        plat_monitor_size(i, &w, &h);
        wr16(b + off, (uint16_t)w);
        wr16(b + off + 2, (uint16_t)h);
        off += 4;
    }
    plat_hostname(name, sizeof(name));
    nl = (int)strlen(name);
    if (nl > 63) nl = 63;
    b[off++] = (uint8_t)nl;
    memcpy(b + off, name, (size_t)nl);
    off += nl;
    msg_send(s, M_INFO, b, (size_t)off);
}

static void send_vinfo(sess *s) {
    uint8_t b[2 + 64];
    char name[64];
    int nl;
    plat_hostname(name, sizeof(name));
    nl = (int)strlen(name);
    if (nl > 63) nl = 63;
    b[0] = (uint8_t)plat_os();
    b[1] = (uint8_t)nl;
    memcpy(b + 2, name, (size_t)nl);
    msg_send(s, M_VINFO, b, (size_t)(2 + nl));
}

static void capture_thread(void *arg);

static void establish(sess *s, const uint8_t isk[64]) {
    uint8_t ktx[32];
    uint64_t now = rd_now_ms();
    if (s->role == ROLE_HOST) {
        rd_kdf(ktx, 32, isk, "h2v-key");
        rd_kdf(s->krx, 32, isk, "v2h-key");
        s->tx.dir = 1; s->rxdir = 2;
    } else {
        rd_kdf(ktx, 32, isk, "v2h-key");
        rd_kdf(s->krx, 32, isk, "h2v-key");
        s->tx.dir = 2; s->rxdir = 1;
    }
    memcpy(s->tx.key, ktx, 32);
    s->tx.counter = 0;
    rd_wipe(ktx, sizeof(ktx));
    rd_wipe(s->sec, sizeof(s->sec));
    s->kcp = ikcp_create(rd32(s->sid), s);
    s->kcp->stream = 1;
    ikcp_setoutput(s->kcp, kcp_output);
    ikcp_setmtu(s->kcp, RD_KCP_MTU);
    ikcp_nodelay(s->kcp, 1, 10, 2, 1);
    ikcp_wndsize(s->kcp, 512, 512);
    s->state = ST_EST;
    s->t_last_recv = now;
    s->t_ping = now;
    s->st_t = now;
    if (s->role == ROLE_HOST) {
        char a[32];
        s->force_full = 1;
        s->monitor = 0;
        s->quality = 1;
        s->clip = 1;
        send_info(s);
        s->capture_alive = 1;
        if (rd_thread_start(capture_thread, s) != 0) s->capture_alive = 0;
        rd_log("host session %d established with %s", s->id, rd_addr_str(&s->peer, a));
        notify_host_sessions(1);
    } else {
        s->was_est = 1;
        send_vinfo(s);
        viewer_state(s, RD_VS_CONNECTED, "已连接");
    }
}

/* ================================================================ 被控端：处理控制消息 */
static void host_msg(sess *s, int type, const uint8_t *p, size_t n) {
    switch (type) {
    case M_VINFO:
        if (n >= 2 && (size_t)(2 + p[1]) <= n) {
            int nl = p[1] > 63 ? 63 : p[1];
            s->peer_os = p[0];
            memcpy(s->peer_name, p + 2, (size_t)nl);
            s->peer_name[nl] = 0;
            s->swap = (s->peer_os == OS_MAC) != (plat_os() == OS_MAC);
            notify_host_sessions(0);
        }
        break;
    case M_ACK:
        if (s->inflight > 0) s->inflight--;
        break;
    case M_MOUSE:
        if (n >= 10) {
            int t = p[0], b = p[1], mx, my, mw, mh;
            double fx = rd16(p + 2) / 65535.0, fy = rd16(p + 4) / 65535.0;
            int dx = (int16_t)rd16(p + 6), dy = (int16_t)rd16(p + 8);
            int x, y;
            if (plat_monitor_rect(s->monitor, &mx, &my, &mw, &mh) != 0) break;
            x = mx + (int)(fx * (mw - 1) + 0.5);
            y = my + (int)(fy * (mh - 1) + 0.5);
            if (t == MOUSE_MOVE) plat_mouse_move(x, y);
            else if ((t == MOUSE_DOWN || t == MOUSE_UP) && b >= 0 && b < 3) {
                s->btn_down[b] = t == MOUSE_DOWN;
                plat_mouse_button(x, y, b, t == MOUSE_DOWN);
            } else if (t == MOUSE_WHEEL) {
                dx = dx > 20 ? 20 : (dx < -20 ? -20 : dx);
                dy = dy > 20 ? 20 : (dy < -20 ? -20 : dy);
                plat_mouse_wheel(dx, dy);
            }
        }
        break;
    case M_KEY:
        if (n >= 2) {
            int vk = p[0], down = p[1] != 0;
            if (s->swap) {
                if (vk == 0xA2) vk = 0x5B;       /* 左 Ctrl -> 左 Win/Command */
                else if (vk == 0x5B) vk = 0xA2;
                else if (vk == 0xA3) vk = 0x5C;  /* 右 Ctrl -> 右 Win/Command */
                else if (vk == 0x5C) vk = 0xA3;
            }
            s->keys_down[vk] = (uint8_t)down;
            plat_key(vk, down);
        }
        break;
    case M_CLIP:
        if (s->clip && n > 0 && n < 1048576 && E.cb.clipboard_remote) {
            char *t = (char *)malloc(n + 1);
            if (t) {
                memcpy(t, p, n);
                t[n] = 0;
                s->clip_hash = hash_str(t);
                E.cb.clipboard_remote(t);
                free(t);
            }
        }
        break;
    case M_SETTINGS:
        if (n >= 4) {
            s->quality = p[0] < 3 ? p[0] : 1;
            s->monitor = p[1] < plat_monitor_count() ? p[1] : 0;
            s->swap = p[2] != 0;
            s->clip = p[3] != 0;
            s->force_full = 1;
        }
        break;
    case M_BYE:
        sess_end(s, "对方已断开");
        break;
    default:
        break;
    }
}

/* ================================================================ 控制端：处理被控端消息 */
static void viewer_msg(sess *s, int type, const uint8_t *p, size_t n) {
    switch (type) {
    case M_INFO:
        if (n >= 2) {
            size_t off = 2;
            int i, nm = p[1] > 16 ? 16 : p[1];
            s->host_os = p[0];
            if (n < 2 + (size_t)nm * 4 + 1) break;
            for (i = 0; i < nm; i++) {
                s->mon[i][0] = rd16(p + off);
                s->mon[i][1] = rd16(p + off + 2);
                off += 4;
            }
            s->nmon = nm;
            if (off < n) {
                int nl = p[off] > 63 ? 63 : p[off];
                if (off + 1 + (size_t)nl <= n) {
                    memcpy(s->host_name, p + off + 1, (size_t)nl);
                    s->host_name[nl] = 0;
                }
            }
            if (E.cb.viewer_info) E.cb.viewer_info(s->id);
        }
        break;
    case M_FRAME:
        if (rd_frame_apply(p, n, &s->fb, &s->fb_w, &s->fb_h, s->fb_lock) == 0) {
            s->st_frames++;
            if (E.cb.viewer_frame) E.cb.viewer_frame(s->id);
        }
        s->st_bytes += (uint32_t)n;
        msg_send(s, M_ACK, NULL, 0);
        ikcp_flush(s->kcp);
        break;
    case M_CLIP:
        if (s->clip && n > 0 && n < 1048576 && E.cb.clipboard_remote) {
            char *t = (char *)malloc(n + 1);
            if (t) {
                memcpy(t, p, n);
                t[n] = 0;
                s->clip_hash = hash_str(t);
                E.cb.clipboard_remote(t);
                free(t);
            }
        }
        break;
    case M_BYE:
        sess_end(s, "对方已断开连接");
        break;
    default:
        break;
    }
}

static void on_data(sess *s, const uint8_t *pkt, int n) {
    uint8_t plain[RD_MAX_PKT + 64];
    char tmp[65536];
    int m, r;
    if (n - 4 > RD_MAX_PKT + 24) return;
    m = rd_open(s->krx, s->rxdir, plain, pkt, 4, pkt + 4, (size_t)(n - 4));
    if (m < 0) return;
    s->t_last_recv = rd_now_ms();
    ikcp_input(s->kcp, (const char *)plain, m);
    while ((r = ikcp_recv(s->kcp, tmp, sizeof(tmp))) > 0) rd_buf_append(&s->rx, tmp, (size_t)r);
    while (s->state == ST_EST && s->rx.len >= 5) {
        uint32_t L = rd32(s->rx.p);
        if (L == 0 || L > 16u * 1024 * 1024) { sess_end(s, "数据格式错误"); return; }
        if (s->rx.len < 4 + (size_t)L) break;
        if (s->role == ROLE_HOST) host_msg(s, s->rx.p[4], s->rx.p + 5, L - 1);
        else viewer_msg(s, s->rx.p[4], s->rx.p + 5, L - 1);
        rd_buf_consume(&s->rx, 4 + (size_t)L);
    }
}

/* ================================================================ 被控端：处理 UDP 包 */
static sess *host_find(const uint8_t vnonce[16]) {
    int i;
    for (i = 0; i < MAX_SESS; i++) {
        sess *s = &E.S[i];
        if (s->role == ROLE_HOST && s->state >= ST_PUNCH && s->state <= ST_EST && memcmp(s->vnonce, vnonce, 16) == 0)
            return s;
    }
    return NULL;
}

static sess *host_new(const uint8_t vnonce[16]) {
    sess *s;
    if (count_host(0) >= MAX_HOST_PENDING) return NULL;
    s = sess_alloc(ROLE_HOST);
    if (!s) return NULL;
    memcpy(s->vnonce, vnonce, 16);
    rd_random(s->hnonce, 16);
    s->state = ST_PUNCH;
    s->t_state = rd_now_ms();
    return s;
}

static void add_cand(sess *s, const struct sockaddr_in *a) {
    int i;
    if (a->sin_addr.s_addr == 0 || a->sin_port == 0) return;
    for (i = 0; i < s->ncand; i++) if (rd_addr_eq(&s->cand[i], a)) return;
    if (s->ncand < MAX_CAND) s->cand[s->ncand++] = *a;
}

static void send_hs_fail(rd_sock sock, const struct sockaddr_in *to, const uint8_t vnonce[16], int code) {
    uint8_t b[24];
    hdr(b, P_HS_FAIL);
    memcpy(b + 4, vnonce, 16);
    b[20] = (uint8_t)code;
    rd_sendto(sock, b, 21, to);
}

static void on_host_packet(const struct sockaddr_in *from, const uint8_t *p, int n) {
    uint64_t now = rd_now_ms();
    int type = p[3];
    sess *s;
    char a[32];
    switch (type) {
    case R_REG_OK:
        if (!rd_addr_eq(from, &E.srv)) return;
        E.t_last_reg_ok = now;
        if (E.srv_status != RD_SRV_ONLINE) {
            E.srv_status = RD_SRV_ONLINE;
            E.t_next_reg = now + 20000;
            if (E.cb.server_status) E.cb.server_status(RD_SRV_ONLINE, "已连接配对服务器（仅用于交换地址，数据点对点直连）");
        }
        break;
    case R_REG_ERR:
        if (!rd_addr_eq(from, &E.srv) || n < 5) return;
        if (p[4] == 1) {
            rd_gen_device_id(E.cfg.device_id);
            rd_gen_token(E.cfg.token);
            if (E.cb.device_id_changed) E.cb.device_id_changed(E.cfg.device_id, E.cfg.token);
            E.t_next_reg = now;
        }
        break;
    case R_PEER: {
        struct sockaddr_in pub, loc;
        int nl, i;
        if (!rd_addr_eq(from, &E.srv) || n < 4 + 16 + 1 + 6 + 1) return;
        s = host_find(p + 4);
        if (!s) s = host_new(p + 4);
        if (!s) return;
        get_addr(p + 21, &pub);
        add_cand(s, &pub);
        nl = p[27] > RD_MAX_LOCAL ? RD_MAX_LOCAL : p[27];
        for (i = 0; i < nl && 28 + i * 6 + 6 <= n; i++) {
            get_addr(p + 28 + i * 6, &loc);
            add_cand(s, &loc);
        }
        rd_log("host: peer info for session, %d candidates, pub %s", s->ncand, rd_addr_str(&pub, a));
        break;
    }
    case P_PUNCH: {
        uint8_t b[40];
        if (n < 20) return;
        s = host_find(p + 4);
        if (!s) {
            if (!E.cfg.allow_direct) return;
            s = host_new(p + 4);
            if (!s) return;
        }
        add_cand(s, from);
        hdr(b, P_PUNCH_ACK);
        memcpy(b + 4, s->vnonce, 16);
        memcpy(b + 20, s->hnonce, 16);
        rd_sendto(E.hsock, b, 36, from);
        break;
    }
    case P_HS1: {
        const char *pws[2];
        int npw = 0, i, gate, off;
        if (n < 4 + 16 + 32) return;
        s = host_find(p + 4);
        if (!s) return;
        if (s->state == ST_HS || s->state == ST_EST) {
            if (s->state == ST_HS && memcmp(s->ya, p + 20, 32) == 0 && rd_addr_eq(from, &s->peer))
                rd_sendto(E.hsock, s->hs2, s->hs2_len, from);
            return;
        }
        gate = host_gate();
        if (gate) {
            send_hs_fail(E.hsock, from, s->vnonce, gate);
            s->state = ST_DEAD;
            return;
        }
        s->peer = *from;
        memcpy(s->ya, p + 20, 32);
        memcpy(s->sid, s->vnonce, 16);
        memcpy(s->sid + 16, s->hnonce, 16);
        if (E.temp_pw[0]) pws[npw++] = E.temp_pw;
        if (E.fixed_pw[0]) pws[npw++] = E.fixed_pw;
        off = hdr(s->hs2, P_HS2);
        memcpy(s->hs2 + off, s->vnonce, 16);
        off += 16;
        s->hs2[off++] = 0;
        s->npub = 0;
        for (i = 0; i < npw; i++) {
            uint8_t conf[16];
            int k = s->npub;
            if (rd_cpace_start(s->sec[k], s->pub[k], pws[i], s->sid) != 0) continue;
            if (rd_cpace_finish(s->isk[k], s->sec[k], s->ya, s->sid, s->ya, s->pub[k]) != 0) {
                send_hs_fail(E.hsock, from, s->vnonce, HSF_BADPW);
                s->state = ST_DEAD;
                return;
            }
            rd_kdf(conf, 16, s->isk[k], "host-confirm");
            memcpy(s->hs2 + off, s->pub[k], 32);
            memcpy(s->hs2 + off + 32, conf, 16);
            off += 48;
            s->npub++;
        }
        s->hs2[20] = (uint8_t)s->npub;
        s->hs2_len = off;
        s->state = ST_HS;
        s->t_state = now;
        rd_sendto(E.hsock, s->hs2, s->hs2_len, from);
        break;
    }
    case P_HS3: {
        int idx;
        uint8_t conf[16];
        if (n < 4 + 16 + 1 + 16) return;
        s = host_find(p + 4);
        if (!s || s->state != ST_HS || !rd_addr_eq(from, &s->peer)) return;
        idx = p[20];
        if (idx < s->npub) {
            rd_kdf(conf, 16, s->isk[idx], "viewer-confirm");
            if (rd_ct_equal16(conf, p + 21)) {
                establish(s, s->isk[idx]);
                return;
            }
        }
        send_hs_fail(E.hsock, from, s->vnonce, HSF_BADPW);
        sess_end(s, "密码错误");
        break;
    }
    case P_DATA: {
        int i;
        for (i = 0; i < MAX_SESS; i++) {
            s = &E.S[i];
            if (s->role != ROLE_HOST || !rd_addr_eq(from, &s->peer)) continue;
            if (s->state == ST_EST) { on_data(s, p, n); return; }
            if (s->state == ST_HS) {
                /* HS3 丢失时：能用某个密钥正确解密，即证明对方知道该密码 */
                int k;
                uint8_t key[32], plain[RD_MAX_PKT + 64];
                if (n - 4 > RD_MAX_PKT + 24) return;
                for (k = 0; k < s->npub; k++) {
                    rd_kdf(key, 32, s->isk[k], "v2h-key");
                    if (rd_open(key, 2, plain, p, 4, p + 4, (size_t)(n - 4)) >= 0) {
                        establish(s, s->isk[k]);
                        on_data(s, p, n);
                        return;
                    }
                }
            }
        }
        break;
    }
    default:
        break;
    }
}

/* ================================================================ 控制端：处理 UDP 包 */
static void on_viewer_packet(sess *s, const struct sockaddr_in *from, const uint8_t *p, int n) {
    int type = p[3];
    uint8_t b[128];
    switch (type) {
    case R_PEER: {
        struct sockaddr_in a;
        int nl, i;
        if (s->state != ST_WAIT_PEER || !rd_addr_eq(from, &s->server) || n < 28) return;
        if (memcmp(p + 4, s->vnonce, 16) != 0) return;
        get_addr(p + 21, &a);
        add_cand(s, &a);
        nl = p[27] > RD_MAX_LOCAL ? RD_MAX_LOCAL : p[27];
        for (i = 0; i < nl && 28 + i * 6 + 6 <= n; i++) {
            get_addr(p + 28 + i * 6, &a);
            add_cand(s, &a);
        }
        s->state = ST_PUNCH;
        s->t_state = rd_now_ms();
        s->t_next = 0;
        viewer_state(s, RD_VS_CONNECTING, "正在建立 P2P 直连…");
        break;
    }
    case R_CONN_ERR:
        if (s->state != ST_WAIT_PEER || !rd_addr_eq(from, &s->server) || n < 21) return;
        if (memcmp(p + 4, s->vnonce, 16) != 0) return;
        sess_end(s, p[20] == 2 ? "请求过于频繁，请稍后再试" : "对方设备不在线，或设备码错误");
        break;
    case P_PUNCH:
        if (s->state == ST_PUNCH && n >= 20 && memcmp(p + 4, s->vnonce, 16) == 0) {
            hdr(b, P_PUNCH);
            memcpy(b + 4, s->vnonce, 16);
            rd_sendto(s->sock, b, 20, from);
        }
        break;
    case P_PUNCH_ACK:
        if (s->state == ST_PUNCH && n >= 36 && memcmp(p + 4, s->vnonce, 16) == 0) {
            char a[32];
            s->peer = *from;
            memcpy(s->hnonce, p + 20, 16);
            memcpy(s->sid, s->vnonce, 16);
            memcpy(s->sid + 16, s->hnonce, 16);
            if (rd_cpace_start(s->sec[0], s->ya, s->password, s->sid) != 0) {
                sess_end(s, "密钥生成失败");
                return;
            }
            s->state = ST_HS;
            s->t_state = rd_now_ms();
            s->t_next = 0;
            rd_log("viewer: direct path %s", rd_addr_str(from, a));
            viewer_state(s, RD_VS_CONNECTING, "已直连，正在验证密码…");
        }
        break;
    case P_HS2:
        if (s->state == ST_HS && n >= 21 && rd_addr_eq(from, &s->peer) && memcmp(p + 4, s->vnonce, 16) == 0) {
            int cnt = p[20], i;
            for (i = 0; i < cnt && i < 2 && 21 + (i + 1) * 48 <= n; i++) {
                const uint8_t *yb = p + 21 + i * 48;
                uint8_t isk[64], conf[16];
                if (rd_cpace_finish(isk, s->sec[0], yb, s->sid, s->ya, yb) != 0) continue;
                rd_kdf(conf, 16, isk, "host-confirm");
                if (rd_ct_equal16(conf, yb + 32)) {
                    hdr(b, P_HS3);
                    memcpy(b + 4, s->vnonce, 16);
                    b[20] = (uint8_t)i;
                    rd_kdf(b + 21, 16, isk, "viewer-confirm");
                    rd_sendto(s->sock, b, 37, &s->peer);
                    establish(s, isk);
                    rd_wipe(isk, sizeof(isk));
                    return;
                }
                rd_wipe(isk, sizeof(isk));
            }
            /* 密码不对：告知对方（被控端计入失败次数） */
            hdr(b, P_HS3);
            memcpy(b + 4, s->vnonce, 16);
            b[20] = 255;
            memset(b + 21, 0, 16);
            rd_sendto(s->sock, b, 37, &s->peer);
            sess_end(s, "密码错误");
        }
        break;
    case P_HS_FAIL:
        if ((s->state == ST_HS || s->state == ST_PUNCH) && n >= 21 && memcmp(p + 4, s->vnonce, 16) == 0) {
            const char *t = "对方拒绝连接";
            switch (p[20]) {
            case HSF_BADPW: t = "密码错误"; break;
            case HSF_LOCKED: t = "密码错误次数过多，对方已暂时锁定，请 1 分钟后再试"; break;
            case HSF_DISABLED: t = "对方未开启“允许远程控制本机”"; break;
            case HSF_FULL: t = "对方连接数已满"; break;
            case HSF_BUSY: t = "对方正忙，请稍后再试"; break;
            }
            sess_end(s, t);
        }
        break;
    case P_DATA:
        if (s->state == ST_EST && rd_addr_eq(from, &s->peer)) on_data(s, p, n);
        break;
    default:
        break;
    }
}

/* ================================================================ 定时任务 */
static void resolver_thread(void *arg) {
    unsigned gen = (unsigned)(uintptr_t)arg;
    char server[128];
    struct sockaddr_in a;
    int ok;
    rd_mutex_lock(&E.lock);
    rd_strlcpy(server, E.cfg.server, sizeof(server));
    rd_mutex_unlock(&E.lock);
    ok = rd_resolve(server, RD_DEFAULT_SERVER_PORT, &a) == 0;
    rd_mutex_lock(&E.lock);
    if (gen == E.srv_gen) {
        E.srv_resolving = 0;
        if (ok) {
            E.srv = a;
            E.srv_resolved = 1;
            E.t_next_reg = 0;
        } else {
            E.srv_retry_t = rd_now_ms() + 15000;
            if (E.cb.server_status) E.cb.server_status(RD_SRV_OFFLINE, "无法解析配对服务器地址，15 秒后重试");
        }
    }
    rd_mutex_unlock(&E.lock);
    wake();
}

static void send_reg(void) {
    uint8_t b[128];
    int off = hdr(b, R_REG), i;
    memcpy(b + off, E.cfg.device_id, 9);
    off += 9;
    for (i = 0; i < 32; i++) {
        unsigned v = 0;
        sscanf(E.cfg.token + i * 2, "%2x", &v);
        b[off + i] = (uint8_t)v;
    }
    off += 32;
    off += put_locals(b + off, E.hport);
    rd_sendto(E.hsock, b, off, &E.srv);
}

static void punch_all(sess *s) {
    uint8_t b[24];
    int i;
    hdr(b, P_PUNCH);
    memcpy(b + 4, s->vnonce, 16);
    for (i = 0; i < s->ncand; i++) rd_sendto(sess_sock(s), b, 20, &s->cand[i]);
}

static void host_try_send_frame(sess *s) {
    if (s->frame_ready && s->inflight < MAX_FRAME_INFLIGHT && ikcp_waitsnd(s->kcp) < 4000) {
        msg_send(s, M_FRAME, s->frame.p, s->frame.len);
        s->inflight++;
        s->frame_ready = 0;
        ikcp_flush(s->kcp);
    }
}

static int tick(uint64_t now) {
    int i, busy = 0;
    /* 被控端：向配对服务器注册（保持 NAT 映射） */
    if (E.cfg.server[0] && E.hsock != RD_BADSOCK) {
        if (!E.srv_resolved) {
            if (!E.srv_resolving && now >= E.srv_retry_t) {
                E.srv_resolving = 1;
                if (rd_thread_start(resolver_thread, (void *)(uintptr_t)E.srv_gen) != 0) E.srv_resolving = 0;
            }
        } else if (now >= E.t_next_reg) {
            send_reg();
            E.t_next_reg = now + (E.srv_status == RD_SRV_ONLINE ? 20000 : 3000);
        }
        if (E.srv_resolved && E.srv_status == RD_SRV_ONLINE && now - E.t_last_reg_ok > 65000) {
            E.srv_status = RD_SRV_OFFLINE;
            E.srv_resolved = 0; /* 重新解析（服务器 IP 可能变化） */
            E.srv_gen++;
            if (E.cb.server_status) E.cb.server_status(RD_SRV_OFFLINE, "与配对服务器失去联系，正在重连…");
        }
        if (E.srv_resolved && E.srv_status != RD_SRV_ONLINE) {
            if (E.t_reg_first == 0) E.t_reg_first = now;
            else if (now - E.t_reg_first > 10000) {
                E.t_reg_first = now + 3600000; /* 只提示一次，直到状态变化 */
                if (E.cb.server_status) E.cb.server_status(RD_SRV_OFFLINE, "配对服务器无响应（请检查地址、服务器防火墙 UDP 端口）");
            }
        } else {
            E.t_reg_first = 0;
        }
    }

    for (i = 0; i < MAX_SESS; i++) {
        sess *s = &E.S[i];
        uint64_t age = now - s->t_state;
        switch (s->state) {
        case ST_WAIT_PEER:
            busy = 1;
            if (age > 8000) { sess_end(s, "配对服务器无响应，请检查服务器地址或网络"); break; }
            if (now >= s->t_next) {
                uint8_t b[128];
                int off = hdr(b, R_CONN);
                uint16_t port = 0;
                struct sockaddr_in me;
                socklen_t ml = sizeof(me);
                if (getsockname(s->sock, (struct sockaddr *)&me, &ml) == 0) port = ntohs(me.sin_port);
                memcpy(b + off, s->target_id, 9);
                off += 9;
                memcpy(b + off, s->vnonce, 16);
                off += 16;
                off += put_locals(b + off, port);
                rd_sendto(s->sock, b, off, &s->server);
                s->t_next = now + 500;
            }
            break;
        case ST_PUNCH:
            busy = 1;
            if (age > 12000) {
                if (s->role == ROLE_VIEWER)
                    sess_end(s, "无法建立 P2P 直连：双方网络可能都处于对称型 NAT（如部分 4G/5G 热点、公司网络）。"
                                "可尝试让一方换网络，或在被控端路由器上映射 UDP 端口后用 IP:端口 直连");
                else
                    s->state = ST_DEAD;
                break;
            }
            if (now >= s->t_next) {
                punch_all(s);
                s->t_next = now + 150;
            }
            break;
        case ST_HS:
            busy = 1;
            if (s->role == ROLE_VIEWER) {
                if (age > 10000) { sess_end(s, "验证超时"); break; }
                if (now >= s->t_next) {
                    uint8_t b[64];
                    hdr(b, P_HS1);
                    memcpy(b + 4, s->vnonce, 16);
                    memcpy(b + 20, s->ya, 32);
                    rd_sendto(s->sock, b, 52, &s->peer);
                    s->t_next = now + 400;
                }
            } else if (age > 15000) {
                sess_end(s, "验证超时");
            }
            break;
        case ST_EST:
            busy = 1;
            if (now - s->t_last_recv > 20000) { sess_end(s, "连接超时（网络中断）"); break; }
            if (s->kcp->state == (IUINT32)-1) { sess_end(s, "连接中断"); break; }
            if (now - s->t_ping > 2000) {
                msg_send(s, M_PING, NULL, 0);
                s->t_ping = now;
            }
            if (s->role == ROLE_HOST) host_try_send_frame(s);
            ikcp_update(s->kcp, (IUINT32)now);
            if (s->role == ROLE_VIEWER && now - s->st_t >= 1000) {
                s->fps = (int)(s->st_frames * 1000 / (now - s->st_t));
                s->kbps = (int)((uint64_t)s->st_bytes * 8 / (now - s->st_t));
                s->st_frames = s->st_bytes = 0;
                s->st_t = now;
            }
            break;
        case ST_RESOLVE:
            busy = 1;
            break;
        default:
            break;
        }
    }
    sess_reap();
    return busy;
}

/* ================================================================ 主循环 */
static void engine_thread(void *arg) {
    uint8_t buf[RD_MAX_PKT + 512];
    (void)arg;
    for (;;) {
        fd_set rf;
        struct timeval tv;
        int i, busy, maxfd = 0;
        rd_mutex_lock(&E.lock);
        busy = tick(rd_now_ms());
        FD_ZERO(&rf);
        if (E.hsock != RD_BADSOCK) { FD_SET(E.hsock, &rf); if ((int)E.hsock > maxfd) maxfd = (int)E.hsock; }
        FD_SET(E.wsock, &rf);
        if ((int)E.wsock > maxfd) maxfd = (int)E.wsock;
        for (i = 0; i < MAX_SESS; i++) {
            sess *s = &E.S[i];
            if (s->role == ROLE_VIEWER && s->sock != RD_BADSOCK && s->state != ST_FREE) {
                FD_SET(s->sock, &rf);
                if ((int)s->sock > maxfd) maxfd = (int)s->sock;
            }
        }
        rd_mutex_unlock(&E.lock);

        tv.tv_sec = 0;
        tv.tv_usec = busy ? 5000 : 250000;
        if (select(maxfd + 1, &rf, NULL, NULL, &tv) < 0) {
            rd_sleep_ms(5);
            continue;
        }

        rd_mutex_lock(&E.lock);
        if (FD_ISSET(E.wsock, &rf)) {
            struct sockaddr_in f;
            while (rd_recvfrom(E.wsock, buf, sizeof(buf), &f) >= 0) {}
        }
        if (E.hsock != RD_BADSOCK && FD_ISSET(E.hsock, &rf)) {
            struct sockaddr_in f;
            int n, cnt = 0;
            while (cnt++ < 2000 && (n = rd_recvfrom(E.hsock, buf, sizeof(buf), &f)) >= 0) {
                if (n >= 4 && buf[0] == 'R' && buf[1] == 'D' && buf[2] == RD_PVER) on_host_packet(&f, buf, n);
            }
        }
        for (i = 0; i < MAX_SESS; i++) {
            sess *s = &E.S[i];
            if (s->role == ROLE_VIEWER && s->sock != RD_BADSOCK && s->state != ST_FREE && FD_ISSET(s->sock, &rf)) {
                struct sockaddr_in f;
                int n, cnt = 0;
                while (cnt++ < 2000 && s->sock != RD_BADSOCK && (n = rd_recvfrom(s->sock, buf, sizeof(buf), &f)) >= 0) {
                    if (n >= 4 && buf[0] == 'R' && buf[1] == 'D' && buf[2] == RD_PVER && s->state != ST_DEAD)
                        on_viewer_packet(s, &f, buf, n);
                }
            }
        }
        rd_mutex_unlock(&E.lock);
    }
}

/* ================================================================ 被控端截屏线程 */
static void capture_thread(void *arg) {
    sess *s = (sess *)arg;
    plat_capturer *cap = plat_capture_open();
    rd_differ d;
    rd_image img;
    rd_buf out;
    uint64_t last_change = rd_now_ms();
    int refined = 1;
    memset(&d, 0, sizeof(d));
    memset(&img, 0, sizeof(img));
    memset(&out, 0, sizeof(out));
    while (!s->capture_stop) {
        int q, busy, n, mon, maxw, interval, cx, cy;
        uint64_t t0 = rd_now_ms();
        rd_mutex_lock(&E.lock);
        q = s->quality;
        mon = s->monitor;
        busy = s->frame_ready || s->inflight >= MAX_FRAME_INFLIGHT;
        rd_mutex_unlock(&E.lock);
        if (busy) { rd_sleep_ms(3); continue; }
        if (q < 0 || q > 2) q = 1;
        maxw = PRESET[q].max_w;
        interval = 1000 / PRESET[q].fps;
        if (!cap || plat_capture_grab(cap, mon, maxw, &img) != 0) {
            rd_sleep_ms(200);
            if (!cap) cap = plat_capture_open();
            continue;
        }
        if (plat_cursor_pos(&cx, &cy) == 0) {
            int mx, my, mw, mh;
            if (plat_monitor_rect(mon, &mx, &my, &mw, &mh) == 0 && cx >= mx && cy >= my && cx < mx + mw && cy < my + mh)
                rd_draw_cursor(&img, (int)((double)(cx - mx) * img.w / mw), (int)((double)(cy - my) * img.h / mh));
        }
        {
            int force = s->force_full;
            s->force_full = 0;
            n = rd_frame_encode(&d, &img, PRESET[q].q, force, &out);
        }
        if (n == 0) {
            if (!refined && rd_now_ms() - last_change > 1500) {
                /* 画面静止：用高质量重发整屏，消除 JPEG 压缩痕迹 */
                n = rd_frame_encode(&d, &img, PRESET[q].q + 25 > 92 ? 92 : PRESET[q].q + 25, 1, &out);
                refined = 1;
            }
        } else {
            refined = 0;
            last_change = rd_now_ms();
        }
        if (n > 0) {
            rd_buf tmp;
            rd_mutex_lock(&E.lock);
            tmp = s->frame;
            s->frame = out;
            out = tmp;
            s->frame_ready = 1;
            rd_mutex_unlock(&E.lock);
            wake();
        } else if (rd_now_ms() - last_change > 3000) {
            rd_sleep_ms(120); /* 画面长时间不变时降低截屏频率 */
            continue;
        }
        {
            int el = (int)(rd_now_ms() - t0);
            if (el < interval) rd_sleep_ms(interval - el);
        }
    }
    if (cap) plat_capture_close(cap);
    rd_differ_free(&d);
    free(img.px);
    rd_buf_free(&out);
    rd_mutex_lock(&E.lock);
    s->capture_alive = 0;
    rd_mutex_unlock(&E.lock);
    wake();
}

/* ================================================================ 对外接口 */
static rd_sock open_wake_socket(void) {
    struct sockaddr_in a;
    socklen_t al = sizeof(a);
    rd_sock s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == RD_BADSOCK) return s;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || getsockname(s, (struct sockaddr *)&a, &al) != 0) {
        rd_sock_close(s);
        return RD_BADSOCK;
    }
#ifdef _WIN32
    { u_long nb = 1; ioctlsocket(s, FIONBIO, &nb); }
#else
    { int fl = fcntl(s, F_GETFL, 0); fcntl(s, F_SETFL, fl | O_NONBLOCK); }
#endif
    E.waddr = a;
    return s;
}

static void open_host_socket(void) {
    if (E.hsock != RD_BADSOCK) rd_sock_close(E.hsock);
    E.hsock = rd_udp_open((uint16_t)E.cfg.p2p_port, &E.hport);
    if (E.hsock == RD_BADSOCK) E.hsock = rd_udp_open(0, &E.hport); /* 端口被占用时随机端口 */
}

int rd_engine_start(const rd_config *cfg, const rd_callbacks *cb) {
    if (E.started) return 0;
    memset(&E, 0, sizeof(E));
    if (rd_net_init() != 0) return -1;
    rd_mutex_init(&E.lock);
    {
        int i;
        for (i = 0; i < MAX_SESS; i++) rd_mutex_init(&E.fbl[i]);
    }
    E.cfg = *cfg;
    E.cb = *cb;
    E.allow = 1;
    E.hsock = RD_BADSOCK;
    E.wsock = open_wake_socket();
    if (E.wsock == RD_BADSOCK) return -1;
    open_host_socket();
    E.srv_status = cfg->server[0] ? RD_SRV_OFFLINE : RD_SRV_NONE;
    if (!cfg->server[0] && E.cb.server_status) E.cb.server_status(RD_SRV_NONE, "未设置配对服务器，仅可用 IP 直连");
    else if (E.cb.server_status) E.cb.server_status(RD_SRV_OFFLINE, "正在连接配对服务器…");
    E.started = 1;
    if (rd_thread_start(engine_thread, NULL) != 0) return -1;
    return 0;
}

void rd_engine_set_config(const rd_config *cfg) {
    int i, srv_changed, port_changed;
    rd_mutex_lock(&E.lock);
    srv_changed = strcmp(cfg->server, E.cfg.server) != 0;
    port_changed = cfg->p2p_port != E.cfg.p2p_port;
    E.cfg = *cfg;
    if (port_changed) {
        for (i = 0; i < MAX_SESS; i++) if (E.S[i].role == ROLE_HOST) sess_end(&E.S[i], "端口已更改");
        open_host_socket();
        E.t_next_reg = 0;
    }
    if (srv_changed) {
        E.srv_gen++;
        E.srv_resolved = 0;
        E.srv_resolving = 0;
        E.srv_retry_t = 0;
        E.t_last_reg_ok = 0;
        E.srv_status = cfg->server[0] ? RD_SRV_OFFLINE : RD_SRV_NONE;
        if (E.cb.server_status)
            E.cb.server_status(E.srv_status, cfg->server[0] ? "正在连接配对服务器…" : "未设置配对服务器，仅可用 IP 直连");
    }
    rd_mutex_unlock(&E.lock);
    wake();
}

void rd_engine_set_passwords(const char *temp_pw, const char *fixed_pw) {
    rd_mutex_lock(&E.lock);
    rd_strlcpy(E.temp_pw, temp_pw ? temp_pw : "", sizeof(E.temp_pw));
    rd_strlcpy(E.fixed_pw, fixed_pw ? fixed_pw : "", sizeof(E.fixed_pw));
    rd_mutex_unlock(&E.lock);
}

void rd_engine_set_allow(int allow) {
    rd_mutex_lock(&E.lock);
    E.allow = allow;
    rd_mutex_unlock(&E.lock);
}

int rd_engine_p2p_port(void) {
    int p;
    rd_mutex_lock(&E.lock);
    p = E.hport;
    rd_mutex_unlock(&E.lock);
    return p;
}

typedef struct { int vid; char target[160]; char server[128]; } connect_job;

static int is_device_id(const char *t, char out[10]) {
    int n = 0;
    for (; *t; t++) {
        if (*t == ' ' || *t == '-') continue;
        if (*t < '0' || *t > '9' || n >= 9) return 0;
        out[n++] = *t;
    }
    out[n] = 0;
    return n == 9;
}

static void connect_thread(void *arg) {
    connect_job *j = (connect_job *)arg;
    char id[10];
    struct sockaddr_in a;
    int is_id = is_device_id(j->target, id);
    int ok = is_id ? rd_resolve(j->server, RD_DEFAULT_SERVER_PORT, &a) == 0
                   : rd_resolve(j->target, RD_DEFAULT_P2P_PORT, &a) == 0;
    sess *s;
    rd_mutex_lock(&E.lock);
    s = sess_by_id(j->vid);
    if (s && s->state == ST_RESOLVE) {
        if (!ok) {
            sess_end(s, is_id ? "无法解析配对服务器地址" : "无法解析对方地址");
        } else if (is_id) {
            s->server = a;
            memcpy(s->target_id, id, 10);
            s->state = ST_WAIT_PEER;
            s->t_state = rd_now_ms();
            viewer_state(s, RD_VS_CONNECTING, "正在通过服务器查找对方…");
        } else {
            s->ncand = 0;
            add_cand(s, &a);
            s->state = ST_PUNCH;
            s->t_state = rd_now_ms();
            viewer_state(s, RD_VS_CONNECTING, "正在直连对方…");
        }
    }
    rd_mutex_unlock(&E.lock);
    free(j);
    wake();
}

int rd_connect(const char *target, const char *password) {
    sess *s;
    connect_job *j;
    char id[10];
    int vid;
    if (!target || !*target || !password || !*password) return -1;
    rd_mutex_lock(&E.lock);
    if (is_device_id(target, id) && !E.cfg.server[0]) { rd_mutex_unlock(&E.lock); return -2; }
    s = sess_alloc(ROLE_VIEWER);
    if (!s) { rd_mutex_unlock(&E.lock); return -3; }
    s->sock = rd_udp_open(0, NULL);
    if (s->sock == RD_BADSOCK) { s->state = ST_FREE; rd_mutex_unlock(&E.lock); return -4; }
    rd_random(s->vnonce, 16);
    rd_strlcpy(s->password, password, sizeof(s->password));
    s->state = ST_RESOLVE;
    vid = s->id;
    j = (connect_job *)calloc(1, sizeof(*j));
    j->vid = vid;
    rd_strlcpy(j->target, target, sizeof(j->target));
    rd_strlcpy(j->server, E.cfg.server, sizeof(j->server));
    rd_mutex_unlock(&E.lock);
    if (rd_thread_start(connect_thread, j) != 0) { free(j); return -5; }
    return vid;
}

void rd_viewer_mouse(int vid, int type, int button, double fx, double fy, int dx, int dy) {
    sess *s;
    uint8_t b[10];
    fx = fx < 0 ? 0 : (fx > 1 ? 1 : fx);
    fy = fy < 0 ? 0 : (fy > 1 ? 1 : fy);
    b[0] = (uint8_t)type;
    b[1] = (uint8_t)button;
    wr16(b + 2, (uint16_t)(fx * 65535.0 + 0.5));
    wr16(b + 4, (uint16_t)(fy * 65535.0 + 0.5));
    wr16(b + 6, (uint16_t)(int16_t)dx);
    wr16(b + 8, (uint16_t)(int16_t)dy);
    rd_mutex_lock(&E.lock);
    s = sess_by_id(vid);
    if (s && s->role == ROLE_VIEWER && s->state == ST_EST) {
        msg_send(s, M_MOUSE, b, 10);
        ikcp_flush(s->kcp);
    }
    rd_mutex_unlock(&E.lock);
}

void rd_viewer_key(int vid, int vk, int down) {
    sess *s;
    uint8_t b[2];
    if (vk <= 0 || vk > 255) return;
    b[0] = (uint8_t)vk;
    b[1] = (uint8_t)(down ? 1 : 0);
    rd_mutex_lock(&E.lock);
    s = sess_by_id(vid);
    if (s && s->role == ROLE_VIEWER && s->state == ST_EST) {
        msg_send(s, M_KEY, b, 2);
        ikcp_flush(s->kcp);
    }
    rd_mutex_unlock(&E.lock);
}

void rd_viewer_settings(int vid, int quality, int monitor, int swap, int clip) {
    sess *s;
    rd_mutex_lock(&E.lock);
    s = sess_by_id(vid);
    if (s && s->role == ROLE_VIEWER) {
        s->quality = quality;
        s->monitor = monitor;
        s->swap = swap;
        s->clip = clip;
        if (s->state == ST_EST) send_settings(s);
    }
    rd_mutex_unlock(&E.lock);
    wake();
}

void rd_viewer_close(int vid) {
    sess *s;
    rd_mutex_lock(&E.lock);
    s = sess_by_id(vid);
    if (s && s->role == ROLE_VIEWER) {
        if (s->state == ST_EST) {
            msg_send(s, M_BYE, NULL, 0);
            ikcp_flush(s->kcp);
        }
        if (s->state != ST_DEAD) {
            s->state = ST_DEAD; /* 主动关闭，不再回调界面 */
        }
        s->released = 1;
    }
    rd_mutex_unlock(&E.lock);
    wake();
}

/* 仅由界面线程调用。注意：持有帧缓冲锁期间不能再获取 E.lock（引擎线程按 E.lock -> 帧缓冲锁 的顺序加锁） */
static rd_mutex *g_locked_fb;

int rd_viewer_lock_fb(int vid, int *w, int *h, const uint8_t **bgra) {
    sess *s;
    rd_mutex *l = NULL;
    rd_mutex_lock(&E.lock);
    s = sess_by_id(vid);
    if (s && s->role == ROLE_VIEWER) l = s->fb_lock;
    rd_mutex_unlock(&E.lock);
    if (!l) return -1;
    rd_mutex_lock(l);
    if (!s->fb) { rd_mutex_unlock(l); return -1; }
    *w = s->fb_w;
    *h = s->fb_h;
    *bgra = s->fb;
    g_locked_fb = l;
    return 0;
}

void rd_viewer_unlock_fb(int vid) {
    (void)vid;
    if (g_locked_fb) {
        rd_mutex *l = g_locked_fb;
        g_locked_fb = NULL;
        rd_mutex_unlock(l);
    }
}

int rd_viewer_info(int vid, char *name, int namelen, int *host_os, int *nmon, int mon_wh[16][2]) {
    sess *s;
    int r = -1;
    rd_mutex_lock(&E.lock);
    s = sess_by_id(vid);
    if (s && s->role == ROLE_VIEWER) {
        if (name) rd_strlcpy(name, s->host_name, (size_t)namelen);
        if (host_os) *host_os = s->host_os;
        if (nmon) *nmon = s->nmon;
        if (mon_wh) memcpy(mon_wh, s->mon, sizeof(s->mon));
        r = 0;
    }
    rd_mutex_unlock(&E.lock);
    return r;
}

int rd_viewer_stats(int vid, int *fps, int *kbps, int *rtt) {
    sess *s;
    int r = -1;
    rd_mutex_lock(&E.lock);
    s = sess_by_id(vid);
    if (s && s->state == ST_EST) {
        *fps = s->fps;
        *kbps = s->kbps;
        *rtt = s->kcp ? s->kcp->rx_srtt : 0;
        r = 0;
    }
    rd_mutex_unlock(&E.lock);
    return r;
}

void rd_host_disconnect_all(void) {
    int i;
    rd_mutex_lock(&E.lock);
    for (i = 0; i < MAX_SESS; i++) {
        sess *s = &E.S[i];
        if (s->role == ROLE_HOST && s->state == ST_EST) {
            msg_send(s, M_BYE, NULL, 0);
            ikcp_flush(s->kcp);
            sess_end(s, "本机已断开");
        }
    }
    rd_mutex_unlock(&E.lock);
    wake();
}

void rd_clipboard_local(const char *utf8) {
    int i;
    uint32_t h;
    size_t n;
    if (!utf8) return;
    n = strlen(utf8);
    if (n == 0 || n >= 1048576) return;
    h = hash_str(utf8);
    rd_mutex_lock(&E.lock);
    for (i = 0; i < MAX_SESS; i++) {
        sess *s = &E.S[i];
        if (s->state == ST_EST && s->clip && s->clip_hash != h) {
            s->clip_hash = h;
            msg_send(s, M_CLIP, (const uint8_t *)utf8, n);
        }
    }
    rd_mutex_unlock(&E.lock);
    wake();
}

/* ================================================================ 工具 */
void rd_gen_password(char out[9]) {
    static const char A[] = "abcdefghjkmnpqrstuvwxyz23456789"; /* 31 个字符，去掉易混淆的 i l o 0 1 */
    int i = 0;
    while (i < 8) {
        uint8_t r;
        rd_random(&r, 1);
        if (r >= 248) continue; /* 拒绝采样，避免取模偏差 */
        out[i++] = A[r % 31];
    }
    out[8] = 0;
}

void rd_gen_device_id(char out[10]) {
    uint32_t r;
    do { rd_random(&r, 4); } while (r >= 4200000000u);
    snprintf(out, 10, "%09u", 100000000u + r % 900000000u);
}

void rd_gen_token(char out[65]) {
    uint8_t r[32];
    int i;
    rd_random(r, 32);
    for (i = 0; i < 32; i++) snprintf(out + i * 2, 3, "%02x", r[i]);
}

/* 路径为 UTF-8；Windows 上转为宽字符，支持中文用户名目录 */
static FILE *rd_fopen(const char *path, const char *mode) {
#ifdef _WIN32
    wchar_t wp[1024], wm[8];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wp, 1024)) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, mode, -1, wm, 8);
    return _wfopen(wp, wm);
#else
    return fopen(path, mode);
#endif
}

void rd_config_defaults(rd_config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->p2p_port = RD_DEFAULT_P2P_PORT;
    cfg->allow_direct = 1;
}

int rd_config_load(const char *path, rd_config *cfg) {
    FILE *f = rd_fopen(path, "rb");
    char line[512];
    int changed = 0;
    rd_config_defaults(cfg);
    if (f) {
        while (fgets(line, sizeof(line), f)) {
            char *eq = strchr(line, '='), *v, *e;
            if (!eq) continue;
            *eq = 0;
            v = eq + 1;
            e = v + strlen(v);
            while (e > v && (e[-1] == '\n' || e[-1] == '\r')) *--e = 0;
            if (!strcmp(line, "device_id")) rd_strlcpy(cfg->device_id, v, sizeof(cfg->device_id));
            else if (!strcmp(line, "token")) rd_strlcpy(cfg->token, v, sizeof(cfg->token));
            else if (!strcmp(line, "server")) rd_strlcpy(cfg->server, v, sizeof(cfg->server));
            else if (!strcmp(line, "p2p_port")) cfg->p2p_port = atoi(v);
            else if (!strcmp(line, "allow_direct")) cfg->allow_direct = atoi(v);
            else if (!strcmp(line, "fixed_pw")) rd_strlcpy(cfg->fixed_pw, v, sizeof(cfg->fixed_pw));
        }
        fclose(f);
    }
    {
        char tmp[10];
        if (strlen(cfg->device_id) != 9 || !is_device_id(cfg->device_id, tmp)) { rd_gen_device_id(cfg->device_id); changed = 1; }
    }
    if (strlen(cfg->token) != 64) { rd_gen_token(cfg->token); changed = 1; }
    if (cfg->p2p_port <= 0 || cfg->p2p_port > 65535) cfg->p2p_port = RD_DEFAULT_P2P_PORT;
    if (changed) rd_config_save(path, cfg);
    return 0;
}

int rd_config_save(const char *path, const rd_config *cfg) {
    FILE *f = rd_fopen(path, "wb");
    if (!f) return -1;
    fprintf(f, "device_id=%s\ntoken=%s\nserver=%s\np2p_port=%d\nallow_direct=%d\nfixed_pw=%s\n", cfg->device_id,
            cfg->token, cfg->server, cfg->p2p_port, cfg->allow_direct, cfg->fixed_pw);
    fclose(f);
#ifndef _WIN32
    chmod(path, 0600);
#endif
    return 0;
}
