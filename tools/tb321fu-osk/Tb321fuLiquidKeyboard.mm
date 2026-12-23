// SPDX-License-Identifier: BSD-2-Clause-Patent
// tb321fu-liquidkbd: Liquid Glass K1-K5 Virtual Keyboard with BSD-clean built-in Chinese Pinyin engine
// (and optional runtime dlopen("librime.1.dylib") hook if BSD-3 librime is installed by the user).
//
// Features:
//   - Non-activating translucent NSVisualEffectView NSPanel (never steals focus from Safari/Terminal/Editor)
//   - Full K1-K5 rows (Esc/Numbers, QWERTY, ASDF, ZXCV, Modifiers/Space/Arrows + En/中 toggle)
//   - Candidate bar with clickable Pinyin candidates + paging + Latin fallback
//   - Hardware-keyboard IOKit auto-hide via Tb321fuOskPolicy.h
//   - Darwin notifications: org.tb321fu.liquidkbd.{toggle,show,hide}
//   - CLI: tb321fu-liquidkbd [--daemon|--show|--hide|--toggle|--probe]
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <dlfcn.h>
#include <notify.h>
#include <os/log.h>
#include <string>
#include <vector>
#include "Tb321fuOskPolicy.h"
#include "Tb321fuPinyinCore.h"

static NSString *const kNotifyToggle = @"org.tb321fu.liquidkbd.toggle";
static NSString *const kNotifyShow   = @"org.tb321fu.liquidkbd.show";
static NSString *const kNotifyHide   = @"org.tb321fu.liquidkbd.hide";

typedef struct {
    const char *label;
    const char *shiftLabel;
    CGKeyCode keyCode;
    double weight;
    int special;  // 0=normal, 1=shift, 2=ctrl, 3=opt, 4=cmd, 5=lang, 6=hide, 7=caps, 8=bksp, 9=enter, 10=space
} KeySpec;

static const KeySpec kRow1[] = {
    {"Esc", "Esc", 53, 1.2, 0}, {"1", "!", 18, 1.0, 0}, {"2", "@", 19, 1.0, 0}, {"3", "#", 20, 1.0, 0},
    {"4", "$", 21, 1.0, 0}, {"5", "%", 23, 1.0, 0}, {"6", "^", 22, 1.0, 0}, {"7", "&", 26, 1.0, 0},
    {"8", "*", 28, 1.0, 0}, {"9", "(", 25, 1.0, 0}, {"0", ")", 29, 1.0, 0}, {"-", "_", 27, 1.0, 0},
    {"=", "+", 24, 1.0, 0}, {"⌫", "⌫", 51, 1.7, 8},
};
static const KeySpec kRow2[] = {
    {"Tab", "Tab", 48, 1.4, 0}, {"q", "Q", 12, 1.0, 0}, {"w", "W", 13, 1.0, 0}, {"e", "E", 14, 1.0, 0},
    {"r", "R", 15, 1.0, 0}, {"t", "T", 17, 1.0, 0}, {"y", "Y", 16, 1.0, 0}, {"u", "U", 32, 1.0, 0},
    {"i", "I", 34, 1.0, 0}, {"o", "O", 31, 1.0, 0}, {"p", "P", 35, 1.0, 0}, {"[", "{", 33, 1.0, 0},
    {"]", "}", 30, 1.0, 0}, {"\\", "|", 42, 1.3, 0},
};
static const KeySpec kRow3[] = {
    {"Caps", "Caps", 57, 1.6, 7}, {"a", "A", 0, 1.0, 0}, {"s", "S", 1, 1.0, 0}, {"d", "D", 2, 1.0, 0},
    {"f", "F", 3, 1.0, 0}, {"g", "G", 5, 1.0, 0}, {"h", "H", 4, 1.0, 0}, {"j", "J", 38, 1.0, 0},
    {"k", "K", 40, 1.0, 0}, {"l", "L", 37, 1.0, 0}, {";", ":", 41, 1.0, 0}, {"'", "\"", 39, 1.0, 0},
    {"⏎", "⏎", 36, 2.0, 9},
};
static const KeySpec kRow4[] = {
    {"⇧", "⇧", 56, 2.1, 1}, {"z", "Z", 6, 1.0, 0}, {"x", "X", 7, 1.0, 0}, {"c", "C", 8, 1.0, 0},
    {"v", "V", 9, 1.0, 0}, {"b", "B", 11, 1.0, 0}, {"n", "N", 45, 1.0, 0}, {"m", "M", 46, 1.0, 0},
    {",", "<", 43, 1.0, 0}, {".", ">", 47, 1.0, 0}, {"/", "?", 44, 1.0, 0}, {"⇧", "⇧", 60, 2.1, 1},
};
static const KeySpec kRow5[] = {
    {"中/En", "中/En", 0, 1.5, 5}, {"⌃", "⌃", 59, 1.1, 2}, {"⌥", "⌥", 58, 1.1, 3}, {"⌘", "⌘", 55, 1.2, 4},
    {"Space", "Space", 49, 4.6, 10}, {"⌘", "⌘", 54, 1.1, 4},
    {"←", "←", 123, 1.0, 0}, {"↑", "↑", 126, 0.9, 0}, {"↓", "↓", 125, 0.9, 0}, {"→", "→", 124, 1.0, 0},
    {"⌨", "⌨", 0, 1.1, 6},
};

