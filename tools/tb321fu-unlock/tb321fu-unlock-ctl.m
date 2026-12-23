// SPDX-License-Identifier: BSD-2-Clause-Patent
// tb321fu-unlock-ctl: CLI & atomic AuthDB backup/enable/restore manager for Tb321fuUnlockPlugin.bundle.
// Stays disarmed by default until user explicitly runs `sudo tb321fu-unlock-ctl enable`.
#import <Foundation/Foundation.h>
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>
#include "Tb321fuUnlockIpc.h"

static NSString *const kPluginSrc = @"/private/var/ngpu/security-plugins/Tb321fuUnlockPlugin.bundle";
static NSString *const kPluginDst = @"/Library/Security/SecurityAgentPlugins/Tb321fuUnlockPlugin.bundle";
// Omit ",privileged" so SecurityAgent (GUI _securityagent) runs our AppKit lockscreen plugin, NOT headless authorizationhost.
static NSString *const kMechEntry = @"Tb321fuUnlockPlugin:unlock";

static bool sendRpc(const TbUnlockIpcReq *req, TbUnlockIpcResp *resp) {
    memset(resp, 0, sizeof(*resp));
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strlcpy(addr.sun_path, TB_UNLOCK_SOCK_PATH, sizeof(addr.sun_path));
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return false;
    }
    bool ok = (write(fd, req, sizeof(*req)) == (ssize_t)sizeof(*req));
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

static bool promptHidden(const char *prompt, char *out, size_t cap) {
    fprintf(stderr, "%s", prompt);
    fflush(stderr);
    struct termios oldt, newt;
    bool tty = (tcgetattr(STDIN_FILENO, &oldt) == 0);
    if (tty) {
        newt = oldt;
        newt.c_lflag &= ~(tcflag_t)ECHO;
        tcsetattr(STDIN_FILENO, TCSANOW, &newt);
    }
    bool ok = (fgets(out, (int)cap, stdin) != NULL);
    if (tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        fprintf(stderr, "\n");
    }
    if (ok) {
        size_t n = strlen(out);
        while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r')) out[--n] = '\0';
    }
    return ok;
}

static NSString *sha256Hex(NSData *data) {
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    NSMutableString *s = [NSMutableString stringWithCapacity:64];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) [s appendFormat:@"%02x", digest[i]];
    return s;
}

static NSData *readAuthRight(NSString *right) {
    NSTask *t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/security"];
    t.arguments = @[@"authorizationdb", @"read", right];
    NSPipe *p = [NSPipe pipe];
    t.standardOutput = p;
    if (![t launchAndReturnError:nil]) return nil;
    NSData *d = [[p fileHandleForReading] readDataToEndOfFile];
    [t waitUntilExit];
    return t.terminationStatus == 0 ? d : nil;
}

static bool writeAuthRight(NSString *right, NSData *plistData) {
    NSTask *t = [[NSTask alloc] init];
    t.executableURL = [NSURL fileURLWithPath:@"/usr/bin/security"];
    t.arguments = @[@"authorizationdb", @"write", right];
    NSPipe *p = [NSPipe pipe];
    t.standardInput = p;
    if (![t launchAndReturnError:nil]) return false;
    [[p fileHandleForWriting] writeData:plistData];
    [[p fileHandleForWriting] closeFile];
    [t waitUntilExit];
    return t.terminationStatus == 0;
}

