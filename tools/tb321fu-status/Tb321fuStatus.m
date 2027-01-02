// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tb321fuStatus.app: lightweight native LSUIElement menu bar companion for Lenovo Legion Y700 Gen 3 (TB321FU) macOS 27.3.
// - Live Retina menu bar summary (CPU%, Battery %) with zero-wakeup sleep pause
// - Lazy Control Center-style popover (reads kern.tb321fu.perf ONLY while open):
//     * 4-cluster SM8650P CPU frequencies & TSENS temperatures
//     * Adreno 750v2 GPU clock request & temp, Display resolution/refresh
//     * Battery %, Voltage, Power (W), Temperature (deci-Kelvin -> C), Cycle Count
//     * Quick 4-way screen rotation (0° / 90° / 180° / 270°) via tb321fu-rotated
//     * Quick On-Screen Keyboard toggle via tb321fu-osk
//     * 1-Click Clean Reboot to Android via AppleEvent kAERestart -> loginwindow -> PE_halt_restart
#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#import <mach/mach.h>
#import <sys/mount.h>
#import <sys/sysctl.h>
#import <errno.h>
#import <ifaddrs.h>
#import <net/if.h>
#import <net/if_dl.h>
#import <notify.h>

static bool isChineseLocale(void) {
    NSArray<NSString *> *langs = [NSLocale preferredLanguages];
    return langs.count > 0 && [langs.firstObject hasPrefix:@"zh"];
}

static NSString *L(NSString *en, NSString *zh) {
    return isChineseLocale() ? zh : en;
}

typedef struct {
    double cpuPct;
    double memUsedGiB;
    double memTotalGiB;
    int battPct;
    int battMv;
    int battMa;
    double battWatts;
    double battTempC;
    int battCycles;
    BOOL battCharging;
    BOOL battOnline;
    double netRxKBps;
    double netTxKBps;
    int dispW, dispH, dispHz, dispRot;
    double d0MHz, d1MHz, d2MHz, d3MHz;
    double d0C, d1C, d2C, d3C, gpuC;
    int gpuMHz;
    double diskFreeGiB, diskTotalGiB;
    char buildId[48];
    char metalPlugin[48];
} TbMetrics;

static BOOL readSysctlString(const char *name, char *buf, size_t cap) {
    size_t len = cap - 1;
    if (sysctlbyname(name, buf, &len, NULL, 0) != 0) return NO;
    buf[len < cap ? len : cap - 1] = '\0';
    return YES;
}

static long long cfNumLL(CFDictionaryRef dict, CFStringRef key, long long fallback) {
    if (!dict) return fallback;
    CFTypeRef v = CFDictionaryGetValue(dict, key);
    if (!v) return fallback;
    if (CFGetTypeID(v) == CFNumberGetTypeID()) {
        long long n = fallback;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n)) return n;
    } else if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
        return CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
    }
    return fallback;
}

static void readBattery(TbMetrics *m) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Tb321fuBattery"));
    if (!svc) svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOPMPowerSource"));
    if (!svc) return;
    CFMutableDictionaryRef props = NULL;
    if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) == KERN_SUCCESS && props) {
        m->battPct = (int)cfNumLL(props, CFSTR("CurrentCapacity"), 0);
        m->battMv = (int)cfNumLL(props, CFSTR("Voltage"), 0);
        long long instMa = cfNumLL(props, CFSTR("InstantAmperage"), INT64_MIN);
        if (instMa == INT64_MIN) instMa = cfNumLL(props, CFSTR("Amperage"), 0);
        m->battMa = (int)instMa;
        m->battWatts = ((double)m->battMv * (double)m->battMa) / 1000000.0;
        long long rawT = cfNumLL(props, CFSTR("Temperature"), 0);
        // Tb321fuBattery publishes Temperature in deci-Kelvin on macOS (e.g. 3072 = 34.05 C).
        if (rawT > 2000 && rawT < 4500) {
            m->battTempC = (double)rawT / 10.0 - 273.15;
        } else if (rawT > 0 && rawT < 10000) {
            m->battTempC = (double)rawT / 100.0;
        }
        m->battCycles = (int)cfNumLL(props, CFSTR("CycleCount"), 0);
        m->battCharging = cfNumLL(props, CFSTR("IsCharging"), 0) != 0;
        m->battOnline = cfNumLL(props, CFSTR("ExternalConnected"), 0) != 0;
        CFRelease(props);
    }
    IOObjectRelease(svc);
}

