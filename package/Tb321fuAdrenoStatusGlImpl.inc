/* SPDX-License-Identifier: MIT OR BSD-2-Clause-Patent */
/* TB321FU Wave 0.5 Phase B: AGXDeviceUserClient GL surface broker methods & 'STAT' update.
 * Adapted from UniXNU/drivers/Adreno740/NativeAdrenoPublish.cpp (MIT).
 * Included by NativeAdrenoPublish.cpp right before native_adreno_new_user_client(). */

extern "C" void native_adreno_hwsched_status_update(
    uint32_t submitted, uint32_t retired, uint32_t fault_epoch,
    bool irq_retire, bool poisoned)
{
    if (!__atomic_load_n(&gStatusPageEnabled, __ATOMIC_ACQUIRE)) return;
    NativeAdrenoSharedStatus *p = __atomic_load_n(&gStatusLine, __ATOMIC_ACQUIRE);
    IOSimpleLock *lk = __atomic_load_n(&gStatusLock, __ATOMIC_ACQUIRE);
    if (!p || !lk) return;
    uint32_t flags = 0;
    if (poisoned) flags |= NativeAdrenoStatusPoisoned;
    else if (irq_retire) flags |= NativeAdrenoStatusIrqRetire;
    const uint32_t suspends = uint32_t(g.status.counts().suspends);
    IOInterruptState ist = IOSimpleLockLockDisableInterrupt(lk);
    const uint32_t prevSub = __atomic_load_n(&p->submitted, __ATOMIC_RELAXED);
    const uint32_t prevRet = __atomic_load_n(&p->global_retired, __ATOMIC_RELAXED);
    const uint32_t prevFlt = __atomic_load_n(&p->fault_epoch, __ATOMIC_RELAXED);
    if (int32_t(submitted - prevSub) < 0) submitted = prevSub;
    if (int32_t(retired - prevRet) < 0) retired = prevRet;
    if (int32_t(fault_epoch - prevFlt) < 0) fault_epoch = prevFlt;
    const uint32_t s = __atomic_load_n(&p->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&p->seq, s + 1u, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&p->flags, flags, __ATOMIC_RELAXED);
    __atomic_store_n(&p->submitted, submitted, __ATOMIC_RELAXED);
    __atomic_store_n(&p->global_retired, retired, __ATOMIC_RELAXED);
    __atomic_store_n(&p->ring_retired[0], retired, __ATOMIC_RELAXED);
    __atomic_store_n(&p->ring_retired[1], 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->fault_epoch, fault_epoch, __ATOMIC_RELAXED);
    __atomic_store_n(&p->suspends, suspends, __ATOMIC_RELAXED);
    __atomic_store_n(&p->recovery_epoch, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&p->seq, s + 2u, __ATOMIC_RELEASE);
    IOSimpleLockUnlockEnableInterrupt(lk, ist);
}

static void tb321fuInitStatusPageAndIds(IOService *service, const NativeAdrenoAbiDeviceInfo *info)
{
    unsigned status_page = 1;
    PE_parse_boot_argn("gpu-status-page", &status_page, sizeof(status_page));
    bool enabled = (status_page != 0);
    if (enabled && !gStatusPage) {
        IOBufferMemoryDescriptor *page = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, 4096, 4096);
        if (page) {
            void *bytes = page->getBytesNoCopy();
            if (bytes) {
                memset(bytes, 0, 4096);
                auto *line = static_cast<NativeAdrenoSharedStatus *>(bytes);
                line->magic = NativeAdrenoStatusPageMagic;
                line->version = NativeAdrenoStatusPageVer;
                __atomic_thread_fence(__ATOMIC_RELEASE);
                gStatusPage = page;
                __atomic_store_n(&gStatusLine, line, __ATOMIC_RELEASE);
            } else {
                page->release();
            }
        }
    }
    enabled = enabled && (__atomic_load_n(&gStatusLine, __ATOMIC_ACQUIRE) != nullptr);
    __atomic_store_n(&gStatusPageEnabled, enabled, __ATOMIC_RELEASE);
    NativeAdrenoUserClient::setStatusPageEnabled(enabled);
    static constexpr uint32_t kQualcommVendorId = 0x5143u;
    const uint32_t deviceId = (info && info->chip_id) ? info->chip_id : 0x43051401u;
    if (OSData *vid = OSData::withBytes(&kQualcommVendorId, sizeof(kQualcommVendorId))) {
        service->setProperty("vendor-id", vid);
        vid->release();
    }
    if (OSData *did = OSData::withBytes(&deviceId, sizeof(deviceId))) {
        service->setProperty("device-id", did);
        did->release();
    }
}

