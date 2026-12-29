#ifndef PHX_HARDWARE_OPS_H
#define PHX_HARDWARE_OPS_H

#include <stdint.h>

// Explicit boundary between host-testable policy and hardware access. A backend is never selected implicitly:
// production callers must request Native, while host tests must request HostModel.
enum class PhxHardwareBackendKind : uint8_t { Unspecified, Native, HostModel };
enum class PhxHardwareOp : uint32_t {
    MmioRead       = 1u << 0,
    MmioWrite      = 1u << 1,
    MemoryAllocate = 1u << 2,
    MemoryRelease  = 1u << 3,
    VmMap          = 1u << 4,
    VmUnmap        = 1u << 5,
    QueueSubmit    = 1u << 6,
    FenceWait      = 1u << 7,
    VblankRead     = 1u << 8,
    VblankWait     = 1u << 9,
    FirmwareLoad   = 1u << 10,
    FirmwareRelease= 1u << 11,
    RetiredRead    = 1u << 12,
    VmMapRange     = 1u << 13,
    VmUnmapRange   = 1u << 14,
    SubmitIb       = 1u << 15,
    FenceWaitRange = 1u << 16,
};

enum class PhxHardwareError : uint8_t {
    None, WrongBackend, InvalidAbi, MissingOperation, InvalidArgument, BackendFailure, InvalidResult
};

struct PhxHardwareOps {
    uint32_t abiVersion{1};
    PhxHardwareBackendKind backend{PhxHardwareBackendKind::Unspecified};
    void *context{nullptr};
    uint64_t mmioBytes{0};

    bool (*mmioRead32)(void *, uint64_t offset, uint32_t *value){nullptr};
    bool (*mmioWrite32)(void *, uint64_t offset, uint32_t value){nullptr};
    bool (*memoryAllocate)(void *, uint64_t bytes, uint64_t alignment, uint64_t *handle){nullptr};
    bool (*memoryRelease)(void *, uint64_t handle){nullptr};
    bool (*vmMap)(void *, uint8_t vmid, uint64_t handle, uint64_t va, uint64_t bytes, uint32_t flags){nullptr};
    bool (*vmUnmap)(void *, uint8_t vmid, uint64_t va, uint64_t bytes){nullptr};
    bool (*queueSubmit)(void *, uint8_t queue, const uint32_t *commands, uint32_t dwords, uint64_t *sequence){nullptr};
    bool (*fenceWait)(void *, uint8_t queue, uint64_t sequence, uint64_t timeoutNs){nullptr};
    bool (*vblankRead)(void *, uint8_t connector, uint64_t *sequence){nullptr};
    bool (*vblankWait)(void *, uint8_t connector, uint64_t target, uint64_t timeoutNs){nullptr};
    bool (*firmwareLoad)(void *, uint32_t imageId, const void **bytes, uint64_t *length, uint32_t *version){nullptr};
    void (*firmwareRelease)(void *, const void *bytes, uint64_t length){nullptr};
    // ABI 2: the retired sequence is global across the driver's queues (PhxBringup::gpuRetired), not tied to one queue.
    bool (*retiredRead)(void *, uint64_t *sequence){nullptr};
    // ABI 2: offset-aware GPU VM mapping. Returns 0 on success or the backend error code (IOReturn in the driver), so
    // callers keep kIOReturnNoMemory/kIOReturnVMError instead of a boolean that erases the cause.
    int32_t (*vmMapRange)(void *, uint8_t vmid, uint64_t handle, uint64_t offset, uint64_t va, uint64_t bytes,
                          uint32_t flags){nullptr};
    int32_t (*vmUnmapRange)(void *, uint8_t vmid, uint64_t va, uint64_t bytes){nullptr};
    // ABI 2: indirect-buffer submission on one queue (0 = compute, 1 = gfx). Returns 0 or the backend error code and
    // publishes the queue sequence; the IB arrays are owned by the caller for the duration of the call.
    int32_t (*submitIb)(void *, uint8_t queue, uint32_t handle, const uint64_t *ibVa, const uint32_t *ibDw,
                        uint32_t count, uint32_t cid, uint64_t *sequence){nullptr};
    // ABI 2: wait until the queue's retired fence reaches `sequence`, bounded by timeoutNs. Returns 0 on success or the
    // backend error code; the caller still re-checks its own condition after the wait.
    int32_t (*fenceWaitRange)(void *, uint8_t queue, uint64_t sequence, uint64_t timeoutNs){nullptr};
};