static char *readSysctlStringAlloc(const char *name) {
    for (int attempt = 0; attempt < 2; ++attempt) {
        size_t len = 0;
        if (sysctlbyname(name, NULL, &len, NULL, 0) != 0 || len == 0 || len > (128u << 10)) {
            return NULL;
        }
        size_t cap = len + 4096u;
        if (cap > (192u << 10)) cap = (192u << 10);
        char *buf = (char *)calloc(1, cap + 1);
        if (!buf) return NULL;
        size_t actual = cap;
        if (sysctlbyname(name, buf, &actual, NULL, 0) == 0) {
            if (actual > cap) actual = cap;
            buf[actual] = '\0';
            return buf;
        }
        int err = errno;
        free(buf);
        if (err != ENOMEM) return NULL;
    }
    return NULL;
}

static void readPerfDetail(TbMetrics *m) {
    char *buf = readSysctlStringAlloc("kern.tb321fu.perf");
    if (buf) {
        const char *p = NULL;
        if ((p = strstr(buf, "d0(cpus=")) && (p = strstr(p, "state="))) m->d0MHz = strtod(p + 6, NULL);
        if ((p = strstr(buf, "d1(cpus=")) && (p = strstr(p, "state="))) m->d1MHz = strtod(p + 6, NULL);
        if ((p = strstr(buf, "d2(cpus=")) && (p = strstr(p, "state="))) m->d2MHz = strtod(p + 6, NULL);
        if ((p = strstr(buf, "d3(cpus=")) && (p = strstr(p, "state="))) m->d3MHz = strtod(p + 6, NULL);
        if ((p = strstr(buf, "TB321FU thermal:"))) {
            const char *q;
            if ((q = strstr(p, "d0="))) m->d0C = strtod(q + 3, NULL);
            if ((q = strstr(p, "d1="))) m->d1C = strtod(q + 3, NULL);
            if ((q = strstr(p, "d2="))) m->d2C = strtod(q + 3, NULL);
            if ((q = strstr(p, "d3="))) m->d3C = strtod(q + 3, NULL);
            if ((q = strstr(p, "gpu="))) m->gpuC = strtod(q + 4, NULL);
        }
        if ((p = strstr(buf, "TB321FU gpu-dcvs:"))) {
            const char *lp = strchr(p, '(');
            if (lp) m->gpuMHz = (int)strtol(lp + 1, NULL, 10);
        }
        free(buf);
    }
    if (!readSysctlString("kern.tb321fu.build_id", m->buildId, sizeof(m->buildId))) {
        strlcpy(m->buildId, "unknown", sizeof(m->buildId));
    }
    strlcpy(m->metalPlugin, "Metal", sizeof(m->metalPlugin));
    io_service_t gpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    if (gpu) {
        CFTypeRef prop = IORegistryEntryCreateCFProperty(gpu, CFSTR("MetalPluginName"), kCFAllocatorDefault, 0);
        if (prop && CFGetTypeID(prop) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)prop, m->metalPlugin, sizeof(m->metalPlugin), kCFStringEncodingUTF8);
        }
        if (prop) CFRelease(prop);
        IOObjectRelease(gpu);
    }
}

static NSString *gpuDisplayLabel(const TbMetrics *m) {
    NSString *gpuRequest = m->gpuMHz > 0 ? [NSString stringWithFormat:@"%dMHz", m->gpuMHz] : @"—";
    return [NSString stringWithFormat:@"Adreno 750 %@ %@ %.1f°C · %dx%d@%dHz",
            L(@"req", @"请求"), gpuRequest, m->gpuC, m->dispW, m->dispH, m->dispHz];
}

