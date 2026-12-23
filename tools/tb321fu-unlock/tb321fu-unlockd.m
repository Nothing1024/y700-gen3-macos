// SPDX-License-Identifier: BSD-2-Clause-Patent
// tb321fu-unlockd: root daemon managing TB321FU PIN/Pattern encrypted credential vault,
// anti-bruteforce lockout persistence, LOCAL_PEERCRED/getpeereid access control, and
// lockscreen Direct-Touch mode override.
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <os/log.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "Tb321fuUnlockIpc.h"

static os_log_t gLog;
static uid_t gSecAgentUid = (uid_t)-1;
static gid_t gSecAgentGid = (gid_t)-1;
static bool gSavedTouchValid = false;
static int gSavedTouchMode = 0;
static uint32_t gMemFailCount = 0;
static uint64_t gMemLockoutUntil = 0;

static void resolveSecAgentUid(void) {
    if (gSecAgentUid != (uid_t)-1) return;
    struct passwd *pw = getpwnam("_securityagent");
    if (pw) {
        gSecAgentUid = pw->pw_uid;
        gSecAgentGid = pw->pw_gid;
    }
}

static bool peerCanAuth(uid_t euid) {
    if (euid == 0) return true;
    resolveSecAgentUid();
    return gSecAgentUid != (uid_t)-1 && euid == gSecAgentUid;
}

static bool readFull(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

static bool writeFull(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = write(fd, p + sent, n - sent);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        sent += (size_t)w;
    }
    return true;
}

static int atomicWriteVault(const uint8_t *buf, size_t len) {
    (void)mkdir(TB_UNLOCK_DB_DIR, 0700);
    (void)chmod(TB_UNLOCK_DB_DIR, 0700);
    const char *tmp = TB_UNLOCK_VAULT_PATH ".tmp";
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    bool ok = writeFull(fd, buf, len) && fsync(fd) == 0;
    close(fd);
    if (!ok) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, TB_UNLOCK_VAULT_PATH) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

static ssize_t readVault(uint8_t *buf, size_t cap) {
    int fd = open(TB_UNLOCK_VAULT_PATH, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (size_t)st.st_size > cap) {
        close(fd);
        return -1;
    }
    bool ok = readFull(fd, buf, (size_t)st.st_size);
    close(fd);
    return ok ? (ssize_t)st.st_size : -1;
}

