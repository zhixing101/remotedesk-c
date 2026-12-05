/* Windows 界面（纯 Win32 API，C 语言），支持 Windows 7 及以上。 */
#include "common.h"
#include "engine.h"
#include "proto.h"
#include <commctrl.h>
#include <shlobj.h>
#include <imm.h>

#define WM_RD_SERVER  (WM_APP + 1)
#define WM_RD_HOSTS   (WM_APP + 2)
#define WM_RD_VSTATE  (WM_APP + 3)
#define WM_RD_FRAME   (WM_APP + 4)
#define WM_RD_VINFO   (WM_APP + 5)
#define WM_RD_CLIP    (WM_APP + 6)
#define WM_RD_DEVID   (WM_APP + 7)

enum {
    ID_COPY = 100, ID_REFRESH, ID_ALLOW, ID_CONNECT, ID_SETTINGS, ID_DISCONNECT_HOST,
    ID_V_MON = 200, ID_V_QUAL, ID_V_CLIP, ID_V_SWAP, ID_V_CLOSE,
    ID_S_SAVE = 300, ID_S_CANCEL
};

typedef struct {
    int vid;
    HWND hwnd, mon, qual, clip, swap, close, stat, lmon, lqual;
    int vx, vy, vw, vh;        /* 画面在窗口中的位置 */
    int bar_h, wheel_acc, hwheel_acc, buttons;
    uint8_t keys[256];
    volatile LONG frame_pending;
} viewer_t;

#define MAX_VIEWERS 8
static viewer_t g_v[MAX_VIEWERS];

static HINSTANCE g_inst;
static HWND g_main, hId, hPw, hAllow, hLan, hTarget, hPass, hConnect, hConnStat, hSess, hSessBtn, hSrv;
static HFONT g_font, g_big, g_mid;
static HBRUSH g_bg;
static int g_dpi = 96;
static rd_config g_cfg;
static char g_cfgpath[1024];
static char g_temp_pw[9];
static int g_pending_vid;
static int g_srv_status = RD_SRV_NONE;
static COLORREF g_conn_color, g_sess_color = RGB(192, 57, 43);
static DWORD g_clip_seq;
static HHOOK g_hook;

static int S(int v) { return MulDiv(v, g_dpi, 96); }

/* ================================================================ 字符串 */
static wchar_t *to_w(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)(n > 0 ? n : 1));
    if (!w) return NULL;
    if (n <= 0) { w[0] = 0; return w; }
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static char *to_u8(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = (char *)malloc((size_t)(n > 0 ? n : 1));
    if (!s) return NULL;
    if (n <= 0) { s[0] = 0; return s; }
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

static void set_text_u8(HWND h, const char *s) {
    wchar_t *w = to_w(s);
    if (w) { SetWindowTextW(h, w); free(w); }
}

static void get_text_u8(HWND h, char *out, int len) {
    wchar_t w[512];
    char *s;
    GetWindowTextW(h, w, 512);
    s = to_u8(w);
    rd_strlcpy(out, s ? s : "", (size_t)len);
    free(s);
}

static void trim(char *s) {
    char *b = s, *e;
    while (*b == ' ' || *b == '\t') b++;
    memmove(s, b, strlen(b) + 1);
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
}

/* ================================================================ 引擎回调（引擎线程中，只做转发） */
static void cb_server(int st, const char *t) { PostMessageW(g_main, WM_RD_SERVER, (WPARAM)(st + 1), (LPARAM)_strdup(t)); }
static void cb_hosts(int n, const char *d, int is_new) {
    PostMessageW(g_main, WM_RD_HOSTS, (WPARAM)(n | (is_new << 16)), (LPARAM)_strdup(d));
}
typedef struct { int vid, state; char text[256]; } vstate_msg;
static void cb_vstate(int vid, int st, const char *t) {
    vstate_msg *m = (vstate_msg *)malloc(sizeof(*m));
    if (!m) return;
    m->vid = vid;
    m->state = st;
    rd_strlcpy(m->text, t, sizeof(m->text));
    PostMessageW(g_main, WM_RD_VSTATE, 0, (LPARAM)m);
}
static void cb_frame(int vid) {
    int i;
    for (i = 0; i < MAX_VIEWERS; i++) {
        if (g_v[i].vid == vid && g_v[i].hwnd) {
            if (InterlockedExchange(&g_v[i].frame_pending, 1) == 0) PostMessageW(g_v[i].hwnd, WM_RD_FRAME, 0, 0);
            return;
        }
    }
}
static void cb_vinfo(int vid) { PostMessageW(g_main, WM_RD_VINFO, (WPARAM)vid, 0); }
static void cb_clip(const char *t) { PostMessageW(g_main, WM_RD_CLIP, 0, (LPARAM)_strdup(t)); }
static void cb_devid(const char *id, const char *tok) {
    char *s = (char *)malloc(80);
    if (!s) return;
    snprintf(s, 80, "%s %s", id, tok);
    PostMessageW(g_main, WM_RD_DEVID, 0, (LPARAM)s);
}

/* ================================================================ 剪贴板 */
static void clip_set(const char *u8) {
    wchar_t *w = to_w(u8);
    size_t bytes;
    HGLOBAL g;
    if (!w) return;
    bytes = (wcslen(w) + 1) * sizeof(wchar_t);
    g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (g) {
        void *p = GlobalLock(g);
        memcpy(p, w, bytes);
        GlobalUnlock(g);
        if (OpenClipboard(g_main)) {
            EmptyClipboard();
            if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
            CloseClipboard();
        } else {
            GlobalFree(g);
        }
    }
    free(w);
    g_clip_seq = GetClipboardSequenceNumber();
}

static void clip_poll(void) {
    DWORD seq = GetClipboardSequenceNumber();
    if (seq == g_clip_seq) return;
    g_clip_seq = seq;
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !OpenClipboard(g_main)) return;
    {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        if (h) {
            const wchar_t *w = (const wchar_t *)GlobalLock(h);
            if (w) {
                char *u = to_u8(w);
                GlobalUnlock(h);
                CloseClipboard();
                if (u) { rd_clipboard_local(u); free(u); }
                return;
            }
        }
    }
    CloseClipboard();
}

