/* macOS 界面（Cocoa）。macOS 的原生界面只能通过 Objective-C 调用，本文件是唯一的 Objective-C 代码，
 * 其余（引擎、加密、截屏、键鼠注入）都是 C。编译：见 build_mac.sh（-fobjc-arc）。 */
#import <Cocoa/Cocoa.h>
#import <ApplicationServices/ApplicationServices.h>
#include <dlfcn.h>
#include "../src/common.h"
#include "../src/engine.h"
#include "../src/proto.h"
#include "keymap.h"

static rd_config g_cfg;
static char g_cfgpath[1024];
static char g_temp_pw[9];
static volatile int g_frame_pending[64];

@class AppDelegate;
static AppDelegate *g_app;

static NSString *U(const char *s) { return [NSString stringWithUTF8String:s ? s : ""] ?: @""; }

/* ================================================================ 远程画面视图 */
@class ViewerController;

@interface RDView : NSView
@property (nonatomic) int vid;
@property (nonatomic, weak) ViewerController *ctl;
- (void)releaseAll;
@end

static void app_viewer_closed(ViewerController *v);

@interface ViewerController : NSObject <NSWindowDelegate>
@property (nonatomic) int vid;
@property (nonatomic, strong) NSWindow *window;
@property (nonatomic, strong) RDView *view;
@property (nonatomic, strong) NSPopUpButton *monPop, *qualPop;
@property (nonatomic, strong) NSButton *clipBox, *swapBox;
@property (nonatomic, strong) NSTextField *stats;
@property (nonatomic, strong) NSTimer *timer;
@property (nonatomic) BOOL closed;
- (instancetype)initWithVid:(int)vid title:(NSString *)title;
- (void)applySettings;
- (void)infoArrived;
- (void)frameArrived;
- (void)closeWindow;
@end

@implementation RDView {
    NSRect _img;
    NSTrackingArea *_track;
    uint8_t _keys[256];
    double _wheel, _hwheel;
    int _buttons;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)e { return YES; }

- (void)updateTrackingAreas {
    if (_track) [self removeTrackingArea:_track];
    _track = [[NSTrackingArea alloc] initWithRect:NSZeroRect
                                          options:NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
                                            owner:self userInfo:nil];
    [self addTrackingArea:_track];
    [super updateTrackingAreas];
}

- (void)drawRect:(NSRect)dirty {
    CGContextRef cg = [NSGraphicsContext currentContext].CGContext;
    NSRect b = self.bounds;
    int w, h;
    const uint8_t *px;
    [[NSColor blackColor] setFill];
    NSRectFill(b);
    if (rd_viewer_lock_fb(self.vid, &w, &h, &px) == 0) {
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGDataProviderRef dp = CGDataProviderCreateWithData(NULL, px, (size_t)w * h * 4, NULL);
        CGImageRef im = CGImageCreate((size_t)w, (size_t)h, 8, 32, (size_t)w * 4, cs,
                                      kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little, dp, NULL, false,
                                      kCGRenderingIntentDefault);
        double sc = MIN(b.size.width / w, b.size.height / h);
        double dw = w * sc, dh = h * sc;
        _img = NSMakeRect((b.size.width - dw) / 2, (b.size.height - dh) / 2, dw, dh);
        if (im) {
            CGContextSaveGState(cg);
            CGContextSetInterpolationQuality(cg, kCGInterpolationHigh);
            /* 视图是翻转坐标，绘制位图前翻回来 */
            CGContextTranslateCTM(cg, _img.origin.x, _img.origin.y + dh);
            CGContextScaleCTM(cg, 1, -1);
            CGContextDrawImage(cg, CGRectMake(0, 0, dw, dh), im);
            CGContextRestoreGState(cg);
            CGImageRelease(im);
        }
        CGDataProviderRelease(dp);
        CGColorSpaceRelease(cs);
        rd_viewer_unlock_fb(self.vid);
    } else {
        NSDictionary *a = @{ NSForegroundColorAttributeName : [NSColor lightGrayColor],
                             NSFontAttributeName : [NSFont systemFontOfSize:14] };
        NSString *t = @"正在等待画面…";
        NSSize s = [t sizeWithAttributes:a];
        [t drawAtPoint:NSMakePoint((b.size.width - s.width) / 2, (b.size.height - s.height) / 2) withAttributes:a];
    }
}

- (BOOL)norm:(NSEvent *)e fx:(double *)fx fy:(double *)fy clamp:(BOOL)clamp {
    NSPoint p = [self convertPoint:e.locationInWindow fromView:nil];
    if (_img.size.width <= 0 || _img.size.height <= 0) return NO;
    *fx = (p.x - _img.origin.x) / _img.size.width;
    *fy = (p.y - _img.origin.y) / _img.size.height;
    if (*fx < 0 || *fy < 0 || *fx > 1 || *fy > 1) {
        if (!clamp) return NO;
        *fx = MAX(0, MIN(1, *fx));
        *fy = MAX(0, MIN(1, *fy));
    }
    return YES;
}

