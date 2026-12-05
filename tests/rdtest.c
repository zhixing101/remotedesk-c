/* 命令行集成测试：
 *   rdtest host <服务器|-> <端口> <密码>       作为被控端运行，打印设备码，30 秒后输出注入统计
 *   rdtest view <服务器|-> <目标> <密码>       作为控制端连接，收画面、发键鼠，输出结果
 */
#include "../src/common.h"
#include "../src/engine.h"
#include "../src/proto.h"

extern int g_moves, g_downs, g_ups, g_wheels, g_keys, g_last_x, g_last_y, g_last_vk;

static volatile int v_state, v_frames, v_info;
static char v_text[256];

static void cb_server(int st, const char *t) { printf("[server] %d %s\n", st, t); fflush(stdout); }
static void cb_host(int n, const char *d, int is_new) { printf("[host] sessions=%d new=%d %s\n", n, is_new, d); fflush(stdout); }
static void cb_vstate(int vid, int st, const char *t) {
    (void)vid;
    v_state = st;
    rd_strlcpy(v_text, t, sizeof(v_text));
    printf("[viewer] state=%d %s\n", st, t);
    fflush(stdout);
}
static void cb_frame(int vid) { (void)vid; v_frames++; }
static void cb_info(int vid) { (void)vid; v_info = 1; }
static void cb_clip(const char *t) { printf("[clip] %s\n", t); fflush(stdout); }
static void cb_id(const char *id, const char *tok) { (void)tok; printf("[id] %s\n", id); fflush(stdout); }

int main(int argc, char **argv) {
    rd_config cfg;
    rd_callbacks cb = { cb_server, cb_host, cb_vstate, cb_frame, cb_info, cb_clip, cb_id };
    if (argc < 5) { fprintf(stderr, "usage\n"); return 2; }
    setvbuf(stdout, NULL, _IONBF, 0);
    rd_config_defaults(&cfg);
    rd_gen_device_id(cfg.device_id);
    rd_gen_token(cfg.token);
    if (strcmp(argv[2], "-")) rd_strlcpy(cfg.server, argv[2], sizeof(cfg.server));

    if (!strcmp(argv[1], "host")) {
        int secs = getenv("RD_SECS") ? atoi(getenv("RD_SECS")) : 30, i;
        cfg.p2p_port = atoi(argv[3]);
        rd_engine_start(&cfg, &cb);
        rd_engine_set_passwords(argv[4], getenv("RD_FIXED"));
        printf("[id] %s port=%d\n", cfg.device_id, rd_engine_p2p_port());
        for (i = 0; i < secs * 10; i++) {
            rd_sleep_ms(100);
            if (i == 50) rd_clipboard_local("来自被控端的剪贴板");
        }
        printf("[inject] moves=%d downs=%d ups=%d wheels=%d keys=%d last=(%d,%d) vk=0x%02x\n", g_moves, g_downs,
               g_ups, g_wheels, g_keys, g_last_x, g_last_y, g_last_vk);
        return 0;
    } else {
        int vid, i, w = 0, h = 0, fps = 0, kbps = 0, rtt = 0, nmon = 0, os = 0;
        const uint8_t *px;
        char name[64] = "";
        int mon[16][2];
        uint64_t t0;
        cfg.p2p_port = 0;
        rd_engine_start(&cfg, &cb);
        rd_engine_set_allow(0);
        t0 = rd_now_ms();
        vid = rd_connect(argv[3], argv[4]);
        if (vid <= 0) { printf("connect err %d\n", vid); return 1; }
        while (v_state != RD_VS_CONNECTED && v_state != RD_VS_FAILED && rd_now_ms() - t0 < 20000) rd_sleep_ms(20);
        if (v_state != RD_VS_CONNECTED) { printf("RESULT FAIL %s\n", v_text); return 1; }
        printf("connected in %llu ms\n", (unsigned long long)(rd_now_ms() - t0));
        while (!v_info && rd_now_ms() - t0 < 25000) rd_sleep_ms(20);
        rd_viewer_info(vid, name, sizeof(name), &os, &nmon, mon);
        printf("info: name=%s os=%d monitors=%d (%dx%d)\n", name, os, nmon, mon[0][0], mon[0][1]);
        rd_viewer_settings(vid, 1, 1, 1, 1);
        rd_sleep_ms(2500);
        for (i = 0; i < 50; i++) { rd_viewer_mouse(vid, 0, 0, i / 50.0, 0.5, 0, 0); rd_sleep_ms(5); }
        rd_viewer_mouse(vid, 0, 0, 0.5, 0.25, 0, 0);
        rd_viewer_mouse(vid, 1, 0, 0.5, 0.25, 0, 0);
        rd_viewer_mouse(vid, 2, 0, 0.5, 0.25, 0, 0);
        rd_viewer_mouse(vid, 3, 0, 0, 0, 0, -3);
        rd_viewer_key(vid, 0xA2, 1); /* 左 Ctrl（开启互换后被控端应收到 0x5B） */
        rd_viewer_key(vid, 'C', 1);
        rd_viewer_key(vid, 'C', 0);
        rd_viewer_key(vid, 0xA2, 0);
        rd_clipboard_local("来自控制端的剪贴板");
        rd_sleep_ms(1500);
        rd_viewer_stats(vid, &fps, &kbps, &rtt);
        if (rd_viewer_lock_fb(vid, &w, &h, &px) == 0) {
            /* 采样红色方块所在行，确认画面内容正确解码 */
            int x, red = 0;
            for (x = 0; x < w; x++) {
                const uint8_t *p = px + ((size_t)(h / 3 + 50) * w + x) * 4;
                if (p[2] > 200 && p[1] < 60 && p[0] < 60) red++;
            }
            rd_viewer_unlock_fb(vid);
            printf("frames=%d fb=%dx%d red_pixels_in_row=%d fps=%d kbps=%d rtt=%dms\n", v_frames, w, h, red, fps, kbps, rtt);
        }
        rd_viewer_close(vid);
        rd_sleep_ms(300);
        printf("RESULT OK\n");
        return 0;
    }
}
