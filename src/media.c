#include "media.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_HDR
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#include "stb_image_write.h"

#define TILE 32
#define MAX_RECTS 48

int rd_image_reserve(rd_image *img, int w, int h) {
    size_t need = (size_t)w * (size_t)h * 4;
    if (need > img->cap) {
        uint8_t *p = (uint8_t *)realloc(img->px, need);
        if (!p) return -1;
        img->px = p;
        img->cap = need;
    }
    img->w = w;
    img->h = h;
    return 0;
}

void rd_differ_free(rd_differ *d) {
    free(d->prev.px);
    memset(d, 0, sizeof(*d));
}

typedef struct { int x0, y0, x1, y1; } rect;

static void jpg_write(void *ctx, void *data, int size) { rd_buf_append((rd_buf *)ctx, data, (size_t)size); }

static int encode_rects(const rd_image *img, const rect *r, int n, int quality, rd_buf *out) {
    uint8_t hdr[8];
    uint8_t *rgb = NULL;
    size_t rgbcap = 0;
    int i, x, y;
    out->len = 0;
    wr16(hdr, (uint16_t)img->w);
    wr16(hdr + 2, (uint16_t)img->h);
    wr16(hdr + 4, (uint16_t)n);
    rd_buf_append(out, hdr, 6);
    for (i = 0; i < n; i++) {
        int w = r[i].x1 - r[i].x0, h = r[i].y1 - r[i].y0;
        size_t need = (size_t)w * h * 3, lenpos;
        if (need > rgbcap) {
            uint8_t *np = (uint8_t *)realloc(rgb, need);
            if (!np) { free(rgb); return -1; }
            rgb = np;
            rgbcap = need;
        }
        for (y = 0; y < h; y++) {
            const uint8_t *src = img->px + ((size_t)(r[i].y0 + y) * img->w + r[i].x0) * 4;
            uint8_t *dst = rgb + (size_t)y * w * 3;
            for (x = 0; x < w; x++) {
                dst[0] = src[2];
                dst[1] = src[1];
                dst[2] = src[0];
                src += 4;
                dst += 3;
            }
        }
        wr16(hdr, (uint16_t)r[i].x0);
        wr16(hdr + 2, (uint16_t)r[i].y0);
        wr32(hdr + 4, 0);
        lenpos = out->len + 4;
        rd_buf_append(out, hdr, 8);
        stbi_write_jpg_to_func(jpg_write, out, w, h, 3, rgb, quality);
        wr32(out->p + lenpos, (uint32_t)(out->len - lenpos - 4));
    }
    free(rgb);
    return n;
}

int rd_frame_encode(rd_differ *d, const rd_image *img, int quality, int force_full, rd_buf *out) {
    rect rects[MAX_RECTS], active[256];
    int nr = 0, na = 0, tx, ty, i;
    int tw = (img->w + TILE - 1) / TILE, th = (img->h + TILE - 1) / TILE;
    int full = force_full || !d->have_prev || d->prev.w != img->w || d->prev.h != img->h;
    int overflow = 0;
    rect bbox = { img->w, img->h, 0, 0 };

    if (!full) {
        for (ty = 0; ty < th; ty++) {
            int y0 = ty * TILE, y1 = y0 + TILE > img->h ? img->h : y0 + TILE;
            rect runs[128];
            int nruns = 0, run_start = -1;
            for (tx = 0; tx <= tw; tx++) {
                int dirty = 0;
                if (tx < tw) {
                    int x0 = tx * TILE, x1 = x0 + TILE > img->w ? img->w : x0 + TILE, y;
                    size_t off, bytes = (size_t)(x1 - x0) * 4;
                    for (y = y0; y < y1 && !dirty; y++) {
                        off = ((size_t)y * img->w + x0) * 4;
                        if (memcmp(img->px + off, d->prev.px + off, bytes) != 0) dirty = 1;
                    }
                }
                if (dirty && run_start < 0) run_start = tx;
                if (!dirty && run_start >= 0) {
                    if (nruns < 128) {
                        rect r;
                        r.x0 = run_start * TILE;
                        r.x1 = tx * TILE > img->w ? img->w : tx * TILE;
                        r.y0 = y0;
                        r.y1 = y1;
                        runs[nruns++] = r;
                    }
                    run_start = -1;
                }
            }
            /* 与上一行横向范围相同的矩形向下延伸，其余的结束 */
            {
                rect next[256];
                int nn = 0, j;
                for (i = 0; i < na; i++) {
                    int merged = 0;
                    for (j = 0; j < nruns; j++) {
                        if (runs[j].x0 == active[i].x0 && runs[j].x1 == active[i].x1 && active[i].y1 == runs[j].y0) {
                            active[i].y1 = runs[j].y1;
                            runs[j].x0 = -1; /* 已用 */
                            merged = 1;
                            break;
                        }
                    }
                    if (merged) { if (nn < 256) next[nn++] = active[i]; }
                    else if (nr < MAX_RECTS) rects[nr++] = active[i];
                    else overflow = 1;
                }
                for (j = 0; j < nruns; j++)
                    if (runs[j].x0 >= 0 && nn < 256) next[nn++] = runs[j];
                memcpy(active, next, sizeof(rect) * (size_t)nn);
                na = nn;
            }
        }
        for (i = 0; i < na; i++) {
            if (nr < MAX_RECTS) rects[nr++] = active[i];
            else overflow = 1;
        }
        if (nr == 0) return 0;
        if (overflow) {
            for (i = 0; i < nr; i++) {
                if (rects[i].x0 < bbox.x0) bbox.x0 = rects[i].x0;
                if (rects[i].y0 < bbox.y0) bbox.y0 = rects[i].y0;
                if (rects[i].x1 > bbox.x1) bbox.x1 = rects[i].x1;
                if (rects[i].y1 > bbox.y1) bbox.y1 = rects[i].y1;
            }
            rects[0] = bbox;
            nr = 1;
        }
    } else {
        rects[0].x0 = 0; rects[0].y0 = 0; rects[0].x1 = img->w; rects[0].y1 = img->h;
        nr = 1;
    }

    if (rd_image_reserve(&d->prev, img->w, img->h) != 0) return -1;
    memcpy(d->prev.px, img->px, (size_t)img->w * img->h * 4);
    d->have_prev = 1;
    return encode_rects(img, rects, nr, quality, out);
}