inline bool phxHardwareHas(const PhxHardwareOps &ops, PhxHardwareOp operation) {
    switch (operation) {
    case PhxHardwareOp::MmioRead: return ops.mmioRead32 != nullptr;
    case PhxHardwareOp::MmioWrite: return ops.mmioWrite32 != nullptr;
    case PhxHardwareOp::MemoryAllocate: return ops.memoryAllocate != nullptr;
    case PhxHardwareOp::MemoryRelease: return ops.memoryRelease != nullptr;
    case PhxHardwareOp::VmMap: return ops.vmMap != nullptr;
    case PhxHardwareOp::VmUnmap: return ops.vmUnmap != nullptr;
    case PhxHardwareOp::QueueSubmit: return ops.queueSubmit != nullptr;
    case PhxHardwareOp::FenceWait: return ops.fenceWait != nullptr;
    case PhxHardwareOp::VblankRead: return ops.vblankRead != nullptr;
    case PhxHardwareOp::VblankWait: return ops.vblankWait != nullptr;
    case PhxHardwareOp::FirmwareLoad: return ops.firmwareLoad != nullptr;
    case PhxHardwareOp::FirmwareRelease: return ops.firmwareRelease != nullptr;
    case PhxHardwareOp::RetiredRead: return ops.retiredRead != nullptr;
    case PhxHardwareOp::VmMapRange: return ops.vmMapRange != nullptr;
    case PhxHardwareOp::VmUnmapRange: return ops.vmUnmapRange != nullptr;
    case PhxHardwareOp::SubmitIb: return ops.submitIb != nullptr;
    case PhxHardwareOp::FenceWaitRange: return ops.fenceWaitRange != nullptr;
    }
    return false;
}

inline PhxHardwareError phxHardwareValidate(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                           uint32_t requiredOperations) {
    if ((expected != PhxHardwareBackendKind::Native && expected != PhxHardwareBackendKind::HostModel) ||
        ops.backend != expected)
        return PhxHardwareError::WrongBackend;
    if ((ops.abiVersion != 1 && ops.abiVersion != 2) || !ops.context) return PhxHardwareError::InvalidAbi;
    constexpr uint32_t allOperations = (1u << 17) - 1;
    if (requiredOperations & ~allOperations) return PhxHardwareError::InvalidArgument;
    for (uint32_t bit = 1; bit <= static_cast<uint32_t>(PhxHardwareOp::FenceWaitRange); bit <<= 1) {
        if ((requiredOperations & bit) && !phxHardwareHas(ops, static_cast<PhxHardwareOp>(bit)))
            return PhxHardwareError::MissingOperation;
    }
    return PhxHardwareError::None;
}

inline PhxHardwareError phxHardwareRead32(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                         uint64_t offset, uint32_t *value) {
    if (!value || (offset & 3u) || ops.mmioBytes < sizeof(uint32_t) ||
        offset > ops.mmioBytes - sizeof(uint32_t)) return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::MmioRead));
        valid != PhxHardwareError::None) return valid;
    uint32_t result = 0;
    if (!ops.mmioRead32(ops.context, offset, &result)) return PhxHardwareError::BackendFailure;
    *value = result;
    return PhxHardwareError::None;
}

inline PhxHardwareError phxHardwareWrite32(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                           uint64_t offset, uint32_t value) {
    if ((offset & 3u) || ops.mmioBytes < sizeof(uint32_t) ||
        offset > ops.mmioBytes - sizeof(uint32_t)) return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::MmioWrite));
        valid != PhxHardwareError::None) return valid;
    return ops.mmioWrite32(ops.context, offset, value) ? PhxHardwareError::None : PhxHardwareError::BackendFailure;
}

