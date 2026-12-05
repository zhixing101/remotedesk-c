/* RemoteDesk 引擎：P2P 连接、加密握手、可靠传输、推流、键鼠转发。
 * 界面层（ui_win.c / mac/main.m）只调用这里的函数。
 *
 * 线程说明：引擎在自己的线程运行；回调函数在引擎线程中被调用，
 * 界面层必须把事件转发到界面线程（PostMessage / dispatch_async），
 * 且不得在回调里同步调用引擎函数。 */
#ifndef RD_ENGINE_H
#define RD_ENGINE_H
#include <stdint.h>

typedef struct {
    char device_id[16];   /* 9 位数字 */
    char token[72];       /* 64 位十六进制，证明设备码归属 */
    char server[128];     /* 配对服务器 host[:port]，空=仅直连 */
    int  p2p_port;        /* 本机 UDP 端口 */
    int  allow_direct;    /* 允许对方用 IP:端口 直接连接 */
    char fixed_pw[64];    /* 固定密码（可空） */
} rd_config;

enum { RD_VS_CONNECTING = 1, RD_VS_CONNECTED, RD_VS_FAILED, RD_VS_CLOSED };
enum { RD_SRV_NONE = -1, RD_SRV_OFFLINE = 0, RD_SRV_ONLINE = 1 };

typedef struct {
    void (*server_status)(int status, const char *text);
    void (*host_sessions)(int count, const char *desc, int is_new);
    void (*viewer_state)(int vid, int state, const char *text);
    void (*viewer_frame)(int vid);
    void (*viewer_info)(int vid);
    void (*clipboard_remote)(const char *utf8);
    void (*device_id_changed)(const char *id, const char *token);
} rd_callbacks;

int  rd_engine_start(const rd_config *cfg, const rd_callbacks *cb);
void rd_engine_set_config(const rd_config *cfg);
void rd_engine_set_passwords(const char *temp_pw, const char *fixed_pw);
void rd_engine_set_allow(int allow);
int  rd_engine_p2p_port(void);

/* 发起远程控制。target 为 9 位设备码或 IP[:端口]。返回 vid(>0)，或 <0 */
int  rd_connect(const char *target, const char *password);
void rd_viewer_mouse(int vid, int type, int button, double fx, double fy, int dx, int dy);
void rd_viewer_key(int vid, int vk, int down);
void rd_viewer_settings(int vid, int quality, int monitor, int swap, int clip);
void rd_viewer_close(int vid);   /* 关闭并释放（界面窗口关闭时调用） */
int  rd_viewer_lock_fb(int vid, int *w, int *h, const uint8_t **bgra); /* 成功返回 0，需配对 unlock */
void rd_viewer_unlock_fb(int vid);
int  rd_viewer_info(int vid, char *name, int namelen, int *host_os, int *nmon, int mon_wh[16][2]);
int  rd_viewer_stats(int vid, int *fps, int *kbps, int *rtt);

void rd_host_disconnect_all(void);
void rd_clipboard_local(const char *utf8);

void rd_gen_password(char out[9]);
void rd_gen_device_id(char out[10]);
void rd_gen_token(char out[65]);

/* 配置文件（key=value 文本） */
int  rd_config_load(const char *path, rd_config *cfg);
int  rd_config_save(const char *path, const rd_config *cfg);
void rd_config_defaults(rd_config *cfg);

#endif
