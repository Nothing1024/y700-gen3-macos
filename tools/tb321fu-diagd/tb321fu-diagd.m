// SPDX-License-Identifier: MIT
// TB321FU Zero-Reboot Live Telemetry, Control & Subsystem Test Daemon for macOS 27.3 (arm64e).
//
// Listens on dual-stack [::]:17321 over USB CDC-NCM (AppleUSBNCMData / 192.168.73.2 / fe80::) and Wi-Fi (en0),
// writes periodic crash-safe telemetry snapshots to /Users/Shared/tb321fu-diag/latest.json, and provides
// built-in native Metal, VideoToolbox, CoreAudio, IOKit, Display, Power, and shell execution endpoints.

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <CoreGraphics/CoreGraphics.h>
#import <VideoToolbox/VideoToolbox.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreAudio/CoreAudio.h>
#import <AudioToolbox/AudioToolbox.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/ps/IOPowerSources.h>
#import <IOKit/ps/IOPSKeys.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <net/if.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>
#include "../tb321fu-bootguard/bootguard_health.h"

extern char **environ;

#define DIAG_PORT 17321
#define DIAG_DIR  "/Users/Shared/tb321fu-diag"
#define DIAG_TOKEN_NGPU "/private/var/ngpu/etc/tb321fu-diagd.token"
#define DIAG_TOKEN_DB   "/private/var/db/tb321fu-diagd.token"

static uint64_t gStartTicks = 0;
static char gAuthToken[128] = {0};

static double
ticks_to_ms(uint64_t ticks)
{
	static mach_timebase_info_data_t tb = {0, 0};
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return (double)ticks * (double)tb.numer / (double)tb.denom / 1e6;
}

static NSString *
sysctl_str(const char *name)
{
	char buf[8192];
	size_t len = sizeof(buf) - 1;
	if (sysctlbyname(name, buf, &len, NULL, 0) != 0) {
		return @"";
	}
	buf[len] = '\0';
	return [NSString stringWithUTF8String:buf] ?: @"";
}

static int64_t
sysctl_i64(const char *name)
{
	int64_t val = 0;
	size_t len = sizeof(val);
	if (sysctlbyname(name, &val, &len, NULL, 0) == 0) {
		if (len == 4) {
			int32_t v32 = 0;
			memcpy(&v32, &val, 4);
			return v32;
		}
		return val;
	}
	return -1;
}

static NSDictionary *
run_command_sync(NSString *cmd, int uid, double timeoutSec)
{
	uint64_t t0 = mach_absolute_time();
	NSPipe *outPipe = [NSPipe pipe];
	NSPipe *errPipe = [NSPipe pipe];
	NSTask *task = [[NSTask alloc] init];
	if (uid > 0) {
		task.launchPath = @"/bin/launchctl";
		task.arguments = @[
			@"asuser", [NSString stringWithFormat:@"%d", uid],
			@"/usr/bin/su", @"-m", @"unixnu", @"-c", cmd
		];
	} else {
		task.launchPath = @"/bin/sh";
		task.arguments = @[@"-c", cmd];
	}
	task.standardOutput = outPipe;
	task.standardError = errPipe;

	NSError *launchErr = nil;
	if (![task launchAndReturnError:&launchErr]) {
		return @{
			@"rc": @(-1),
			@"stdout": @"",
			@"stderr": launchErr.localizedDescription ?: @"launch failed",
			@"elapsed_ms": @(ticks_to_ms(mach_absolute_time() - t0)),
		};
	}

	__block NSData *outData = nil;
	__block NSData *errData = nil;
	dispatch_group_t grp = dispatch_group_create();
	dispatch_group_async(grp, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		outData = [[outPipe fileHandleForReading] readDataToEndOfFile];
	});
	dispatch_group_async(grp, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
		errData = [[errPipe fileHandleForReading] readDataToEndOfFile];
	});

	double waited = 0.0;
	BOOL timedOut = NO;
	while (task.isRunning && waited < timeoutSec) {
		usleep(20000);
		waited += 0.02;
	}
	if (task.isRunning) {
		timedOut = YES;
		kill(task.processIdentifier, SIGKILL);
	}
	[task waitUntilExit];
	dispatch_group_wait(grp, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));

	NSString *outStr = [[NSString alloc] initWithData:(outData ?: [NSData data]) encoding:NSUTF8StringEncoding];
	if (!outStr) {
		outStr = [[NSString alloc] initWithData:(outData ?: [NSData data]) encoding:NSISOLatin1StringEncoding] ?: @"";
	}
	NSString *errStr = [[NSString alloc] initWithData:(errData ?: [NSData data]) encoding:NSUTF8StringEncoding];
	if (!errStr) {
		errStr = [[NSString alloc] initWithData:(errData ?: [NSData data]) encoding:NSISOLatin1StringEncoding] ?: @"";
	}
	return @{
		@"rc": @(timedOut ? -9 : task.terminationStatus),
		@"timed_out": @(timedOut),
		@"stdout": outStr,
		@"stderr": errStr,
		@"elapsed_ms": @(ticks_to_ms(mach_absolute_time() - t0)),
	};
}

static NSArray *
collect_net_interfaces(void)
{
	NSMutableArray *arr = [NSMutableArray array];
	struct ifaddrs *ifap = NULL;
	if (getifaddrs(&ifap) != 0) {
		return arr;
	}
	for (struct ifaddrs *ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
		if (!ifa->ifa_name || !ifa->ifa_addr) {
			continue;
		}
		int fam = ifa->ifa_addr->sa_family;
		char host[INET6_ADDRSTRLEN] = {0};
		if (fam == AF_INET) {
			struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
			inet_ntop(AF_INET, &sin->sin_addr, host, sizeof(host));
		} else if (fam == AF_INET6) {
			struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)ifa->ifa_addr;
			inet_ntop(AF_INET6, &sin6->sin6_addr, host, sizeof(host));
		} else {
			continue;
		}
		[arr addObject:@{
			@"name": [NSString stringWithUTF8String:ifa->ifa_name] ?: @"",
			@"family": fam == AF_INET ? @"inet" : @"inet6",
			@"addr": [NSString stringWithUTF8String:host] ?: @"",
			@"up": @((ifa->ifa_flags & IFF_UP) != 0),
			@"running": @((ifa->ifa_flags & IFF_RUNNING) != 0),
		}];
	}
	freeifaddrs(ifap);
	return arr;
}