static void readDisplayAndDisk(TbMetrics *m) {
    CGDirectDisplayID d = CGMainDisplayID();
    if (d) {
        m->dispW = (int)CGDisplayPixelsWide(d);
        m->dispH = (int)CGDisplayPixelsHigh(d);
        m->dispRot = ((int)(CGDisplayRotation(d) + 0.5) % 360 + 360) % 360;
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(d);
        if (mode) {
            m->dispHz = (int)(CGDisplayModeGetRefreshRate(mode) + 0.5);
            CGDisplayModeRelease(mode);
        }
        if (m->dispHz <= 0) m->dispHz = 120;
    }
    struct statfs sf;
    if (statfs("/System/Volumes/Data", &sf) == 0 || statfs("/", &sf) == 0) {
        m->diskTotalGiB = ((double)sf.f_blocks * (double)sf.f_bsize) / (1024.0 * 1024.0 * 1024.0);
        m->diskFreeGiB = ((double)sf.f_bavail * (double)sf.f_bsize) / (1024.0 * 1024.0 * 1024.0);
    }
}

static void runHelperWithResultAsync(NSString *path, NSArray<NSString *> *args,
                                     void (^done)(int rc, NSString *stdoutText, NSString *stderrText)) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSTask *task = [[NSTask alloc] init];
        task.executableURL = [NSURL fileURLWithPath:path];
        task.arguments = args;
        NSPipe *outPipe = [NSPipe pipe];
        NSPipe *errPipe = [NSPipe pipe];
        task.standardOutput = outPipe;
        task.standardError = errPipe;
        NSError *err = nil;
        int rc = -1;
        NSString *outStr = @"";
        NSString *errStr = @"";
        if ([task launchAndReturnError:&err]) {
            NSData *od = [[outPipe fileHandleForReading] readDataToEndOfFile];
            NSData *ed = [[errPipe fileHandleForReading] readDataToEndOfFile];
            [task waitUntilExit];
            rc = task.terminationStatus;
            outStr = [[NSString alloc] initWithData:(od ?: [NSData data]) encoding:NSUTF8StringEncoding] ?: @"";
            errStr = [[NSString alloc] initWithData:(ed ?: [NSData data]) encoding:NSUTF8StringEncoding] ?: @"";
        } else {
            errStr = err.localizedDescription ?: @"launch failed";
        }
        if (done) {
            dispatch_async(dispatch_get_main_queue(), ^{
                done(rc, outStr, errStr);
            });
        }
    });
}

static void runHelperAsync(NSString *path, NSArray<NSString *> *args, dispatch_block_t done) {
    runHelperWithResultAsync(path, args, ^(int rc, NSString *outStr, NSString *errStr) {
        (void)rc; (void)outStr; (void)errStr;
        if (done) done();
    });
}

static OSStatus requestCleanRestartToAndroid(void) {
    const ProcessSerialNumber psn = {0, kSystemProcess};
    AEAddressDesc target = {typeNull, NULL};
    OSStatus err = AECreateDesc(typeProcessSerialNumber, &psn, sizeof(psn), &target);
    if (err != noErr) return err;

    AppleEvent event = {typeNull, NULL};
    err = AECreateAppleEvent(kCoreEventClass, kAERestart, &target, kAutoGenerateReturnID, kAnyTransactionID, &event);
    AEDisposeDesc(&target);
    if (err != noErr) return err;

    AppleEvent reply = {typeNull, NULL};
    err = AESendMessage(&event, &reply, kAENoReply, kAEDefaultTimeout);
    AEDisposeDesc(&event);
    if (reply.descriptorType != typeNull) AEDisposeDesc(&reply);
    return err;
}

@interface TbStatusDelegate : NSObject <NSApplicationDelegate, NSPopoverDelegate>
@property (strong) NSStatusItem *statusItem;
@property (strong) NSPopover *popover;
@property (strong) NSTimer *timer;
@property (assign) BOOL paused;
@property (assign) BOOL popoverOpen;
@property (assign) uint64_t prevUser, prevSys, prevIdle, prevNice;
@property (assign) uint64_t prevRx, prevTx;
@property (assign) double prevNetTime;

@property (strong) NSTextField *lblTitle;
@property (strong) NSTextField *lblCpu;
@property (strong) NSTextField *lblClusters;
@property (strong) NSTextField *lblGpuDisp;
@property (strong) NSTextField *lblMemDisk;
@property (strong) NSTextField *lblBatt;
@property (strong) NSTextField *lblNet;
@property (strong) NSTextField *lblBuild;
@property (strong) NSSegmentedControl *segRotate;
@property (strong) NSSegmentedControl *segTouchMode;
@property (strong) NSButton *btnGameMode;
@property (strong) NSButton *btnChargeLimit;
@property (strong) NSButton *btnNightShift;
@end