- (void)moveEvent:(NSEvent *)e {
    double fx, fy;
    if ([self norm:e fx:&fx fy:&fy clamp:_buttons != 0]) rd_viewer_mouse(self.vid, MOUSE_MOVE, 0, fx, fy, 0, 0);
}
- (void)mouseMoved:(NSEvent *)e { [self moveEvent:e]; }
- (void)mouseDragged:(NSEvent *)e { [self moveEvent:e]; }
- (void)rightMouseDragged:(NSEvent *)e { [self moveEvent:e]; }
- (void)otherMouseDragged:(NSEvent *)e { [self moveEvent:e]; }

- (void)button:(int)b down:(BOOL)down event:(NSEvent *)e {
    double fx, fy;
    if (down) {
        [self.window makeFirstResponder:self];
        if (![self norm:e fx:&fx fy:&fy clamp:NO]) return;
        _buttons |= 1 << b;
    } else {
        if (!(_buttons & (1 << b))) return;
        [self norm:e fx:&fx fy:&fy clamp:YES];
        _buttons &= ~(1 << b);
    }
    rd_viewer_mouse(self.vid, down ? MOUSE_DOWN : MOUSE_UP, b, fx, fy, 0, 0);
}
- (void)mouseDown:(NSEvent *)e { [self button:BTN_LEFT down:YES event:e]; }
- (void)mouseUp:(NSEvent *)e { [self button:BTN_LEFT down:NO event:e]; }
- (void)rightMouseDown:(NSEvent *)e { [self button:BTN_RIGHT down:YES event:e]; }
- (void)rightMouseUp:(NSEvent *)e { [self button:BTN_RIGHT down:NO event:e]; }
- (void)otherMouseDown:(NSEvent *)e { [self button:BTN_MIDDLE down:YES event:e]; }
- (void)otherMouseUp:(NSEvent *)e { [self button:BTN_MIDDLE down:NO event:e]; }

- (void)scrollWheel:(NSEvent *)e {
    double dy = e.hasPreciseScrollingDeltas ? e.scrollingDeltaY / 12.0 : e.deltaY;
    double dx = e.hasPreciseScrollingDeltas ? e.scrollingDeltaX / 12.0 : e.deltaX;
    int iy, ix;
    _wheel += dy;
    _hwheel += dx;
    iy = (int)_wheel;
    ix = (int)_hwheel;
    if (iy || ix) {
        _wheel -= iy;
        _hwheel -= ix;
        /* Mac 横向滚动方向与 Windows 相反 */
        rd_viewer_mouse(self.vid, MOUSE_WHEEL, 0, 0, 0, -ix, iy);
    }
}

- (void)sendKey:(int)vk down:(BOOL)down {
    if (vk <= 0 || vk > 255) return;
    _keys[vk] = down ? 1 : 0;
    rd_viewer_key(self.vid, vk, down);
}

- (void)keyDown:(NSEvent *)e { [self sendKey:rd_mac_to_vk(e.keyCode) down:YES]; }
- (void)keyUp:(NSEvent *)e { [self sendKey:rd_mac_to_vk(e.keyCode) down:NO]; }

- (void)flagsChanged:(NSEvent *)e {
    /* 用设备相关的修饰键位区分左右键 */
    static const struct { int key, mask; } M[] = {
        { 0x38, 0x02 }, { 0x3C, 0x04 }, { 0x3B, 0x01 }, { 0x3E, 0x2000 },
        { 0x3A, 0x20 }, { 0x3D, 0x40 }, { 0x37, 0x08 }, { 0x36, 0x10 },
    };
    unsigned i;
    int vk = rd_mac_to_vk(e.keyCode);
    if (e.keyCode == 0x39) { /* Caps Lock：每次切换发一次完整按键 */
        [self sendKey:0x14 down:YES];
        [self sendKey:0x14 down:NO];
        return;
    }
    for (i = 0; i < sizeof(M) / sizeof(M[0]); i++) {
        if (M[i].key == e.keyCode) {
            [self sendKey:vk down:(e.modifierFlags & M[i].mask) != 0];
            return;
        }
    }
}

/* Command 组合键会先走菜单快捷键，这里截下来发给对方。
 * macOS 在按住 Command 时不发送 keyUp，所以立即补发抬起。 */
- (BOOL)performKeyEquivalent:(NSEvent *)e {
    if (self.window.firstResponder != self || e.type != NSEventTypeKeyDown) return NO;
    int vk = rd_mac_to_vk(e.keyCode);
    [self sendKey:vk down:YES];
    if (e.modifierFlags & NSEventModifierFlagCommand) [self sendKey:vk down:NO];
    return YES;
}

- (void)releaseAll {
    int k;
    for (k = 0; k < 256; k++) if (_keys[k]) { rd_viewer_key(self.vid, k, 0); _keys[k] = 0; }
}
- (BOOL)resignFirstResponder { [self releaseAll]; return YES; }
@end