/* ================================================================ 控件工具 */
static HWND mk(const wchar_t *cls, const wchar_t *text, DWORD style, int x, int y, int w, int h, HWND parent, int id,
               HFONT font) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), parent,
                             (HMENU)(INT_PTR)id, g_inst, NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)(font ? font : g_font), TRUE);
    return c;
}

static HWND mk_edit(const wchar_t *text, DWORD style, int x, int y, int w, int h, HWND parent, int id, HFONT f) {
    HWND c = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | style,
                             S(x), S(y), S(w), S(h), parent, (HMENU)(INT_PTR)id, g_inst, NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)(f ? f : g_font), TRUE);
    return c;
}

static void fmt_id(const char *id, wchar_t *out, int n) {
    _snwprintf(out, (size_t)n, L"%.3S %.3S %.3S", id, id + 3, id + 6);
    out[n - 1] = 0;
}

static void update_lan_label(void) {
    uint32_t ips[4];
    int n = rd_local_ipv4s(ips, 4), port = rd_engine_p2p_port();
    char buf[256];
    if (!g_cfg.allow_direct) {
        set_text_u8(hLan, "IP 直连：已关闭");
        return;
    }
    if (n > 0) {
        struct sockaddr_in a;
        char s[32];
        memset(&a, 0, sizeof(a));
        a.sin_addr.s_addr = ips[0];
        a.sin_port = htons((uint16_t)port);
        snprintf(buf, sizeof(buf), "IP 直连地址：%s", rd_addr_str(&a, s));
    } else {
        snprintf(buf, sizeof(buf), "IP 直连端口：%d (UDP)", port);
    }
    set_text_u8(hLan, buf);
}

static void config_path(void) {
    wchar_t dir[MAX_PATH], full[MAX_PATH + 64];
    char *u;
    if (SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, dir) != S_OK) GetTempPathW(MAX_PATH, dir);
    _snwprintf(full, MAX_PATH + 64, L"%s\\RemoteDesk", dir);
    full[MAX_PATH + 63] = 0;
    CreateDirectoryW(full, NULL);
    wcscat(full, L"\\config.txt");
    u = to_u8(full);
    rd_strlcpy(g_cfgpath, u ? u : "config.txt", sizeof(g_cfgpath));
    free(u);
}

/* ================================================================ 远程画面窗口 */
static viewer_t *viewer_by_hwnd(HWND h) {
    int i;
    for (i = 0; i < MAX_VIEWERS; i++) if (g_v[i].hwnd == h) return &g_v[i];
    return NULL;
}
static viewer_t *viewer_by_vid(int vid) {
    int i;
    for (i = 0; i < MAX_VIEWERS; i++) if (g_v[i].hwnd && g_v[i].vid == vid) return &g_v[i];
    return NULL;
}

static void viewer_apply(viewer_t *v) {
    int q = (int)SendMessageW(v->qual, CB_GETCURSEL, 0, 0);
    int m = (int)SendMessageW(v->mon, CB_GETCURSEL, 0, 0);
    rd_viewer_settings(v->vid, q < 0 ? 1 : q, m < 0 ? 0 : m, SendMessageW(v->swap, BM_GETCHECK, 0, 0) == BST_CHECKED,
                       SendMessageW(v->clip, BM_GETCHECK, 0, 0) == BST_CHECKED);
}

static void viewer_release_keys(viewer_t *v) {
    int k;
    for (k = 0; k < 256; k++) if (v->keys[k]) { rd_viewer_key(v->vid, k, 0); v->keys[k] = 0; }
}

static void viewer_layout(viewer_t *v) {
    RECT rc;
    int x = S(8), y = S(6), h = S(24), w;
    GetClientRect(v->hwnd, &rc);
    v->bar_h = S(36);
    MoveWindow(v->lmon, x, y + S(4), S(44), h, TRUE); x += S(46);
    MoveWindow(v->mon, x, y, S(170), S(200), TRUE); x += S(180);
    MoveWindow(v->lqual, x, y + S(4), S(32), h, TRUE); x += S(34);
    MoveWindow(v->qual, x, y, S(70), S(200), TRUE); x += S(82);
    MoveWindow(v->clip, x, y, S(96), h, TRUE); x += S(100);
    MoveWindow(v->swap, x, y, S(150), h, TRUE); x += S(156);
    w = rc.right - S(78);
    MoveWindow(v->close, w, y, S(70), h, TRUE);
    MoveWindow(v->stat, x, y + S(4), w - x - S(8) > 0 ? w - x - S(8) : 0, h, TRUE);
}

