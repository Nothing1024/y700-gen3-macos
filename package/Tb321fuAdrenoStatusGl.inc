/* SPDX-License-Identifier: MIT OR BSD-2-Clause-Patent */
/* TB321FU Wave 0.5 Phase B: Read-only 'STAT' fence/status page, OpenGL-over-Metal
 * IOAccelSurface broker (adapted from UniXNU/drivers/Adreno740/NativeAdrenoPublish.cpp, MIT),
 * and honest PCI-style Qualcomm Adreno 750v2 IDs. */

enum : UInt32 {
    NativeAdrenoGlSurfaceOpenType0 = 0,
    NativeAdrenoGlSurfaceOpenType2 = 0x20,
    NativeAdrenoGlSelGetState = 2,
    NativeAdrenoGlSelSetShapeBacking = 6,
    NativeAdrenoGlSelSetIdMode = 7,
    NativeAdrenoGlSelSetScale = 8,
    NativeAdrenoGlSelSetShape = 9,
    NativeAdrenoGlSelFlush = 10,
    NativeAdrenoGlSelControl = 16,
    NativeAdrenoGlSelSetShapeBackingLen = 17,
    NativeAdrenoGlSelBrokerQuery = 20,
    NativeAdrenoGlSelBrokerRegPorts = 21,
    NativeAdrenoGlSelBrokerUnreg = 22,
    NativeAdrenoGlControlGetIOSurfacePort = 0x14,
};

namespace {
IOBufferMemoryDescriptor *gStatusPage = nullptr;
NativeAdrenoSharedStatus *gStatusLine = nullptr;
IOSimpleLock *gStatusLock = nullptr;
bool gStatusPageEnabled = false;

struct GlSurfaceEntry {
    bool inUse;
    task_t task;
    uint32_t sid;
    uint32_t width;
    uint32_t height;
    uint32_t flags;
    uint64_t drawableMode;
    uint32_t accelRefs;
    bool drawableReg;
    uint64_t regGen;
    const void *brokerClient;
    OSObject *bufObjs[2];
};

enum { kMaxGlSurfaces = 64, kMaxGlSurfacesPerTask = 16 };
IOLock *gGlSurfaceLock = nullptr;
uint64_t gGlSurfaceNextGen = 1;
GlSurfaceEntry gGlSurfaces[kMaxGlSurfaces] = {};

static GlSurfaceEntry *glFindEntryLocked(task_t task, uint32_t sid, bool create)
{
    GlSurfaceEntry *freeSlot = nullptr;
    unsigned taskCount = 0;
    for (unsigned i = 0; i < kMaxGlSurfaces; ++i) {
        GlSurfaceEntry &e = gGlSurfaces[i];
        if (e.inUse) {
            if (e.task == task) {
                if (e.sid == sid) return &e;
                ++taskCount;
            }
        } else if (!freeSlot) {
            freeSlot = &e;
        }
    }
    if (create && freeSlot && taskCount < kMaxGlSurfacesPerTask) {
        memset(freeSlot, 0, sizeof(*freeSlot));
        freeSlot->inUse = true;
        freeSlot->task = task;
        freeSlot->sid = sid;
        return freeSlot;
    }
    return nullptr;
}
} // namespace