@implementation ViewerController

- (NSTextField *)label:(NSString *)s frame:(NSRect)f {
    NSTextField *t = [NSTextField labelWithString:s];
    t.frame = f;
    return t;
}

- (instancetype)initWithVid:(int)vid title:(NSString *)title {
    self = [super init];
    if (!self) return nil;
    _vid = vid;
    NSRect scr = [NSScreen mainScreen].visibleFrame;
    NSRect fr = NSMakeRect(0, 0, scr.size.width * 0.85, scr.size.height * 0.85);
    _window = [[NSWindow alloc] initWithContentRect:fr
                                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                    NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable
                                            backing:NSBackingStoreBuffered defer:NO];
    _window.releasedWhenClosed = NO;
    _window.title = [NSString stringWithFormat:@"远程控制 - %@", title];
    _window.delegate = self;
    [_window center];

    NSView *content = _window.contentView;
    CGFloat W = content.bounds.size.width, H = content.bounds.size.height, bar = 36;
    NSView *tb = [[NSView alloc] initWithFrame:NSMakeRect(0, H - bar, W, bar)];
    tb.autoresizingMask = NSViewWidthSizable | NSViewMinYMargin;
    [content addSubview:tb];

    CGFloat x = 8;
    [tb addSubview:[self label:@"显示器" frame:NSMakeRect(x, 9, 44, 18)]];
    x += 46;
    _monPop = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(x, 5, 180, 26) pullsDown:NO];
    [_monPop addItemWithTitle:@"显示器 1"];
    _monPop.target = self;
    _monPop.action = @selector(applySettings);
    [tb addSubview:_monPop];
    x += 188;
    [tb addSubview:[self label:@"画质" frame:NSMakeRect(x, 9, 32, 18)]];
    x += 34;
    _qualPop = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(x, 5, 80, 26) pullsDown:NO];
    [_qualPop addItemsWithTitles:@[ @"流畅", @"标准", @"高清" ]];
    [_qualPop selectItemAtIndex:1];
    _qualPop.target = self;
    _qualPop.action = @selector(applySettings);
    [tb addSubview:_qualPop];
    x += 92;
    _clipBox = [NSButton checkboxWithTitle:@"同步剪贴板" target:self action:@selector(applySettings)];
    _clipBox.frame = NSMakeRect(x, 8, 100, 20);
    _clipBox.state = NSControlStateValueOn;
    [tb addSubview:_clipBox];
    x += 104;
    _swapBox = [NSButton checkboxWithTitle:@"Ctrl ⇄ Command 互换" target:self action:@selector(applySettings)];
    _swapBox.frame = NSMakeRect(x, 8, 170, 20);
    [tb addSubview:_swapBox];
    x += 176;
    NSButton *close = [NSButton buttonWithTitle:@"断开" target:self action:@selector(closeWindow)];
    close.frame = NSMakeRect(W - 80, 4, 72, 28);
    close.autoresizingMask = NSViewMinXMargin;
    [tb addSubview:close];
    _stats = [self label:@"" frame:NSMakeRect(x, 9, MAX(0, W - 88 - x), 18)];
    _stats.alignment = NSTextAlignmentRight;
    _stats.autoresizingMask = NSViewWidthSizable;
    _stats.textColor = [NSColor secondaryLabelColor];
    [tb addSubview:_stats];

    _view = [[RDView alloc] initWithFrame:NSMakeRect(0, 0, W, H - bar)];
    _view.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    _view.vid = vid;
    _view.ctl = self;
    [content addSubview:_view];

    [_window makeKeyAndOrderFront:nil];
    [_window makeFirstResponder:_view];
    _timer = [NSTimer scheduledTimerWithTimeInterval:1.0 target:self selector:@selector(tick) userInfo:nil repeats:YES];
    return self;
}

- (void)tick {
    int fps, kbps, rtt;
    if (rd_viewer_stats(self.vid, &fps, &kbps, &rtt) == 0)
        self.stats.stringValue = [NSString stringWithFormat:@"P2P 直连  %d 帧/秒  %d kbps  延迟 %d ms", fps, kbps, rtt];
}

- (void)applySettings {
    rd_viewer_settings(self.vid, (int)self.qualPop.indexOfSelectedItem, (int)MAX(0, self.monPop.indexOfSelectedItem),
                       self.swapBox.state == NSControlStateValueOn, self.clipBox.state == NSControlStateValueOn);
    [self.window makeFirstResponder:self.view];
}