void AGXDeviceUserClient::releaseGlSurfaceState()
{
    if (!gGlSurfaceLock) return;
    task_t task = nullptr;
    for (;;) {
        OSObject *toDrop[8];
        unsigned dropCount = 0;
        bool more = false;
        IOLockLock(gGlSurfaceLock);
        glClosed_ = true;
        task_t curTask = owningTask_;
        if (curTask && surfaceSid_) {
            GlSurfaceEntry *e = glFindEntryLocked(curTask, surfaceSid_, false);
            if (e) {
                if (e->accelRefs > 0) --e->accelRefs;
                if (e->accelRefs == 0 && !e->drawableReg) memset(e, 0, sizeof(*e));
            }
            surfaceSid_ = 0;
        }
        if (curTask && glBrokerUsed_) {
            for (unsigned i = 0; i < kMaxGlSurfaces; ++i) {
                GlSurfaceEntry &e = gGlSurfaces[i];
                if (!e.inUse || e.task != curTask || e.brokerClient != this) continue;
                if (dropCount + 2u > 8u) { more = true; break; }
                for (unsigned b = 0; b < 2; ++b) {
                    if (e.bufObjs[b]) toDrop[dropCount++] = e.bufObjs[b];
                    e.bufObjs[b] = nullptr;
                }
                e.drawableReg = false;
                e.regGen = 0;
                e.drawableMode = 0;
                e.brokerClient = nullptr;
                if (e.accelRefs == 0) memset(&e, 0, sizeof(e));
            }
            if (!more) glBrokerUsed_ = false;
        }
        if (!more && curTask) {
            task = curTask;
            owningTask_ = nullptr;
        }
        IOLockUnlock(gGlSurfaceLock);
        for (unsigned i = 0; i < dropCount; ++i) toDrop[i]->release();
        if (!more) break;
    }
    if (task) task_deallocate(task);
}