@implementation TbStatusDelegate

- (NSTextField *)makeLabel:(NSFont *)font color:(NSColor *)color {
    NSTextField *tf = [NSTextField labelWithString:@""];
    tf.font = font;
    tf.textColor = color;
    tf.lineBreakMode = NSLineBreakByTruncatingTail;
    tf.maximumNumberOfLines = 2;
    return tf;
}

- (void)buildPopover {
    NSViewController *vc = [[NSViewController alloc] init];
    NSView *root = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 340, 504)];
    vc.view = root;

    NSStackView *stack = [[NSStackView alloc] initWithFrame:NSInsetRect(root.bounds, 14, 12)];
    stack.orientation = NSUserInterfaceLayoutOrientationVertical;
    stack.alignment = NSLayoutAttributeLeading;
    stack.spacing = 8;
    stack.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [root addSubview:stack];

    NSFont *titleFont = [NSFont systemFontOfSize:13 weight:NSFontWeightSemibold];
    NSFont *monoFont = [NSFont monospacedSystemFontOfSize:11.5 weight:NSFontWeightRegular];
    NSFont *secFont = [NSFont systemFontOfSize:11 weight:NSFontWeightMedium];

    self.lblTitle = [self makeLabel:titleFont color:NSColor.labelColor];
    self.lblTitle.stringValue = L(@"Legion Y700 Gen 3 · macOS 27.3", @"拯救者 Y700 三代 · macOS 27.3");
    [stack addArrangedSubview:self.lblTitle];

    self.lblCpu = [self makeLabel:monoFont color:NSColor.labelColor];
    self.lblClusters = [self makeLabel:monoFont color:NSColor.secondaryLabelColor];
    self.lblGpuDisp = [self makeLabel:[NSFont monospacedDigitSystemFontOfSize:11 weight:NSFontWeightRegular]
                                 color:NSColor.labelColor];
    self.lblMemDisk = [self makeLabel:monoFont color:NSColor.labelColor];
    self.lblBatt = [self makeLabel:monoFont color:NSColor.labelColor];
    self.lblNet = [self makeLabel:monoFont color:NSColor.secondaryLabelColor];
    self.lblBuild = [self makeLabel:monoFont color:NSColor.tertiaryLabelColor];

    for (NSTextField *f in @[self.lblCpu, self.lblClusters, self.lblGpuDisp, self.lblMemDisk, self.lblBatt, self.lblNet, self.lblBuild]) {
        [stack addArrangedSubview:f];
    }

    NSBox *sep1 = [[NSBox alloc] initWithFrame:NSMakeRect(0, 0, 296, 1)];
    sep1.boxType = NSBoxSeparator;
    [stack addArrangedSubview:sep1];

    NSTextField *rotLbl = [self makeLabel:secFont color:NSColor.secondaryLabelColor];
    rotLbl.stringValue = L(@"Screen Orientation", @"屏幕方向（4 向原生旋转）");
    [stack addArrangedSubview:rotLbl];

    self.segRotate = [NSSegmentedControl segmentedControlWithLabels:@[@"0°", @"90°", @"180°", @"270°"]
                                                       trackingMode:NSSegmentSwitchTrackingSelectOne
                                                             target:self
                                                             action:@selector(onRotateChanged:)];
    [stack addArrangedSubview:self.segRotate];

    NSTextField *tmLbl = [self makeLabel:secFont color:NSColor.secondaryLabelColor];
    tmLbl.stringValue = L(@"Touch Input Mode (4-Finger Tap)", @"触控模式（4指轻点快捷切换）");
    [stack addArrangedSubview:tmLbl];

    self.segTouchMode = [NSSegmentedControl segmentedControlWithLabels:@[L(@"Direct Touch", @"直接触控"), L(@"Trackpad", @"触控板")]
                                                          trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                target:self
                                                                action:@selector(onTouchModeChanged:)];
    [stack addArrangedSubview:self.segTouchMode];

    NSStackView *row = [[NSStackView alloc] init];
    row.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    row.spacing = 8;

    NSButton *btnOsk = [NSButton buttonWithTitle:L(@"Liquid Keyboard", @"毛玻璃键盘")
                                          target:self
                                          action:@selector(onToggleOsk:)];
    btnOsk.bezelStyle = NSBezelStyleRounded;
    [row addArrangedSubview:btnOsk];

    self.btnGameMode = [NSButton buttonWithTitle:L(@"Game Mode", @"游戏模式")
                                          target:self
                                          action:@selector(onToggleGameMode:)];
    self.btnGameMode.bezelStyle = NSBezelStyleRounded;
    [row addArrangedSubview:self.btnGameMode];
    [stack addArrangedSubview:row];

    NSStackView *row2 = [[NSStackView alloc] init];
    row2.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    row2.spacing = 8;

    self.btnChargeLimit = [NSButton buttonWithTitle:L(@"80% Cap: OFF", @"80%充电: 关")
                                             target:self
                                             action:@selector(onToggleChargeLimit:)];
    self.btnChargeLimit.bezelStyle = NSBezelStyleRounded;
    [row2 addArrangedSubview:self.btnChargeLimit];

    NSButton *btnDiag = [NSButton buttonWithTitle:L(@"Export Diagnostics", @"导出脱敏诊断")
                                           target:self
                                           action:@selector(onExportDiag:)];
    btnDiag.bezelStyle = NSBezelStyleRounded;
    [row2 addArrangedSubview:btnDiag];
    [stack addArrangedSubview:row2];

    NSStackView *row3 = [[NSStackView alloc] init];
    row3.orientation = NSUserInterfaceLayoutOrientationHorizontal;
    row3.spacing = 8;

    self.btnNightShift = [NSButton buttonWithTitle:L(@"Night Shift: OFF", @"硬件护眼: 关")
                                            target:self
                                            action:@selector(onToggleNightShift:)];
    self.btnNightShift.bezelStyle = NSBezelStyleRounded;
    [row3 addArrangedSubview:self.btnNightShift];

    NSButton *btnAndroid = [NSButton buttonWithTitle:L(@"Reboot to Android", @"重启回 Android")
                                              target:self
                                              action:@selector(onRebootAndroid:)];
    btnAndroid.bezelStyle = NSBezelStyleRounded;
    [row3 addArrangedSubview:btnAndroid];
    [stack addArrangedSubview:row3];

    self.popover = [[NSPopover alloc] init];
    self.popover.behavior = NSPopoverBehaviorTransient;
    self.popover.contentViewController = vc;
    self.popover.delegate = self;
}