- (void)infoArrived {
    char name[64];
    int os = 0, nmon = 0, mon[16][2], i;
    if (rd_viewer_info(self.vid, name, sizeof(name), &os, &nmon, mon) != 0) return;
    [self.monPop removeAllItems];
    for (i = 0; i < nmon; i++)
        [self.monPop addItemWithTitle:[NSString stringWithFormat:@"显示器 %d (%dx%d)", i + 1, mon[i][0], mon[i][1]]];
    if (nmon == 0) [self.monPop addItemWithTitle:@"显示器 1"];
    /* Mac 控制 Windows：默认把 Command 当作 Ctrl */
    self.swapBox.state = os != OS_MAC ? NSControlStateValueOn : NSControlStateValueOff;
    if (name[0]) self.window.title = [NSString stringWithFormat:@"远程控制 - %@", U(name)];
    [self applySettings];
}

- (void)frameArrived { [self.view setNeedsDisplay:YES]; }

- (void)closeWindow { [self.window performClose:nil]; }

- (void)windowWillClose:(NSNotification *)n {
    if (self.closed) return;
    self.closed = YES;
    [self.view releaseAll];
    [self.timer invalidate];
    rd_viewer_close(self.vid);
    app_viewer_closed(self);
}

- (void)windowDidResignKey:(NSNotification *)n { [self.view releaseAll]; }
@end

/* ================================================================ 主窗口 */
@interface AppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property (nonatomic, strong) NSWindow *window;
@property (nonatomic, strong) NSTextField *idLabel, *pwLabel, *lanLabel, *connStatus, *sessLabel, *srvLabel, *permLabel;
@property (nonatomic, strong) NSTextField *target;
@property (nonatomic, strong) NSSecureTextField *pass;
@property (nonatomic, strong) NSButton *allowBox, *connectBtn, *sessBtn, *permBtn;
@property (nonatomic, strong) NSMutableArray<ViewerController *> *viewers;
@property (nonatomic, strong) id activity;
@property (nonatomic) int pendingVid;
@property (nonatomic) NSInteger clipCount;
@property (nonatomic, copy) NSString *pendingTarget;
- (void)serverStatus:(int)st text:(NSString *)t;
- (void)hostSessions:(int)n desc:(NSString *)d isNew:(int)isNew;
- (void)viewer:(int)vid state:(int)st text:(NSString *)t;
- (ViewerController *)viewerFor:(int)vid;
- (void)setClipboard:(NSString *)s;
- (void)deviceId:(NSString *)i token:(NSString *)t;
- (void)viewerClosed:(ViewerController *)v;
@end

/* 引擎回调：在引擎线程中，转到主线程处理 */
static void cb_server(int st, const char *t) {
    @autoreleasepool {
        NSString *s = U(t);
        dispatch_async(dispatch_get_main_queue(), ^{ [g_app serverStatus:st text:s]; });
    }
}
static void cb_hosts(int n, const char *d, int is_new) {
    @autoreleasepool {
        NSString *s = U(d);
        dispatch_async(dispatch_get_main_queue(), ^{ [g_app hostSessions:n desc:s isNew:is_new]; });
    }
}
static void cb_vstate(int vid, int st, const char *t) {
    @autoreleasepool {
        NSString *s = U(t);
        dispatch_async(dispatch_get_main_queue(), ^{ [g_app viewer:vid state:st text:s]; });
    }
}
static void cb_frame(int vid) {
    if (__sync_lock_test_and_set(&g_frame_pending[vid & 63], 1) == 0) {
        dispatch_async(dispatch_get_main_queue(), ^{
            g_frame_pending[vid & 63] = 0;
            [[g_app viewerFor:vid] frameArrived];
        });
    }
}
static void cb_vinfo(int vid) {
    dispatch_async(dispatch_get_main_queue(), ^{ [[g_app viewerFor:vid] infoArrived]; });
}
static void cb_clip(const char *t) {
    @autoreleasepool {
        NSString *s = U(t);
        dispatch_async(dispatch_get_main_queue(), ^{ [g_app setClipboard:s]; });
    }
}
static void cb_devid(const char *id, const char *tok) {
    @autoreleasepool {
        NSString *a = U(id), *b = U(tok);
        dispatch_async(dispatch_get_main_queue(), ^{ [g_app deviceId:a token:b]; });
    }
}

@implementation AppDelegate

- (NSTextField *)label:(NSString *)s x:(CGFloat)x y:(CGFloat)y w:(CGFloat)w h:(CGFloat)h size:(CGFloat)sz {
    NSTextField *t = [NSTextField labelWithString:s];
    t.frame = NSMakeRect(x, 330 - y - h, w, h); /* 以左上角为原点布局 */
    t.font = sz >= 20 ? [NSFont monospacedDigitSystemFontOfSize:sz weight:NSFontWeightBold] : [NSFont systemFontOfSize:sz];
    [self.window.contentView addSubview:t];
    return t;
}

- (NSButton *)button:(NSString *)s x:(CGFloat)x y:(CGFloat)y w:(CGFloat)w action:(SEL)a {
    NSButton *b = [NSButton buttonWithTitle:s target:self action:a];
    b.frame = NSMakeRect(x, 330 - y - 30, w, 30);
    [self.window.contentView addSubview:b];
    return b;
}

