// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU Clean-Room UUID-Preserving PII-Redacting Diagnostic Collector.
// Zero Python/CLT dependencies on macOS 27.3; safe to invoke from Tb321fuStatus.app or CLI.

#import <Foundation/Foundation.h>
#import <CommonCrypto/CommonDigest.h>
#include <sys/sysctl.h>

static NSString *
sha256_prefix8(NSString *salt, NSString *value)
{
    NSString *joined = [NSString stringWithFormat:@"%@:%@", salt, [value lowercaseString]];
    NSData *data = [joined dataUsingEncoding:NSUTF8StringEncoding];
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
    return [NSString stringWithFormat:@"%02x%02x%02x%02x", digest[0], digest[1], digest[2], digest[3]];
}

static NSString *
redact_text(NSString *input, NSString *serialNumber, NSString *salt)
{
    if (!input) return @"";
    NSMutableString *out = [input mutableCopy];

    // 1. Redact device serial number if provided.
    if (serialNumber.length >= 4) {
        [out replaceOccurrencesOfString:serialNumber
                             withString:@"<REDACTED-SERIAL>"
                                options:NSCaseInsensitiveSearch
                                  range:NSMakeRange(0, out.length)];
    }

    // 2. Redact diagd bearer token parameters.
    {
        NSRegularExpression *re = [NSRegularExpression
            regularExpressionWithPattern:@"(tb321fu-diagd-token=)([^\\s\"',]+)"
                                 options:NSRegularExpressionCaseInsensitive
                                   error:nil];
        [re replaceMatchesInString:out options:0 range:NSMakeRange(0, out.length)
                      withTemplate:@"$1<REDACTED-TOKEN>"];
    }

    // 3. Pseudonymize RFC-4122 UUIDs deterministically within one bundle so log correlation survives.
    {
        NSRegularExpression *re = [NSRegularExpression
            regularExpressionWithPattern:@"\\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\b"
                                 options:0
                                   error:nil];
        NSArray<NSTextCheckingResult *> *matches = [re matchesInString:out options:0 range:NSMakeRange(0, out.length)];
        for (NSTextCheckingResult *m in [matches reverseObjectEnumerator]) {
            NSString *raw = [out substringWithRange:m.range];
            NSString *tag = [NSString stringWithFormat:@"UUID-%@", sha256_prefix8(salt, raw)];
            [out replaceCharactersInRange:m.range withString:tag];
        }
    }

    // 4. Redact email / Apple ID strings.
    {
        NSRegularExpression *re = [NSRegularExpression
            regularExpressionWithPattern:@"\\b[A-Za-z0-9._%+\\-]+@[A-Za-z0-9.\\-]+\\.[A-Za-z]{2,}\\b"
                                 options:0
                                   error:nil];
        [re replaceMatchesInString:out options:0 range:NSMakeRange(0, out.length)
                      withTemplate:@"<REDACTED-EMAIL>"];
    }

    // 5. Redact MAC addresses.
    {
        NSRegularExpression *re = [NSRegularExpression
            regularExpressionWithPattern:@"\\b(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}\\b"
                                 options:0
                                   error:nil];
        [re replaceMatchesInString:out options:0 range:NSMakeRange(0, out.length)
                      withTemplate:@"<REDACTED-MAC>"];
    }

    // 6. Redact Wi-Fi SSID values in key=value / key: value forms.
    {
        NSRegularExpression *re = [NSRegularExpression
            regularExpressionWithPattern:@"((?:BSSID|SSID)\\s*[:=]\\s*)([^\\r\\n,;]+)"
                                 options:NSRegularExpressionCaseInsensitive
                                   error:nil];
        [re replaceMatchesInString:out options:0 range:NSMakeRange(0, out.length)
                      withTemplate:@"$1<REDACTED-SSID>"];
    }

    // 7. Redact non-local IPv4 addresses (preserve 127.0.0.1 and 192.168.73.* USB diagnostic net).
    {
        NSRegularExpression *re = [NSRegularExpression
            regularExpressionWithPattern:@"\\b(?:(?:25[0-5]|2[0-4]\\d|1\\d\\d|[1-9]?\\d)\\.){3}(?:25[0-5]|2[0-4]\\d|1\\d\\d|[1-9]?\\d)\\b"
                                 options:0
                                   error:nil];
        NSArray<NSTextCheckingResult *> *matches = [re matchesInString:out options:0 range:NSMakeRange(0, out.length)];
        for (NSTextCheckingResult *m in [matches reverseObjectEnumerator]) {
            NSString *ip = [out substringWithRange:m.range];
            if ([ip isEqualToString:@"127.0.0.1"] || [ip hasPrefix:@"192.168.73."] ||
                [ip isEqualToString:@"0.0.0.0"] || [ip isEqualToString:@"255.255.255.255"]) {
                continue;
            }
            [out replaceCharactersInRange:m.range withString:@"<REDACTED-IP>"];
        }
    }

    // 8. Redact global unicast (2000::/3) and ULA (fc00::/7) IPv6 addresses.
    {
        NSRegularExpression *re = [NSRegularExpression
            regularExpressionWithPattern:@"\\b(?:[23][0-9a-fA-F]{3}|[fF][cCdD][0-9a-fA-F]{2}):[0-9a-fA-F:]{2,35}\\b"
                                 options:0
                                   error:nil];
        [re replaceMatchesInString:out options:0 range:NSMakeRange(0, out.length)
                      withTemplate:@"<REDACTED-IPV6>"];
    }

    return out;
}