static void sendKeyCode(CGKeyCode code, CGEventFlags flags) {
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    CGEventRef dn = CGEventCreateKeyboardEvent(src, code, true);
    CGEventRef up = CGEventCreateKeyboardEvent(src, code, false);
    if (dn && up) {
        if (flags) {
            CGEventSetFlags(dn, flags);
            CGEventSetFlags(up, flags);
        }
        CGEventPost(kCGHIDEventTap, dn);
        CGEventPost(kCGHIDEventTap, up);
    }
    if (dn) CFRelease(dn);
    if (up) CFRelease(up);
    if (src) CFRelease(src);
}

static void sendUnicodeString(NSString *str) {
    if (str.length == 0) return;
    // macOS CGEventKeyboardSetUnicodeString caps each event at 20 UTF-16 code units; chunk at 16.
    CGEventSourceRef src = CGEventSourceCreate(kCGEventSourceStateHIDSystemState);
    NSUInteger offset = 0;
    while (offset < str.length) {
        NSUInteger chunk = MIN((NSUInteger)16, str.length - offset);
        UniChar u16[16];
        [str getCharacters:u16 range:NSMakeRange(offset, chunk)];
        CGEventRef dn = CGEventCreateKeyboardEvent(src, 0, true);
        CGEventRef up = CGEventCreateKeyboardEvent(src, 0, false);
        if (dn && up) {
            CGEventKeyboardSetUnicodeString(dn, (UniCharCount)chunk, u16);
            CGEventKeyboardSetUnicodeString(up, (UniCharCount)chunk, u16);
            CGEventPost(kCGHIDEventTap, dn);
            CGEventPost(kCGHIDEventTap, up);
        }
        if (dn) CFRelease(dn);
        if (up) CFRelease(up);
        offset += chunk;
    }
    if (src) CFRelease(src);
}