static int viewer_norm(viewer_t *v, int x, int y, double *fx, double *fy, int clamp) {
    if (v->vw <= 0 || v->vh <= 0) return 0;
    *fx = (double)(x - v->vx) / v->vw;
    *fy = (double)(y - v->vy) / v->vh;
    if (*fx < 0 || *fy < 0 || *fx > 1 || *fy > 1) {
        if (!clamp) return 0;
        *fx = *fx < 0 ? 0 : (*fx > 1 ? 1 : *fx);
        *fy = *fy < 0 ? 0 : (*fy > 1 ? 1 : *fy);
    }
    return 1;
}

static void viewer_paint(viewer_t *v) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(v->hwnd, &ps);
    RECT rc, bar;
    int w, h, aw, ah;
    const uint8_t *px;
    GetClientRect(v->hwnd, &rc);
    bar = rc;
    bar.bottom = v->bar_h;
    FillRect(dc, &bar, GetSysColorBrush(COLOR_BTNFACE));
    aw = rc.right;
    ah = rc.bottom - v->bar_h;
    if (ah > 0 && rd_viewer_lock_fb(v->vid, &w, &h, &px) == 0) {
        BITMAPINFO bi;
        double sc = (double)aw / w < (double)ah / h ? (double)aw / w : (double)ah / h;
        RECT r;
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        v->vw = (int)(w * sc);
        v->vh = (int)(h * sc);
        v->vx = (aw - v->vw) / 2;
        v->vy = v->bar_h + (ah - v->vh) / 2;
        memset(&bi, 0, sizeof(bi));
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        SetStretchBltMode(dc, sc < 1.0 ? HALFTONE : COLORONCOLOR);
        SetBrushOrgEx(dc, 0, 0, NULL);
        StretchDIBits(dc, v->vx, v->vy, v->vw, v->vh, 0, 0, w, h, px, &bi, DIB_RGB_COLORS, SRCCOPY);
        rd_viewer_unlock_fb(v->vid);
        /* 黑边 */
        SetRect(&r, 0, v->bar_h, aw, v->vy); FillRect(dc, &r, black);
        SetRect(&r, 0, v->vy + v->vh, aw, rc.bottom); FillRect(dc, &r, black);
        SetRect(&r, 0, v->vy, v->vx, v->vy + v->vh); FillRect(dc, &r, black);
        SetRect(&r, v->vx + v->vw, v->vy, aw, v->vy + v->vh); FillRect(dc, &r, black);
    } else if (ah > 0) {
        RECT r;
        SetRect(&r, 0, v->bar_h, aw, rc.bottom);
        FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(200, 200, 200));
        SelectObject(dc, g_font);
        DrawTextW(dc, L"正在等待画面…", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    EndPaint(v->hwnd, &ps);
}

static int map_vk(WPARAM wp, LPARAM lp) {
    int vk = (int)wp, ext = (lp >> 24) & 1;
    if (vk == VK_SHIFT) return (int)MapVirtualKeyW((UINT)((lp >> 16) & 0xFF), 3 /* MAPVK_VSC_TO_VK_EX */);
    if (vk == VK_CONTROL) return ext ? VK_RCONTROL : VK_LCONTROL;
    if (vk == VK_MENU) return ext ? VK_RMENU : VK_LMENU;
    return vk;
}

