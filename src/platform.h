/* 平台相关功能接口：截屏、键鼠注入。由 plat_win.c / plat_mac.c / plat_test.c 实现。 */
#ifndef RD_PLATFORM_H
#define RD_PLATFORM_H
#include <stdint.h>

typedef struct {
    int w, h;          /* 像素 */
    uint8_t *px;       /* BGRA，每行 w*4 字节 */
    size_t cap;
} rd_image;

typedef struct plat_capturer plat_capturer;

int   plat_os(void);                                   /* OS_WIN / OS_MAC / OS_LINUX */
void  plat_hostname(char *buf, int len);

int   plat_monitor_count(void);
/* 显示器在“输入坐标系”中的位置（Windows: 物理像素；Mac: 点），idx 从 0 开始 */
int   plat_monitor_rect(int idx, int *x, int *y, int *w, int *h);
/* 显示器的真实像素尺寸（用于界面显示） */
int   plat_monitor_size(int idx, int *w, int *h);

/* 截屏：每个截屏线程打开自己的 capturer。宽度超过 max_w 时等比缩小。成功返回 0 */
plat_capturer *plat_capture_open(void);
int   plat_capture_grab(plat_capturer *c, int monitor, int max_w, rd_image *img);
void  plat_capture_close(plat_capturer *c);

int   plat_cursor_pos(int *x, int *y);                 /* 输入坐标系 */

void  plat_mouse_move(int x, int y);
void  plat_mouse_button(int x, int y, int button, int down);
void  plat_mouse_wheel(int dx, int dy);                /* 单位：格，正数=向上/向右 */
void  plat_key(int vk, int down);                      /* Windows 虚拟键码（线上统一格式） */

#endif