- (void)sampleCpuAndMem:(TbMetrics *)m {
    host_cpu_load_info_data_t cpu;
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&cpu, &count) == KERN_SUCCESS) {
        uint64_t u = cpu.cpu_ticks[CPU_STATE_USER], s = cpu.cpu_ticks[CPU_STATE_SYSTEM];
        uint64_t i = cpu.cpu_ticks[CPU_STATE_IDLE], n = cpu.cpu_ticks[CPU_STATE_NICE];
        uint64_t du = u - self.prevUser, ds = s - self.prevSys, di = i - self.prevIdle, dn = n - self.prevNice;
        uint64_t tot = du + ds + di + dn;
        if (tot > 0 && self.prevIdle > 0) m->cpuPct = 100.0 * (double)(du + ds + dn) / (double)tot;
        self.prevUser = u; self.prevSys = s; self.prevIdle = i; self.prevNice = n;
    }

    // Only the popover displays RAM usage. Keep the CPU baseline current above.
    if (!self.popoverOpen) return;

    uint64_t memTotal = 0;
    size_t sz = sizeof(memTotal);
    sysctlbyname("hw.memsize", &memTotal, &sz, NULL, 0);
    m->memTotalGiB = (double)memTotal / (1024.0 * 1024.0 * 1024.0);

    vm_statistics64_data_t vm;
    mach_msg_type_number_t vmCount = HOST_VM_INFO64_COUNT;
    vm_size_t pageSize = 4096;
    host_page_size(mach_host_self(), &pageSize);
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm, &vmCount) == KERN_SUCCESS) {
        uint64_t usedPages = vm.active_count + vm.wire_count + vm.compressor_page_count;
        m->memUsedGiB = ((double)usedPages * (double)pageSize) / (1024.0 * 1024.0 * 1024.0);
    }

}

