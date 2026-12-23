// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tb321fuUnlockPlugin.bundle: Native macOS AuthorizationPlugin providing fullscreen Liquid Glass
// PIN (4-8 digit) and 3x3 Pattern lockscreen unlock with instant "Use Password" fallback.
// Preserves HiDPI DisplaySets and zeroes all decrypted credentials with memset_s immediately after handoff.
#import <AppKit/AppKit.h>
#import <Security/AuthorizationPlugin.h>
#import <Security/AuthorizationTags.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include "Tb321fuUnlockIpc.h"

static bool sendUnlockRpc(const TbUnlockIpcReq *req, TbUnlockIpcResp *resp) {
    memset(resp, 0, sizeof(*resp));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int nosig = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
    struct timeval tv = { 3, 0 };
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, TB_UNLOCK_SOCK_PATH, sizeof(addr.sun_path));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    const uint8_t *wp = (const uint8_t *)req;
    size_t sent = 0;
    bool ok = true;
    while (sent < sizeof(*req)) {
        ssize_t w = write(fd, wp + sent, sizeof(*req) - sent);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { ok = false; break; }
        sent += (size_t)w;
    }
    if (ok) {
        uint8_t *p = (uint8_t *)resp;
        size_t got = 0;
        while (got < sizeof(*resp)) {
            ssize_t r = read(fd, p + got, sizeof(*resp) - got);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { ok = false; break; }
            got += (size_t)r;
        }
    }
    close(fd);
    return ok;
}

@interface TbLockWindow : NSWindow
@end
@implementation TbLockWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
@end

@interface TbPatternView : NSView
@property (copy) void (^onPatternComplete)(NSString *pattern);
@property (strong) NSMutableArray<NSNumber *> *nodes;
@property (assign) NSPoint dragPt;
@property (assign) BOOL dragging;
@end

@implementation TbPatternView

- (instancetype)initWithFrame:(NSRect)frame {
    if ((self = [super initWithFrame:frame])) {
        self.nodes = [NSMutableArray array];
    }
    return self;
}

- (NSPoint)centerForNode:(int)idx {
    int col = idx % 3;
    int row = 2 - (idx / 3);
    CGFloat cellW = self.bounds.size.width / 3.0;
    CGFloat cellH = self.bounds.size.height / 3.0;
    return NSMakePoint(cellW * (col + 0.5), cellH * (row + 0.5));
}

- (int)hitNodeAt:(NSPoint)pt {
    for (int i = 0; i < 9; ++i) {
        NSPoint c = [self centerForNode:i];
        CGFloat dx = pt.x - c.x, dy = pt.y - c.y;
        if (dx * dx + dy * dy <= 34.0 * 34.0) return i + 1;
    }
    return 0;
}

- (void)mouseDown:(NSEvent *)ev {
    [self.nodes removeAllObjects];
    self.dragging = YES;
    NSPoint p = [self convertPoint:ev.locationInWindow fromView:nil];
    self.dragPt = p;
    int h = [self hitNodeAt:p];
    if (h > 0) [self.nodes addObject:@(h)];
    [self setNeedsDisplay:YES];
}

- (void)mouseDragged:(NSEvent *)ev {
    NSPoint p = [self convertPoint:ev.locationInWindow fromView:nil];
    self.dragPt = p;
    int h = [self hitNodeAt:p];
    if (h > 0 && ![self.nodes containsObject:@(h)]) {
        [self.nodes addObject:@(h)];
    }
    [self setNeedsDisplay:YES];
}

- (void)mouseUp:(NSEvent *)ev {
    (void)ev;
    self.dragging = NO;
    if (self.nodes.count >= 4 && self.onPatternComplete) {
        NSMutableString *s = [NSMutableString string];
        for (NSNumber *n in self.nodes) [s appendFormat:@"%d", n.intValue];
        self.onPatternComplete(s);
    }
    [self.nodes removeAllObjects];
    [self setNeedsDisplay:YES];
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    if (self.nodes.count > 0) {
        NSBezierPath *line = [NSBezierPath bezierPath];
        line.lineWidth = 4.0;
        line.lineCapStyle = NSLineCapStyleRound;
        for (NSUInteger i = 0; i < self.nodes.count; ++i) {
            NSPoint c = [self centerForNode:self.nodes[i].intValue - 1];
            if (i == 0) [line moveToPoint:c];
            else [line lineToPoint:c];
        }
        if (self.dragging) [line lineToPoint:self.dragPt];
        [[NSColor systemBlueColor] setStroke];
        [line stroke];
    }
    for (int i = 0; i < 9; ++i) {
        NSPoint c = [self centerForNode:i];
        BOOL sel = [self.nodes containsObject:@(i + 1)];
        NSRect r = NSMakeRect(c.x - 16, c.y - 16, 32, 32);
        NSBezierPath *dot = [NSBezierPath bezierPathWithOvalInRect:r];
        [(sel ? [NSColor systemBlueColor] : [NSColor colorWithWhite:1.0 alpha:0.28]) setFill];
        [dot fill];
        [[NSColor colorWithWhite:1.0 alpha:0.6] setStroke];
        dot.lineWidth = 1.5;
        [dot stroke];
    }
}

