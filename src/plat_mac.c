/* macOS 平台层（10.13+，纯 C，CoreGraphics）：截屏 + Quartz 事件注入。
 * 需要用户在“系统设置 → 隐私与安全性”中授予“屏幕录制”和“辅助功能”权限。 */
#include "common.h"
#include "platform.h"
#include "proto.h"
#include "media.h"
#include "../mac/keymap.h"
#include <ApplicationServices/ApplicationServices.h>
#include <dlfcn.h>

struct plat_capturer {
    CGContextRef ctx;
    CGColorSpaceRef cs;
    void *buf;
    int w, h;
};

static int displays(CGDirectDisplayID *ids, int max) {
    uint32_t n = 0, i;
    CGDirectDisplayID mainid = CGMainDisplayID();
    if (CGGetActiveDisplayList((uint32_t)max, ids, &n) != kCGErrorSuccess || n == 0) {
        ids[0] = mainid;
        return 1;
    }
    for (i = 1; i < n; i++) /* 主显示器排第一 */
        if (ids[i] == mainid) { ids[i] = ids[0]; ids[0] = mainid; }
    return (int)n;
}

static CGDirectDisplayID display_at(int idx) {
    CGDirectDisplayID ids[16];
    int n = displays(ids, 16);
    if (idx < 0 || idx >= n) idx = 0;
    return ids[idx];
}

int plat_os(void) { return OS_MAC; }

void plat_hostname(char *buf, int len) {
    char h[256];
    char *dot;
    if (gethostname(h, sizeof(h)) != 0) rd_strlcpy(h, "Mac", sizeof(h));
    h[sizeof(h) - 1] = 0;
    dot = strstr(h, ".local");
    if (dot) *dot = 0;
    rd_strlcpy(buf, h, (size_t)len);
}

int plat_monitor_count(void) {
    CGDirectDisplayID ids[16];
    return displays(ids, 16);
}

int plat_monitor_rect(int idx, int *x, int *y, int *w, int *h) {
    CGRect b = CGDisplayBounds(display_at(idx)); /* 全局坐标（点），左上角为原点 */
    *x = (int)b.origin.x;
    *y = (int)b.origin.y;
    *w = (int)b.size.width;
    *h = (int)b.size.height;
    return 0;
}

int plat_monitor_size(int idx, int *w, int *h) {
    CGDirectDisplayID d = display_at(idx);
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(d);
    if (m) {
        *w = (int)CGDisplayModeGetPixelWidth(m);
        *h = (int)CGDisplayModeGetPixelHeight(m);
        CGDisplayModeRelease(m);
    } else {
        *w = (int)CGDisplayPixelsWide(d);
        *h = (int)CGDisplayPixelsHigh(d);
    }
    return 0;
}

/* CGDisplayCreateImage 在 macOS 15 SDK 中被标记为过时，动态获取以兼容新旧 SDK */
typedef CGImageRef (*create_image_fn)(CGDirectDisplayID);
static create_image_fn get_create_image(void) {
    static create_image_fn fn;
    if (!fn) fn = (create_image_fn)dlsym(RTLD_DEFAULT, "CGDisplayCreateImage");
    return fn;
}

