#ifndef PHX_VM_RECOVERY_H
#define PHX_VM_RECOVERY_H

#include <stdint.h>

enum class PhxVmRecoveryResult { NotNeeded, Busy, FlushFailed, Recovered };

template <typename FlushFn>
inline PhxVmRecoveryResult phxTryVmRecovery(bool faulted, bool queuesIdle, uint32_t firstVmid, uint32_t count,
                                             FlushFn flush) {
    if (!faulted)
        return PhxVmRecoveryResult::NotNeeded;
    if (!queuesIdle)
        return PhxVmRecoveryResult::Busy;
    for (uint32_t i = 0; i < count; ++i)
        if (!flush(firstVmid + i))
            return PhxVmRecoveryResult::FlushFailed;
    return PhxVmRecoveryResult::Recovered;
}

#endif
