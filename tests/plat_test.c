/* 测试用平台层（Linux 无界面）：合成画面 + 记录注入的键鼠事件。 */
#include "../src/common.h"
#include "../src/platform.h"
#include "../src/proto.h"

struct plat_capturer { int frame; };

int  g_moves, g_downs, g_ups, g_wheels, g_keys, g_last_x, g_last_y, g_last_vk;

int plat_os(void) { return OS_LINUX; }
void plat_hostname(char *buf, int len) {
    const char *n = getenv("RD_NAME");
    rd_strlcpy(buf, n ? n : "test-host", (size_t)len);
}
int plat_monitor_count(void) { return 2; }
int plat_monitor_rect(int idx, int *x, int *y, int *w, int *h) {
    *x = idx * 1920; *y = 0; *w = 1920; *h = 1080;
    return 0;
}
int plat_monitor_size(int idx, int *w, int *h) { (void)idx; *w = 1920; *h = 1080; return 0; }

plat_capturer *plat_capture_open(void) { return (plat_capturer *)calloc(1, sizeof(plat_capturer)); }
void plat_capture_close(plat_capturer *c) { free(c); }

int plat_capture_grab(plat_capturer *c, int monitor, int max_w, rd_image *img) {
    int w = 1920 > max_w ? max_w : 1920, h = w * 1080 / 1920, x, y;
    int bx = (c->frame * 7) % (w - 100), by = h / 3;
    size_t need = (size_t)w * h * 4;
    if (img->cap < need) { img->px = (uint8_t *)realloc(img->px, need); img->cap = need; }
    img->w = w; img->h = h;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++) {
            uint8_t *p = img->px + ((size_t)y * w + x) * 4;
            int in = x >= bx && x < bx + 100 && y >= by && y < by + 100;
            p[0] = in ? 0 : (uint8_t)(x * 255 / w);
            p[1] = in ? 0 : (uint8_t)(y * 255 / h);
            p[2] = in ? 255 : (uint8_t)(monitor ? 200 : 40);
            p[3] = 255;
        }
    /* 动画只在前 40 帧，之后静止，用于测试“静止后高质量补发” */
    if (c->frame < 40) c->frame++;
    return 0;
}

int plat_cursor_pos(int *x, int *y) { *x = g_last_x; *y = g_last_y; return 0; }
void plat_mouse_move(int x, int y) { g_moves++; g_last_x = x; g_last_y = y; }
void plat_mouse_button(int x, int y, int b, int down) {
    (void)b;
    g_last_x = x; g_last_y = y;
    if (down) g_downs++; else g_ups++;
}
void plat_mouse_wheel(int dx, int dy) { (void)dx; (void)dy; g_wheels++; }
void plat_key(int vk, int down) { (void)down; g_keys++; g_last_vk = vk; }