static void handleClient(int fd) {
    uid_t euid = (uid_t)-1;
    gid_t egid = (gid_t)-1;
    if (getpeereid(fd, &euid, &egid) != 0) return;
    // Enforce ACL BEFORE reading so unprivileged local peers cannot stall the accept loop.
    if (!peerCanAuth(euid)) return;

    TbUnlockIpcReq req;
    TbUnlockIpcResp resp;
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    if (!readFull(fd, &req, sizeof(req))) return;
    req.secret[TB_UNLOCK_MAX_SECRET] = '\0';
    req.username[TB_UNLOCK_MAX_USER] = '\0';
    req.password[TB_UNLOCK_MAX_PASS] = '\0';

    time_t rawNow = time(NULL);
    const uint64_t nowSec = (rawNow > 0) ? (uint64_t)rawNow : 1ULL;
    uint8_t vault[1024];

    switch (req.op) {
        case TB_UIPC_STATUS: {
            if (!peerCanAuth(euid)) {
                resp.status = -EPERM;
                strlcpy(resp.message, "permission denied", sizeof(resp.message));
                break;
            }
            ssize_t vl = readVault(vault, sizeof(vault));
            if (vl >= (ssize_t)sizeof(TbUnlockVaultHeader)) {
                TbUnlockVaultHeader hdr;
                memcpy(&hdr, vault, sizeof(hdr));
                if (memcmp(hdr.magic, TB_UNLOCK_MAGIC, 8) == 0 && hdr.version == TB_UNLOCK_VERSION) {
                    resp.configured = 1;
                    resp.kind = hdr.kind;
                    resp.fail_count = hdr.fail_count;
                    resp.lockout_rem = tb_unlock_remaining_lockout(&hdr, nowSec);
                }
            }
            resp.status = 0;
            break;
        }
        case TB_UIPC_SET: {
            if (euid != 0) {
                resp.status = -EPERM;
                strlcpy(resp.message, "root required", sizeof(resp.message));
                break;
            }
            size_t vlen = 0;
            int rc = tb_unlock_seal((TbUnlockKind)req.kind, req.secret, req.username, req.password,
                                    TB_UNLOCK_PBKDF_ITER, vault, sizeof(vault), &vlen);
            if (rc != 0) {
                resp.status = rc;
                strlcpy(resp.message, "invalid secret or credentials", sizeof(resp.message));
            } else if (atomicWriteVault(vault, vlen) != 0) {
                resp.status = -EIO;
                strlcpy(resp.message, "failed to persist vault", sizeof(resp.message));
            } else {
                resp.status = 0;
                resp.configured = 1;
                resp.kind = req.kind;
                strlcpy(resp.message, "vault sealed", sizeof(resp.message));
                os_log(gLog, "vault sealed kind=%u by uid=%u", req.kind, euid);
            }
            break;
        }
        case TB_UIPC_CLEAR: {
            if (euid != 0) {
                resp.status = -EPERM;
                strlcpy(resp.message, "root required", sizeof(resp.message));
                break;
            }
            (void)unlink(TB_UNLOCK_VAULT_PATH);
            resp.status = 0;
            strlcpy(resp.message, "vault cleared", sizeof(resp.message));
            os_log(gLog, "vault cleared by uid=%u", euid);
            break;
        }
        case TB_UIPC_VERIFY: {
            if (!peerCanAuth(euid)) {
                resp.status = -EPERM;
                strlcpy(resp.message, "permission denied", sizeof(resp.message));
                break;
            }
            ssize_t vl = readVault(vault, sizeof(vault));
            if (vl < (ssize_t)sizeof(TbUnlockVaultHeader)) {
                resp.status = -ENOENT;
                strlcpy(resp.message, "vault not configured", sizeof(resp.message));
                break;
            }
            // Merge in-memory lockout floor in case previous vault write failed.
            TbUnlockVaultHeader preHdr;
            memcpy(&preHdr, vault, sizeof(preHdr));
            if (gMemFailCount > preHdr.fail_count) preHdr.fail_count = gMemFailCount;
            if (gMemLockoutUntil > preHdr.lockout_until) preHdr.lockout_until = gMemLockoutUntil;
            memcpy(vault, &preHdr, sizeof(preHdr));

            uint64_t rem = 0;
            int rc = tb_unlock_verify(vault, (size_t)vl, req.secret, nowSec,
                                      resp.username, sizeof(resp.username),
                                      resp.password, sizeof(resp.password), &rem);
            TbUnlockVaultHeader hdr;
            memcpy(&hdr, vault, sizeof(hdr));
            resp.configured = 1;
            resp.kind = hdr.kind;
            resp.fail_count = hdr.fail_count;
            resp.lockout_rem = rem;
            resp.status = rc;
            if (rc == 0) {
                gMemFailCount = 0;
                gMemLockoutUntil = 0;
                if (atomicWriteVault(vault, (size_t)vl) != 0) {
                    os_log_error(gLog, "failed to persist unlocked vault reset");
                }
            } else if (rc == 1) {
                gMemFailCount = hdr.fail_count;
                gMemLockoutUntil = hdr.lockout_until;
                if (atomicWriteVault(vault, (size_t)vl) != 0) {
                    os_log_error(gLog, "failed to persist fail_count=%u (in-memory floor active)", hdr.fail_count);
                }
            }
            if (rc == 0) strlcpy(resp.message, "unlocked", sizeof(resp.message));
            else if (rc == 1) strlcpy(resp.message, "wrong secret", sizeof(resp.message));
            else if (rc == 2) strlcpy(resp.message, "locked out", sizeof(resp.message));
            else strlcpy(resp.message, "vault error", sizeof(resp.message));
            break;
        }
        case TB_UIPC_LOCK_ENTER: {
            if (!peerCanAuth(euid)) { resp.status = -EPERM; break; }
            int cur = 0;
            size_t sz = sizeof(cur);
            if (!gSavedTouchValid && sysctlbyname("kern.tb321fu.touch_mode", &cur, &sz, NULL, 0) == 0) {
                gSavedTouchMode = cur;
                gSavedTouchValid = true;
            }
            int direct = 0;
            (void)sysctlbyname("kern.tb321fu.touch_mode", NULL, NULL, &direct, sizeof(direct));
            resp.status = 0;
            break;
        }
        case TB_UIPC_LOCK_EXIT: {
            if (!peerCanAuth(euid)) { resp.status = -EPERM; break; }
            if (gSavedTouchValid) {
                int restore = gSavedTouchMode;
                (void)sysctlbyname("kern.tb321fu.touch_mode", NULL, NULL, &restore, sizeof(restore));
                gSavedTouchValid = false;
            }
            resp.status = 0;
            break;
        }
        default:
            resp.status = -EINVAL;
            break;
    }

    (void)writeFull(fd, &resp, sizeof(resp));
    tb_unlock_wipe(&req, sizeof(req));
    tb_unlock_wipe(&resp, sizeof(resp));
    tb_unlock_wipe(vault, sizeof(vault));
}

int main(int argc, const char **argv) {
    (void)argc; (void)argv;
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        gLog = os_log_create("com.tb321fu.unlockd", "daemon");
        resolveSecAgentUid();

        (void)unlink(TB_UNLOCK_SOCK_PATH);
        int srv = socket(AF_UNIX, SOCK_STREAM, 0);
        if (srv < 0) {
            os_log_error(gLog, "socket failed: %{errno}d", errno);
            return 1;
        }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strlcpy(addr.sun_path, TB_UNLOCK_SOCK_PATH, sizeof(addr.sun_path));
        if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            os_log_error(gLog, "bind failed: %{errno}d", errno);
            close(srv);
            return 1;
        }
        // Restrict socket to root:_securityagent (0660) when _securityagent group is resolvable;
        // fallback 0666 still enforces immediate pre-read getpeereid() ACL.
        if (gSecAgentGid != (gid_t)-1 && chown(TB_UNLOCK_SOCK_PATH, 0, gSecAgentGid) == 0) {
            (void)chmod(TB_UNLOCK_SOCK_PATH, 0660);
        } else {
            (void)chmod(TB_UNLOCK_SOCK_PATH, 0666);
        }
        if (listen(srv, 16) != 0) {
            os_log_error(gLog, "listen failed: %{errno}d", errno);
            close(srv);
            return 1;
        }
        os_log(gLog, "tb321fu-unlockd listening on %{public}s (secagent_uid=%d)",
               TB_UNLOCK_SOCK_PATH, (int)gSecAgentUid);

        for (;;) {
            int cfd = accept(srv, NULL, NULL);
            if (cfd < 0) {
                if (errno == EINTR) continue;
                usleep(50000);
                continue;
            }
            struct timeval tv = { 5, 0 };
            setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
            handleClient(cfd);
            close(cfd);
        }
    }
    return 0;
}
