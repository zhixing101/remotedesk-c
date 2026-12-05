/* Windows 平台层（Windows 7 及以上）：GDI 截屏 + SendInput 键鼠注入。
 * 进程需开启 DPI 感知（见 ui_win.c），此时截屏与鼠标坐标都是物理像素。 */
#include "common.h"
#include "platform.h"
#include "proto.h"
#include "media.h"

struct plat_capturer {
    HDC scr, mem;
    HBITMAP bmp, old;
    void *bits;
    int w, h;
};

typedef struct { RECT r[16]; int n; } mon_list;

static BOOL CALLBACK mon_cb(HMONITOR hm, HDC dc, LPRECT rc, LPARAM lp) {
    mon_list *l = (mon_list *)lp;
    MONITORINFO mi;
    (void)dc; (void)rc;
    mi.cbSize = sizeof(mi);
    if (l->n < 16 && GetMonitorInfoW(hm, &mi)) {
        if (mi.dwFlags & MONITORINFOF_PRIMARY) { /* 主显示器排第一 */
            memmove(&l->r[1], &l->r[0], sizeof(RECT) * (size_t)l->n);
            l->r[0] = mi.rcMonitor;
        } else {
            l->r[l->n] = mi.rcMonitor;
        }
        l->n++;
    }
    return TRUE;
}

static void get_mons(mon_list *l) {
    l->n = 0;
    EnumDisplayMonitors(NULL, NULL, mon_cb, (LPARAM)l);
    if (l->n == 0) {
        l->r[0].left = 0; l->r[0].top = 0;
        l->r[0].right = GetSystemMetrics(SM_CXSCREEN);
        l->r[0].bottom = GetSystemMetrics(SM_CYSCREEN);
        l->n = 1;
    }
}

int plat_os(void) { return OS_WIN; }

void plat_hostname(char *buf, int len) {
    wchar_t w[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(w, &n)) WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, len, NULL, NULL);
    else rd_strlcpy(buf, "Windows", (size_t)len);
}

int plat_monitor_count(void) {
    mon_list l;
    get_mons(&l);
    return l.n;
}

int plat_monitor_rect(int idx, int *x, int *y, int *w, int *h) {
    mon_list l;
    get_mons(&l);
    if (idx < 0 || idx >= l.n) idx = 0;
    *x = l.r[idx].left;
    *y = l.r[idx].top;
    *w = l.r[idx].right - l.r[idx].left;
    *h = l.r[idx].bottom - l.r[idx].top;
    return 0;
}

int plat_monitor_size(int idx, int *w, int *h) {
    int x, y;
    return plat_monitor_rect(idx, &x, &y, w, h);
}