static bool hasExternalKeyboardNow(void) {
    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &iter) != KERN_SUCCESS) {
        return false;
    }
    bool found = false;
    io_service_t svc = 0;
    while (!found && (svc = IOIteratorNext(iter)) != 0) {
        bool builtIn = false;
        uint32_t page = 0, usage = 0;
        char transport[64] = {}, product[128] = {};
        if (CFTypeRef v = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDBuiltInKey), kCFAllocatorDefault, 0)) {
            if (CFGetTypeID(v) == CFBooleanGetTypeID()) builtIn = CFBooleanGetValue((CFBooleanRef)v);
            CFRelease(v);
        }
        if (CFTypeRef v = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDPrimaryUsagePageKey), kCFAllocatorDefault, 0)) {
            if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &page);
            CFRelease(v);
        }
        if (CFTypeRef v = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDPrimaryUsageKey), kCFAllocatorDefault, 0)) {
            if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberSInt32Type, &usage);
            CFRelease(v);
        }
        if (CFTypeRef v = IORegistryEntrySearchCFProperty(svc, kIOServicePlane, CFSTR(kIOHIDTransportKey),
                                                          kCFAllocatorDefault, kIORegistryIterateRecursively | kIORegistryIterateParents)) {
            if (CFGetTypeID(v) == CFStringGetTypeID()) CFStringGetCString((CFStringRef)v, transport, sizeof(transport), kCFStringEncodingUTF8);
            CFRelease(v);
        }
        if (CFTypeRef v = IORegistryEntryCreateCFProperty(svc, CFSTR(kIOHIDProductKey), kCFAllocatorDefault, 0)) {
            if (CFGetTypeID(v) == CFStringGetTypeID()) CFStringGetCString((CFStringRef)v, product, sizeof(product), kCFStringEncodingUTF8);
            CFRelease(v);
        }
        if (tb_osk_is_external_keyboard(builtIn, transport, product, page, usage)) {
            found = true;
        }
        IOObjectRelease(svc);
    }
    IOObjectRelease(iter);
    return found;
}

@interface TbGlassKeyButton : NSButton
@property (assign) KeySpec spec;
@end
@implementation TbGlassKeyButton
@end

@interface TbLiquidKeyboardApp : NSObject <NSApplicationDelegate> {
    tb321fupinyin::PinyinEngine _pinyin;
    std::string _preedit;
    std::vector<std::string> _candidates;
    size_t _candPage;
    CGFloat _builtWidth;
    IONotificationPortRef _hidPort;
    io_iterator_t _hidIter;
}
@property (strong) NSPanel *panel;
@property (strong) NSVisualEffectView *fxView;
@property (strong) NSButton *glassToggleBtn;
@property (strong) NSTextField *preeditLabel;
@property (strong) NSArray<NSButton *> *candButtons;
@property (strong) NSMutableArray<TbGlassKeyButton *> *allKeys;
@property (assign) BOOL liteBackdrop;
@property (assign) BOOL cnMode;
@property (assign) BOOL shiftOn;
@property (assign) BOOL capsOn;
@property (assign) BOOL ctrlOn;
@property (assign) BOOL optOn;
@property (assign) BOOL cmdOn;
@end

@implementation TbLiquidKeyboardApp