- (void)sampleNet:(TbMetrics *)m {
    struct ifaddrs *ifa = NULL;
    if (getifaddrs(&ifa) == 0) {
        uint64_t rx = 0, tx = 0;
        for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
            if (!p->ifa_name || strcmp(p->ifa_name, "en0") != 0) continue;
            if (p->ifa_addr && p->ifa_addr->sa_family == AF_LINK && p->ifa_data) {
                const struct if_data *d = (const struct if_data *)p->ifa_data;
                rx = d->ifi_ibytes;
                tx = d->ifi_obytes;
                break;
            }
        }
        freeifaddrs(ifa);
        double now = CACurrentMediaTime();
        if (self.prevNetTime > 0 && now > self.prevNetTime && rx >= self.prevRx && tx >= self.prevTx) {
            double dt = now - self.prevNetTime;
            m->netRxKBps = (double)(rx - self.prevRx) / (1024.0 * dt);
            m->netTxKBps = (double)(tx - self.prevTx) / (1024.0 * dt);
        }
        self.prevRx = rx; self.prevTx = tx; self.prevNetTime = now;
    }
}

- (void)refreshUI {
    if (self.paused) return;
    TbMetrics m = {};
    [self sampleCpuAndMem:&m];
    readBattery(&m);

    NSString *title = [NSString stringWithFormat:@"Y700 %.0f%% · %d%%", m.cpuPct, m.battPct];
    if (![title isEqualToString:self.statusItem.button.title]) {
        self.statusItem.button.title = title;
    }

    if (!self.popoverOpen) return;

    [self sampleNet:&m];
    readPerfDetail(&m);
    readDisplayAndDisk(&m);

    self.lblCpu.stringValue = [NSString stringWithFormat:@"CPU %.1f%%  (X4 %.0fMHz %.1f°C)",
                               m.cpuPct, m.d2MHz, m.d2C];
    self.lblClusters.stringValue = [NSString stringWithFormat:@"A720H %.0fM(%.0f°C) · A720L %.0fM · A520 %.0fM",
                                    m.d3MHz, m.d3C, m.d1MHz, m.d0MHz];
    self.lblGpuDisp.stringValue = gpuDisplayLabel(&m);
    self.lblMemDisk.stringValue = [NSString stringWithFormat:@"RAM %.1f/%.1fG · Data %.1f/%.1fG free",
                                   m.memUsedGiB, m.memTotalGiB, m.diskFreeGiB, m.diskTotalGiB];
    self.lblBatt.stringValue = [NSString stringWithFormat:@"%@ %d%% · %.2fV · %+.1fW · %.1f°C (%d cyc)",
                                m.battCharging ? @"CHG" : (m.battOnline ? @"AC" : @"BAT"),
                                m.battPct, m.battMv / 1000.0, m.battWatts, m.battTempC, m.battCycles];
    self.lblNet.stringValue = [NSString stringWithFormat:@"Wi-Fi en0 ↓%.1f KB/s  ↑%.1f KB/s",
                               m.netRxKBps, m.netTxKBps];
    self.lblBuild.stringValue = [NSString stringWithFormat:@"Metal %s · build %s",
                                 m.metalPlugin, m.buildId];

    NSInteger idx = (m.dispRot == 90) ? 1 : (m.dispRot == 180) ? 2 : (m.dispRot == 270) ? 3 : 0;
    self.segRotate.selectedSegment = idx;

    int tmode = 0;
    size_t tsz = sizeof(tmode);
    if (sysctlbyname("kern.tb321fu.touch_mode", &tmode, &tsz, NULL, 0) == 0) {
        self.segTouchMode.selectedSegment = tmode ? 1 : 0;
    }
    NSString *gmPath = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/org.tb321fu.gamemode.state"];
    NSString *gmState = [NSString stringWithContentsOfFile:gmPath encoding:NSUTF8StringEncoding error:nil];
    BOOL gmOn = (gmState && [gmState containsString:@"active=1"]);
    self.btnGameMode.title = gmOn ? L(@"Game Mode: ON", @"游戏模式: 开") : L(@"Game Mode: OFF", @"游戏模式: 关");

    int chgCap = 0;
    size_t csz = sizeof(chgCap);
    if (sysctlbyname("kern.tb321fu.charge_limit", &chgCap, &csz, NULL, 0) == 0) {
        self.btnChargeLimit.title = (chgCap >= 55 && chgCap < 100)
            ? [NSString stringWithFormat:L(@"%d%% Cap: ON", @"%d%%充电: 开"), chgCap]
            : L(@"80% Cap: OFF", @"80%充电: 关");
    }

    int nsWarmth = 0;
    size_t nsz = sizeof(nsWarmth);
    if (sysctlbyname("kern.tb321fu.nightshift", &nsWarmth, &nsz, NULL, 0) == 0) {
        self.btnNightShift.title = (nsWarmth > 0)
            ? [NSString stringWithFormat:L(@"Night Shift: %d%%", @"硬件护眼: %d%%"), nsWarmth]
            : L(@"Night Shift: OFF", @"硬件护眼: 关");
    }
}