static LRESULT CALLBACK ViewerProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    viewer_t *v = viewer_by_hwnd(h);
    double fx, fy;
    switch (msg) {
    case WM_SIZE:
        if (v) { viewer_layout(v); InvalidateRect(h, NULL, FALSE); }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        if (v) { viewer_paint(v); return 0; }
        break;
    case WM_RD_FRAME:
        if (v) {
            RECT r;
            InterlockedExchange(&v->frame_pending, 0);
            GetClientRect(h, &r);
            r.top = v->bar_h;
            InvalidateRect(h, &r, FALSE);
        }
        return 0;
    case WM_TIMER:
        if (v) {
            int fps, kbps, rtt;
            if (rd_viewer_stats(v->vid, &fps, &kbps, &rtt) == 0) {
                wchar_t b[128];
                _snwprintf(b, 128, L"P2P 直连  %d 帧/秒  %d kbps  延迟 %d ms", fps, kbps, rtt);
                b[127] = 0;
                SetWindowTextW(v->stat, b);
            }
        }
        return 0;
    case WM_COMMAND:
        if (!v) break;
        switch (LOWORD(wp)) {
        case ID_V_MON: case ID_V_QUAL:
            if (HIWORD(wp) == CBN_SELCHANGE) { viewer_apply(v); SetFocus(h); }
            if (HIWORD(wp) == CBN_CLOSEUP) SetFocus(h);
            break;
        case ID_V_CLIP: case ID_V_SWAP:
            viewer_apply(v);
            SetFocus(h);
            break;
        case ID_V_CLOSE:
            PostMessageW(h, WM_CLOSE, 0, 0);
            break;
        }
        return 0;
    case WM_MOUSEMOVE:
        if (v && viewer_norm(v, (short)LOWORD(lp), (short)HIWORD(lp), &fx, &fy, v->buttons != 0))
            rd_viewer_mouse(v->vid, MOUSE_MOVE, 0, fx, fy, 0, 0);
        return 0;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN:
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP:
        if (v) {
            int b = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) ? BTN_LEFT
                  : (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP) ? BTN_RIGHT : BTN_MIDDLE;
            int down = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN;
            SetFocus(h);
            if (down) {
                if (!viewer_norm(v, (short)LOWORD(lp), (short)HIWORD(lp), &fx, &fy, 0)) return 0;
                v->buttons |= 1 << b;
                SetCapture(h);
            } else {
                if (!(v->buttons & (1 << b))) return 0;
                viewer_norm(v, (short)LOWORD(lp), (short)HIWORD(lp), &fx, &fy, 1);
                v->buttons &= ~(1 << b);
                if (!v->buttons) ReleaseCapture();
            }
            rd_viewer_mouse(v->vid, down ? MOUSE_DOWN : MOUSE_UP, b, fx, fy, 0, 0);
        }
        return 0;
    case WM_MOUSEWHEEL:
    case 0x020E: /* WM_MOUSEHWHEEL */
        if (v) {
            int *acc = msg == WM_MOUSEWHEEL ? &v->wheel_acc : &v->hwheel_acc, steps;
            *acc += GET_WHEEL_DELTA_WPARAM(wp);
            steps = *acc / WHEEL_DELTA;
            if (steps) {
                *acc -= steps * WHEEL_DELTA;
                if (msg == WM_MOUSEWHEEL) rd_viewer_mouse(v->vid, MOUSE_WHEEL, 0, 0, 0, 0, steps);
                else rd_viewer_mouse(v->vid, MOUSE_WHEEL, 0, 0, 0, steps, 0);
            }
        }
        return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN:
        if (v) {
            int vk = map_vk(wp, lp);
            if (vk > 0 && vk < 256) { v->keys[vk] = 1; rd_viewer_key(v->vid, vk, 1); }
        }
        return 0; /* 不交给系统：Alt 不会激活菜单，Alt+F4 也发给对方 */
    case WM_KEYUP: case WM_SYSKEYUP:
        if (v) {
            int vk = map_vk(wp, lp);
            if (vk == VK_SNAPSHOT) rd_viewer_key(v->vid, vk, 1); /* PrintScreen 只有抬起消息 */
            if (vk > 0 && vk < 256) { v->keys[vk] = 0; rd_viewer_key(v->vid, vk, 0); }
        }
        return 0;
    case WM_CHAR: case WM_SYSCHAR: case WM_DEADCHAR: case WM_SYSDEADCHAR:
        return 0;
    case WM_KILLFOCUS:
        if (v) viewer_release_keys(v);
        return 0;
    case WM_CLOSE:
        if (v) {
            viewer_release_keys(v);
            rd_viewer_close(v->vid);
            KillTimer(h, 1);
            v->hwnd = NULL;
            v->vid = 0;
        }
        DestroyWindow(h);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

/* 远程窗口在前台时，拦截 Win 键、Alt+Tab、Ctrl+Esc 发给对方 */
static LRESULT CALLBACK LLKeyProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION) {
        KBDLLHOOKSTRUCT *k = (KBDLLHOOKSTRUCT *)lp;
        viewer_t *v = viewer_by_hwnd(GetForegroundWindow());
        if (v && GetFocus() == v->hwnd && !(k->flags & LLKHF_INJECTED)) {
            int alt = (k->flags & LLKHF_ALTDOWN) != 0, ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            int vk = (int)k->vkCode;
            if (vk == VK_LWIN || vk == VK_RWIN || (vk == VK_TAB && alt) || (vk == VK_ESCAPE && (alt || ctrl))) {
                int down = wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN;
                v->keys[vk] = (uint8_t)down;
                rd_viewer_key(v->vid, vk, down);
                return 1;
            }
        }
    }
    return CallNextHookEx(g_hook, code, wp, lp);
}