plat_capturer *plat_capture_open(void) {
    plat_capturer *c = (plat_capturer *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->cs = CGColorSpaceCreateDeviceRGB();
    return c;
}

void plat_capture_close(plat_capturer *c) {
    if (!c) return;
    if (c->ctx) CGContextRelease(c->ctx);
    if (c->cs) CGColorSpaceRelease(c->cs);
    free(c->buf);
    free(c);
}

int plat_capture_grab(plat_capturer *c, int monitor, int max_w, rd_image *img) {
    create_image_fn fn = get_create_image();
    CGImageRef im;
    int pw, ph, tw, th;
    if (!fn) return -1;
    im = fn(display_at(monitor));
    if (!im) return -1;
    pw = (int)CGImageGetWidth(im);
    ph = (int)CGImageGetHeight(im);
    if (pw <= 0 || ph <= 0) { CGImageRelease(im); return -1; }
    tw = pw > max_w ? max_w : pw;
    th = (int)((double)ph * tw / pw + 0.5);
    if (!c->ctx || c->w != tw || c->h != th) {
        if (c->ctx) CGContextRelease(c->ctx);
        free(c->buf);
        c->buf = malloc((size_t)tw * th * 4);
        if (!c->buf) { c->ctx = NULL; CGImageRelease(im); return -1; }
        /* 小端 + 跳过首字节 => 内存中为 B G R X，与 Windows 一致 */
        c->ctx = CGBitmapContextCreate(c->buf, (size_t)tw, (size_t)th, 8, (size_t)tw * 4, c->cs,
                                       kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
        if (!c->ctx) { CGImageRelease(im); return -1; }
        CGContextSetInterpolationQuality(c->ctx, kCGInterpolationMedium);
        c->w = tw;
        c->h = th;
    }
    CGContextDrawImage(c->ctx, CGRectMake(0, 0, tw, th), im);
    CGImageRelease(im);
    if (rd_image_reserve(img, tw, th) != 0) return -1;
    memcpy(img->px, c->buf, (size_t)tw * th * 4);
    return 0;
}

int plat_cursor_pos(int *x, int *y) {
    CGEventRef e = CGEventCreate(NULL);
    CGPoint p;
    if (!e) return -1;
    p = CGEventGetLocation(e);
    CFRelease(e);
    *x = (int)p.x;
    *y = (int)p.y;
    return 0;
}

/* ---------------------------------------------------------------- 注入 */
static uint8_t g_down[256];
static int g_caps, g_btn = -1, g_clicks = 1, g_last_btn = -1;
static double g_last_t, g_last_x, g_last_y;

static CGEventSourceRef src(void) {
    static CGEventSourceRef s;
    if (!s) s = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    return s;
}

static CGEventFlags cur_flags(void) {
    CGEventFlags f = 0;
    if (g_down[0xA0] || g_down[0xA1] || g_down[0x10]) f |= kCGEventFlagMaskShift;
    if (g_down[0xA2] || g_down[0xA3] || g_down[0x11]) f |= kCGEventFlagMaskControl;
    if (g_down[0xA4] || g_down[0xA5] || g_down[0x12]) f |= kCGEventFlagMaskAlternate;
    if (g_down[0x5B] || g_down[0x5C]) f |= kCGEventFlagMaskCommand;
    if (g_caps) f |= kCGEventFlagMaskAlphaShift;
    return f;
}

static double now_s(void) { return (double)rd_now_ms() / 1000.0; }

static void post_mouse(CGEventType t, int x, int y, CGMouseButton b, int clicks) {
    CGEventRef e = CGEventCreateMouseEvent(src(), t, CGPointMake(x, y), b);
    if (!e) return;
    if (clicks > 0) CGEventSetIntegerValueField(e, kCGMouseEventClickState, clicks);
    CGEventSetFlags(e, cur_flags());
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

void plat_mouse_move(int x, int y) {
    if (g_btn == BTN_LEFT) post_mouse(kCGEventLeftMouseDragged, x, y, kCGMouseButtonLeft, g_clicks);
    else if (g_btn == BTN_RIGHT) post_mouse(kCGEventRightMouseDragged, x, y, kCGMouseButtonRight, g_clicks);
    else if (g_btn == BTN_MIDDLE) post_mouse(kCGEventOtherMouseDragged, x, y, kCGMouseButtonCenter, g_clicks);
    else post_mouse(kCGEventMouseMoved, x, y, kCGMouseButtonLeft, 0);
}

void plat_mouse_button(int x, int y, int button, int down) {
    static const CGEventType T[3][2] = {
        { kCGEventLeftMouseUp, kCGEventLeftMouseDown },
        { kCGEventRightMouseUp, kCGEventRightMouseDown },
        { kCGEventOtherMouseUp, kCGEventOtherMouseDown },
    };
    static const CGMouseButton B[3] = { kCGMouseButtonLeft, kCGMouseButtonRight, kCGMouseButtonCenter };
    if (button < 0 || button > 2) return;
    if (down) {
        /* macOS 需要显式的点击计数才能识别双击/三击 */
        double t = now_s();
        if (button == g_last_btn && t - g_last_t < 0.45 && abs(x - (int)g_last_x) < 5 && abs(y - (int)g_last_y) < 5)
            g_clicks++;
        else
            g_clicks = 1;
        g_last_btn = button;
        g_last_t = t;
        g_last_x = x;
        g_last_y = y;
        g_btn = button;
    } else {
        g_btn = -1;
    }
    post_mouse(T[button][down ? 1 : 0], x, y, B[button], g_clicks);
}

void plat_mouse_wheel(int dx, int dy) {
    CGEventRef e = CGEventCreateScrollWheelEvent(src(), kCGScrollEventUnitLine, 2, dy, dx);
    if (!e) return;
    CGEventSetFlags(e, cur_flags());
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

void plat_key(int vk, int down) {
    int kc = rd_vk_to_mac(vk);
    CGEventRef e;
    if (kc < 0 || vk < 0 || vk > 255) return;
    if (vk == 0x14) { /* Caps Lock：按下时切换状态 */
        if (down) g_caps = !g_caps;
    }
    g_down[vk] = (uint8_t)(down ? 1 : 0);
    e = CGEventCreateKeyboardEvent(src(), (CGKeyCode)kc, down ? true : false);
    if (!e) return;
    CGEventSetFlags(e, cur_flags());
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}