- (void)box:(NSString *)title x:(CGFloat)x y:(CGFloat)y w:(CGFloat)w h:(CGFloat)h {
    NSBox *b = [[NSBox alloc] initWithFrame:NSMakeRect(x, 330 - y - h, w, h)];
    b.title = title;
    [self.window.contentView addSubview:b];
}

- (NSString *)fmtId {
    NSString *s = U(g_cfg.device_id);
    if (s.length != 9) return s;
    return [NSString stringWithFormat:@"%@ %@ %@", [s substringToIndex:3], [s substringWithRange:NSMakeRange(3, 3)],
                                      [s substringFromIndex:6]];
}

- (void)buildMenu {
    NSMenu *bar = [[NSMenu alloc] init];
    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    NSMenu *appMenu = [[NSMenu alloc] init];
    [appMenu addItemWithTitle:@"关于 RemoteDesk" action:@selector(orderFrontStandardAboutPanel:) keyEquivalent:@""];
    [appMenu addItem:[NSMenuItem separatorItem]];
    [appMenu addItemWithTitle:@"隐藏 RemoteDesk" action:@selector(hide:) keyEquivalent:@"h"];
    [appMenu addItemWithTitle:@"退出 RemoteDesk" action:@selector(terminate:) keyEquivalent:@"q"];
    appItem.submenu = appMenu;
    [bar addItem:appItem];
    NSMenuItem *editItem = [[NSMenuItem alloc] init];
    NSMenu *edit = [[NSMenu alloc] initWithTitle:@"编辑"];
    [edit addItemWithTitle:@"撤销" action:@selector(undo:) keyEquivalent:@"z"];
    [edit addItem:[NSMenuItem separatorItem]];
    [edit addItemWithTitle:@"剪切" action:@selector(cut:) keyEquivalent:@"x"];
    [edit addItemWithTitle:@"拷贝" action:@selector(copy:) keyEquivalent:@"c"];
    [edit addItemWithTitle:@"粘贴" action:@selector(paste:) keyEquivalent:@"v"];
    [edit addItemWithTitle:@"全选" action:@selector(selectAll:) keyEquivalent:@"a"];
    editItem.submenu = edit;
    [bar addItem:editItem];
    NSApp.mainMenu = bar;
}

- (void)applicationDidFinishLaunching:(NSNotification *)n {
    rd_callbacks cb = { cb_server, cb_hosts, cb_vstate, cb_frame, cb_vinfo, cb_clip, cb_devid };
    NSString *dir = [NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES).firstObject
        stringByAppendingPathComponent:@"RemoteDesk"];
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
    rd_strlcpy(g_cfgpath, [dir stringByAppendingPathComponent:@"config.txt"].UTF8String, sizeof(g_cfgpath));
    rd_config_load(g_cfgpath, &g_cfg);
    rd_gen_password(g_temp_pw);
    self.viewers = [NSMutableArray array];
    [self buildMenu];

    /* 被控时不能被 App Nap 降速 */
    self.activity = [[NSProcessInfo processInfo] beginActivityWithOptions:NSActivityUserInitiatedAllowingIdleSystemSleep |
                                                                          NSActivityLatencyCritical
                                                                   reason:@"Remote assistance"];

    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 640, 330)
                                              styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                                        NSWindowStyleMaskMiniaturizable
                                                backing:NSBackingStoreBuffered defer:NO];
    self.window.title = @"RemoteDesk 远程协助（P2P 直连）";
    self.window.delegate = self;
    self.window.releasedWhenClosed = NO;

    [self box:@"允许控制本机" x:12 y:6 w:300 h:222];
    [self label:@"本机设备码" x:28 y:34 w:200 h:18 size:13];
    self.idLabel = [self label:[self fmtId] x:28 y:54 w:206 h:32 size:24];
    self.idLabel.selectable = YES;
    [self button:@"复制" x:236 y:56 w:64 action:@selector(copyId)];
    [self label:@"临时密码" x:28 y:96 w:200 h:18 size:13];
    self.pwLabel = [self label:U(g_temp_pw) x:28 y:116 w:206 h:32 size:24];
    self.pwLabel.selectable = YES;
    [self button:@"刷新" x:236 y:118 w:64 action:@selector(refreshPw)];
    self.allowBox = [NSButton checkboxWithTitle:@"允许远程控制本机" target:self action:@selector(toggleAllow)];
    self.allowBox.frame = NSMakeRect(28, 330 - 162 - 20, 260, 20);
    self.allowBox.state = NSControlStateValueOn;
    [self.window.contentView addSubview:self.allowBox];
    self.lanLabel = [self label:@"" x:28 y:190 w:280 h:18 size:12];
    self.lanLabel.textColor = [NSColor secondaryLabelColor];

    [self box:@"远程控制设备" x:324 y:6 w:304 h:222];
    [self label:@"对方设备码 或 IP 地址" x:340 y:34 w:270 h:18 size:13];
    self.target = [[NSTextField alloc] initWithFrame:NSMakeRect(340, 330 - 56 - 26, 272, 26)];
    self.target.font = [NSFont systemFontOfSize:15];
    [self.window.contentView addSubview:self.target];
    [self label:@"对方密码" x:340 y:90 w:270 h:18 size:13];
    self.pass = [[NSSecureTextField alloc] initWithFrame:NSMakeRect(340, 330 - 112 - 26, 272, 26)];
    self.pass.font = [NSFont systemFontOfSize:15];
    self.pass.target = self;
    self.pass.action = @selector(connect);
    [self.window.contentView addSubview:self.pass];
    self.connectBtn = [self button:@"连  接" x:338 y:148 w:276 action:@selector(connect)];
    self.connectBtn.keyEquivalent = @"\r";
    self.connStatus = [self label:@"" x:340 y:186 w:280 h:36 size:12];

    self.sessLabel = [self label:@"" x:12 y:236 w:500 h:20 size:13];
    self.sessLabel.textColor = [NSColor systemRedColor];
    self.sessBtn = [self button:@"断开被控" x:524 y:232 w:104 action:@selector(disconnectHost)];
    self.sessBtn.hidden = YES;
    self.permLabel = [self label:@"" x:12 y:260 w:500 h:20 size:12];
    self.permLabel.textColor = [NSColor systemOrangeColor];
    self.permBtn = [self button:@"去授权" x:524 y:256 w:104 action:@selector(grantPermissions)];
    self.permBtn.hidden = YES;
    self.srvLabel = [self label:@"" x:12 y:290 w:500 h:34 size:12];
    [self button:@"设置" x:548 y:290 w:80 action:@selector(openSettings)];

    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];

    if (rd_engine_start(&g_cfg, &cb) != 0) {
        NSAlert *a = [[NSAlert alloc] init];
        a.messageText = @"网络初始化失败";
        [a runModal];
    }
    rd_engine_set_passwords(g_temp_pw, g_cfg.fixed_pw);
    [self updateLan];
    self.clipCount = [NSPasteboard generalPasteboard].changeCount;
    [NSTimer scheduledTimerWithTimeInterval:1.0 target:self selector:@selector(pollClipboard) userInfo:nil repeats:YES];
    [self checkPermissions];
    [NSTimer scheduledTimerWithTimeInterval:3.0 target:self selector:@selector(checkPermissions) userInfo:nil repeats:YES];
}

