// SPDX-License-Identifier: BSD-2-Clause-Patent
// Kernel BSD vnode firmware reader for TB321FU macOS 27.3:
//   1) sheng_fw_open / sheng_fw_read / sheng_fw_close (ADSP /private/var/ngpu/firmware/lpass/*.mbn)
//   2) tb321fu_bt_fw_read / tb321fu_bt_fw_release (QcaBluetooth /private/var/ngpu/firmware/qca/*)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/errno.h>
#include <IOKit/IOLib.h>
#include <libkern/crypto/sha2.h>
#include <string.h>

typedef struct {
    vnode_t vp;
    uint64_t size;
} TbFwHandle;

int sheng_fw_open(const char *path, void **handle, uint64_t *size)
{
    if (!path || !handle || !size) return EINVAL;
    *handle = NULL;
    *size = 0;
    vnode_t root = vfs_rootvnode();
    if (!root) return EAGAIN;
    vnode_put(root);

    vnode_t vp = NULLVP;
    vfs_context_t ctx = vfs_context_kernel();
    int err = vnode_open(path, FREAD, 0, 0, &vp, ctx);
    if (err) return err;

    struct vnode_attr attr;
    VATTR_INIT(&attr);
    VATTR_WANTED(&attr, va_data_size);
    err = vnode_getattr(vp, &attr, ctx);
    if (!err && (vnode_vtype(vp) != VREG || !VATTR_IS_SUPPORTED(&attr, va_data_size) || attr.va_data_size == 0))
        err = EFTYPE;
    if (err) {
        vnode_close(vp, FREAD, ctx);
        return err;
    }

    TbFwHandle *h = (TbFwHandle *)IOMallocData(sizeof(*h));
    if (!h) {
        vnode_close(vp, FREAD, ctx);
        return ENOMEM;
    }
    h->vp = vp;
    h->size = attr.va_data_size;
    *handle = h;
    *size = h->size;
    return 0;
}

int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length)
{
    TbFwHandle *h = (TbFwHandle *)handle;
    if (!h || !h->vp || !to) return EINVAL;
    if (!length) return 0;
    if (offset > h->size || length > h->size - offset || length > (size_t)INT_MAX) return EINVAL;

    vfs_context_t ctx = vfs_context_kernel();
    int resid = (int)length;
    int err = vn_rdwr(UIO_READ, h->vp, (caddr_t)to, (int)length, (off_t)offset,
                      UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid,
                      vfs_context_proc(ctx));
    if (!err && resid) err = EIO;
    return err;
}

void sheng_fw_close(void *handle)
{
    TbFwHandle *h = (TbFwHandle *)handle;
    if (!h) return;
    if (h->vp) {
        vfs_context_t ctx = vfs_context_kernel();
        vnode_close(h->vp, FREAD, ctx);
    }
    IOFreeData(h, sizeof(*h));
}

static const struct {
    const char *base;
    const char *path;
    size_t length;
    uint8_t digest[32];
} kBtStock[] = {
    {
        "hmtbtfw20.tlv",
        "/private/var/ngpu/firmware/qca/hmtbtfw20.tlv",
        265528u,
        {
            0xb4, 0xe7, 0xf6, 0x1e, 0x7d, 0xd0, 0x90, 0xe5,
            0x68, 0x11, 0x86, 0x0a, 0x77, 0x81, 0xff, 0x3b,
            0x0c, 0xe8, 0xe8, 0x7c, 0xc0, 0x48, 0x0f, 0xea,
            0xab, 0x34, 0xbf, 0x4f, 0x61, 0x43, 0x08, 0xc5
        }
    },
    {
        "hmtnv20.bin",
        "/private/var/ngpu/firmware/qca/hmtnv20.bin",
        9492u,
        {
            0x51, 0x3b, 0xef, 0x77, 0x99, 0x8f, 0x23, 0x9b,
            0xe1, 0xec, 0x5e, 0x85, 0x3f, 0x1a, 0x85, 0xf9,
            0x6f, 0x52, 0xb6, 0xd0, 0x24, 0x07, 0x36, 0x85,
            0xf9, 0x29, 0xa3, 0x70, 0x11, 0xe5, 0x5d, 0x4b
        }
    },
};

int tb321fu_bt_fw_read(const char *name, const uint8_t **out_data, size_t *out_size)
{
    if (!name || !out_data || !out_size) return -EINVAL;
    *out_data = NULL;
    *out_size = 0;

    const char *base = name;
    if (!strncmp(base, "qca/", 4)) base += 4;

    unsigned match = 99u;
    for (unsigned i = 0; i < sizeof(kBtStock) / sizeof(kBtStock[0]); ++i) {
        if (!strcmp(base, kBtStock[i].base)) {
            match = i;
            break;
        }
    }
    if (match >= sizeof(kBtStock) / sizeof(kBtStock[0])) return -ENOENT;

    void *h = NULL;
    uint64_t fsz = 0;
    int err = sheng_fw_open(kBtStock[match].path, &h, &fsz);
    if (err) return -err;
    if (fsz != kBtStock[match].length) {
        sheng_fw_close(h);
        return -EFTYPE;
    }

    uint8_t *buf = (uint8_t *)IOMallocData(kBtStock[match].length);
    if (!buf) {
        sheng_fw_close(h);
        return -ENOMEM;
    }
    err = sheng_fw_read(h, 0, buf, kBtStock[match].length);
    sheng_fw_close(h);
    if (err) {
        IOFreeData(buf, kBtStock[match].length);
        return -err;
    }

    SHA256_CTX sha;
    uint8_t digest[32];
    SHA256_Init(&sha);
    SHA256_Update(&sha, buf, (unsigned int)kBtStock[match].length);
    SHA256_Final(digest, &sha);
    if (memcmp(digest, kBtStock[match].digest, sizeof(digest)) != 0) {
        IOFreeData(buf, kBtStock[match].length);
        return -EIO;
    }

    *out_data = buf;
    *out_size = kBtStock[match].length;
    return 0;
}

void tb321fu_bt_fw_release(const uint8_t *data, size_t size)
{
    if (data && size) IOFreeData((void *)data, size);
}