static void viewer_open(int vid, const char *target) {
    viewer_t *v = NULL;
    RECT wa;
    int i, w, h;
    wchar_t title[200], *tw;
    static const wchar_t *Q[3] = { L"流畅", L"标准", L"高清" };
    for (i = 0; i < MAX_VIEWERS; i++) if (!g_v[i].hwnd) { v = &g_v[i]; break; }
    if (!v) { rd_viewer_close(vid); return; }
    memset(v, 0, sizeof(*v));
    v->vid = vid;
    v->bar_h = S(36);
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    w = (wa.right - wa.left) * 85 / 100;
    h = (wa.bottom - wa.top) * 85 / 100;
    tw = to_w(target);
    _snwprintf(title, 200, L"远程控制 - %s", tw ? tw : L"");
    title[199] = 0;
    free(tw);
    v->hwnd = CreateWindowExW(0, L"RDViewer", title, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                              wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - h) / 2, w, h,
                              NULL, NULL, g_inst, NULL);
    v->lmon = mk(L"STATIC", L"显示器", 0, 0, 0, 10, 10, v->hwnd, 0, NULL);
    v->mon = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 0, 0, 10, 10, v->hwnd, ID_V_MON, NULL);
    v->lqual = mk(L"STATIC", L"画质", 0, 0, 0, 10, 10, v->hwnd, 0, NULL);
    v->qual = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST, 0, 0, 10, 10, v->hwnd, ID_V_QUAL, NULL);
    v->clip = mk(L"BUTTON", L"同步剪贴板", BS_AUTOCHECKBOX, 0, 0, 10, 10, v->hwnd, ID_V_CLIP, NULL);
    v->swap = mk(L"BUTTON", L"Ctrl ⇄ Command 互换", BS_AUTOCHECKBOX, 0, 0, 10, 10, v->hwnd, ID_V_SWAP, NULL);
    v->close = mk(L"BUTTON", L"断开", BS_PUSHBUTTON, 0, 0, 10, 10, v->hwnd, ID_V_CLOSE, NULL);
    v->stat = mk(L"STATIC", L"", SS_RIGHT, 0, 0, 10, 10, v->hwnd, 0, NULL);
    for (i = 0; i < 3; i++) SendMessageW(v->qual, CB_ADDSTRING, 0, (LPARAM)Q[i]);
    SendMessageW(v->qual, CB_SETCURSEL, 1, 0);
    SendMessageW(v->mon, CB_ADDSTRING, 0, (LPARAM)L"显示器 1");
    SendMessageW(v->mon, CB_SETCURSEL, 0, 0);
    SendMessageW(v->clip, BM_SETCHECK, BST_CHECKED, 0);
    ImmAssociateContext(v->hwnd, NULL); /* 关闭本机输入法，按键原样发给对方，用对方的输入法打字 */
    viewer_layout(v);
    SetTimer(v->hwnd, 1, 1000, NULL);
    ShowWindow(v->hwnd, SW_SHOW);
    SetForegroundWindow(v->hwnd);
    SetFocus(v->hwnd);
}

static void viewer_info(int vid) {
    viewer_t *v = viewer_by_vid(vid);
    char name[64];
    int os = 0, nmon = 0, mon[16][2], i;
    if (!v || rd_viewer_info(vid, name, sizeof(name), &os, &nmon, mon) != 0) return;
    SendMessageW(v->mon, CB_RESETCONTENT, 0, 0);
    for (i = 0; i < nmon; i++) {
        wchar_t b[64];
        _snwprintf(b, 64, L"显示器 %d (%dx%d)", i + 1, mon[i][0], mon[i][1]);
        b[63] = 0;
        SendMessageW(v->mon, CB_ADDSTRING, 0, (LPARAM)b);
    }
    SendMessageW(v->mon, CB_SETCURSEL, 0, 0);
    SendMessageW(v->swap, BM_SETCHECK, os == OS_MAC ? BST_CHECKED : BST_UNCHECKED, 0);
    if (name[0]) {
        wchar_t t[200], *wn = to_w(name);
        _snwprintf(t, 200, L"远程控制 - %s", wn ? wn : L"");
        t[199] = 0;
        free(wn);
        SetWindowTextW(v->hwnd, t);
    }
    viewer_apply(v);
}

/* ================================================================ 设置对话框 */
static HWND s_wnd, s_server, s_port, s_direct, s_fixed;
static int s_done;