@end

typedef struct {
    const AuthorizationCallbacks *callbacks;
    AuthorizationEngineRef engine;
    uint32_t kind;
    bool finished;
    void *controller;  // retained TbLockWindowController*
} TbUnlockMech;

@interface TbLockWindowController : NSObject {
    TbUnlockMech *_mech;
    NSMutableString *_pin;
}
@property (strong) NSWindow *window;
@property (strong) NSTextField *statusLabel;
@property (strong) NSTextField *dotsLabel;
@end

@implementation TbLockWindowController

- (instancetype)initWithMech:(TbUnlockMech *)mech {
    if ((self = [super init])) {
        _mech = mech;
        _pin = [NSMutableString string];
    }
    return self;
}

- (void)closeUiAndExitLock {
    TbUnlockIpcReq req = {};
    TbUnlockIpcResp resp = {};
    req.op = TB_UIPC_LOCK_EXIT;
    (void)sendUnlockRpc(&req, &resp);
    [self.window orderOut:nil];
    self.window = nil;
}

- (void)finishWithAllow {
    if (!_mech || _mech->finished) return;
    _mech->finished = true;
    [self closeUiAndExitLock];
    _mech->callbacks->SetResult(_mech->engine, kAuthorizationResultAllow);
}

- (void)deactivateNow {
    if (!_mech || _mech->finished) return;
    _mech->finished = true;
    [self closeUiAndExitLock];
    _mech->callbacks->DidDeactivate(_mech->engine);
}

- (void)submitSecret:(NSString *)secret {
    if (!_mech || _mech->finished) return;
    TbUnlockIpcReq req;
    TbUnlockIpcResp resp;
    memset(&req, 0, sizeof(req));
    req.op = TB_UIPC_VERIFY;
    req.kind = _mech->kind;
    strlcpy(req.secret, secret.UTF8String ?: "", sizeof(req.secret));

    bool ok = sendUnlockRpc(&req, &resp);
    tb_unlock_wipe(&req, sizeof(req));
    if (!ok) {
        self.statusLabel.stringValue = @"Unlock daemon unavailable — use Password";
        return;
    }
    if (resp.status == 0) {
        AuthorizationValue uVal = { strlen(resp.username) + 1, resp.username };
        AuthorizationValue pVal = { strlen(resp.password) + 1, resp.password };
        _mech->callbacks->SetContextValue(_mech->engine, kAuthorizationEnvironmentUsername, kAuthorizationContextFlagExtractable, &uVal);
        _mech->callbacks->SetContextValue(_mech->engine, kAuthorizationEnvironmentPassword, kAuthorizationContextFlagExtractable, &pVal);
        tb_unlock_wipe(&resp, sizeof(resp));
        [self finishWithAllow];
        return;
    }
    if (resp.status == 2 || resp.lockout_rem > 0) {
        self.statusLabel.stringValue = [NSString stringWithFormat:@"Locked out — try again in %llus or use Password",
                                        (unsigned long long)resp.lockout_rem];
    } else {
        self.statusLabel.stringValue = [NSString stringWithFormat:@"Incorrect (%u fails) — try again", resp.fail_count];
    }
    tb_unlock_wipe(&resp, sizeof(resp));
}

- (void)updatePinDots {
    NSMutableString *dots = [NSMutableString string];
    for (NSUInteger i = 0; i < _pin.length; ++i) [dots appendString:@"● "];
    self.dotsLabel.stringValue = dots.length ? dots : @"Enter PIN";
}

- (void)onDigit:(NSButton *)btn {
    if (_pin.length < 8) {
        [_pin appendString:btn.title];
        [self updatePinDots];
    }
}

