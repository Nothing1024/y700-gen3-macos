// SPDX-License-Identifier: MIT
// TB321FU launchd watchdogd + lite daemon policy (ported from UniXNU-sheng BootWatchdogPolicy.c).
// Runs after writable Data mounts, before /sbin/launchd execs.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/sysproto.h>
#include <sys/fcntl.h>
#include <sys/stat.h>
#include <pexpert/pexpert.h>

static const char policy_head[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>";
static const char policy_watchdogd[] = "<key>com.apple.watchdogd</key><true/>";
static const char policy_tail[] = "</dict></plist>\n";

// lite=1: on macOS 27.3, disable ONLY non-existent / crash-looping daemons (matching erhai disabled-jobs):
//   - mobileactivationd (hangs App Store / FairPlay for 55s with no SEP identity)
//   - prngseedd / xprotectd / endpointsecurityd / modelcatalogd (crash-loop & burn ReportCrash CPU)
//   - cameracaptured (no camera driver yet)
// Keep adid, fairplayd.A2, identityservicesd, amsengagementd, locationd, PerfPowerServices (fixed by AppleSMCBridge)
// enabled so Apple Account, App Store, iCloud, and Push work natively.
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
static const char lite_jobs[] =
    "com.apple.mobileactivationd,com.apple.prngseedd,com.apple.security.xprotectd,"
    "com.apple.endpointsecurity.endpointsecurityd,com.apple.modelcatalogd,com.apple.cameracaptured";
#else
static const char lite_jobs[] =
    "com.apple.identityservicesd,com.apple.locationd,com.apple.CommCenter,"
    "com.apple.photoanalysisd,com.apple.mediaanalysisd,com.apple.mediastream.mstreamd,com.apple.icloud.searchpartyd,"
    "com.apple.findmy.findmybeaconingd,com.apple.familycircled,com.apple.financed,com.apple.softwareupdateservicesd,"
    "com.apple.ndoagent,com.apple.biomesyncd,com.apple.email.maild,com.apple.amsengagementd,com.apple.adid,com.apple.eyereliefd,"
    "com.apple.fairplayd.A2,com.apple.passd,com.apple.mobile.obliteration,com.apple.coreduetd,"
    "com.apple.PerfPowerServices,com.apple.PerfPowerServicesExtended,com.apple.perfpowermetricd,com.apple.siriinferenced,"
    "com.apple.siriknowledged,com.apple.siriactionsd,com.apple.duetexpertd,com.apple.modelcatalogd,"
    "com.apple.cameracaptured";
#endif

static char policy[2048], jobs[200], enable_jobs[200];
volatile int sheng_watchdog_policy_status = -1;

// Static switches offloaded from the 1000-byte bootloader command line (pexpert/gen/bootargs.c
// parses PE_builtin_boot_args after the command line, so explicit boot-args still override).
char PE_builtin_boot_args[] =
    "owner-staged-apps=1 owner-dataprotect=1 disable-jobs=com.apple.cameracaptured "
    "sched_preemption_disable_debug_mode=0 interrupt-masked-debug-mode=0 validation_disables=0x11040"
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    " timebase-user=1 cs-lazy=1 armcpu-edge=1 boot-payload-release=1"
    " acm_fastsim=1 lite=1"
    " tb321fu-iris33=1 vt-paravirt=1 wifi=1 wifi-hw-csum=0 bluetooth=1 adsp=2 audio=1 battery=1"
    " vmm-hide=bluetoothd,BlueTool,sharingd,rapportd,wifip2pd,"
    "adid,fairplayd,fairplaydeviceidentityd,akd,apsd,identityservicesd,imagent,"
    "corebrightnessd,AirPlayXPCHelper,AirPlayUIAgent,ControlCenter,"
    "useractivityd,UniversalControl,AirPlay+Receiver,ContinuityCaptureAgent,"
    "SidecarRelay,SidecarDisplayAgent,avconferenced,callservicesd,chronod,"
    "iPhone+Mirroring"
    " gpu-owned-coherent=1 gpu-bundle-system=1 disable-watchdogd=1 offline-legacy-cpu-present=1"
    " vm_compression_limit=786432 vm_idle_compress_target_mb=6144 ml-timeout-lock-panic-scale=40"
#endif
    ;

#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
// Zero-sudo Data seed ownership normalization: ensure top-level Data directories are root:wheel
// (and sticky temp dirs are 01777) before PID 1 /sbin/launchd performs its early startup checks.
static void tb321fu_macos_fix_root_owners(proc_t p, uint64_t scratch) {
    static const char *const root_dirs[] = {
        "/System/Volumes/Data",
        "/private",
        "/private/etc",
        "/private/var",
        "/private/var/db",
        "/private/var/db/dslocal",
        "/private/var/db/dslocal/nodes",
        "/private/var/db/dslocal/nodes/Default",
        "/private/var/run",
        "/private/var/log",
        "/private/tmp",
        "/private/var/tmp",
        "/Library",
        "/Library/LaunchDaemons",
        "/Library/LaunchAgents",
        "/Library/Preferences",
        "/Library/GPUBundles",
        "/Users",
        "/Users/Shared",
        "/Applications",
    };
    static const char *const sticky_dirs[] = {
        "/private/tmp",
        "/private/var/tmp",
        "/Users/Shared",
    };
    int32_t result = 0;
    for (unsigned i = 0; i < sizeof(root_dirs) / sizeof(root_dirs[0]); ++i) {
        if (copyout(root_dirs[i], scratch, strlen(root_dirs[i]) + 1) == 0) {
            struct chown_args ca = {.path = scratch, .uid = 0, .gid = 0};
            (void)chown(p, &ca, &result);
        }
    }
    for (unsigned i = 0; i < sizeof(sticky_dirs) / sizeof(sticky_dirs[0]); ++i) {
        if (copyout(sticky_dirs[i], scratch, strlen(sticky_dirs[i]) + 1) == 0) {
            struct chmod_args ma = {.path = scratch, .mode = 01777};
            (void)chmod(p, &ma, &result);
        }
    }
}
#endif

static int append_job_state(const char **cursor, int disabled) {
    const char *c = *cursor, *e = c;
    while (*e && *e != ',') ++e;
    if (e > c) {
        if (strlcat(policy, "<key>", sizeof(policy)) >= sizeof(policy)) return EINVAL;
        size_t at = strlen(policy);
        if (at + (size_t)(e - c) + 1 >= sizeof(policy)) return EINVAL;
        memcpy(policy + at, c, (size_t)(e - c));
        policy[at + (size_t)(e - c)] = 0;
        if (strlcat(policy, disabled ? "</key><true/>" : "</key><false/>", sizeof(policy)) >= sizeof(policy)) return EINVAL;
    }
    *cursor = *e ? e + 1 : e;
    return 0;
}

static int append_job(const char **cursor) { return append_job_state(cursor, 1); }

int sheng_boot_watchdog_policy(void *process, uint64_t scratch) {
    proc_t p = process;
    int enabled = 0, error = 0, fd = -1;
    int32_t result = 0;
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    tb321fu_macos_fix_root_owners(p, scratch);
#endif
    PE_parse_boot_argn("disable-watchdogd", &enabled, sizeof(enabled));
    if (!PE_parse_boot_argn("disable-jobs", jobs, sizeof(jobs))) jobs[0] = 0;
    jobs[sizeof(jobs) - 1] = 0;
    if (!PE_parse_boot_argn("enable-jobs", enable_jobs, sizeof(enable_jobs))) enable_jobs[0] = 0;
    enable_jobs[sizeof(enable_jobs) - 1] = 0;
    int lite = 0;
    PE_parse_boot_argn("lite", &lite, sizeof(lite));
    if (lite != 1 && lite != 2) lite = 0;
    if (enabled != 1) enabled = 0;
    for (const char *c = enable_jobs; *c; ++c)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '.' || *c == '-' || *c == ','))
            return EINVAL;
    for (const char *c = jobs; *c; ++c)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '.' || *c == '-' || *c == ','))
            return EINVAL;
    if (!enabled && !jobs[0] && !enable_jobs[0] && !lite) return 0;

    policy[0] = 0;
    strlcat(policy, policy_head, sizeof(policy));
    if (enabled) strlcat(policy, policy_watchdogd, sizeof(policy));
    if (lite) {
        for (const char *c = lite_jobs; *c;) {
            if ((error = append_job(&c))) return error;
        }
    }
    if (lite == 2) {
        const char *icon_agent = "com.apple.iconservices.iconservicesagent";
        if ((error = append_job(&icon_agent))) return error;
    }
    for (const char *c = jobs; *c;) {
        if ((error = append_job(&c))) return error;
    }
    for (const char *c = enable_jobs; *c;) {
        if ((error = append_job_state(&c, 0))) return error;
    }
    strlcat(policy, policy_tail, sizeof(policy));

    const char *directory = "/private/var/db/com.apple.xpc.launchd";
    const char *path = "/private/var/db/com.apple.xpc.launchd/disabled.plist";
    if ((error = copyout(directory, scratch, strlen(directory) + 1))) goto done;
    struct mkdir_args md = {.path = scratch, .mode = 0755};
    error = mkdir(p, &md, &result);
    if (error && error != EEXIST) goto done;

    if ((error = copyout(path, scratch, strlen(path) + 1))) goto done;
    struct open_args op = {.path = scratch, .flags = O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, .mode = 0644};
    if ((error = open(p, &op, &result))) goto done;
    fd = result;

    for (size_t sent = 0, total = strlen(policy); sent < total;) {
        size_t piece = total - sent < 0x1f0 ? total - sent : 0x1f0;
        if ((error = copyout(policy + sent, scratch + 0x200, piece))) goto done;
        struct write_args wr = {.fd = fd, .cbuf = scratch + 0x200, .nbyte = piece};
        user_ssize_t written = 0;
        if ((error = write(p, &wr, &written))) goto done;
        if (written != (user_ssize_t)piece) { error = EIO; goto done; }
        sent += piece;
    }
    struct fchown_args owner = {.fd = fd, .uid = 0, .gid = 0};
    if ((error = fchown(p, &owner, &result))) goto done;
    struct fchmod_args mode = {.fd = fd, .mode = 0644};
    if ((error = fchmod(p, &mode, &result))) goto done;
    struct fsync_args sync = {.fd = fd};
    if ((error = fsync(p, &sync, &result))) goto done;

    struct fstat64_args sa = {.fd = fd, .ub = scratch + 0x800};
    struct stat64 st = {0};
    if ((error = sys_fstat64(p, &sa, &result)) || (error = copyin(sa.ub, &st, sizeof(st)))) goto done;
    if (st.st_uid != 0 || st.st_gid != 0 || !S_ISREG(st.st_mode) || (st.st_mode & 0777) != 0644 || st.st_size != (off_t)strlen(policy))
        error = EINVAL;

done:
    if (fd >= 0) {
        struct close_args cl = {.fd = fd};
        int e = sys_close(p, &cl, &result);
        if (!error) error = e;
    }
    if (!error) {
        const char *marker = "/private/var/db/com.apple.xpc.launchd/disabled.migrated";
        error = copyout(marker, scratch, strlen(marker) + 1);
        if (!error) {
            struct open_args mark = {.path = scratch, .flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, .mode = 0644};
            error = open(p, &mark, &result);
            if (!error) {
                struct close_args cl = {.fd = result};
                error = sys_close(p, &cl, &result);
            } else if (error == EEXIST) {
                error = 0;
            }
        }
    }
    sheng_watchdog_policy_status = error;
    printf("[TB321FU] launchd policy applied: rc=%d (disable-watchdogd=%d, lite=%d, bytes=%zu)\n",
           error, enabled, lite, strlen(policy));
    return error;
}