static int installPlugin(void) {
    if (geteuid() != 0) { fprintf(stderr, "root required\n"); return 1; }
    NSFileManager *fm = [NSFileManager defaultManager];
    if (![fm fileExistsAtPath:kPluginSrc]) {
        fprintf(stderr, "staged plugin not found: %s\n", kPluginSrc.UTF8String);
        return 1;
    }
    [fm createDirectoryAtPath:@"/Library/Security/SecurityAgentPlugins" withIntermediateDirectories:YES attributes:nil error:nil];
    [fm removeItemAtPath:kPluginDst error:nil];
    NSError *err = nil;
    if (![fm copyItemAtPath:kPluginSrc toPath:kPluginDst error:&err]) {
        fprintf(stderr, "copy failed: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }
    // Enforce root:wheel ownership and non-world-writable permissions required by SecurityAgent.
    (void)chmod(kPluginDst.UTF8String, 0755);
    (void)chown(kPluginDst.UTF8String, 0, 0);
    printf("[OK] Installed %s\n", kPluginDst.UTF8String);
    return 0;
}

static int enableAuthDb(void) {
    if (geteuid() != 0) { fprintf(stderr, "root required\n"); return 1; }
    TbUnlockIpcReq req = {};
    TbUnlockIpcResp resp = {};
    req.op = TB_UIPC_STATUS;
    if (!sendRpc(&req, &resp) || !resp.configured) {
        fprintf(stderr, "REFUSED: configure a PIN or Pattern first (tb321fu-unlock-ctl set-pin <user>)\n");
        return 1;
    }
    if (![[NSFileManager defaultManager] fileExistsAtPath:kPluginDst]) {
        if (installPlugin() != 0) return 1;
    }
    NSFileManager *fm = [NSFileManager defaultManager];
    NSString *bdir = @TB_UNLOCK_BACKUP_DIR;
    [fm createDirectoryAtPath:bdir withIntermediateDirectories:YES attributes:@{NSFilePosixPermissions: @(0700)} error:nil];

    for (NSString *right in @[@"system.login.console", @"system.login.screensaver"]) {
        NSData *orig = readAuthRight(right);
        if (!orig) { fprintf(stderr, "failed reading AuthDB %s\n", right.UTF8String); return 1; }
        NSString *bfile = [bdir stringByAppendingPathComponent:[right stringByAppendingString:@".plist"]];
        NSString *hfile = [bfile stringByAppendingString:@".sha256"];
        if (![fm fileExistsAtPath:bfile]) {
            if (![orig writeToFile:bfile atomically:YES] ||
                ![sha256Hex(orig) writeToFile:hfile atomically:YES encoding:NSUTF8StringEncoding error:nil]) {
                fprintf(stderr, "failed writing AuthDB backup %s\n", bfile.UTF8String);
                return 1;
            }
        }
        NSMutableDictionary *dict = [NSPropertyListSerialization propertyListWithData:orig options:NSPropertyListMutableContainersAndLeaves format:NULL error:nil];
        NSMutableArray *mechs = dict[@"mechanisms"];
        if (![mechs isKindOfClass:[NSMutableArray class]]) continue;
        if (![mechs containsObject:kMechEntry]) {
            NSUInteger idx = [mechs indexOfObject:@"loginwindow:login"];
            if (idx == NSNotFound) idx = [mechs indexOfObject:@"authenticate"];
            if (idx == NSNotFound) idx = 0;
            [mechs insertObject:kMechEntry atIndex:idx];
            NSData *updated = [NSPropertyListSerialization dataWithPropertyList:dict format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
            if (!updated || !writeAuthRight(right, updated)) {
                fprintf(stderr, "failed writing AuthDB %s\n", right.UTF8String);
                return 1;
            }
        }
    }
    printf("[OK] Enabled Tb321fuUnlockPlugin in AuthDB (SHA-256 backup saved under %s)\n", TB_UNLOCK_BACKUP_DIR);
    return 0;
}

static int restoreAuthDb(void) {
    if (geteuid() != 0) { fprintf(stderr, "root required\n"); return 1; }
    NSString *bdir = @TB_UNLOCK_BACKUP_DIR;
    for (NSString *right in @[@"system.login.console", @"system.login.screensaver"]) {
        NSString *bfile = [bdir stringByAppendingPathComponent:[right stringByAppendingString:@".plist"]];
        NSString *hfile = [bfile stringByAppendingString:@".sha256"];
        NSData *orig = [NSData dataWithContentsOfFile:bfile];
        NSString *wantHash = [[NSString stringWithContentsOfFile:hfile encoding:NSUTF8StringEncoding error:nil]
                              stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
        if (!orig || !wantHash || ![sha256Hex(orig) isEqualToString:wantHash]) {
            // Safe fallback: strip our mechanism entry directly from live AuthDB.
            NSData *live = readAuthRight(right);
            NSMutableDictionary *dict = live ? [NSPropertyListSerialization propertyListWithData:live options:NSPropertyListMutableContainersAndLeaves format:NULL error:nil] : nil;
            NSMutableArray *mechs = dict[@"mechanisms"];
            if ([mechs isKindOfClass:[NSMutableArray class]] && [mechs containsObject:kMechEntry]) {
                [mechs removeObject:kMechEntry];
                NSData *updated = [NSPropertyListSerialization dataWithPropertyList:dict format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
                if (updated) (void)writeAuthRight(right, updated);
            }
            continue;
        }
        if (!writeAuthRight(right, orig)) {
            fprintf(stderr, "failed restoring AuthDB %s\n", right.UTF8String);
            return 1;
        }
    }
    printf("[OK] Restored original macOS AuthDB (Tb321fuUnlockPlugin disarmed)\n");
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr,
                "usage: tb321fu-unlock-ctl <status|set-pin <user>|set-pattern <user>|clear|install|enable|disable|restore-authdb>\n");
            return 2;
        }
        if (!strcmp(argv[1], "status")) {
            TbUnlockIpcReq req = {};
            TbUnlockIpcResp resp = {};
            req.op = TB_UIPC_STATUS;
            bool up = sendRpc(&req, &resp);
            bool installed = [[NSFileManager defaultManager] fileExistsAtPath:kPluginDst];
            NSData *con = readAuthRight(@"system.login.console");
            NSString *conStr = con ? [[NSString alloc] initWithData:con encoding:NSUTF8StringEncoding] : @"";
            bool armed = [conStr containsString:kMechEntry];
            printf("daemon=%d status=%d configured=%u kind=%u fails=%u lockout_rem=%llu plugin_installed=%d authdb_armed=%d%s%s\n",
                   up ? 1 : 0, resp.status, resp.configured, resp.kind, resp.fail_count,
                   (unsigned long long)resp.lockout_rem, installed ? 1 : 0, armed ? 1 : 0,
                   resp.message[0] ? " msg=" : "", resp.message);
            return 0;
        }
        if ((!strcmp(argv[1], "set-pin") || !strcmp(argv[1], "set-pattern")) && argc >= 3) {
            if (geteuid() != 0) { fprintf(stderr, "root required\n"); return 1; }
            TbUnlockIpcReq req = {};
            TbUnlockIpcResp resp = {};
            req.op = TB_UIPC_SET;
            req.kind = !strcmp(argv[1], "set-pin") ? TB_UNLOCK_KIND_PIN : TB_UNLOCK_KIND_PATTERN;
            strlcpy(req.username, argv[2], sizeof(req.username));
            char confirm[TB_UNLOCK_MAX_SECRET + 1] = {};
            if (!promptHidden("Account macOS password: ", req.password, sizeof(req.password)) ||
                !promptHidden(req.kind == TB_UNLOCK_KIND_PIN ? "New PIN (4-8 digits): " : "New 3x3 pattern (4-9 unique digits 1-9): ",
                              req.secret, sizeof(req.secret)) ||
                !promptHidden("Confirm: ", confirm, sizeof(confirm))) {
                tb_unlock_wipe(&req, sizeof(req));
                tb_unlock_wipe(confirm, sizeof(confirm));
                return 1;
            }
            if (strcmp(req.secret, confirm) != 0) {
                fprintf(stderr, "Mismatch\n");
                tb_unlock_wipe(&req, sizeof(req));
                tb_unlock_wipe(confirm, sizeof(confirm));
                return 1;
            }
            tb_unlock_wipe(confirm, sizeof(confirm));
            bool ok = sendRpc(&req, &resp);
            tb_unlock_wipe(&req, sizeof(req));
            if (!ok || resp.status != 0) {
                fprintf(stderr, "Failed (%d): %s\n", resp.status, resp.message);
                return 1;
            }
            printf("[OK] Encrypted vault saved for %s\n", argv[2]);
            return 0;
        }
        if (!strcmp(argv[1], "clear")) {
            TbUnlockIpcReq req = {};
            TbUnlockIpcResp resp = {};
            req.op = TB_UIPC_CLEAR;
            return (sendRpc(&req, &resp) && resp.status == 0) ? 0 : 1;
        }
        if (!strcmp(argv[1], "install")) return installPlugin();
        if (!strcmp(argv[1], "enable")) return enableAuthDb();
        if (!strcmp(argv[1], "disable") || !strcmp(argv[1], "restore-authdb")) return restoreAuthDb();
        fprintf(stderr, "Unknown command: %s\n", argv[1]);
        return 2;
    }
}