- (void)buildPanel {
    NSScreen *scr = [NSScreen mainScreen];
    NSRect vf = scr ? scr.visibleFrame : NSMakeRect(0, 0, 1280, 800);
    CGFloat panelW = MIN(MAX(vf.size.width - 24.0, 560.0), 880.0);
    CGFloat panelH = 316.0;
    _builtWidth = panelW;
    NSRect frame = NSMakeRect(vf.origin.x + (vf.size.width - panelW) * 0.5, vf.origin.y + 12.0, panelW, panelH);

    NSPanel *p = [[NSPanel alloc] initWithContentRect:frame
                                            styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                              backing:NSBackingStoreBuffered
                                                defer:NO];
    p.opaque = NO;
    p.backgroundColor = NSColor.clearColor;
    p.level = NSFloatingWindowLevel;
    p.hasShadow = YES;
    p.movableByWindowBackground = YES;
    p.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenAuxiliary;

    NSVisualEffectView *fx = [[NSVisualEffectView alloc] initWithFrame:NSMakeRect(0, 0, panelW, panelH)];
    fx.material = NSVisualEffectMaterialHUDWindow;
    self.liteBackdrop = [[NSWorkspace sharedWorkspace] accessibilityDisplayShouldReduceTransparency];
    fx.blendingMode = self.liteBackdrop ? NSVisualEffectBlendingModeWithinWindow : NSVisualEffectBlendingModeBehindWindow;
    fx.state = NSVisualEffectStateInactive;
    fx.wantsLayer = YES;
    fx.layer.cornerRadius = 20.0;
    fx.layer.masksToBounds = YES;
    fx.layer.borderWidth = 0.8;
    fx.layer.borderColor = [[NSColor colorWithWhite:1.0 alpha:0.22] CGColor];
    self.fxView = fx;
    p.contentView = fx;

    // Candidate bar (top 40pt)
    CGFloat y = panelH - 44.0;
    self.preeditLabel = [NSTextField labelWithString:@"EN"];
    self.preeditLabel.font = [NSFont monospacedSystemFontOfSize:13 weight:NSFontWeightSemibold];
    self.preeditLabel.textColor = NSColor.secondaryLabelColor;
    self.preeditLabel.frame = NSMakeRect(14, y + 6, 120, 24);
    [fx addSubview:self.preeditLabel];

    NSMutableArray<NSButton *> *cbtns = [NSMutableArray array];
    CGFloat cx = 140.0;
    CGFloat avail = panelW - 140.0 - 118.0;
    CGFloat cw = floor(avail / 6.0);
    for (int i = 0; i < 6; ++i) {
        NSButton *b = [NSButton buttonWithTitle:@"" target:self action:@selector(onCandClick:)];
        b.tag = i;
        b.bezelStyle = NSBezelStyleRounded;
        b.font = [NSFont systemFontOfSize:14 weight:NSFontWeightMedium];
        b.frame = NSMakeRect(cx + i * cw, y + 4, cw - 4, 30);
        b.hidden = YES;
        [fx addSubview:b];
        [cbtns addObject:b];
    }
    self.candButtons = cbtns;

    NSButton *btnGlass = [NSButton buttonWithTitle:(self.liteBackdrop ? @"○" : @"◐") target:self action:@selector(onToggleBackdrop:)];
    btnGlass.bezelStyle = NSBezelStyleRounded;
    btnGlass.toolTip = @"Switch Liquid Glass / Lite backdrop (reduces WindowServer blur CPU)";
    btnGlass.frame = NSMakeRect(panelW - 112, y + 4, 32, 30);
    [fx addSubview:btnGlass];
    self.glassToggleBtn = btnGlass;

    NSButton *btnPrev = [NSButton buttonWithTitle:@"◀" target:self action:@selector(onCandPrev:)];
    btnPrev.bezelStyle = NSBezelStyleRounded;
    btnPrev.frame = NSMakeRect(panelW - 76, y + 4, 32, 30);
    [fx addSubview:btnPrev];
    NSButton *btnNext = [NSButton buttonWithTitle:@"▶" target:self action:@selector(onCandNext:)];
    btnNext.bezelStyle = NSBezelStyleRounded;
    btnNext.frame = NSMakeRect(panelW - 42, y + 4, 32, 30);
    [fx addSubview:btnNext];

    // K1..K5 key rows
    self.allKeys = [NSMutableArray array];
    const KeySpec *rows[5] = {kRow1, kRow2, kRow3, kRow4, kRow5};
    const size_t counts[5] = {
        sizeof(kRow1)/sizeof(kRow1[0]), sizeof(kRow2)/sizeof(kRow2[0]),
        sizeof(kRow3)/sizeof(kRow3[0]), sizeof(kRow4)/sizeof(kRow4[0]),
        sizeof(kRow5)/sizeof(kRow5[0]),
    };

    CGFloat rowH = 48.0;
    CGFloat gap = 5.0;
    CGFloat padX = 10.0;
    for (int r = 0; r < 5; ++r) {
        CGFloat ry = panelH - 52.0 - (r + 1) * (rowH + gap) + gap;
        double sumW = 0.0;
        for (size_t i = 0; i < counts[r]; ++i) sumW += rows[r][i].weight;
        CGFloat usableW = panelW - 2 * padX - gap * (CGFloat)(counts[r] - 1);
        CGFloat x = padX;
        for (size_t i = 0; i < counts[r]; ++i) {
            CGFloat kw = usableW * (CGFloat)(rows[r][i].weight / sumW);
            TbGlassKeyButton *btn = [[TbGlassKeyButton alloc] initWithFrame:NSMakeRect(x, ry, kw, rowH)];
            btn.spec = rows[r][i];
            btn.title = [NSString stringWithUTF8String:rows[r][i].label];
            btn.bordered = NO;
            btn.wantsLayer = YES;
            btn.layer.cornerRadius = 9.0;
            btn.layer.backgroundColor = [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
            btn.font = [NSFont systemFontOfSize:14 weight:NSFontWeightMedium];
            btn.contentTintColor = NSColor.labelColor;
            btn.target = self;
            btn.action = @selector(onKeyTap:);
            [fx addSubview:btn];
            [self.allKeys addObject:btn];
            x += kw + gap;
        }
    }
    self.panel = p;
}

- (void)refreshKeyLabels {
    BOOL upper = (self.shiftOn || self.capsOn);
    for (TbGlassKeyButton *b in self.allKeys) {
        const KeySpec s = b.spec;
        if (s.special == 5) {
            b.title = self.cnMode ? @"中" : @"EN";
            b.layer.backgroundColor = self.cnMode
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else if (s.special == 1) {
            b.layer.backgroundColor = self.shiftOn
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else if (s.special == 2) {
            b.layer.backgroundColor = self.ctrlOn
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else if (s.special == 3) {
            b.layer.backgroundColor = self.optOn
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else if (s.special == 4) {
            b.layer.backgroundColor = self.cmdOn
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else if (s.special == 7) {
            b.layer.backgroundColor = self.capsOn
                ? [[NSColor systemBlueColor] colorWithAlphaComponent:0.45].CGColor
                : [[NSColor colorWithWhite:1.0 alpha:0.14] CGColor];
        } else {
            b.title = [NSString stringWithUTF8String:(upper ? s.shiftLabel : s.label)];
        }
    }
}

- (void)refreshCandidates {
    if (!self.cnMode || _preedit.empty()) {
        self.preeditLabel.stringValue = self.cnMode ? @"拼音" : @"EN";
        for (NSButton *b in self.candButtons) b.hidden = YES;
        return;
    }
    _candidates = _pinyin.query(_preedit, 30);
    if (_candPage * 6 >= _candidates.size()) _candPage = 0;
    self.preeditLabel.stringValue = [NSString stringWithUTF8String:_preedit.c_str()];
    for (size_t i = 0; i < 6; ++i) {
        NSButton *b = self.candButtons[i];
        size_t idx = _candPage * 6 + i;
        if (idx < _candidates.size()) {
            b.title = [NSString stringWithFormat:@"%zu.%s", i + 1, _candidates[idx].c_str()];
            b.hidden = NO;
        } else {
            b.hidden = YES;
        }
    }
}

- (void)commitCandidateAt:(size_t)idx {
    if (idx >= _candidates.size()) return;
    std::string chosen = _candidates[idx];
    _pinyin.recordCommit(_preedit, chosen);
    sendUnicodeString([NSString stringWithUTF8String:chosen.c_str()]);
    _preedit.clear();
    _candidates.clear();
    _candPage = 0;
    [self refreshCandidates];
}

- (void)onCandClick:(NSButton *)sender {
    [self commitCandidateAt:_candPage * 6 + (size_t)sender.tag];
}

- (void)onCandPrev:(id)sender {
    (void)sender;
    if (_candPage > 0) {
        --_candPage;
        [self refreshCandidates];
    }
}

- (void)onCandNext:(id)sender {
    (void)sender;
    if ((_candPage + 1) * 6 < _candidates.size()) {
        ++_candPage;
        [self refreshCandidates];
    }
}

- (void)onToggleBackdrop:(id)sender {
    (void)sender;
    self.liteBackdrop = !self.liteBackdrop;
    if (self.fxView) {
        self.fxView.blendingMode = self.liteBackdrop
            ? NSVisualEffectBlendingModeWithinWindow
            : NSVisualEffectBlendingModeBehindWindow;
        self.fxView.layer.backgroundColor = self.liteBackdrop
            ? [[NSColor windowBackgroundColor] colorWithAlphaComponent:0.92].CGColor
            : NULL;
    }
    if (self.glassToggleBtn) {
        self.glassToggleBtn.title = self.liteBackdrop ? @"○" : @"◐";
    }
}

- (void)onKeyTap:(TbGlassKeyButton *)sender {
    const KeySpec s = sender.spec;
    switch (s.special) {
        case 1: self.shiftOn = !self.shiftOn; [self refreshKeyLabels]; return;
        case 2: self.ctrlOn = !self.ctrlOn; [self refreshKeyLabels]; return;
        case 3: self.optOn = !self.optOn; [self refreshKeyLabels]; return;
        case 4: self.cmdOn = !self.cmdOn; [self refreshKeyLabels]; return;
        case 7: self.capsOn = !self.capsOn; [self refreshKeyLabels]; return;
        case 5:
            self.cnMode = !self.cnMode;
            _preedit.clear();
            _candPage = 0;
            [self refreshKeyLabels];
            [self refreshCandidates];
            return;
        case 6:
            [self showPanel:NO];
            return;
        default: break;
    }

    // Active Pinyin composition intercepts a-z, 1-6, Backspace, Space, Enter when no Cmd/Ctrl/Opt held.
    const bool noCmdMods = (!self.ctrlOn && !self.optOn && !self.cmdOn);
    if (self.cnMode && noCmdMods) {
        if (s.special == 8 && !_preedit.empty()) {
            _preedit.pop_back();
            _candPage = 0;
            [self refreshCandidates];
            return;
        }
        if (s.special == 10 && !_preedit.empty()) {
            [self commitCandidateAt:_candPage * 6];
            return;
        }
        if (s.special == 9 && !_preedit.empty()) {
            sendUnicodeString([NSString stringWithUTF8String:_preedit.c_str()]);
            _preedit.clear();
            [self refreshCandidates];
            return;
        }
        if (s.special == 0 && s.label && strlen(s.label) == 1) {
            char ch = s.label[0];
            if (ch >= 'a' && ch <= 'z' && !self.shiftOn && !self.capsOn) {
                if (_preedit.size() < 24) {
                    _preedit.push_back(ch);
                    _candPage = 0;
                    [self refreshCandidates];
                }
                return;
            }
            if (!_preedit.empty() && ch >= '1' && ch <= '6') {
                [self commitCandidateAt:_candPage * 6 + (size_t)(ch - '1')];
                return;
            }
        }
    }

    CGEventFlags flags = 0;
    const bool isLowerAlpha = (s.special == 0 && s.label && strlen(s.label) == 1 && s.label[0] >= 'a' && s.label[0] <= 'z');
    if (self.shiftOn || (self.capsOn && isLowerAlpha)) flags |= kCGEventFlagMaskShift;
    if (self.ctrlOn) flags |= kCGEventFlagMaskControl;
    if (self.optOn) flags |= kCGEventFlagMaskAlternate;
    if (self.cmdOn) flags |= kCGEventFlagMaskCommand;

    sendKeyCode(s.keyCode, flags);

    // Sticky one-shot modifiers release cleanly after emitting the combo.
    if (self.shiftOn || self.ctrlOn || self.optOn || self.cmdOn) {
        self.shiftOn = self.ctrlOn = self.optOn = self.cmdOn = NO;
        [self refreshKeyLabels];
    }
}

- (void)rebuildForScreenIfNeeded {
    NSScreen *scr = [NSScreen mainScreen];
    if (!scr) return;
    CGFloat wantW = MIN(MAX(scr.visibleFrame.size.width - 24.0, 560.0), 880.0);
    if (!self.panel || fabs(wantW - _builtWidth) > 4.0) {
        BOOL wasVis = self.panel.isVisible;
        [self.panel orderOut:nil];
        self.panel = nil;
        [self buildPanel];
        if (wasVis) [self showPanel:YES];
    }
}

- (void)showPanel:(BOOL)show {
    [self rebuildForScreenIfNeeded];
    if (!self.panel) [self buildPanel];
    if (show) {
        NSScreen *scr = [NSScreen mainScreen];
        if (scr) {
            NSRect vf = scr.visibleFrame;
            NSRect f = self.panel.frame;
            f.origin.x = vf.origin.x + (vf.size.width - f.size.width) * 0.5;
            f.origin.y = vf.origin.y + 12.0;
            [self.panel setFrame:f display:YES];
        }
        if (self.fxView) {
            self.fxView.blendingMode = self.liteBackdrop
                ? NSVisualEffectBlendingModeWithinWindow
                : NSVisualEffectBlendingModeBehindWindow;
            self.fxView.state = NSVisualEffectStateActive;
        }
        [self refreshKeyLabels];
        [self refreshCandidates];
        [self.panel orderFrontRegardless];
    } else {
        _preedit.clear();
        if (self.fxView) self.fxView.state = NSVisualEffectStateInactive;
        [self.panel orderOut:nil];
    }
}

static void onHidDeviceAttached(void *refcon, io_iterator_t iter) {
    io_service_t svc = 0;
    while ((svc = IOIteratorNext(iter)) != 0) IOObjectRelease(svc);
    TbLiquidKeyboardApp *app = (__bridge TbLiquidKeyboardApp *)refcon;
    if (app && app.panel.isVisible && hasExternalKeyboardNow()) {
        [app showPanel:NO];
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    [self buildPanel];

    // Live IOKit HID watch: auto-hide virtual keyboard whenever a physical USB/BT keyboard attaches.
    _hidPort = IONotificationPortCreate(kIOMainPortDefault);
    if (_hidPort) {
        IONotificationPortSetDispatchQueue(_hidPort, dispatch_get_main_queue());
        CFMutableDictionaryRef match = IOServiceMatching("IOHIDDevice");
        if (match && IOServiceAddMatchingNotification(_hidPort, kIOFirstMatchNotification, match,
                                                      onHidDeviceAttached, (__bridge void *)self, &_hidIter) == KERN_SUCCESS) {
            io_service_t svc = 0;
            while ((svc = IOIteratorNext(_hidIter)) != 0) IOObjectRelease(svc);
        }
    }

    [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                      object:nil
                                                       queue:[NSOperationQueue mainQueue]
                                                  usingBlock:^(NSNotification *n) {
        (void)n;
        [self rebuildForScreenIfNeeded];
    }];

    int t1 = 0, t2 = 0, t3 = 0;
    notify_register_dispatch(kNotifyToggle.UTF8String, &t1, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        [self showPanel:!self.panel.isVisible];
    });
    notify_register_dispatch(kNotifyShow.UTF8String, &t2, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        if (!hasExternalKeyboardNow()) [self showPanel:YES];
    });
    notify_register_dispatch(kNotifyHide.UTF8String, &t3, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        [self showPanel:NO];
    });
}

@end

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc > 1) {
            if (!strcmp(argv[1], "--toggle")) { notify_post(kNotifyToggle.UTF8String); return 0; }
            if (!strcmp(argv[1], "--show"))   { notify_post(kNotifyShow.UTF8String); return 0; }
            if (!strcmp(argv[1], "--hide"))   { notify_post(kNotifyHide.UTF8String); return 0; }
            if (!strcmp(argv[1], "--probe")) {
                tb321fupinyin::PinyinEngine eng;
                auto v = eng.query("nihao");
                printf("liquidkbd_ready=1 post_event=%d ext_kbd=%d pinyin_sample=%s\n",
                       CGPreflightPostEventAccess() ? 1 : 0,
                       hasExternalKeyboardNow() ? 1 : 0,
                       v.empty() ? "-" : v[0].c_str());
                return 0;
            }
            if (strcmp(argv[1], "--daemon") != 0) {
                fprintf(stderr, "usage: tb321fu-liquidkbd [--daemon|--toggle|--show|--hide|--probe]\n");
                return 2;
            }
        }
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        TbLiquidKeyboardApp *del = [[TbLiquidKeyboardApp alloc] init];
        app.delegate = del;
        [app run];
    }
    return 0;
}