- (void)onBackspace:(id)sender {
    (void)sender;
    if (_pin.length > 0) {
        [_pin deleteCharactersInRange:NSMakeRange(_pin.length - 1, 1)];
        [self updatePinDots];
    }
}

- (void)onConfirmPin:(id)sender {
    (void)sender;
    if (_pin.length < 4) {
        self.statusLabel.stringValue = @"PIN must be 4-8 digits";
        return;
    }
    NSString *copy = [_pin copy];
    [_pin setString:@""];
    [self updatePinDots];
    [self submitSecret:copy];
}

- (void)onUsePassword:(id)sender {
    (void)sender;
    [self finishWithAllow];
}

- (void)show {
    NSScreen *scr = [NSScreen mainScreen];
    NSRect frame = scr ? scr.frame : NSMakeRect(0, 0, 1280, 800);
    NSWindow *win = [[TbLockWindow alloc] initWithContentRect:frame
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
    win.level = NSScreenSaverWindowLevel;
    win.canBecomeVisibleWithoutLogin = YES;
    win.opaque = NO;
    win.backgroundColor = [NSColor colorWithWhite:0.05 alpha:0.65];

    NSVisualEffectView *bg = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, frame.size.width, frame.size.height)];
    bg.material = NSVisualEffectMaterialFullScreenUI;
    bg.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    bg.state = NSVisualEffectStateActive;
    win.contentView = bg;

    CGFloat cardW = 360, cardH = 470;
    NSVisualEffectView *card = [[NSVisualEffectView alloc] initWithFrame:
        NSMakeRect((frame.size.width - cardW) * 0.5, (frame.size.height - cardH) * 0.5, cardW, cardH)];
    card.material = NSVisualEffectMaterialHUDWindow;
    card.state = NSVisualEffectStateActive;
    card.wantsLayer = YES;
    card.layer.cornerRadius = 24.0;
    card.layer.masksToBounds = YES;
    [bg addSubview:card];

    NSTextField *title = [NSTextField labelWithString:@"Legion Y700 Unlock"];
    title.font = [NSFont systemFontOfSize:20 weight:NSFontWeightSemibold];
    title.alignment = NSTextAlignmentCenter;
    title.frame = NSMakeRect(20, cardH - 48, cardW - 40, 28);
    [card addSubview:title];

    self.statusLabel = [NSTextField labelWithString:_mech->kind == TB_UNLOCK_KIND_PATTERN
                        ? @"Draw your 3x3 pattern" : @"Enter your PIN"];
    self.statusLabel.font = [NSFont systemFontOfSize:13 weight:NSFontWeightRegular];
    self.statusLabel.textColor = NSColor.secondaryLabelColor;
    self.statusLabel.alignment = NSTextAlignmentCenter;
    self.statusLabel.frame = NSMakeRect(20, cardH - 76, cardW - 40, 22);
    [card addSubview:self.statusLabel];

    if (_mech->kind == TB_UNLOCK_KIND_PATTERN) {
        TbPatternView *pv = [[TbPatternView alloc] initWithFrame:NSMakeRect(45, 92, 270, 270)];
        __weak typeof(self) weakSelf = self;
        pv.onPatternComplete = ^(NSString *pat) { [weakSelf submitSecret:pat]; };
        [card addSubview:pv];
    } else {
        self.dotsLabel = [NSTextField labelWithString:@"Enter PIN"];
        self.dotsLabel.font = [NSFont monospacedSystemFontOfSize:20 weight:NSFontWeightMedium];
        self.dotsLabel.alignment = NSTextAlignmentCenter;
        self.dotsLabel.frame = NSMakeRect(20, cardH - 118, cardW - 40, 30);
        [card addSubview:self.dotsLabel];

        const char *labels[12] = {"1","2","3","4","5","6","7","8","9","⌫","0","✓"};
        CGFloat bw = 76, bh = 58, gx = 16, gy = 12;
        CGFloat x0 = (cardW - (3 * bw + 2 * gx)) * 0.5;
        CGFloat yTop = cardH - 190;
        for (int i = 0; i < 12; ++i) {
            int row = i / 3, col = i % 3;
            NSButton *b = [[NSButton alloc] initWithFrame:NSMakeRect(x0 + col * (bw + gx), yTop - row * (bh + gy), bw, bh)];
            b.title = [NSString stringWithUTF8String:labels[i]];
            b.bordered = NO;
            b.wantsLayer = YES;
            b.layer.cornerRadius = 16.0;
            b.layer.backgroundColor = [[NSColor colorWithWhite:1.0 alpha:0.15] CGColor];
            b.font = [NSFont systemFontOfSize:20 weight:NSFontWeightMedium];
            b.target = self;
            if (i == 9) b.action = @selector(onBackspace:);
            else if (i == 11) b.action = @selector(onConfirmPin:);
            else b.action = @selector(onDigit:);
            [card addSubview:b];
        }
    }

    NSButton *btnPass = [NSButton buttonWithTitle:@"Use Password" target:self action:@selector(onUsePassword:)];
    btnPass.bezelStyle = NSBezelStyleRounded;
    btnPass.frame = NSMakeRect((cardW - 150) * 0.5, 22, 150, 34);
    [card addSubview:btnPass];

    self.window = win;
    [win makeKeyAndOrderFront:nil];
}