IOReturn AGXDeviceUserClient::handleGlSurfaceMethod(uint32_t selector, IOExternalMethodArguments *arguments)
{
    if (!arguments || !gGlSurfaceLock) return kIOReturnNotReady;
    if (!owningTask_ || current_task() != owningTask_) return kIOReturnNotPrivileged;
    switch (selector) {
    case NativeAdrenoGlSelGetState:
        if (arguments->scalarOutput && arguments->scalarOutputCount >= 1) {
            arguments->scalarOutput[0] = 1;
            arguments->scalarOutputCount = 1;
        }
        return kIOReturnSuccess;
    case NativeAdrenoGlSelSetIdMode: {
        if (!arguments->scalarInput || arguments->scalarInputCount < 2) return kIOReturnBadArgument;
        const uint32_t sid = uint32_t(arguments->scalarInput[0]);
        const uint32_t flags = uint32_t(arguments->scalarInput[1]);
        if (!sid) return kIOReturnBadArgument;
        IOLockLock(gGlSurfaceLock);
        if (glClosed_) { IOLockUnlock(gGlSurfaceLock); return kIOReturnNotOpen; }
        if (surfaceSid_ == sid) {
            GlSurfaceEntry *cur = glFindEntryLocked(owningTask_, sid, false);
            if (cur) cur->flags = flags;
            IOLockUnlock(gGlSurfaceLock);
            return cur ? kIOReturnSuccess : kIOReturnNotFound;
        }
        GlSurfaceEntry *e = glFindEntryLocked(owningTask_, sid, true);
        if (!e) { IOLockUnlock(gGlSurfaceLock); return kIOReturnNoResources; }
        if (surfaceSid_) {
            GlSurfaceEntry *prev = glFindEntryLocked(owningTask_, surfaceSid_, false);
            if (prev) {
                if (prev->accelRefs > 0) --prev->accelRefs;
                if (prev->accelRefs == 0 && !prev->drawableReg) memset(prev, 0, sizeof(*prev));
            }
        }
        ++e->accelRefs;
        surfaceSid_ = sid;
        e->flags = flags;
        IOLockUnlock(gGlSurfaceLock);
        return kIOReturnSuccess;
    }
    case NativeAdrenoGlSelSetScale:
    case NativeAdrenoGlSelFlush:
        return kIOReturnSuccess;
    case NativeAdrenoGlSelSetShapeBacking:
    case NativeAdrenoGlSelSetShape:
    case NativeAdrenoGlSelSetShapeBackingLen: {
        int16_t bounds[4] = {};
        const bool haveBounds = (arguments->structureInput && arguments->structureInputSize >= 12);
        if (haveBounds) memcpy(bounds, static_cast<const uint8_t *>(arguments->structureInput) + 4, sizeof(bounds));
        IOLockLock(gGlSurfaceLock);
        if (glClosed_) { IOLockUnlock(gGlSurfaceLock); return kIOReturnNotOpen; }
        const uint32_t sid = surfaceSid_;
        if (!sid) { IOLockUnlock(gGlSurfaceLock); return kIOReturnNotReady; }
        if (haveBounds && bounds[2] > 0 && bounds[3] > 0) {
            GlSurfaceEntry *e = glFindEntryLocked(owningTask_, sid, false);
            if (e) { e->width = uint32_t(bounds[2]); e->height = uint32_t(bounds[3]); }
        }
        IOLockUnlock(gGlSurfaceLock);
        return kIOReturnSuccess;
    }
    case NativeAdrenoGlSelControl: {
        if (!arguments->scalarInput || arguments->scalarInputCount < 2) return kIOReturnBadArgument;
        const uint32_t param = uint32_t(arguments->scalarInput[0]);
        const uint32_t data = uint32_t(arguments->scalarInput[1]);
        if (param != NativeAdrenoGlControlGetIOSurfacePort) {
            if (arguments->scalarOutput && arguments->scalarOutputCount >= 1) {
                arguments->scalarOutput[0] = 0;
                arguments->scalarOutputCount = 1;
            }
            return kIOReturnSuccess;
        }
        if (!arguments->scalarOutput || arguments->scalarOutputCount < 1 || data >= 2) return kIOReturnBadArgument;
        OSObject *obj = nullptr;
        IOLockLock(gGlSurfaceLock);
        const bool closed = glClosed_;
        if (!closed && surfaceSid_) {
            GlSurfaceEntry *e = glFindEntryLocked(owningTask_, surfaceSid_, false);
            if (e && e->drawableReg && e->bufObjs[data]) { obj = e->bufObjs[data]; obj->retain(); }
        }
        IOLockUnlock(gGlSurfaceLock);
        if (closed) return kIOReturnNotOpen;
        if (!obj) return kIOReturnNotFound;
        mach_port_name_t outPort = 0;
        const IOReturn kr = IOUserClient::copyPortNameForObjectInTask(owningTask_, obj, &outPort);
        obj->release();
        if (kr != kIOReturnSuccess || outPort == 0) return kr ? kr : kIOReturnError;
        arguments->scalarOutput[0] = outPort;
        arguments->scalarOutputCount = 1;
        return kIOReturnSuccess;
    }
    case NativeAdrenoGlSelBrokerQuery: {
        if (!arguments->scalarInput || arguments->scalarInputCount < 1 ||
            !arguments->scalarOutput || arguments->scalarOutputCount < 4) return kIOReturnBadArgument;
        const uint32_t sid = uint32_t(arguments->scalarInput[0]);
        IOLockLock(gGlSurfaceLock);
        if (glClosed_) { IOLockUnlock(gGlSurfaceLock); return kIOReturnNotOpen; }
        GlSurfaceEntry *e = sid ? glFindEntryLocked(owningTask_, sid, false) : nullptr;
        if (e) {
            arguments->scalarOutput[0] = 1;
            arguments->scalarOutput[1] = e->width;
            arguments->scalarOutput[2] = e->height;
            arguments->scalarOutput[3] = e->drawableMode ? e->drawableMode : e->flags;
        } else {
            arguments->scalarOutput[0] = 0;
            arguments->scalarOutput[1] = 0;
            arguments->scalarOutput[2] = 0;
            arguments->scalarOutput[3] = 0;
        }
        IOLockUnlock(gGlSurfaceLock);
        arguments->scalarOutputCount = 4;
        return kIOReturnSuccess;
    }
    case NativeAdrenoGlSelBrokerRegPorts: {
        if (!arguments->scalarInput || arguments->scalarInputCount < 4 ||
            !arguments->scalarOutput || arguments->scalarOutputCount < 1) return kIOReturnBadArgument;
        const uint32_t sid = uint32_t(arguments->scalarInput[0]);
        const mach_port_name_t port0 = mach_port_name_t(arguments->scalarInput[1]);
        const mach_port_name_t port1 = mach_port_name_t(arguments->scalarInput[2]);
        const uint64_t drawableMode = arguments->scalarInput[3];
        if (!sid || !port0 || !port1) return kIOReturnBadArgument;
        OSObject *obj0 = nullptr, *obj1 = nullptr;
        const IOReturn kr0 = IOUserClient::copyObjectForPortNameInTask(owningTask_, port0, &obj0);
        const IOReturn kr1 = IOUserClient::copyObjectForPortNameInTask(owningTask_, port1, &obj1);
        if (kr0 != kIOReturnSuccess || kr1 != kIOReturnSuccess || !obj0 || !obj1 ||
            !obj0->metaCast("IOSurfaceSendRight") || !obj1->metaCast("IOSurfaceSendRight")) {
            if (obj0) obj0->release();
            if (obj1) obj1->release();
            return kIOReturnBadArgument;
        }
        OSObject *oldObjs[2] = {nullptr, nullptr};
        uint64_t outGen = 0;
        IOReturn st = kIOReturnSuccess;
        IOLockLock(gGlSurfaceLock);
        if (glClosed_) {
            st = kIOReturnNotOpen;
        } else {
            GlSurfaceEntry *e = glFindEntryLocked(owningTask_, sid, true);
            if (!e) {
                st = kIOReturnNoResources;
            } else {
                oldObjs[0] = e->bufObjs[0];
                oldObjs[1] = e->bufObjs[1];
                e->bufObjs[0] = obj0;
                e->bufObjs[1] = obj1;
                e->drawableReg = true;
                e->brokerClient = this;
                e->drawableMode = drawableMode;
                outGen = gGlSurfaceNextGen++;
                if (gGlSurfaceNextGen == 0) gGlSurfaceNextGen = 1;
                e->regGen = outGen;
                glBrokerUsed_ = true;
            }
        }
        IOLockUnlock(gGlSurfaceLock);
        if (st != kIOReturnSuccess) {
            obj0->release();
            obj1->release();
            return st;
        }
        for (unsigned i = 0; i < 2; ++i) if (oldObjs[i]) oldObjs[i]->release();
        arguments->scalarOutput[0] = outGen;
        arguments->scalarOutputCount = 1;
        return kIOReturnSuccess;
    }
    case NativeAdrenoGlSelBrokerUnreg: {
        if (!arguments->scalarInput || arguments->scalarInputCount < 2) return kIOReturnBadArgument;
        const uint32_t sid = uint32_t(arguments->scalarInput[0]);
        const uint64_t gen = arguments->scalarInput[1];
        if (!sid || !gen) return kIOReturnBadArgument;
        OSObject *drop[2] = {nullptr, nullptr};
        IOLockLock(gGlSurfaceLock);
        GlSurfaceEntry *e = glFindEntryLocked(owningTask_, sid, false);
        if (e && e->drawableReg && e->regGen == gen) {
            drop[0] = e->bufObjs[0];
            drop[1] = e->bufObjs[1];
            e->bufObjs[0] = nullptr;
            e->bufObjs[1] = nullptr;
            e->drawableReg = false;
            e->regGen = 0;
            e->drawableMode = 0;
            e->brokerClient = nullptr;
            if (e->accelRefs == 0) memset(e, 0, sizeof(*e));
        }
        IOLockUnlock(gGlSurfaceLock);
        for (unsigned i = 0; i < 2; ++i) if (drop[i]) drop[i]->release();
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnUnsupported;
    }
}