int rd_frame_apply(const uint8_t *p, size_t n, uint8_t **fb, int *fb_w, int *fb_h, rd_mutex *lock) {
    int fw, fh, nr, i;
    size_t off = 6;
    typedef struct { int x, y, w, h; uint8_t *rgb; } tile;
    tile tiles[64];
    int nt = 0, ok = 0;
    if (n < 6) return -1;
    fw = rd16(p);
    fh = rd16(p + 2);
    nr = rd16(p + 4);
    if (fw <= 0 || fh <= 0 || nr > 64) return -1;
    for (i = 0; i < nr; i++) {
        int x, y, w, h, comp;
        uint32_t len;
        uint8_t *rgb;
        if (off + 8 > n) break;
        x = rd16(p + off);
        y = rd16(p + off + 2);
        len = rd32(p + off + 4);
        off += 8;
        if (len > n - off) break;
        rgb = stbi_load_from_memory(p + off, (int)len, &w, &h, &comp, 3);
        off += len;
        if (!rgb) continue;
        if (x + w > fw || y + h > fh) { stbi_image_free(rgb); continue; }
        tiles[nt].x = x; tiles[nt].y = y; tiles[nt].w = w; tiles[nt].h = h; tiles[nt].rgb = rgb;
        nt++;
    }
    rd_mutex_lock(lock);
    if (!*fb || *fb_w != fw || *fb_h != fh) {
        uint8_t *nfb = (uint8_t *)calloc((size_t)fw * fh, 4);
        if (nfb) {
            free(*fb);
            *fb = nfb;
            *fb_w = fw;
            *fb_h = fh;
        }
    }
    if (*fb && *fb_w == fw && *fb_h == fh) {
        for (i = 0; i < nt; i++) {
            int x, y;
            for (y = 0; y < tiles[i].h; y++) {
                const uint8_t *s = tiles[i].rgb + (size_t)y * tiles[i].w * 3;
                uint8_t *d = *fb + ((size_t)(tiles[i].y + y) * fw + tiles[i].x) * 4;
                for (x = 0; x < tiles[i].w; x++) {
                    d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255;
                    s += 3;
                    d += 4;
                }
            }
        }
        ok = 1;
    }
    rd_mutex_unlock(lock);
    for (i = 0; i < nt; i++) stbi_image_free(tiles[i].rgb);
    return ok ? 0 : -1;
}

static const char *ARROW[] = {
    "X",
    "XX",
    "X.X",
    "X..X",
    "X...X",
    "X....X",
    "X.....X",
    "X......X",
    "X.......X",
    "X........X",
    "X.....XXXXX",
    "X..X..X",
    "X.X X..X",
    "XX  X..X",
    "X    X..X",
    "     X..X",
    "      XX",
};

void rd_draw_cursor(rd_image *img, int cx, int cy) {
    int s = img->w >= 2400 ? 2 : 1, r, c, i, j;
    for (r = 0; r < (int)(sizeof(ARROW) / sizeof(ARROW[0])); r++) {
        const char *row = ARROW[r];
        for (c = 0; row[c]; c++) {
            uint8_t v;
            if (row[c] == 'X') v = 0;
            else if (row[c] == '.') v = 255;
            else continue;
            for (i = 0; i < s; i++)
                for (j = 0; j < s; j++) {
                    int x = cx + c * s + j, y = cy + r * s + i;
                    if (x >= 0 && y >= 0 && x < img->w && y < img->h) {
                        uint8_t *p = img->px + ((size_t)y * img->w + x) * 4;
                        p[0] = p[1] = p[2] = v;
                    }
                }
        }
    }
}