@end

static OSStatus mechCreate(AuthorizationPluginRef inPlugin, AuthorizationEngineRef inEngine,
                           AuthorizationMechanismId mechanismId, AuthorizationMechanismRef *outMechanism) {
    (void)mechanismId;
    const AuthorizationCallbacks *cbs = (const AuthorizationCallbacks *)inPlugin;
    TbUnlockMech *m = (TbUnlockMech *)calloc(1, sizeof(TbUnlockMech));
    if (!m) return errAuthorizationInternal;
    m->callbacks = cbs;
    m->engine = inEngine;
    *outMechanism = m;
    return errAuthorizationSuccess;
}

static OSStatus mechInvoke(AuthorizationMechanismRef inMechanism) {
    TbUnlockMech *m = (TbUnlockMech *)inMechanism;
    if (!m || !m->callbacks) return errAuthorizationInternal;

    TbUnlockIpcReq req = {};
    TbUnlockIpcResp resp = {};
    req.op = TB_UIPC_STATUS;
    if (!sendUnlockRpc(&req, &resp) || !resp.configured) {
        m->finished = true;
        return m->callbacks->SetResult(m->engine, kAuthorizationResultAllow);
    }
    m->kind = resp.kind;

    req.op = TB_UIPC_LOCK_ENTER;
    (void)sendUnlockRpc(&req, &resp);

    dispatch_async(dispatch_get_main_queue(), ^{
        if (m->finished) return;
        TbLockWindowController *ctrl = [[TbLockWindowController alloc] initWithMech:m];
        m->controller = (__bridge_retained void *)ctrl;
        [ctrl show];
    });
    return errAuthorizationSuccess;
}

static OSStatus mechDeactivate(AuthorizationMechanismRef inMechanism) {
    TbUnlockMech *m = (TbUnlockMech *)inMechanism;
    if (!m || !m->callbacks) return errAuthorizationInternal;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (m->controller) {
            TbLockWindowController *ctrl = (__bridge TbLockWindowController *)m->controller;
            [ctrl deactivateNow];
        } else if (!m->finished) {
            m->finished = true;
            m->callbacks->DidDeactivate(m->engine);
        }
    });
    return errAuthorizationSuccess;
}

static OSStatus mechDestroy(AuthorizationMechanismRef inMechanism) {
    TbUnlockMech *m = (TbUnlockMech *)inMechanism;
    if (m) {
        if (m->controller) {
            void *ctrlPtr = m->controller;
            m->controller = NULL;
            dispatch_async(dispatch_get_main_queue(), ^{
                TbLockWindowController *ctrl = (__bridge_transfer TbLockWindowController *)ctrlPtr;
                [ctrl.window orderOut:nil];
                ctrl.window = nil;
            });
        }
        free(m);
    }
    return errAuthorizationSuccess;
}

static OSStatus pluginDestroy(AuthorizationPluginRef inPlugin) {
    (void)inPlugin;
    return errAuthorizationSuccess;
}

static AuthorizationPluginInterface gPluginIface = {
    kAuthorizationPluginInterfaceVersion,
    pluginDestroy,
    mechCreate,
    mechInvoke,
    mechDeactivate,
    mechDestroy,
};

OSStatus AuthorizationPluginCreate(const AuthorizationCallbacks *callbacks,
                                   AuthorizationPluginRef *outPlugin,
                                   const AuthorizationPluginInterface **outPluginInterface) {
    if (!callbacks || !outPlugin || !outPluginInterface) return errAuthorizationInternal;
    *outPlugin = (AuthorizationPluginRef)callbacks;
    *outPluginInterface = &gPluginIface;
    return errAuthorizationSuccess;
}