static BOOL
ioreg_class_present(const char *clsName, NSMutableDictionary *propsOut)
{
	io_iterator_t iter = IO_OBJECT_NULL;
	kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(clsName), &iter);
	if (kr != KERN_SUCCESS || iter == IO_OBJECT_NULL) {
		return NO;
	}
	io_service_t svc = IOIteratorNext(iter);
	BOOL found = (svc != IO_OBJECT_NULL);
	if (found && propsOut) {
		CFMutableDictionaryRef dict = NULL;
		if (IORegistryEntryCreateCFProperties(svc, &dict, kCFAllocatorDefault, kNilOptions) == KERN_SUCCESS && dict) {
			NSDictionary *ns = (__bridge_transfer NSDictionary *)dict;
			for (NSString *k in @[@"IOModel", @"MetalPluginName", @"MetalPluginClassName", @"IOClass",
			                      @"CurrentCapacity", @"MaxCapacity", @"ExternalConnected", @"IsCharging",
			                      @"Temperature", @"Voltage", @"CycleCount", @"Product", @"DeviceUsagePairs"]) {
				if (ns[k] && ([ns[k] isKindOfClass:[NSString class]] || [ns[k] isKindOfClass:[NSNumber class]])) {
					propsOut[k] = ns[k];
				}
			}
		}
	}
	if (svc != IO_OBJECT_NULL) {
		IOObjectRelease(svc);
	}
	IOObjectRelease(iter);
	return found;
}

static NSDictionary *
collect_audio_devices(void)
{
	AudioObjectPropertyAddress addr = {
		kAudioHardwarePropertyDevices,
		kAudioObjectPropertyScopeGlobal,
		kAudioObjectPropertyElementMain
	};
	UInt32 dataSize = 0;
	if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &dataSize) != noErr || dataSize == 0) {
		return @{@"count": @0, @"devices": @[]};
	}
	UInt32 count = dataSize / sizeof(AudioDeviceID);
	AudioDeviceID *ids = (AudioDeviceID *)calloc(count, sizeof(AudioDeviceID));
	if (!ids) {
		return @{@"count": @0, @"devices": @[]};
	}
	NSMutableArray *list = [NSMutableArray array];
	if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &dataSize, ids) == noErr) {
		for (UInt32 i = 0; i < count; i++) {
			CFStringRef cfName = NULL;
			UInt32 sz = sizeof(cfName);
			AudioObjectPropertyAddress naddr = {
				kAudioObjectPropertyName,
				kAudioObjectPropertyScopeGlobal,
				kAudioObjectPropertyElementMain
			};
			NSString *name = @"?";
			if (AudioObjectGetPropertyData(ids[i], &naddr, 0, NULL, &sz, &cfName) == noErr && cfName) {
				name = (__bridge_transfer NSString *)cfName;
			}
			Float64 rate = 0;
			sz = sizeof(rate);
			AudioObjectPropertyAddress raddr = {
				kAudioDevicePropertyNominalSampleRate,
				kAudioObjectPropertyScopeGlobal,
				kAudioObjectPropertyElementMain
			};
			AudioObjectGetPropertyData(ids[i], &raddr, 0, NULL, &sz, &rate);
			[list addObject:@{@"id": @(ids[i]), @"name": name, @"sample_rate": @(rate)}];
		}
	}
	free(ids);
	return @{@"count": @(list.count), @"devices": list};
}

static NSDictionary *
collect_power_info(void)
{
	NSMutableDictionary *out = [NSMutableDictionary dictionary];
	NSMutableDictionary *ioProps = [NSMutableDictionary dictionary];
	out[@"iopm_service_present"] = @(ioreg_class_present("IOPMPowerSource", ioProps));
	out[@"iopm_props"] = ioProps;
	CFTypeRef blob = IOPSCopyPowerSourcesInfo();
	if (blob) {
		CFArrayRef list = IOPSCopyPowerSourcesList(blob);
		if (list) {
			NSMutableArray *sources = [NSMutableArray array];
			CFIndex n = CFArrayGetCount(list);
			for (CFIndex i = 0; i < n; i++) {
				CFDictionaryRef desc = IOPSGetPowerSourceDescription(blob, CFArrayGetValueAtIndex(list, i));
				if (desc) {
					[sources addObject:[(__bridge NSDictionary *)desc copy]];
				}
			}
			out[@"iops_sources"] = sources;
			CFRelease(list);
		}
		CFRelease(blob);
	}
	return out;
}

static NSDictionary *
collect_telemetry(void)
{
	NSMutableDictionary *root = [NSMutableDictionary dictionary];
	root[@"uptime_ms"] = @(ticks_to_ms(mach_absolute_time() - gStartTicks));
	root[@"osversion"] = sysctl_str("kern.osversion");
	root[@"osproductversion"] = sysctl_str("kern.osproductversion");
	root[@"bootargs"] = sysctl_str("kern.bootargs");
	root[@"ncpu"] = @(sysctl_i64("hw.ncpu"));
	root[@"activecpu"] = @(sysctl_i64("hw.activecpu"));
	root[@"memsize"] = @(sysctl_i64("hw.memsize"));

	NSString *kernJson = sysctl_str("kern.tb321fu.telemetry_json");
	if (kernJson.length > 0) {
		NSData *kd = [kernJson dataUsingEncoding:NSUTF8StringEncoding];
		id parsed = kd ? [NSJSONSerialization JSONObjectWithData:kd options:0 error:nil] : nil;
		root[@"kernel_telemetry"] = parsed ?: kernJson;
	}

	NSArray<id<MTLDevice>> *mtlDevs = MTLCopyAllDevices();
	NSMutableArray *gpuList = [NSMutableArray array];
	for (id<MTLDevice> d in mtlDevs) {
		[gpuList addObject:@{
			@"name": d.name ?: @"?",
			@"registry_id": @(d.registryID),
			@"low_power": @(d.isLowPower),
			@"headless": @(d.isHeadless),
			@"unified_memory": @(d.hasUnifiedMemory),
		}];
	}
	root[@"metal_devices"] = gpuList;

	CGDirectDisplayID mainDisp = CGMainDisplayID();
	root[@"main_display"] = @{
		@"id": @(mainDisp),
		@"width": @(CGDisplayPixelsWide(mainDisp)),
		@"height": @(CGDisplayPixelsHigh(mainDisp)),
	};

	NSMutableDictionary *services = [NSMutableDictionary dictionary];
	for (NSString *cls in @[@"IOAccelerator", @"AppleARMBacklight", @"IOHIDDevice", @"IOHIDEventService",
	                        @"IOEthernetInterface", @"IOUSBHostController", @"IOBluetoothHCIController",
	                        @"AppleSmartBattery", @"AppleVirtIOBlockStorageDevice"]) {
		NSMutableDictionary *p = [NSMutableDictionary dictionary];
		BOOL ok = ioreg_class_present(cls.UTF8String, p);
		services[cls] = @{@"present": @(ok), @"props": p};
	}
	root[@"iokit"] = services;
	root[@"network"] = collect_net_interfaces();
	root[@"audio"] = collect_audio_devices();
	root[@"power"] = collect_power_info();
	root[@"vt_h264_hw"] = @(VTIsHardwareDecodeSupported(kCMVideoCodecType_H264) ? YES : NO);
	root[@"vt_hevc_hw"] = @(VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC) ? YES : NO);

	NSDictionary *ps = run_command_sync(@"/bin/ps -axo pid,uid,%cpu,rss,comm | /usr/bin/grep -E 'WindowServer|Finder|Dock|loginwindow|SystemUIServer|coreaudiod|bluetoothd|wpa_supplicant|tb321fu' | /usr/bin/grep -v grep", 0, 5.0);
	root[@"key_processes"] = ps[@"stdout"] ?: @"";
	return root;
}