- (BOOL)windowShouldClose:(NSWindow *)w {
    if (w == self.window) [NSApp terminate:nil];
    return YES;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app {
    if (self.viewers.count > 0 || !self.sessBtn.hidden) {
        NSAlert *a = [[NSAlert alloc] init];
        a.messageText = @"当前有远程连接，确定退出吗？";
        [a addButtonWithTitle:@"退出"];
        [a addButtonWithTitle:@"取消"];
        if ([a runModal] != NSAlertFirstButtonReturn) return NSTerminateCancel;
    }
    rd_host_disconnect_all();
    for (ViewerController *v in [self.viewers copy]) [v closeWindow];
    usleep(150000);
    return NSTerminateNow;
}

/* ---------------------------------------------------------------- 动作 */
- (void)copyId {
    [[NSPasteboard generalPasteboard] clearContents];
    [[NSPasteboard generalPasteboard] setString:U(g_cfg.device_id) forType:NSPasteboardTypeString];
}

- (void)refreshPw {
    rd_gen_password(g_temp_pw);
    rd_engine_set_passwords(g_temp_pw, g_cfg.fixed_pw);
    self.pwLabel.stringValue = U(g_temp_pw);
}

- (void)toggleAllow { rd_engine_set_allow(self.allowBox.state == NSControlStateValueOn); }

- (void)disconnectHost { rd_host_disconnect_all(); }

- (void)setConn:(NSString *)s color:(NSColor *)c {
    self.connStatus.stringValue = s;
    self.connStatus.textColor = c;
}

- (void)connect {
    NSCharacterSet *ws = [NSCharacterSet whitespaceCharacterSet];
    NSString *t = [self.target.stringValue stringByTrimmingCharactersInSet:ws];
    NSString *p = [self.pass.stringValue stringByTrimmingCharactersInSet:ws];
    int vid;
    if (self.pendingVid) return;
    if (!t.length) { [self setConn:@"请输入对方设备码或 IP 地址" color:[NSColor systemRedColor]]; return; }
    if (!p.length) { [self setConn:@"请输入对方密码" color:[NSColor systemRedColor]]; return; }
    if ([[t stringByReplacingOccurrencesOfString:@" " withString:@""] isEqualToString:U(g_cfg.device_id)]) {
        [self setConn:@"不能连接本机" color:[NSColor systemRedColor]];
        return;
    }
    vid = rd_connect(t.UTF8String, p.UTF8String);
    if (vid <= 0) {
        [self setConn:vid == -2 ? @"未设置配对服务器：请在“设置”中填写，或输入对方 IP 直连" : @"无法发起连接"
                color:[NSColor systemRedColor]];
        return;
    }
    self.pendingVid = vid;
    self.pendingTarget = t;
    self.connectBtn.enabled = NO;
    [self setConn:@"正在连接…" color:[NSColor secondaryLabelColor]];
}

- (void)updateLan {
    uint32_t ips[4];
    int n = rd_local_ipv4s(ips, 4);
    if (!g_cfg.allow_direct) { self.lanLabel.stringValue = @"IP 直连：已关闭"; return; }
    if (n > 0) {
        struct sockaddr_in a;
        char s[32];
        memset(&a, 0, sizeof(a));
        a.sin_addr.s_addr = ips[0];
        a.sin_port = htons((uint16_t)rd_engine_p2p_port());
        self.lanLabel.stringValue = [NSString stringWithFormat:@"IP 直连地址：%@", U(rd_addr_str(&a, s))];
    } else {
        self.lanLabel.stringValue = [NSString stringWithFormat:@"IP 直连端口：%d (UDP)", rd_engine_p2p_port()];
    }
}

- (NSTextField *)field:(NSString *)v y:(CGFloat)y secure:(BOOL)secure in:(NSView *)view {
    NSTextField *f = secure ? (NSTextField *)[[NSSecureTextField alloc] init] : [[NSTextField alloc] init];
    f.frame = NSMakeRect(0, y, 400, 24);
    f.stringValue = v;
    [view addSubview:f];
    return f;
}

- (void)openSettings {
    NSView *v = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 400, 250)];
    NSTextField *l;
    l = [NSTextField labelWithString:@"配对服务器地址（只交换地址，数据点对点直连）"];
    l.frame = NSMakeRect(0, 226, 400, 18);
    [v addSubview:l];
    NSTextField *server = [self field:U(g_cfg.server) y:200 secure:NO in:v];
    server.placeholderString = @"例如 1.2.3.4 或 rd.example.com:21116";
    l = [NSTextField labelWithString:@"本机 UDP 端口"];
    l.frame = NSMakeRect(0, 168, 400, 18);
    [v addSubview:l];
    NSTextField *port = [self field:[NSString stringWithFormat:@"%d", g_cfg.p2p_port] y:142 secure:NO in:v];
    port.frame = NSMakeRect(0, 142, 100, 24);
    NSButton *direct = [NSButton checkboxWithTitle:@"允许对方用 IP:端口 直接连接" target:nil action:nil];
    direct.frame = NSMakeRect(0, 110, 400, 20);
    direct.state = g_cfg.allow_direct ? NSControlStateValueOn : NSControlStateValueOff;
    [v addSubview:direct];
    l = [NSTextField labelWithString:@"固定密码（可选，用于无人值守，至少 8 位）"];
    l.frame = NSMakeRect(0, 76, 400, 18);
    [v addSubview:l];
    NSTextField *fixed = [self field:U(g_cfg.fixed_pw) y:50 secure:YES in:v];

    NSAlert *a = [[NSAlert alloc] init];
    a.messageText = @"设置";
    a.accessoryView = v;
    [a addButtonWithTitle:@"保存"];
    [a addButtonWithTitle:@"取消"];
    if ([a runModal] != NSAlertFirstButtonReturn) return;

    NSCharacterSet *ws = [NSCharacterSet whitespaceCharacterSet];
    NSString *fp = [fixed.stringValue stringByTrimmingCharactersInSet:ws];
    int p = port.intValue;
    if (p <= 0 || p > 65535 || (fp.length > 0 && fp.length < 8)) {
        NSAlert *e = [[NSAlert alloc] init];
        e.messageText = p <= 0 || p > 65535 ? @"端口无效" : @"固定密码至少 8 位";
        [e runModal];
        return;
    }
    rd_strlcpy(g_cfg.server, [server.stringValue stringByTrimmingCharactersInSet:ws].UTF8String, sizeof(g_cfg.server));
    g_cfg.p2p_port = p;
    g_cfg.allow_direct = direct.state == NSControlStateValueOn;
    rd_strlcpy(g_cfg.fixed_pw, fp.UTF8String, sizeof(g_cfg.fixed_pw));
    rd_config_save(g_cfgpath, &g_cfg);
    rd_engine_set_config(&g_cfg);
    rd_engine_set_passwords(g_temp_pw, g_cfg.fixed_pw);
    [self updateLan];
}

