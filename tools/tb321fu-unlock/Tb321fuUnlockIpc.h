// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared IPC wire structs between tb321fu-unlockd, Tb321fuUnlockPlugin.bundle, and tb321fu-unlock-ctl.
#pragma once
#include <stdint.h>
#include "Tb321fuUnlockCore.h"

#define TB_UNLOCK_SOCK_PATH   "/private/var/run/org.tb321fu.unlock.sock"
#define TB_UNLOCK_DB_DIR      "/private/var/db/tb321fu-unlock"
#define TB_UNLOCK_VAULT_PATH  "/private/var/db/tb321fu-unlock/vault.bin"
#define TB_UNLOCK_BACKUP_DIR  "/private/var/db/tb321fu-unlock/authdb-backup"

typedef enum {
    TB_UIPC_STATUS = 1,
    TB_UIPC_SET = 2,
    TB_UIPC_CLEAR = 3,
    TB_UIPC_VERIFY = 4,
    TB_UIPC_LOCK_ENTER = 5,
    TB_UIPC_LOCK_EXIT = 6,
} TbUnlockIpcOp;

typedef struct {
    uint32_t op;
    uint32_t kind;
    char secret[TB_UNLOCK_MAX_SECRET + 1];
    char username[TB_UNLOCK_MAX_USER + 1];
    char password[TB_UNLOCK_MAX_PASS + 1];
} TbUnlockIpcReq;

typedef struct {
    int32_t status;           // 0=ok, 1=wrong, 2=locked, <0=error
    uint32_t configured;      // 0/1
    uint32_t kind;            // TbUnlockKind
    uint32_t fail_count;
    uint64_t lockout_rem;
    char username[TB_UNLOCK_MAX_USER + 1];
    char password[TB_UNLOCK_MAX_PASS + 1];
    char message[128];
} TbUnlockIpcResp;