static NSDictionary *
run_metal_benchmark(void)
{
	uint64_t t0 = mach_absolute_time();
	NSArray<id<MTLDevice>> *devs = MTLCopyAllDevices();
	if (devs.count == 0) {
		return @{@"ok": @NO, @"error": @"MTLCopyAllDevices returned 0 devices"};
	}
	id<MTLDevice> dev = devs[0];
	id<MTLCommandQueue> q = [dev newCommandQueue];
	if (!q) {
		return @{@"ok": @NO, @"device": dev.name ?: @"?", @"error": @"newCommandQueue returned nil"};
	}

	NSError *err = nil;
	NSString *msl =
	    @"#include <metal_stdlib>\n"
	    @"using namespace metal;\n"
	    @"kernel void fma_bench(device const float4 *inA [[buffer(0)]],\n"
	    @"                      device float4 *outB [[buffer(1)]],\n"
	    @"                      uint gid [[thread_position_in_grid]]) {\n"
	    @"    float4 v = inA[gid];\n"
	    @"    for (int i = 0; i < 64; ++i) {\n"
	    @"        v = fma(v, float4(1.0009765625f), float4(0.5f));\n"
	    @"    }\n"
	    @"    outB[gid] = v;\n"
	    @"}\n"
	    @"struct VOut { float4 pos [[position]]; float4 col; };\n"
	    @"vertex VOut vs_quad(uint vid [[vertex_id]]) {\n"
	    @"    float2 p[4] = { float2(-1,-1), float2(1,-1), float2(-1,1), float2(1,1) };\n"
	    @"    VOut o; o.pos = float4(p[vid], 0.0, 1.0); o.col = float4(0.25, 0.5, 0.75, 1.0); return o;\n"
	    @"}\n"
	    @"fragment float4 fs_quad(VOut in [[stage_in]]) { return in.col; }\n";

	id<MTLLibrary> lib = [dev newLibraryWithSource:msl options:nil error:&err];
	if (!lib) {
		return @{@"ok": @NO, @"device": dev.name ?: @"?", @"error": err.localizedDescription ?: @"newLibraryWithSource failed"};
	}

	id<MTLFunction> fn = [lib newFunctionWithName:@"fma_bench"];
	id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
	if (!pso) {
		return @{@"ok": @NO, @"device": dev.name ?: @"?", @"error": err.localizedDescription ?: @"compute PSO failed"};
	}

	const NSUInteger count4 = 262144; // 1,048,576 floats (4 MiB)
	id<MTLBuffer> bufA = [dev newBufferWithLength:count4 * 16 options:MTLResourceStorageModeShared];
	id<MTLBuffer> bufB = [dev newBufferWithLength:count4 * 16 options:MTLResourceStorageModeShared];
	float *ptrA = (float *)bufA.contents;
	for (NSUInteger i = 0; i < count4 * 4; i++) {
		ptrA[i] = (float)(i & 255) * 0.01f;
	}

	uint64_t tc0 = mach_absolute_time();
	const int dispatches = 16;
	for (int d = 0; d < dispatches; d++) {
		id<MTLCommandBuffer> cb = [q commandBuffer];
		id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
		[enc setComputePipelineState:pso];
		[enc setBuffer:bufA offset:0 atIndex:0];
		[enc setBuffer:bufB offset:0 atIndex:1];
		NSUInteger tg = MIN((NSUInteger)256, pso.maxTotalThreadsPerThreadgroup);
		[enc dispatchThreads:MTLSizeMake(count4, 1, 1) threadsPerThreadgroup:MTLSizeMake(tg, 1, 1)];
		[enc endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
	}
	double computeMs = ticks_to_ms(mach_absolute_time() - tc0);
	// Verify element 0 against exact CPU reference
	float ref = 0.0f;
	for (int i = 0; i < 64; i++) {
		ref = ref * 1.0009765625f + 0.5f;
	}
	float got0 = ((float *)bufB.contents)[0];
	double absErr = fabs((double)got0 - (double)ref);
	// 262144 * 4 floats * 64 FMAs * 2 FLOPs * 16 dispatches
	double totalFlops = (double)count4 * 4.0 * 64.0 * 2.0 * (double)dispatches;
	double gflops = (computeMs > 0.0) ? (totalFlops / (computeMs * 1e6)) : 0.0;

	// Offscreen BGRA8 render verification
	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	                                                                              width:128
	                                                                             height:128
	                                                                          mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
	MTLRenderPipelineDescriptor *rpd = [[MTLRenderPipelineDescriptor alloc] init];
	rpd.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
	rpd.fragmentFunction = [lib newFunctionWithName:@"fs_quad"];
	rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	id<MTLRenderPipelineState> rpso = [dev newRenderPipelineStateWithDescriptor:rpd error:&err];
	BOOL renderOk = NO;
	uint32_t px = 0;
	if (rpso && tex) {
		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
		pass.colorAttachments[0].texture = tex;
		pass.colorAttachments[0].loadAction = MTLLoadActionClear;
		pass.colorAttachments[0].storeAction = MTLStoreActionStore;
		pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
		id<MTLCommandBuffer> rcb = [q commandBuffer];
		id<MTLRenderCommandEncoder> renc = [rcb renderCommandEncoderWithDescriptor:pass];
		[renc setRenderPipelineState:rpso];
		[renc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
		[renc endEncoding];
		[rcb commit];
		[rcb waitUntilCompleted];
		[tex getBytes:&px bytesPerRow:128 * 4 fromRegion:MTLRegionMake2D(64, 64, 1, 1) mipmapLevel:0];
		uint8_t b = px & 0xff, g = (px >> 8) & 0xff, r = (px >> 16) & 0xff, a = (px >> 24) & 0xff;
		renderOk = (abs((int)r - 64) <= 3 && abs((int)g - 128) <= 3 && abs((int)b - 191) <= 3 && a >= 252);
	}

	return @{
		@"ok": @(absErr < 1e-2 && renderOk),
		@"device": dev.name ?: @"?",
		@"registry_id": @(dev.registryID),
		@"compute_ms": @(computeMs),
		@"compute_gflops": @(gflops),
		@"compute_ref": @(ref),
		@"compute_got": @(got0),
		@"compute_abs_err": @(absErr),
		@"render_ok": @(renderOk),
		@"render_bgra_hex": [NSString stringWithFormat:@"0x%08x", px],
		@"total_ms": @(ticks_to_ms(mach_absolute_time() - t0)),
	};
}

typedef struct {
	int iters;
	double result;
} CpuWorkArg;

static void *
cpu_bench_worker(void *arg)
{
	CpuWorkArg *w = (CpuWorkArg *)arg;
	double a = 1.0000001, b = 0.9999997, c = 1.234567, d = 0.765432;
	for (int i = 0; i < w->iters; ++i) {
		a = a * 1.00000003 + b * 0.00000007;
		b = b * 0.99999997 + c * 0.00000005;
		c = c * 1.00000002 - d * 0.00000004;
		d = d * 0.99999998 + a * 0.00000003;
	}
	w->result = a + b + c + d;
	return NULL;
}

static NSDictionary *
run_cpu_benchmark(void)
{
	const int iters1 = 80000000;  // 80M * 8 FLOPs = 640 MFLOPs
	const int iters8 = 80000000;
	CpuWorkArg a1 = {iters1, 0.0};
	uint64_t t0 = mach_absolute_time();
	cpu_bench_worker(&a1);
	double ms1 = ticks_to_ms(mach_absolute_time() - t0);
	double gflops1 = ms1 > 0.0 ? ((double)iters1 * 8.0 / (ms1 * 1e6)) : 0.0;

	pthread_t th[8];
	CpuWorkArg a8[8];
	uint64_t t1 = mach_absolute_time();
	for (int i = 0; i < 8; ++i) {
		a8[i].iters = iters8;
		a8[i].result = 0.0;
		pthread_create(&th[i], NULL, cpu_bench_worker, &a8[i]);
	}
	double sum8 = 0.0;
	for (int i = 0; i < 8; ++i) {
		pthread_join(th[i], NULL);
		sum8 += a8[i].result;
	}
	double ms8 = ticks_to_ms(mach_absolute_time() - t1);
	double gflops8 = ms8 > 0.0 ? ((double)iters8 * 8.0 * 8.0 / (ms8 * 1e6)) : 0.0;
	NSString *perf = sysctl_str("kern.tb321fu.perf");
	return @{
		@"ok": @YES,
		@"single_ms": @(ms1),
		@"single_gflops": @(gflops1),
		@"single_check": @(a1.result),
		@"multi8_ms": @(ms8),
		@"multi8_gflops": @(gflops8),
		@"scaling": @(gflops1 > 0.0 ? gflops8 / gflops1 : 0.0),
		@"multi8_check": @(sum8),
		@"perf": perf,
	};
}

typedef struct {
	CMVideoFormatDescriptionRef fmt;
	NSMutableArray *samples;
	OSStatus encStatus;
} VtEncCtx;

static void
vt_enc_cb(void *refcon, void *srcRefcon, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sbuf)
{
	(void)srcRefcon;
	(void)flags;
	VtEncCtx *ctx = (VtEncCtx *)refcon;
	if (status != noErr || !sbuf) {
		if (ctx->encStatus == noErr) ctx->encStatus = status ? status : -1;
		return;
	}
	if (!ctx->fmt) {
		CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sbuf);
		if (fd) {
			ctx->fmt = (CMVideoFormatDescriptionRef)CFRetain(fd);
		}
	}
	CFRetain(sbuf);
	[ctx->samples addObject:(__bridge_transfer id)sbuf];
}

typedef struct {
	int decoded;
	OSStatus decStatus;
	uint64_t lumaSum;
	int outW;
	int outH;
} VtDecCtx;

static void
vt_dec_cb(void *refcon, void *srcRefcon, OSStatus status, VTDecodeInfoFlags flags,
          CVImageBufferRef imageBuffer, CMTime pts, CMTime dur)
{
	(void)srcRefcon;
	(void)flags;
	(void)pts;
	(void)dur;
	VtDecCtx *ctx = (VtDecCtx *)refcon;
	if (status != noErr || !imageBuffer) {
		if (ctx->decStatus == noErr) ctx->decStatus = status ? status : -1;
		return;
	}
	ctx->decoded++;
	CVPixelBufferLockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
	ctx->outW = (int)CVPixelBufferGetWidth(imageBuffer);
	ctx->outH = (int)CVPixelBufferGetHeight(imageBuffer);
	const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 0);
	size_t bpr = CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 0);
	if (base && bpr >= 64 && ctx->outH >= 64) {
		for (int y = 0; y < 64; ++y) {
			for (int x = 0; x < 64; ++x) {
				ctx->lumaSum += base[(size_t)y * bpr + (size_t)x];
			}
		}
	}
	CVPixelBufferUnlockBaseAddress(imageBuffer, kCVPixelBufferLock_ReadOnly);
}

