/* 画面编解码：分块差分 + JPEG。 */
#ifndef RD_MEDIA_H
#define RD_MEDIA_H
#include "common.h"
#include "platform.h"

typedef struct { rd_image prev; int have_prev; } rd_differ;

/* 与上一帧比较，把变化区域编码为 M_FRAME 内容写入 out。返回区域数（0=无变化） */
int  rd_frame_encode(rd_differ *d, const rd_image *img, int quality, int force_full, rd_buf *out);
void rd_differ_free(rd_differ *d);

/* 把 M_FRAME 解码到 BGRA 帧缓冲（必要时重新分配）。lock 为帧缓冲锁。成功返回 0 */
int  rd_frame_apply(const uint8_t *p, size_t n, uint8_t **fb, int *fb_w, int *fb_h, rd_mutex *lock);

/* 在截图上画鼠标箭头（截屏 API 不包含鼠标指针） */
void rd_draw_cursor(rd_image *img, int x, int y);

int  rd_image_reserve(rd_image *img, int w, int h);

#endif