plat_capturer *plat_capture_open(void) {
    plat_capturer *c = (plat_capturer *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->scr = GetDC(NULL);
    c->mem = CreateCompatibleDC(c->scr);
    if (!c->scr || !c->mem) { plat_capture_close(c); return NULL; }
    return c;
}

void plat_capture_close(plat_capturer *c) {
    if (!c) return;
    if (c->bmp) { SelectObject(c->mem, c->old); DeleteObject(c->bmp); }
    if (c->mem) DeleteDC(c->mem);
    if (c->scr) ReleaseDC(NULL, c->scr);
    free(c);
}

int plat_capture_grab(plat_capturer *c, int monitor, int max_w, rd_image *img) {
    int x, y, sw, sh, tw, th;
    BOOL ok;
    plat_monitor_rect(monitor, &x, &y, &sw, &sh);
    if (sw <= 0 || sh <= 0) return -1;
    tw = sw > max_w ? max_w : sw;
    th = (int)((double)sh * tw / sw + 0.5);
    if (!c->bmp || c->w != tw || c->h != th) {
        BITMAPINFO bi;
        if (c->bmp) { SelectObject(c->mem, c->old); DeleteObject(c->bmp); c->bmp = NULL; }
        memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = tw;
        bi.bmiHeader.biHeight = -th; /* 自上而下 */
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        c->bmp = CreateDIBSection(c->mem, &bi, DIB_RGB_COLORS, &c->bits, NULL, 0);
        if (!c->bmp) return -1;
        c->old = (HBITMAP)SelectObject(c->mem, c->bmp);
        c->w = tw;
        c->h = th;
    }
    if (tw == sw) {
        ok = BitBlt(c->mem, 0, 0, tw, th, c->scr, x, y, SRCCOPY);
    } else {
        SetStretchBltMode(c->mem, HALFTONE);
        SetBrushOrgEx(c->mem, 0, 0, NULL);
        ok = StretchBlt(c->mem, 0, 0, tw, th, c->scr, x, y, sw, sh, SRCCOPY);
    }
    GdiFlush();
    if (!ok) {
        /* 屏幕 DC 可能因桌面切换（锁屏、UAC）失效，重建 */
        ReleaseDC(NULL, c->scr);
        c->scr = GetDC(NULL);
        return -1;
    }
    if (rd_image_reserve(img, tw, th) != 0) return -1;
    memcpy(img->px, c->bits, (size_t)tw * th * 4);
    return 0;
}

int plat_cursor_pos(int *x, int *y) {
    POINT p;
    if (!GetCursorPos(&p)) return -1;
    *x = p.x;
    *y = p.y;
    return 0;
}

static void send_mouse(DWORD flags, LONG dx, LONG dy, DWORD data) {
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_MOUSE;
    in.mi.dx = dx;
    in.mi.dy = dy;
    in.mi.mouseData = data;
    in.mi.dwFlags = flags;
    SendInput(1, &in, sizeof(in));
}

void plat_mouse_move(int x, int y) {
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    LONG nx, ny;
    if (vw <= 1 || vh <= 1) { SetCursorPos(x, y); return; }
    /* 归一化到 0..65535，向上取整保证落在目标像素上 */
    nx = (LONG)(((LONGLONG)(x - vx) * 65536 + vw - 1) / vw);
    ny = (LONG)(((LONGLONG)(y - vy) * 65536 + vh - 1) / vh);
    send_mouse(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK, nx, ny, 0);
}

void plat_mouse_button(int x, int y, int button, int down) {
    static const DWORD F[3][2] = {
        { MOUSEEVENTF_LEFTUP, MOUSEEVENTF_LEFTDOWN },
        { MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_RIGHTDOWN },
        { MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_MIDDLEDOWN },
    };
    if (button < 0 || button > 2) return;
    plat_mouse_move(x, y);
    send_mouse(F[button][down ? 1 : 0], 0, 0, 0);
}

void plat_mouse_wheel(int dx, int dy) {
    if (dy) send_mouse(MOUSEEVENTF_WHEEL, 0, 0, (DWORD)(dy * WHEEL_DELTA));
    if (dx) send_mouse(0x01000 /* MOUSEEVENTF_HWHEEL */, 0, 0, (DWORD)(dx * WHEEL_DELTA));
}

static int is_extended(int vk) {
    switch (vk) {
    case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_RCONTROL: case VK_RMENU:
    case VK_LWIN: case VK_RWIN: case VK_APPS: case VK_DIVIDE: case VK_NUMLOCK: case VK_SNAPSHOT:
        return 1;
    }
    return 0;
}

void plat_key(int vk, int down) {
    INPUT in;
    memset(&in, 0, sizeof(in));
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = (WORD)vk;
    in.ki.wScan = (WORD)MapVirtualKeyW((UINT)vk, 0 /* MAPVK_VK_TO_VSC */);
    in.ki.dwFlags = (down ? 0 : KEYEVENTF_KEYUP) | (is_extended(vk) ? KEYEVENTF_EXTENDEDKEY : 0);
    SendInput(1, &in, sizeof(in));
}