static NSDictionary *
test_vt_codec(CMVideoCodecType codec, NSString *name, int width, int height, int frameCount)
{
	VtEncCtx enc = {NULL, [NSMutableArray array], noErr};
	VTCompressionSessionRef cs = NULL;
	OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, width, height, codec,
	    NULL, NULL, NULL, vt_enc_cb, &enc, &cs);
	if (st != noErr || !cs) {
		return @{@"codec": name, @"ok": @NO, @"stage": @"enc_create", @"status": @(st)};
	}
	VTSessionSetProperty(cs, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
	VTSessionSetProperty(cs, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
	VTSessionSetProperty(cs, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@(15));
	VTCompressionSessionPrepareToEncodeFrames(cs);

	for (int i = 0; i < frameCount; ++i) {
		CVPixelBufferRef pb = NULL;
		if (CVPixelBufferCreate(kCFAllocatorDefault, (size_t)width, (size_t)height,
		    kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, NULL, &pb) != kCVReturnSuccess || !pb) {
			continue;
		}
		CVPixelBufferLockBaseAddress(pb, 0);
		uint8_t *yPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0);
		size_t yBpr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
		for (int y = 0; y < height; ++y) {
			memset(yPlane + (size_t)y * yBpr, (uint8_t)(40 + ((i * 11 + y / 4) & 0x7f)), (size_t)width);
		}
		uint8_t *uvPlane = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1);
		size_t uvBpr = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
		for (int y = 0; y < height / 2; ++y) {
			memset(uvPlane + (size_t)y * uvBpr, 128, (size_t)width);
		}
		CVPixelBufferUnlockBaseAddress(pb, 0);
		CMTime pts = CMTimeMake(i, 30);
		CMTime dur = CMTimeMake(1, 30);
		VTCompressionSessionEncodeFrame(cs, pb, pts, dur, NULL, NULL, NULL);
		CVPixelBufferRelease(pb);
	}
	VTCompressionSessionCompleteFrames(cs, kCMTimeInvalid);
	VTCompressionSessionInvalidate(cs);
	CFRelease(cs);

	if (!enc.fmt || enc.samples.count == 0) {
		if (enc.fmt) CFRelease(enc.fmt);
		return @{@"codec": name, @"ok": @NO, @"stage": @"enc_empty", @"enc_status": @(enc.encStatus)};
	}

	NSDictionary *decSpec = @{
		(__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @YES,
	};
	NSDictionary *dstAttrs = @{
		(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
		(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
	};
	VtDecCtx dec = {0, noErr, 0, 0, 0};
	VTDecompressionOutputCallbackRecord cb = {vt_dec_cb, &dec};
	VTDecompressionSessionRef ds = NULL;
	st = VTDecompressionSessionCreate(kCFAllocatorDefault, enc.fmt,
	    (__bridge CFDictionaryRef)decSpec, (__bridge CFDictionaryRef)dstAttrs, &cb, &ds);
	if (st != noErr || !ds) {
		CFRelease(enc.fmt);
		return @{@"codec": name, @"ok": @NO, @"stage": @"dec_create", @"status": @(st)};
	}

	CFBooleanRef usingHwRef = NULL;
	BOOL usingHw = NO;
	if (VTSessionCopyProperty(ds, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
	    kCFAllocatorDefault, &usingHwRef) == noErr && usingHwRef) {
		usingHw = (usingHwRef == kCFBooleanTrue);
		CFRelease(usingHwRef);
	}

	uint64_t t0 = mach_absolute_time();
	for (id obj in enc.samples) {
		CMSampleBufferRef sbuf = (__bridge CMSampleBufferRef)obj;
		VTDecodeInfoFlags outFlags = 0;
		OSStatus dst = VTDecompressionSessionDecodeFrame(ds, sbuf, 0, NULL, &outFlags);
		if (dst != noErr && dec.decStatus == noErr) dec.decStatus = dst;
	}
	VTDecompressionSessionWaitForAsynchronousFrames(ds);
	double decMs = ticks_to_ms(mach_absolute_time() - t0);
	VTDecompressionSessionInvalidate(ds);
	CFRelease(ds);
	CFRelease(enc.fmt);

	double fps = (decMs > 0.0 && dec.decoded > 0) ? ((double)dec.decoded * 1000.0 / decMs) : 0.0;
	return @{
		@"codec": name,
		@"ok": @(dec.decoded == (int)enc.samples.count && dec.decStatus == noErr && dec.lumaSum > 0),
		@"hw_supported": @(VTIsHardwareDecodeSupported(codec) ? YES : NO),
		@"using_hw_decoder": @(usingHw),
		@"encoded_frames": @(enc.samples.count),
		@"decoded_frames": @(dec.decoded),
		@"dec_status": @(dec.decStatus),
		@"out_width": @(dec.outW),
		@"out_height": @(dec.outH),
		@"decode_ms": @(decMs),
		@"fps": @(fps),
		@"luma_sum": @(dec.lumaSum),
	};
}

static NSDictionary *
run_video_benchmark(void)
{
	NSDictionary *h264 = test_vt_codec(kCMVideoCodecType_H264, @"H.264-1080p", 1920, 1080, 30);
	NSDictionary *hevc = test_vt_codec(kCMVideoCodecType_HEVC, @"HEVC-1080p", 1920, 1080, 30);
	return @{
		@"ok": @([h264[@"ok"] boolValue] && [hevc[@"ok"] boolValue]),
		@"h264": h264,
		@"hevc": hevc,
		@"perf": sysctl_str("kern.tb321fu.perf"),
	};
}

typedef struct {
	double phase;
	uint64_t renderedFrames;
} ToneCtx;

static OSStatus
tone_render_cb(void *inRefCon, AudioUnitRenderActionFlags *ioActionFlags,
               const AudioTimeStamp *inTimeStamp, UInt32 inBusNumber,
               UInt32 inNumberFrames, AudioBufferList *ioData)
{
	(void)ioActionFlags;
	(void)inTimeStamp;
	(void)inBusNumber;
	ToneCtx *ctx = (ToneCtx *)inRefCon;
	const double inc = 2.0 * M_PI * 440.0 / 48000.0;
	for (UInt32 f = 0; f < inNumberFrames; ++f) {
		float sample = (float)(sin(ctx->phase) * 0.12);
		ctx->phase += inc;
		if (ctx->phase >= 2.0 * M_PI) ctx->phase -= 2.0 * M_PI;
		for (UInt32 b = 0; b < ioData->mNumberBuffers; ++b) {
			float *out = (float *)ioData->mBuffers[b].mData;
			if (!out) continue;
			if (ioData->mBuffers[b].mNumberChannels == 2) {
				out[2 * f] = sample;
				out[2 * f + 1] = sample;
			} else {
				out[f] = sample;
			}
		}
	}
	ctx->renderedFrames += inNumberFrames;
	return noErr;
}

static NSDictionary *
run_audio_play_test(void)
{
	AudioComponentDescription desc = {
		.componentType = kAudioUnitType_Output,
		.componentSubType = kAudioUnitSubType_DefaultOutput,
		.componentManufacturer = kAudioUnitManufacturer_Apple,
		.componentFlags = 0,
		.componentFlagsMask = 0,
	};
	AudioComponent comp = AudioComponentFindNext(NULL, &desc);
	if (!comp) return @{@"ok": @NO, @"stage": @"find_component"};
	AudioUnit au = NULL;
	OSStatus st = AudioComponentInstanceNew(comp, &au);
	if (st != noErr || !au) return @{@"ok": @NO, @"stage": @"new_unit", @"status": @(st)};
	ToneCtx ctx = {0.0, 0};
	AURenderCallbackStruct cb = {tone_render_cb, &ctx};
	AudioUnitSetProperty(au, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb, sizeof(cb));
	AudioStreamBasicDescription asbd = {
		.mSampleRate = 48000.0,
		.mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked,
		.mBytesPerPacket = 8,
		.mFramesPerPacket = 1,
		.mBytesPerFrame = 8,
		.mChannelsPerFrame = 2,
		.mBitsPerChannel = 32,
	};
	AudioUnitSetProperty(au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &asbd, sizeof(asbd));
	st = AudioUnitInitialize(au);
	if (st != noErr) {
		AudioComponentInstanceDispose(au);
		return @{@"ok": @NO, @"stage": @"init", @"status": @(st)};
	}
	st = AudioOutputUnitStart(au);
	if (st == noErr) {
		usleep(600000);
		AudioOutputUnitStop(au);
	}
	AudioUnitUninitialize(au);
	AudioComponentInstanceDispose(au);
	return @{
		@"ok": @(st == noErr && ctx.renderedFrames > 0),
		@"status": @(st),
		@"rendered_frames": @(ctx.renderedFrames),
		@"devices": collect_audio_devices(),
		@"perf": sysctl_str("kern.tb321fu.perf"),
	};
}

static void
configure_usb_ncm_alias_loop(void)
{
	struct ifaddrs *ifap = NULL;
	if (getifaddrs(&ifap) != 0) {
		return;
	}
	NSMutableSet *candidates = [NSMutableSet set];
	BOOL hasEn0 = NO;
	for (struct ifaddrs *ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
		if (!ifa->ifa_name) {
			continue;
		}
		NSString *n = [NSString stringWithUTF8String:ifa->ifa_name];
		if ([n isEqualToString:@"en0"]) {
			hasEn0 = YES;
		} else if ([n hasPrefix:@"en"]) {
			[candidates addObject:n];
		}
	}
	if (candidates.count == 0 && hasEn0) {
		[candidates addObject:@"en0"];
	}
	freeifaddrs(ifap);
	for (NSString *ifn in candidates) {
		NSString *cmd = [NSString stringWithFormat:
		    @"/sbin/ifconfig %@ up >/dev/null 2>&1 || true; "
		    @"/sbin/ifconfig %@ inet6 -ifdisabled >/dev/null 2>&1 || true; "
		    @"/sbin/ifconfig %@ inet 169.254.73.2 netmask 255.255.0.0 alias >/dev/null 2>&1 || true; "
		    @"/sbin/ifconfig %@ inet 192.168.73.2 netmask 255.255.255.0 alias >/dev/null 2>&1 || true",
		    ifn, ifn, ifn, ifn];
		(void)run_command_sync(cmd, 0, 3.0);
	}
}

static void *
heartbeat_thread(void *arg)
{
	(void)arg;
	mkdir("/Users/Shared", 01777);
	mkdir(DIAG_DIR, 0755);
	chmod(DIAG_DIR, 0755);
	BOOL autorunDone = NO;
	for (;;) {
		@autoreleasepool {
			configure_usb_ncm_alias_loop();
			struct stat ar_st;
			if (!autorunDone && lstat(DIAG_DIR "/autorun.sh", &ar_st) == 0 &&
			    S_ISREG(ar_st.st_mode) && ar_st.st_uid == 0 && (ar_st.st_mode & 0022) == 0) {
				autorunDone = YES;
				NSDictionary *ar = run_command_sync(@"/bin/sh " DIAG_DIR "/autorun.sh", 0, 60.0);
				NSData *ard = [NSJSONSerialization dataWithJSONObject:ar options:NSJSONWritingPrettyPrinted error:nil];
				[ard writeToFile:@(DIAG_DIR "/autorun.result.json") atomically:YES];
			}
			NSDictionary *tele = collect_telemetry();
			NSData *jd = [NSJSONSerialization dataWithJSONObject:tele options:NSJSONWritingPrettyPrinted error:nil];
			if (jd) {
				[jd writeToFile:@(DIAG_DIR "/latest.json") atomically:YES];
			}
		}
		sleep(4);
	}
	return NULL;
}

static void
png_append_be32(NSMutableData *out, uint32_t v)
{
	uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v };
	[out appendBytes:b length:4];
}

static void
png_append_chunk(NSMutableData *out, const char type[4], const void *data, size_t len)
{
	png_append_be32(out, (uint32_t)len);
	[out appendBytes:type length:4];
	if (len > 0 && data) [out appendBytes:data length:len];
	uLong crc = crc32(0L, Z_NULL, 0);
	crc = crc32(crc, (const Bytef *)type, 4);
	if (len > 0 && data) crc = crc32(crc, (const Bytef *)data, (uInt)len);
	png_append_be32(out, (uint32_t)crc);
}

static NSData *
encode_rgb24_png(const uint8_t *rgb, uint32_t width, uint32_t height)
{
	size_t rowBytes = (size_t)width * 3u;
	size_t rawLen = (rowBytes + 1u) * (size_t)height;
	uint8_t *raw = (uint8_t *)malloc(rawLen);
	if (!raw) return nil;
	for (uint32_t y = 0; y < height; ++y) {
		raw[(size_t)y * (rowBytes + 1u)] = 0u; /* filter: None */
		memcpy(raw + (size_t)y * (rowBytes + 1u) + 1u, rgb + (size_t)y * rowBytes, rowBytes);
	}
	uLongf zLen = compressBound((uLong)rawLen);
	uint8_t *zBuf = (uint8_t *)malloc((size_t)zLen);
	if (!zBuf) { free(raw); return nil; }
	int zrc = compress2(zBuf, &zLen, raw, (uLong)rawLen, 1);
	free(raw);
	if (zrc != Z_OK) { free(zBuf); return nil; }

	NSMutableData *png = [NSMutableData dataWithCapacity:(NSUInteger)zLen + 128u];
	static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
	[png appendBytes:sig length:8];
	uint8_t ihdr[13] = {
		(uint8_t)(width >> 24), (uint8_t)(width >> 16), (uint8_t)(width >> 8), (uint8_t)width,
		(uint8_t)(height >> 24), (uint8_t)(height >> 16), (uint8_t)(height >> 8), (uint8_t)height,
		8, 2, 0, 0, 0 /* 8-bit RGB */
	};
	png_append_chunk(png, "IHDR", ihdr, sizeof(ihdr));
	png_append_chunk(png, "IDAT", zBuf, (size_t)zLen);
	png_append_chunk(png, "IEND", NULL, 0);
	free(zBuf);
	return png;
}

static void
send_http_response(int fd, int status, const char *contentType, NSData *body)
{
	const char *statusText = (status == 200) ? "OK" : (status == 404 ? "Not Found" : "Error");
	char hdr[512];
	int hlen = snprintf(hdr, sizeof(hdr),
	    "HTTP/1.1 %d %s\r\n"
	    "Content-Type: %s\r\n"
	    "Content-Length: %zu\r\n"
	    "Connection: close\r\n\r\n",
	    status, statusText, contentType, (size_t)body.length);
	if (hlen > 0) {
		(void)send(fd, hdr, (size_t)hlen, 0);
	}
	if (body.length > 0) {
		const uint8_t *p = (const uint8_t *)body.bytes;
		size_t rem = body.length;
		while (rem > 0) {
			ssize_t w = send(fd, p, rem, 0);
			if (w <= 0) {
				break;
			}
			p += w;
			rem -= (size_t)w;
		}
	}
}

static void
send_json(int fd, int status, NSDictionary *obj)
{
	NSData *d = [NSJSONSerialization dataWithJSONObject:obj options:NSJSONWritingPrettyPrinted error:nil];
	if (!d) {
		d = [@"{\"ok\":false}\n" dataUsingEncoding:NSUTF8StringEncoding];
	}
	send_http_response(fd, status, "application/json; charset=utf-8", d);
}

static NSDictionary *
parse_query(NSString *query)
{
	NSMutableDictionary *q = [NSMutableDictionary dictionary];
	for (NSString *part in [query componentsSeparatedByString:@"&"]) {
		NSRange eq = [part rangeOfString:@"="];
		if (eq.location != NSNotFound) {
			NSString *k = [[part substringToIndex:eq.location] stringByRemovingPercentEncoding] ?: @"";
			NSString *v = [[part substringFromIndex:eq.location + 1] stringByRemovingPercentEncoding] ?: @"";
			q[k] = v;
		}
	}
	return q;
}

static void
handle_client(int fd)
{
	@autoreleasepool {
		NSMutableData *req = [NSMutableData data];
		uint8_t buf[16384];
		ssize_t hdrEnd = -1;
		size_t contentLen = 0;
		while (req.length < (64u << 20)) {
			ssize_t n = recv(fd, buf, sizeof(buf), 0);
			if (n <= 0) {
				break;
			}
			[req appendBytes:buf length:(NSUInteger)n];
			if (hdrEnd < 0) {
				const uint8_t *bytes = (const uint8_t *)req.bytes;
				for (size_t i = 0; i + 3 < req.length; i++) {
					if (bytes[i] == '\r' && bytes[i + 1] == '\n' && bytes[i + 2] == '\r' && bytes[i + 3] == '\n') {
						hdrEnd = (ssize_t)(i + 4);
						NSString *hstr = [[NSString alloc] initWithBytes:bytes length:i encoding:NSISOLatin1StringEncoding] ?: @"";
						for (NSString *line in [hstr componentsSeparatedByString:@"\r\n"]) {
							if ([[line lowercaseString] hasPrefix:@"content-length:"]) {
								contentLen = (size_t)[[[line substringFromIndex:15]
								    stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]] longLongValue];
							}
						}
						break;
					}
				}
			}
			if (hdrEnd >= 0 && req.length >= (size_t)hdrEnd + contentLen) {
				break;
			}
		}
		if (hdrEnd < 0) {
			close(fd);
			return;
		}

		NSString *hdrStr = [[NSString alloc] initWithBytes:req.bytes length:(NSUInteger)(hdrEnd - 4) encoding:NSISOLatin1StringEncoding] ?: @"";
		NSArray<NSString *> *hdrLines = [hdrStr componentsSeparatedByString:@"\r\n"];
		NSString *firstLine = [hdrLines firstObject] ?: @"";
		NSArray *parts = [firstLine componentsSeparatedByString:@" "];
		if (parts.count < 2) {
			close(fd);
			return;
		}
		{
			NSString *provided = @"";
			for (NSUInteger li = 1; li < hdrLines.count; ++li) {
				NSString *line = hdrLines[li];
				if ([[line lowercaseString] hasPrefix:@"x-tb321fu-token:"]) {
					provided = [[line substringFromIndex:16]
					    stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
					break;
				}
			}
			if (!tb_consttime_eq(provided.UTF8String, gAuthToken)) {
				send_json(fd, 401, @{@"ok": @NO, @"error": @"unauthorized"});
				close(fd);
				return;
			}
		}
		NSString *method = parts[0];
		NSString *fullTarget = parts[1];
		NSString *path = fullTarget;
		NSDictionary *query = @{};
		NSRange qm = [fullTarget rangeOfString:@"?"];
		if (qm.location != NSNotFound) {
			path = [fullTarget substringToIndex:qm.location];
			query = parse_query([fullTarget substringFromIndex:qm.location + 1]);
		}
		NSData *body = [req subdataWithRange:NSMakeRange((NSUInteger)hdrEnd, MIN(contentLen, req.length - (NSUInteger)hdrEnd))];

		if ([path isEqualToString:@"/ping"]) {
			send_json(fd, 200, @{
				@"ok": @YES,
				@"uptime_ms": @(ticks_to_ms(mach_absolute_time() - gStartTicks)),
				@"osversion": sysctl_str("kern.osversion"),
				@"bootargs": sysctl_str("kern.bootargs"),
			});
		} else if ([path isEqualToString:@"/telemetry"]) {
			send_json(fd, 200, collect_telemetry());
		} else if ([path isEqualToString:@"/control"] && [method isEqualToString:@"POST"]) {
			NSDictionary *j = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
			NSString *cmd = [j isKindOfClass:[NSDictionary class]] ? j[@"cmd"] : nil;
			if (!cmd || cmd.length == 0) {
				send_json(fd, 400, @{@"ok": @NO, @"error": @"missing cmd"});
			} else {
				const char *cstr = cmd.UTF8String;
				int rc = sysctlbyname("kern.tb321fu.control", NULL, NULL, (void *)cstr, strlen(cstr));
				int errNo = errno;
				send_json(fd, 200, @{@"ok": @(rc == 0), @"cmd": cmd, @"rc": @(rc), @"errno": @(rc == 0 ? 0 : errNo)});
			}
		} else if ([path isEqualToString:@"/exec"] && [method isEqualToString:@"POST"]) {
			NSDictionary *j = [NSJSONSerialization JSONObjectWithData:body options:0 error:nil];
			NSString *cmd = [j isKindOfClass:[NSDictionary class]] ? j[@"cmd"] : nil;
			int uid = [j[@"uid"] intValue];
			double timeout = j[@"timeout"] ? [j[@"timeout"] doubleValue] : 30.0;
			if (!cmd) {
				send_json(fd, 400, @{@"ok": @NO, @"error": @"missing cmd"});
			} else {
				send_json(fd, 200, run_command_sync(cmd, uid, timeout));
			}
		} else if ([path isEqualToString:@"/upload"] && [method isEqualToString:@"POST"]) {
			NSString *dst = query[@"path"];
			NSString *modeStr = query[@"mode"] ?: @"0644";
			if (!dst || dst.length == 0) {
				send_json(fd, 400, @{@"ok": @NO, @"error": @"missing ?path=..."});
			} else {
				[[NSFileManager defaultManager] createDirectoryAtPath:[dst stringByDeletingLastPathComponent]
				                          withIntermediateDirectories:YES
				                                           attributes:nil
				                                                error:nil];
				BOOL wrote = [body writeToFile:dst atomically:YES];
				mode_t mode = (mode_t)strtol(modeStr.UTF8String, NULL, 8);
				if (wrote && mode != 0) {
					chmod(dst.UTF8String, mode);
				}
				send_json(fd, wrote ? 200 : 500, @{@"ok": @(wrote), @"path": dst, @"bytes": @(body.length)});
			}
		} else if ([path isEqualToString:@"/download"]) {
			NSString *src = query[@"path"];
			NSData *d = src ? [NSData dataWithContentsOfFile:src] : nil;
			if (!d) {
				send_json(fd, 404, @{@"ok": @NO, @"error": @"file not found"});
			} else {
				send_http_response(fd, 200, "application/octet-stream", d);
			}
		} else if ([path isEqualToString:@"/screenshot"]) {
			NSData *png = nil;
			size_t fbLen = 0;
			if (sysctlbyname("kern.tb321fu.fb_preview", NULL, &fbLen, NULL, 0) == 0 && fbLen > 16) {
				uint8_t *fbBuf = (uint8_t *)malloc(fbLen);
				if (fbBuf) {
					if (sysctlbyname("kern.tb321fu.fb_preview", fbBuf, &fbLen, NULL, 0) == 0 && fbLen >= 16) {
						uint32_t hdr[4] = {0, 0, 0, 0};
						memcpy(hdr, fbBuf, 16);
						if (hdr[0] == 0x42464254u && hdr[1] > 0 && hdr[2] > 0 && hdr[3] == 1u &&
						    fbLen >= 16u + (size_t)hdr[1] * (size_t)hdr[2] * 3u) {
							png = encode_rgb24_png(fbBuf + 16, hdr[1], hdr[2]);
						}
					}
					free(fbBuf);
				}
			}
			if (!png) {
				unlink("/tmp/tb321fu_screen.png");
				(void)run_command_sync(@"/usr/sbin/screencapture -x /tmp/tb321fu_screen.png", 501, 10.0);
				if (access("/tmp/tb321fu_screen.png", R_OK) != 0) {
					(void)run_command_sync(@"/usr/sbin/screencapture -x /tmp/tb321fu_screen.png", 0, 10.0);
				}
				png = [NSData dataWithContentsOfFile:@"/tmp/tb321fu_screen.png"];
			}
			if (png) {
				send_http_response(fd, 200, "image/png", png);
			} else {
				send_json(fd, 500, @{@"ok": @NO, @"error": @"fb_preview and screencapture produced no PNG"});
			}
		} else if ([path isEqualToString:@"/test/metal"]) {
			send_json(fd, 200, run_metal_benchmark());
		} else if ([path isEqualToString:@"/test/cpu"]) {
			send_json(fd, 200, run_cpu_benchmark());
		} else if ([path isEqualToString:@"/test/video"]) {
			send_json(fd, 200, run_video_benchmark());
		} else if ([path isEqualToString:@"/test/audio"]) {
			send_json(fd, 200, collect_audio_devices());
		} else if ([path isEqualToString:@"/test/audio_play"]) {
			send_json(fd, 200, run_audio_play_test());
		} else {
			send_json(fd, 404, @{@"ok": @NO, @"error": @"unknown endpoint", @"path": path});
		}
		close(fd);
	}
}

static int
load_token_from_file(const char *path, char *out, size_t cap)
{
	int fd = open(path, O_RDONLY | O_NOFOLLOW);
	if (fd < 0) {
		return 0;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != 0 || (st.st_mode & 0077) != 0) {
		fprintf(stderr, "[tb321fu-diagd] refusing insecure token file %s (require root:0600)\n", path);
		close(fd);
		return 0;
	}
	FILE *fp = fdopen(fd, "r");
	if (!fp) {
		close(fd);
		return 0;
	}
	char line[256] = {0};
	int ok = 0;
	if (fgets(line, sizeof(line), fp)) {
		size_t n = strlen(line);
		while (n > 0 && isspace((unsigned char)line[n - 1])) {
			line[--n] = '\0';
		}
		if (n >= 8 && n < cap) {
			memcpy(out, line, n + 1);
			ok = 1;
		}
	}
	fclose(fp);
	return ok;
}

int
main(void)
{
	signal(SIGPIPE, SIG_IGN);
	gStartTicks = mach_absolute_time();

	NSString *bootargs = sysctl_str("kern.bootargs");
	if (!tb_bootarg_enabled(bootargs.UTF8String, "tb321fu-diagd")) {
		fprintf(stderr, "[tb321fu-diagd] disabled by default (boot-arg tb321fu-diagd=1 not set); exiting cleanly\n");
		return 0;
	}

	if (!tb_bootarg_value(bootargs.UTF8String, "tb321fu-diagd-token", gAuthToken, sizeof(gAuthToken))) {
		if (!load_token_from_file(DIAG_TOKEN_NGPU, gAuthToken, sizeof(gAuthToken))) {
			(void)load_token_from_file(DIAG_TOKEN_DB, gAuthToken, sizeof(gAuthToken));
		}
	}
	if (gAuthToken[0] == '\0') {
		fprintf(stderr, "[tb321fu-diagd] ERROR: tb321fu-diagd=1 set without a valid root-owned 0600 token; refusing to open :%d\n", DIAG_PORT);
		return 0;
	}
	fprintf(stderr, "[tb321fu-diagd] dev mode active on [::]:%d (X-TB321FU-Token auth enforced)\n", DIAG_PORT);

	pthread_t hb;
	pthread_create(&hb, NULL, heartbeat_thread, NULL);
	pthread_detach(hb);

	int srv = socket(AF_INET6, SOCK_STREAM, 0);
	if (srv < 0) {
		return 1;
	}
	int one = 1, zero = 0;
	setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(srv, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof(zero));

	struct sockaddr_in6 addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin6_len = sizeof(addr);
	addr.sin6_family = AF_INET6;
	addr.sin6_port = htons(DIAG_PORT);
	addr.sin6_addr = in6addr_any;

	if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 16) != 0) {
		close(srv);
		return 2;
	}

	for (;;) {
		int client = accept(srv, NULL, NULL);
		if (client < 0) {
			continue;
		}
		dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
			handle_client(client);
		});
	}
	return 0;
}