inline PhxHardwareError phxHardwareAllocate(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                            uint64_t bytes, uint64_t alignment, uint64_t *handle) {
    if (!handle || !bytes || alignment < 4096 || (alignment & (alignment - 1)) || alignment > (1ull << 30))
        return PhxHardwareError::InvalidArgument;
    const uint32_t required = static_cast<uint32_t>(PhxHardwareOp::MemoryAllocate) |
                              static_cast<uint32_t>(PhxHardwareOp::MemoryRelease);
    if (const auto valid = phxHardwareValidate(ops, expected, required);
        valid != PhxHardwareError::None) return valid;
    uint64_t result = 0;
    if (!ops.memoryAllocate(ops.context, bytes, alignment, &result)) return PhxHardwareError::BackendFailure;
    if (!result) return PhxHardwareError::InvalidResult;
    *handle = result;
    return PhxHardwareError::None;
}

inline PhxHardwareError phxHardwareRelease(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                           uint64_t handle) {
    if (!handle) return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::MemoryRelease));
        valid != PhxHardwareError::None) return valid;
    return ops.memoryRelease(ops.context, handle) ? PhxHardwareError::None : PhxHardwareError::BackendFailure;
}

inline PhxHardwareError phxHardwareMap(const PhxHardwareOps &ops, PhxHardwareBackendKind expected, uint8_t vmid,
                                       uint64_t handle, uint64_t va, uint64_t bytes, uint32_t flags) {
    if (vmid >= 16 || !handle || !bytes || (va & 4095u) || (bytes & 4095u) || va > UINT64_MAX - bytes)
        return PhxHardwareError::InvalidArgument;
    const uint32_t required = static_cast<uint32_t>(PhxHardwareOp::VmMap) |
                              static_cast<uint32_t>(PhxHardwareOp::VmUnmap);
    if (const auto valid = phxHardwareValidate(ops, expected, required);
        valid != PhxHardwareError::None) return valid;
    return ops.vmMap(ops.context, vmid, handle, va, bytes, flags) ? PhxHardwareError::None : PhxHardwareError::BackendFailure;
}

inline PhxHardwareError phxHardwareUnmap(const PhxHardwareOps &ops, PhxHardwareBackendKind expected, uint8_t vmid,
                                         uint64_t va, uint64_t bytes) {
    if (vmid >= 16 || !bytes || (va & 4095u) || (bytes & 4095u) || va > UINT64_MAX - bytes)
        return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::VmUnmap));
        valid != PhxHardwareError::None) return valid;
    return ops.vmUnmap(ops.context, vmid, va, bytes) ? PhxHardwareError::None : PhxHardwareError::BackendFailure;
}

// Range operations use 1-based software contexts. The hardware VMID
// is assigned later by vmBind, independently of this handle.
static constexpr uint8_t kPhxMaxVmContexts = 96;
// ABI 2: offset-aware VM map/unmap. `backendError` receives the backend code (0 on success) so the caller can map it
// back to its own error type instead of losing the cause behind BackendFailure.
inline PhxHardwareError phxHardwareMapRange(const PhxHardwareOps &ops, PhxHardwareBackendKind expected, uint8_t contextId,
                                            uint64_t handle, uint64_t offset, uint64_t va, uint64_t bytes,
                                            uint32_t flags, int32_t *backendError) {
    if (backendError) *backendError = 0;
    if (!contextId || contextId > kPhxMaxVmContexts || !handle || !bytes || (va & 4095u) || (bytes & 4095u) || (offset & 4095u) ||
        va > UINT64_MAX - bytes || offset > UINT64_MAX - bytes)
        return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::VmMapRange));
        valid != PhxHardwareError::None) return valid;
    const int32_t error = ops.vmMapRange(ops.context, contextId, handle, offset, va, bytes, flags);
    if (backendError) *backendError = error;
    return error ? PhxHardwareError::BackendFailure : PhxHardwareError::None;
}