- (void)onStatusClick:(id)sender {
    (void)sender;
    if (self.popover.isShown) {
        [self.popover performClose:nil];
    } else {
        self.popoverOpen = YES;
        [self refreshUI];
        [self.popover showRelativeToRect:self.statusItem.button.bounds
                                  ofView:self.statusItem.button
                           preferredEdge:NSRectEdgeMinY];
        [NSApp activateIgnoringOtherApps:YES];
    }
}

- (void)popoverDidClose:(NSNotification *)note {
    (void)note;
    self.popoverOpen = NO;
}

- (void)onRotateChanged:(NSSegmentedControl *)seg {
    static const int kDeg[4] = {0, 90, 180, 270};
    NSInteger i = seg.selectedSegment;
    if (i < 0 || i > 3) return;
    // Close popover, disable rotate control, and pause 2s CoreGraphics display polling
    // before triggering SkyLight display reconfiguration (prevents popover/CG race freeze).
    [self.popover performClose:nil];
    self.segRotate.enabled = NO;
    [self setPausedState:YES];
    NSString *degStr = [NSString stringWithFormat:@"%d", kDeg[i]];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(180 * NSEC_PER_MSEC)),
                   dispatch_get_main_queue(), ^{
        runHelperAsync(@"/private/var/ngpu/bin/tb321fu-rotated", @[@"--set", degStr], ^{
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1200 * NSEC_PER_MSEC)),
                           dispatch_get_main_queue(), ^{
                self.segRotate.enabled = YES;
                [self setPausedState:NO];
            });
        });
    });
}

- (void)onTouchModeChanged:(NSSegmentedControl *)seg {
    NSString *mode = (seg.selectedSegment == 1) ? @"trackpad" : @"direct";
    runHelperAsync(@"/private/var/ngpu/bin/tb321fu-touch-control", @[@"--mode", mode], nil);
}

- (void)onToggleOsk:(id)sender {
    (void)sender;
    notify_post("org.tb321fu.liquidkbd.toggle");
}

- (void)onToggleGameMode:(id)sender {
    (void)sender;
    notify_post("org.tb321fu.gamemode.toggle");
}

- (void)onToggleChargeLimit:(id)sender {
    (void)sender;
    int cur = 0;
    size_t sz = sizeof(cur);
    (void)sysctlbyname("kern.tb321fu.charge_limit", &cur, &sz, NULL, 0);
    int next = (cur >= 55 && cur < 100) ? 0 : 80;
    (void)sysctlbyname("kern.tb321fu.charge_limit", NULL, NULL, &next, sizeof(next));
    [self refreshUI];
}

- (void)onToggleNightShift:(id)sender {
    (void)sender;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int cur = 0;
        size_t sz = sizeof(cur);
        if (sysctlbyname("kern.tb321fu.nightshift", &cur, &sz, NULL, 0) != 0) return;
        int next = (cur > 0) ? 0 : 55;
        (void)sysctlbyname("kern.tb321fu.nightshift", NULL, NULL, &next, sizeof(next));
        dispatch_async(dispatch_get_main_queue(), ^{
            [self refreshUI];
        });
    });
}