static NSString *
sysctl_string(const char *name)
{
    for (int attempt = 0; attempt < 2; ++attempt) {
        size_t len = 0;
        if (sysctlbyname(name, NULL, &len, NULL, 0) != 0 || len == 0 || len > (128u << 10)) {
            return @"(unavailable)";
        }
        size_t cap = len + 4096u;
        if (cap > (192u << 10)) {
            cap = (192u << 10);
        }
        char *buf = (char *)calloc(1, cap + 1);
        if (!buf) return @"(oom)";
        size_t actual = cap;
        int rc = sysctlbyname(name, buf, &actual, NULL, 0);
        if (rc == 0) {
            if (actual > cap) actual = cap;
            buf[actual] = '\0';
            NSString *s = [NSString stringWithUTF8String:buf] ?: @"";
            free(buf);
            return s;
        }
        int err = errno;
        free(buf);
        if (err != ENOMEM) {
            return @"(unavailable)";
        }
    }
    return @"(unavailable)";
}

static NSString *
run_cmd_capture(NSString *launchPath, NSArray<NSString *> *args)
{
    NSTask *t = [[NSTask alloc] init];
    t.launchPath = launchPath;
    t.arguments = args;
    NSPipe *p = [NSPipe pipe];
    t.standardOutput = p;
    t.standardError = p;
    if (![t launchAndReturnError:nil]) {
        return @"(failed to launch)\n";
    }
    NSData *d = [[p fileHandleForReading] readDataToEndOfFile];
    [t waitUntilExit];
    return [[NSString alloc] initWithData:(d ?: [NSData data]) encoding:NSUTF8StringEncoding] ?: @"";
}

int
main(int argc, const char **argv)
{
    @autoreleasepool {
        BOOL redactStdin = NO;
        NSString *serialOverride = nil;
        NSString *outPath = nil;
        for (int i = 1; i < argc; ++i) {
            if (strcmp(argv[i], "--redact-stdin") == 0) {
                redactStdin = YES;
            } else if (strcmp(argv[i], "--serial") == 0 && i + 1 < argc) {
                serialOverride = [NSString stringWithUTF8String:argv[++i]];
            } else if (strcmp(argv[i], "--output") == 0 && i + 1 < argc) {
                outPath = [NSString stringWithUTF8String:argv[++i]];
            }
        }

        NSString *salt = [[NSUUID UUID] UUIDString];
        if (redactStdin) {
            NSData *inData = [[NSFileHandle fileHandleWithStandardInput] readDataToEndOfFile];
            NSString *inStr = [[NSString alloc] initWithData:(inData ?: [NSData data]) encoding:NSUTF8StringEncoding] ?: @"";
            NSString *redacted = redact_text(inStr, serialOverride ?: @"", salt);
            fputs(redacted.UTF8String, stdout);
            return 0;
        }

        NSString *serial = serialOverride;
        if (!serial.length) {
            NSString *ioregSn = run_cmd_capture(@"/usr/sbin/ioreg", @[@"-rd1", @"-c", @"IOPlatformExpertDevice"]);
            NSRegularExpression *snRe = [NSRegularExpression
                regularExpressionWithPattern:@"\"IOPlatformSerialNumber\"\\s*=\\s*\"([^\"]+)\""
                                     options:0
                                       error:nil];
            NSTextCheckingResult *m = [snRe firstMatchInString:ioregSn options:0 range:NSMakeRange(0, ioregSn.length)];
            if (m && m.numberOfRanges > 1) {
                serial = [ioregSn substringWithRange:[m rangeAtIndex:1]];
            }
        }

        NSMutableString *report = [NSMutableString string];
        [report appendString:@"=== TB321FU Redacted Diagnostic Bundle ===\n"];
        [report appendFormat:@"osversion: %@\n", sysctl_string("kern.osversion")];
        [report appendFormat:@"build_id: %@\n", sysctl_string("kern.tb321fu.build_id")];
        [report appendFormat:@"bootargs: %@\n\n", sysctl_string("kern.bootargs")];
        [report appendString:@"--- bootguard ---\n"];
        [report appendString:([NSString stringWithContentsOfFile:@"/Users/Shared/tb321fu-bootguard.json"
                                                        encoding:NSUTF8StringEncoding
                                                           error:nil] ?: @"(none)\n")];
        [report appendString:@"\n--- telemetry_json ---\n"];
        [report appendString:sysctl_string("kern.tb321fu.telemetry_json")];
        [report appendString:@"\n\n--- perf ---\n"];
        [report appendString:sysctl_string("kern.tb321fu.perf")];
        [report appendString:@"\n--- GPU & Battery IORegistry ---\n"];
        [report appendString:run_cmd_capture(@"/usr/sbin/ioreg", @[@"-r", @"-c", @"IOAccelerator", @"-d", @"2"])];
        [report appendString:run_cmd_capture(@"/usr/sbin/ioreg", @[@"-r", @"-c", @"Tb321fuBattery", @"-d", @"3"])];
        [report appendString:@"\n--- Memory & Disk ---\n"];
        [report appendString:run_cmd_capture(@"/usr/bin/vm_stat", @[])];
        [report appendString:run_cmd_capture(@"/bin/df", @[@"-h"])];

        NSString *redacted = redact_text(report, serial ?: @"", salt);
        if (!outPath) {
            NSDateFormatter *df = [[NSDateFormatter alloc] init];
            df.dateFormat = @"yyyyMMdd-HHmmss";
            outPath = [NSString stringWithFormat:@"/Users/Shared/tb321fu-diag-%@.txt", [df stringFromDate:[NSDate date]]];
        }
        NSError *err = nil;
        if (![redacted writeToFile:outPath atomically:YES encoding:NSUTF8StringEncoding error:&err]) {
            fprintf(stderr, "tb321fu-collect-diag: write failed: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        printf("%s\n", outPath.UTF8String);
        return 0;
    }
}