static LRESULT CALLBACK SettingsProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_COMMAND:
        if (LOWORD(wp) == ID_S_SAVE) {
            char server[128], port[16], fixed[64];
            int p;
            get_text_u8(s_server, server, sizeof(server));
            get_text_u8(s_port, port, sizeof(port));
            get_text_u8(s_fixed, fixed, sizeof(fixed));
            trim(server);
            trim(fixed);
            p = atoi(port);
            if (p <= 0 || p > 65535) { MessageBoxW(h, L"端口无效", L"设置", MB_ICONWARNING); return 0; }
            if (fixed[0] && strlen(fixed) < 8) { MessageBoxW(h, L"固定密码至少 8 位", L"设置", MB_ICONWARNING); return 0; }
            rd_strlcpy(g_cfg.server, server, sizeof(g_cfg.server));
            g_cfg.p2p_port = p;
            g_cfg.allow_direct = SendMessageW(s_direct, BM_GETCHECK, 0, 0) == BST_CHECKED;
            rd_strlcpy(g_cfg.fixed_pw, fixed, sizeof(g_cfg.fixed_pw));
            rd_config_save(g_cfgpath, &g_cfg);
            rd_engine_set_config(&g_cfg);
            rd_engine_set_passwords(g_temp_pw, g_cfg.fixed_pw);
            update_lan_label();
            s_done = 1;
            DestroyWindow(h);
        } else if (LOWORD(wp) == ID_S_CANCEL) {
            s_done = 1;
            DestroyWindow(h);
        }
        return 0;
    case WM_CLOSE:
        s_done = 1;
        DestroyWindow(h);
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)wp, TRANSPARENT);
        if (GetDlgCtrlID((HWND)lp) == 999) SetTextColor((HDC)wp, RGB(120, 120, 120));
        return (LRESULT)g_bg;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void open_settings(void) {
    RECT r;
    wchar_t port[16], *w;
    MSG m;
    int W = 460, H = 330;
    GetWindowRect(g_main, &r);
    s_wnd = CreateWindowExW(WS_EX_DLGMODALFRAME, L"RDSettings", L"设置", WS_POPUP | WS_CAPTION | WS_SYSMENU,
                            r.left + S(60), r.top + S(30), S(W), S(H), g_main, NULL, g_inst, NULL);
    mk(L"STATIC", L"配对服务器地址", 0, 16, 16, 420, 20, s_wnd, 0, NULL);
    w = to_w(g_cfg.server);
    s_server = mk_edit(w, 0, 16, 38, 420, 26, s_wnd, 0, NULL);
    free(w);
    mk(L"STATIC", L"例如 1.2.3.4 或 rd.example.com:21116。服务器只交换地址，画面和键盘数据点对点直连。", SS_LEFT,
       16, 68, 420, 34, s_wnd, 999, NULL);
    mk(L"STATIC", L"本机 UDP 端口", 0, 16, 110, 200, 20, s_wnd, 0, NULL);
    _snwprintf(port, 16, L"%d", g_cfg.p2p_port);
    port[15] = 0;
    s_port = mk_edit(port, ES_NUMBER, 16, 132, 100, 26, s_wnd, 0, NULL);
    s_direct = mk(L"BUTTON", L"允许对方用 IP:端口 直接连接（局域网/公网 IP）", BS_AUTOCHECKBOX | WS_TABSTOP, 130, 134, 310,
                  22, s_wnd, 0, NULL);
    SendMessageW(s_direct, BM_SETCHECK, g_cfg.allow_direct ? BST_CHECKED : BST_UNCHECKED, 0);
    mk(L"STATIC", L"固定密码（可选，用于无人值守，至少 8 位）", 0, 16, 172, 420, 20, s_wnd, 0, NULL);
    w = to_w(g_cfg.fixed_pw);
    s_fixed = mk_edit(w, ES_PASSWORD, 16, 194, 420, 26, s_wnd, 0, NULL);
    free(w);
    mk(L"BUTTON", L"保存", BS_DEFPUSHBUTTON | WS_TABSTOP, 250, 240, 90, 30, s_wnd, ID_S_SAVE, NULL);
    mk(L"BUTTON", L"取消", BS_PUSHBUTTON | WS_TABSTOP, 346, 240, 90, 30, s_wnd, ID_S_CANCEL, NULL);
    ShowWindow(s_wnd, SW_SHOW);
    EnableWindow(g_main, FALSE);
    s_done = 0;
    while (!s_done && GetMessageW(&m, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(s_wnd, &m)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    EnableWindow(g_main, TRUE);
    SetForegroundWindow(g_main);
}

/* ================================================================ 主窗口 */
static void do_connect(void) {
    char target[160], pw[64], id[16];
    int vid, i, n = 0;
    get_text_u8(hTarget, target, sizeof(target));
    get_text_u8(hPass, pw, sizeof(pw));
    trim(target);
    trim(pw);
    if (!target[0]) { set_text_u8(hConnStat, "请输入对方设备码或 IP 地址"); g_conn_color = RGB(192, 57, 43); InvalidateRect(hConnStat, NULL, TRUE); return; }
    if (!pw[0]) { set_text_u8(hConnStat, "请输入对方密码"); g_conn_color = RGB(192, 57, 43); InvalidateRect(hConnStat, NULL, TRUE); return; }
    for (i = 0; target[i] && n < 15; i++) if (target[i] != ' ') id[n++] = target[i];
    id[n] = 0;
    if (!strcmp(id, g_cfg.device_id)) { set_text_u8(hConnStat, "不能连接本机"); g_conn_color = RGB(192, 57, 43); InvalidateRect(hConnStat, NULL, TRUE); return; }
    vid = rd_connect(target, pw);
    if (vid <= 0) {
        set_text_u8(hConnStat, vid == -2 ? "未设置配对服务器：请在“设置”中填写，或输入对方 IP 直连" : "无法发起连接");
        g_conn_color = RGB(192, 57, 43);
        InvalidateRect(hConnStat, NULL, TRUE);
        return;
    }
    g_pending_vid = vid;
    EnableWindow(hConnect, FALSE);
    set_text_u8(hConnStat, "正在连接…");
    g_conn_color = RGB(100, 100, 100);
    InvalidateRect(hConnStat, NULL, TRUE);
}

static void build_main(HWND h) {
    wchar_t idw[32], *pw;
    HWND g;
    g = mk(L"BUTTON", L"允许控制本机", BS_GROUPBOX, 12, 8, 300, 214, h, 0, NULL);
    (void)g;
    mk(L"STATIC", L"本机设备码", 0, 28, 32, 200, 20, h, 0, NULL);
    fmt_id(g_cfg.device_id, idw, 32);
    hId = mk(L"STATIC", idw, 0, 28, 52, 206, 38, h, 0, g_big);
    mk(L"BUTTON", L"复制", BS_PUSHBUTTON, 240, 58, 60, 26, h, ID_COPY, NULL);
    mk(L"STATIC", L"临时密码", 0, 28, 96, 200, 20, h, 0, NULL);
    pw = to_w(g_temp_pw);
    hPw = mk(L"STATIC", pw, 0, 28, 116, 206, 38, h, 0, g_big);
    free(pw);
    mk(L"BUTTON", L"刷新", BS_PUSHBUTTON, 240, 122, 60, 26, h, ID_REFRESH, NULL);
    hAllow = mk(L"BUTTON", L"允许远程控制本机", BS_AUTOCHECKBOX, 28, 162, 270, 22, h, ID_ALLOW, NULL);
    SendMessageW(hAllow, BM_SETCHECK, BST_CHECKED, 0);
    hLan = mk(L"STATIC", L"", 0, 28, 190, 280, 20, h, 999, NULL);

    mk(L"BUTTON", L"远程控制设备", BS_GROUPBOX, 324, 8, 304, 214, h, 0, NULL);
    mk(L"STATIC", L"对方设备码 或 IP 地址", 0, 340, 32, 270, 20, h, 0, NULL);
    hTarget = mk_edit(L"", 0, 340, 52, 272, 30, h, 0, g_mid);
    mk(L"STATIC", L"对方密码", 0, 340, 90, 270, 20, h, 0, NULL);
    hPass = mk_edit(L"", ES_PASSWORD, 340, 110, 272, 30, h, 0, g_mid);
    hConnect = mk(L"BUTTON", L"连  接", BS_DEFPUSHBUTTON | WS_TABSTOP, 340, 150, 272, 34, h, ID_CONNECT, g_mid);
    hConnStat = mk(L"STATIC", L"", 0, 340, 190, 280, 28, h, 0, NULL);

    hSess = mk(L"STATIC", L"", 0, 12, 232, 500, 22, h, 0, NULL);
    hSessBtn = mk(L"BUTTON", L"断开被控", BS_PUSHBUTTON, 528, 228, 100, 28, h, ID_DISCONNECT_HOST, NULL);
    ShowWindow(hSessBtn, SW_HIDE);
    hSrv = mk(L"STATIC", L"", 0, 12, 266, 520, 40, h, 0, NULL);
    mk(L"BUTTON", L"设置", BS_PUSHBUTTON, 548, 264, 80, 28, h, ID_SETTINGS, NULL);
}

static LRESULT CALLBACK MainProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_main = h;
        build_main(h);
        SetTimer(h, 1, 1000, NULL);
        return 0;
    case WM_TIMER:
        clip_poll();
        return 0;
    case WM_CTLCOLORSTATIC: {
        HWND c = (HWND)lp;
        HDC dc = (HDC)wp;
        SetBkMode(dc, TRANSPARENT);
        if (c == hSess) SetTextColor(dc, g_sess_color);
        else if (c == hConnStat) SetTextColor(dc, g_conn_color);
        else if (c == hSrv) SetTextColor(dc, g_srv_status == RD_SRV_ONLINE ? RGB(39, 140, 80)
                                            : g_srv_status == RD_SRV_OFFLINE ? RGB(192, 57, 43) : RGB(110, 110, 110));
        else if (c == hLan) SetTextColor(dc, RGB(110, 110, 110));
        return (LRESULT)g_bg;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_COPY: {
            clip_set(g_cfg.device_id);
            break;
        }
        case ID_REFRESH: {
            wchar_t *w;
            rd_gen_password(g_temp_pw);
            rd_engine_set_passwords(g_temp_pw, g_cfg.fixed_pw);
            w = to_w(g_temp_pw);
            SetWindowTextW(hPw, w);
            free(w);
            break;
        }
        case ID_ALLOW:
            rd_engine_set_allow(SendMessageW(hAllow, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        case IDOK:
        case ID_CONNECT:
            do_connect();
            break;
        case ID_SETTINGS:
            open_settings();
            break;
        case ID_DISCONNECT_HOST:
            rd_host_disconnect_all();
            break;
        }
        return 0;
    case WM_RD_SERVER: {
        char *t = (char *)lp;
        g_srv_status = (int)wp - 1;
        set_text_u8(hSrv, t);
        InvalidateRect(hSrv, NULL, TRUE);
        free(t);
        return 0;
    }
    case WM_RD_HOSTS: {
        char *t = (char *)lp, buf[600];
        int n = (int)(wp & 0xFFFF), is_new = (int)(wp >> 16);
        if (n > 0) {
            snprintf(buf, sizeof(buf), "⚠ 本机正在被远程控制：%s", t);
            set_text_u8(hSess, buf);
            ShowWindow(hSessBtn, SW_SHOW);
            if (is_new) {
                ShowWindow(h, SW_RESTORE);
                SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
                SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
                FlashWindow(h, TRUE);
            }
        } else {
            SetWindowTextW(hSess, L"");
            ShowWindow(hSessBtn, SW_HIDE);
        }
        InvalidateRect(hSess, NULL, TRUE);
        free(t);
        return 0;
    }
    case WM_RD_VSTATE: {
        vstate_msg *m = (vstate_msg *)lp;
        viewer_t *v = viewer_by_vid(m->vid);
        if (m->vid == g_pending_vid) {
            if (m->state == RD_VS_CONNECTING) {
                set_text_u8(hConnStat, m->text);
                g_conn_color = RGB(100, 100, 100);
            } else if (m->state == RD_VS_CONNECTED) {
                char target[160];
                get_text_u8(hTarget, target, sizeof(target));
                g_pending_vid = 0;
                EnableWindow(hConnect, TRUE);
                SetWindowTextW(hPass, L"");
                set_text_u8(hConnStat, "已连接");
                g_conn_color = RGB(39, 140, 80);
                viewer_open(m->vid, target);
            } else {
                g_pending_vid = 0;
                EnableWindow(hConnect, TRUE);
                set_text_u8(hConnStat, m->text);
                g_conn_color = RGB(192, 57, 43);
                rd_viewer_close(m->vid);
            }
            InvalidateRect(hConnStat, NULL, TRUE);
        } else if (v && (m->state == RD_VS_CLOSED || m->state == RD_VS_FAILED)) {
            wchar_t *w = to_w(m->text);
            HWND vw = v->hwnd;
            MessageBoxW(vw, w ? w : L"", L"远程控制", MB_ICONINFORMATION);
            free(w);
            if (IsWindow(vw)) SendMessageW(vw, WM_CLOSE, 0, 0);
        }
        free(m);
        return 0;
    }
    case WM_RD_VINFO:
        viewer_info((int)wp);
        return 0;
    case WM_RD_CLIP: {
        char *t = (char *)lp;
        clip_set(t);
        free(t);
        return 0;
    }
    case WM_RD_DEVID: {
        char *t = (char *)lp;
        wchar_t idw[32];
        if (sscanf(t, "%15s %71s", g_cfg.device_id, g_cfg.token) == 2) {
            rd_config_save(g_cfgpath, &g_cfg);
            fmt_id(g_cfg.device_id, idw, 32);
            SetWindowTextW(hId, idw);
        }
        free(t);
        return 0;
    }
    case WM_CLOSE: {
        int i, busy = 0;
        for (i = 0; i < MAX_VIEWERS; i++) if (g_v[i].hwnd) busy = 1;
        if (IsWindowVisible(hSessBtn)) busy = 1;
        if (busy && MessageBoxW(h, L"当前有远程连接，确定退出吗？", L"RemoteDesk", MB_YESNO | MB_ICONQUESTION) != IDYES)
            return 0;
        rd_host_disconnect_all();
        for (i = 0; i < MAX_VIEWERS; i++) if (g_v[i].hwnd) SendMessageW(g_v[i].hwnd, WM_CLOSE, 0, 0);
        Sleep(150);
        DestroyWindow(h);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void enable_dpi(void) {
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore) {
        typedef HRESULT(WINAPI * fn_t)(int);
        fn_t f = (fn_t)(void *)GetProcAddress(shcore, "SetProcessDpiAwareness");
        if (f && SUCCEEDED(f(2))) return; /* Windows 8.1+：按显示器 DPI 感知 */
    }
    SetProcessDPIAware(); /* Windows 7/8 */
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show) {
    WNDCLASSEXW wc;
    MSG m;
    HDC sdc;
    HANDLE mutex;
    rd_callbacks cb = { cb_server, cb_hosts, cb_vstate, cb_frame, cb_vinfo, cb_clip, cb_devid };
    INITCOMMONCONTROLSEX icc;
    RECT r;
    (void)prev; (void)cmd;
    g_inst = inst;

    mutex = CreateMutexW(NULL, TRUE, L"RemoteDesk.SingleInstance");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(L"RDMain", NULL);
        if (other) { ShowWindow(other, SW_RESTORE); SetForegroundWindow(other); }
        return 0;
    }

    enable_dpi();
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);
    sdc = GetDC(NULL);
    g_dpi = GetDeviceCaps(sdc, LOGPIXELSY);
    ReleaseDC(NULL, sdc);
    g_font = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei");
    g_mid = CreateFontW(-S(17), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei");
    g_big = CreateFontW(-S(26), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Consolas");
    g_bg = GetSysColorBrush(COLOR_BTNFACE);

    config_path();
    rd_config_load(g_cfgpath, &g_cfg);
    rd_gen_password(g_temp_pw);

    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.hbrBackground = g_bg;
    wc.lpfnWndProc = MainProc;
    wc.lpszClassName = L"RDMain";
    RegisterClassExW(&wc);
    wc.lpfnWndProc = SettingsProc;
    wc.lpszClassName = L"RDSettings";
    RegisterClassExW(&wc);
    wc.lpfnWndProc = ViewerProc;
    wc.lpszClassName = L"RDViewer";
    wc.hbrBackground = NULL;
    wc.style = 0; /* 不合成双击消息：双击由对方系统自己识别 */
    RegisterClassExW(&wc);

    SetRect(&r, 0, 0, S(640), S(312));
    AdjustWindowRect(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);
    CreateWindowExW(0, L"RDMain", L"RemoteDesk 远程协助（P2P 直连）", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                    CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, inst, NULL);
    if (!g_main) return 1;

    if (rd_engine_start(&g_cfg, &cb) != 0) {
        MessageBoxW(g_main, L"网络初始化失败", L"RemoteDesk", MB_ICONERROR);
        return 1;
    }
    rd_engine_set_passwords(g_temp_pw, g_cfg.fixed_pw);
    update_lan_label();
    g_clip_seq = GetClipboardSequenceNumber();
    g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, LLKeyProc, inst, 0);

    ShowWindow(g_main, show);
    UpdateWindow(g_main);
    SetFocus(hTarget);
    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        HWND top = GetAncestor(m.hwnd, GA_ROOT);
        if (top == g_main && IsDialogMessageW(g_main, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (g_hook) UnhookWindowsHookEx(g_hook);
    return 0;
}