- (void)onExportDiag:(id)sender {
    (void)sender;
    [self.popover performClose:nil];
    runHelperWithResultAsync(@"/private/var/ngpu/bin/tb321fu-collect-diag", @[], ^(int rc, NSString *outStr, NSString *errStr) {
        NSAlert *alert = [[NSAlert alloc] init];
        NSString *trimmedOut = [outStr stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        if (rc == 0 && trimmedOut.length > 0) {
            alert.messageText = L(@"Redacted Diagnostics Exported", @"脱敏诊断包已导出");
            alert.informativeText = [NSString stringWithFormat:
                L(@"Saved to %@ with serial/MAC/SSID/IPs redacted (UUIDs pseudonymized).",
                  @"已保存至 %@（序列号/MAC/SSID/IP 已自动脱敏，UUID 保持可关联映射）。"),
                trimmedOut];
        } else {
            alert.alertStyle = NSAlertStyleWarning;
            alert.messageText = L(@"Diagnostics Export Failed", @"脱敏诊断包导出失败");
            NSString *detail = [errStr stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
            alert.informativeText = [NSString stringWithFormat:
                L(@"tb321fu-collect-diag exited with status %d: %@",
                  @"tb321fu-collect-diag 退出码 %d：%@"),
                rc, detail.length ? detail : @"unknown error"];
        }
        [alert addButtonWithTitle:L(@"OK", @"好的")];
        [NSApp activateIgnoringOtherApps:YES];
        [alert runModal];
    });
}

- (void)onRebootAndroid:(id)sender {
    (void)sender;
    [self.popover performClose:nil];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = L(@"Reboot to Android?", @"重启并切换回 Android？");
    alert.informativeText = L(@"macOS will cleanly close apps, sync disk, and reboot into stock Android.",
                              @"macOS 会安全关闭应用、同步磁盘数据，然后重启回到原生 Android。");
    [alert addButtonWithTitle:L(@"Reboot to Android", @"重启回 Android")];
    [alert addButtonWithTitle:L(@"Cancel", @"取消")];
    [NSApp activateIgnoringOtherApps:YES];
    if ([alert runModal] == NSAlertFirstButtonReturn) {
        (void)requestCleanRestartToAndroid();
    }
}

- (void)setPausedState:(BOOL)pause {
    self.paused = pause;
    if (pause) {
        [self.timer invalidate];
        self.timer = nil;
    } else if (!self.timer) {
        self.timer = [NSTimer scheduledTimerWithTimeInterval:2.0
                                                      target:self
                                                    selector:@selector(refreshUI)
                                                    userInfo:nil
                                                     repeats:YES];
        self.timer.tolerance = 0.5;
        [self refreshUI];
    }
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    [self buildPopover];
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    self.statusItem.button.font = [NSFont monospacedDigitSystemFontOfSize:12 weight:NSFontWeightMedium];
    self.statusItem.button.title = @"Y700";
    self.statusItem.button.target = self;
    self.statusItem.button.action = @selector(onStatusClick:);

    NSNotificationCenter *wc = [[NSWorkspace sharedWorkspace] notificationCenter];
    NSOperationQueue *mq = [NSOperationQueue mainQueue];
    [wc addObserverForName:NSWorkspaceScreensDidSleepNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setPausedState:YES];
    }];
    [wc addObserverForName:NSWorkspaceWillSleepNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setPausedState:YES];
    }];
    [wc addObserverForName:NSWorkspaceSessionDidResignActiveNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setPausedState:YES];
    }];
    [wc addObserverForName:NSWorkspaceScreensDidWakeNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setPausedState:NO];
    }];
    [wc addObserverForName:NSWorkspaceDidWakeNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setPausedState:NO];
    }];
    [wc addObserverForName:NSWorkspaceSessionDidBecomeActiveNotification object:nil queue:mq usingBlock:^(NSNotification *n) {
        (void)n; [self setPausedState:NO];
    }];

    [self setPausedState:NO];
}

@end

int main(int argc, const char **argv) {
    (void)argc; (void)argv;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        TbStatusDelegate *delegate = [[TbStatusDelegate alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