inline PhxHardwareError phxHardwareUnmapRange(const PhxHardwareOps &ops, PhxHardwareBackendKind expected, uint8_t contextId,
                                              uint64_t va, uint64_t bytes, int32_t *backendError) {
    if (backendError) *backendError = 0;
    if (!contextId || contextId > kPhxMaxVmContexts || !bytes || (va & 4095u) || (bytes & 4095u) || va > UINT64_MAX - bytes)
        return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::VmUnmapRange));
        valid != PhxHardwareError::None) return valid;
    const int32_t error = ops.vmUnmapRange(ops.context, contextId, va, bytes);
    if (backendError) *backendError = error;
    return error ? PhxHardwareError::BackendFailure : PhxHardwareError::None;
}

// ABI 2: indirect-buffer submission through the hardware contract. The backend code is preserved for the caller.
inline PhxHardwareError phxHardwareSubmitIb(const PhxHardwareOps &ops, PhxHardwareBackendKind expected, uint8_t queue,
                                            uint32_t handle, const uint64_t *ibVa, const uint32_t *ibDw,
                                            uint32_t count, uint32_t cid, uint64_t *sequence,
                                            int32_t *backendError) {
    if (backendError) *backendError = 0;
    if (queue >= 16 || !handle || !ibVa || !ibDw || !count || count > 64 || !sequence)
        return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::SubmitIb));
        valid != PhxHardwareError::None) return valid;
    const int32_t error = ops.submitIb(ops.context, queue, handle, ibVa, ibDw, count, cid, sequence);
    if (backendError) *backendError = error;
    return error ? PhxHardwareError::BackendFailure : PhxHardwareError::None;
}

// ABI 2: bounded per-queue fence wait. 0 means the fence was observed; a non-zero code (kIOReturnTimeout in the driver)
// means the caller must re-check its condition and decide on its own timeout policy.
inline PhxHardwareError phxHardwareFenceWait(const PhxHardwareOps &ops, PhxHardwareBackendKind expected, uint8_t queue,
                                             uint64_t sequence, uint64_t timeoutNs, int32_t *backendError) {
    if (backendError) *backendError = 0;
    if (queue >= 16 || !sequence || !timeoutNs) return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::FenceWaitRange));
        valid != PhxHardwareError::None) return valid;
    const int32_t error = ops.fenceWaitRange(ops.context, queue, sequence, timeoutNs);
    if (backendError) *backendError = error;
    return error ? PhxHardwareError::BackendFailure : PhxHardwareError::None;
}

inline PhxHardwareError phxHardwareVblankRead(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                              uint8_t connector, uint64_t *sequence) {
    if (!sequence || connector >= 16) return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::VblankRead));
        valid != PhxHardwareError::None) return valid;
    uint64_t result = 0;
    if (!ops.vblankRead(ops.context, connector, &result)) return PhxHardwareError::BackendFailure;
    *sequence = result;
    return PhxHardwareError::None;
}

inline PhxHardwareError phxHardwareVblankWait(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                              uint8_t connector, uint64_t target, uint64_t timeoutNs) {
    if (connector >= 16 || !target || !timeoutNs) return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::VblankWait));
        valid != PhxHardwareError::None) return valid;
    return ops.vblankWait(ops.context, connector, target, timeoutNs) ? PhxHardwareError::None
                                                                    : PhxHardwareError::BackendFailure;
}

inline PhxHardwareError phxHardwareSubmit(const PhxHardwareOps &ops, PhxHardwareBackendKind expected, uint8_t queue,
                                          const uint32_t *commands, uint32_t dwords, uint64_t *sequence) {
    if (queue >= 16 || !commands || !dwords || dwords > (1u << 20) || !sequence)
        return PhxHardwareError::InvalidArgument;
    const uint32_t required = static_cast<uint32_t>(PhxHardwareOp::QueueSubmit) |
                              static_cast<uint32_t>(PhxHardwareOp::FenceWait);
    if (const auto valid = phxHardwareValidate(ops, expected, required);
        valid != PhxHardwareError::None) return valid;
    uint64_t result = 0;
    if (!ops.queueSubmit(ops.context, queue, commands, dwords, &result)) return PhxHardwareError::BackendFailure;
    if (!result) return PhxHardwareError::InvalidResult;
    *sequence = result;
    return PhxHardwareError::None;
}