/* ---------------------------------------------------------------- 权限 */
- (void)checkPermissions {
    typedef bool (*preflight_fn)(void);
    preflight_fn pf = (preflight_fn)dlsym(RTLD_DEFAULT, "CGPreflightScreenCaptureAccess"); /* 10.15+ */
    BOOL screen = pf ? pf() : YES;
    BOOL ax = AXIsProcessTrusted();
    NSMutableArray *miss = [NSMutableArray array];
    if (!screen) [miss addObject:@"屏幕录制"];
    if (!ax) [miss addObject:@"辅助功能"];
    if (miss.count) {
        self.permLabel.stringValue = [NSString stringWithFormat:@"⚠ 未授予“%@”权限：对方将无法%@",
                                      [miss componentsJoinedByString:@"”“"],
                                      !screen && !ax ? @"看到屏幕和操作" : (!screen ? @"看到屏幕" : @"操作键鼠")];
        self.permBtn.hidden = NO;
    } else {
        self.permLabel.stringValue = @"";
        self.permBtn.hidden = YES;
    }
}

- (void)grantPermissions {
    typedef bool (*fn)(void);
    fn pf = (fn)dlsym(RTLD_DEFAULT, "CGPreflightScreenCaptureAccess");
    fn rq = (fn)dlsym(RTLD_DEFAULT, "CGRequestScreenCaptureAccess");
    if (pf && !pf()) {
        if (rq) rq();
        [[NSWorkspace sharedWorkspace]
            openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"]];
    }
    if (!AXIsProcessTrusted()) {
        NSDictionary *opt = @{ (__bridge NSString *)kAXTrustedCheckOptionPrompt : @YES };
        AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opt);
        [[NSWorkspace sharedWorkspace]
            openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"]];
    }
}

/* ---------------------------------------------------------------- 剪贴板 */
- (void)pollClipboard {
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    if (pb.changeCount == self.clipCount) return;
    self.clipCount = pb.changeCount;
    NSString *s = [pb stringForType:NSPasteboardTypeString];
    if (s.length) rd_clipboard_local(s.UTF8String);
}

- (void)setClipboard:(NSString *)s {
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    [pb clearContents];
    [pb setString:s forType:NSPasteboardTypeString];
    self.clipCount = pb.changeCount;
}

/* ---------------------------------------------------------------- 引擎事件 */
- (void)serverStatus:(int)st text:(NSString *)t {
    self.srvLabel.stringValue = t;
    self.srvLabel.textColor = st == RD_SRV_ONLINE ? [NSColor systemGreenColor]
                            : st == RD_SRV_OFFLINE ? [NSColor systemRedColor] : [NSColor secondaryLabelColor];
}

- (void)hostSessions:(int)n desc:(NSString *)d isNew:(int)isNew {
    if (n > 0) {
        self.sessLabel.stringValue = [NSString stringWithFormat:@"⚠ 本机正在被远程控制：%@", d];
        self.sessBtn.hidden = NO;
        if (isNew) {
            [self.window makeKeyAndOrderFront:nil];
            [NSApp requestUserAttention:NSInformationalRequest];
        }
    } else {
        self.sessLabel.stringValue = @"";
        self.sessBtn.hidden = YES;
    }
}

- (ViewerController *)viewerFor:(int)vid {
    for (ViewerController *v in self.viewers) if (v.vid == vid) return v;
    return nil;
}

- (void)viewer:(int)vid state:(int)st text:(NSString *)t {
    if (vid == self.pendingVid) {
        if (st == RD_VS_CONNECTING) {
            [self setConn:t color:[NSColor secondaryLabelColor]];
        } else if (st == RD_VS_CONNECTED) {
            self.pendingVid = 0;
            self.connectBtn.enabled = YES;
            self.pass.stringValue = @"";
            [self setConn:@"已连接" color:[NSColor systemGreenColor]];
            [self.viewers addObject:[[ViewerController alloc] initWithVid:vid title:self.pendingTarget ?: @""]];
        } else {
            self.pendingVid = 0;
            self.connectBtn.enabled = YES;
            [self setConn:t color:[NSColor systemRedColor]];
            rd_viewer_close(vid);
        }
        return;
    }
    ViewerController *v = [self viewerFor:vid];
    if (v && (st == RD_VS_CLOSED || st == RD_VS_FAILED)) {
        NSAlert *a = [[NSAlert alloc] init];
        a.messageText = t;
        [a beginSheetModalForWindow:v.window completionHandler:^(NSModalResponse r) { [v closeWindow]; }];
    }
}

- (void)viewerClosed:(ViewerController *)v { [self.viewers removeObject:v]; }

- (void)deviceId:(NSString *)i token:(NSString *)t {
    rd_strlcpy(g_cfg.device_id, i.UTF8String, sizeof(g_cfg.device_id));
    rd_strlcpy(g_cfg.token, t.UTF8String, sizeof(g_cfg.token));
    rd_config_save(g_cfgpath, &g_cfg);
    self.idLabel.stringValue = [self fmtId];
}
@end

static void app_viewer_closed(ViewerController *v) { [g_app viewerClosed:v]; }

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        g_app = [[AppDelegate alloc] init];
        app.delegate = g_app;
        [app run];
    }
    return 0;
}