inline PhxHardwareError phxHardwareWaitFence(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                             uint8_t queue, uint64_t sequence, uint64_t timeoutNs) {
    if (queue >= 16 || !sequence || !timeoutNs || timeoutNs > 60'000'000'000ull)
        return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::FenceWait));
        valid != PhxHardwareError::None) return valid;
    return ops.fenceWait(ops.context, queue, sequence, timeoutNs) ? PhxHardwareError::None : PhxHardwareError::BackendFailure;
}

inline PhxHardwareError phxHardwareReadVblank(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                              uint8_t connector, uint64_t *sequence) {
    if (connector >= 8 || !sequence) return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::VblankRead));
        valid != PhxHardwareError::None) return valid;
    uint64_t result = 0;
    if (!ops.vblankRead(ops.context, connector, &result)) return PhxHardwareError::BackendFailure;
    *sequence = result;
    return PhxHardwareError::None;
}

inline PhxHardwareError phxHardwareWaitVblank(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                              uint8_t connector, uint64_t target, uint64_t timeoutNs) {
    if (connector >= 8 || !target || !timeoutNs || timeoutNs > 60'000'000'000ull)
        return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::VblankWait));
        valid != PhxHardwareError::None) return valid;
    return ops.vblankWait(ops.context, connector, target, timeoutNs) ? PhxHardwareError::None : PhxHardwareError::BackendFailure;
}

inline PhxHardwareError phxHardwareLoadFirmware(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                                uint32_t imageId, const void **bytes, uint64_t *length,
                                                uint32_t *version) {
    if (!imageId || !bytes || !length || !version) return PhxHardwareError::InvalidArgument;
    const uint32_t required = static_cast<uint32_t>(PhxHardwareOp::FirmwareLoad) |
                              static_cast<uint32_t>(PhxHardwareOp::FirmwareRelease);
    if (const auto valid = phxHardwareValidate(ops, expected, required); valid != PhxHardwareError::None)
        return valid;
    const void *resultBytes = nullptr;
    uint64_t resultLength = 0;
    uint32_t resultVersion = 0;
    if (!ops.firmwareLoad(ops.context, imageId, &resultBytes, &resultLength, &resultVersion))
        return PhxHardwareError::BackendFailure;
    if (!resultBytes || !resultLength || !resultVersion) {
        if (resultBytes) ops.firmwareRelease(ops.context, resultBytes, resultLength);
        return PhxHardwareError::InvalidResult;
    }
    *bytes = resultBytes;
    *length = resultLength;
    *version = resultVersion;
    return PhxHardwareError::None;
}

inline PhxHardwareError phxHardwareReleaseFirmware(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                                   const void *bytes, uint64_t length) {
    if (!bytes || !length) return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::FirmwareRelease));
        valid != PhxHardwareError::None) return valid;
    ops.firmwareRelease(ops.context, bytes, length);
    return PhxHardwareError::None;
}

// ABI 2: the sequence retired across all of the driver's queues, used by client fence waits (doWaitSeq).
inline PhxHardwareError phxHardwareRetired(const PhxHardwareOps &ops, PhxHardwareBackendKind expected,
                                           uint64_t *sequence) {
    if (!sequence) return PhxHardwareError::InvalidArgument;
    if (const auto valid = phxHardwareValidate(ops, expected, static_cast<uint32_t>(PhxHardwareOp::RetiredRead));
        valid != PhxHardwareError::None) return valid;
    uint64_t result = 0;
    if (!ops.retiredRead(ops.context, &result)) return PhxHardwareError::BackendFailure;
    *sequence = result;
    return PhxHardwareError::None;
}

#endif
