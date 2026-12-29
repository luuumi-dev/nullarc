#ifndef PHX_REFRESH_POLICY_H
#define PHX_REFRESH_POLICY_H

#include <stdint.h>

enum class PhxRefreshResult : uint8_t { None, InvalidConfiguration, InvalidTimestamp, UnsupportedMode, Busy, Timeout };

// Host-testable policy only. The caller supplies observed activity and performs the actual modeset
// after queues drain and the display backend acknowledges the commit.
class PhxRefreshPolicy {
public:
    PhxRefreshPolicy(uint32_t lowMilliHz, uint32_t highMilliHz, uint64_t idleDelayMs, uint64_t minLowDwellMs)
        : low_(lowMilliHz), high_(highMilliHz), idleDelay_(idleDelayMs), minLowDwell_(minLowDwellMs) {}

    uint32_t current() const { return current_; }
    uint64_t lastActivityMs() const { return lastActivityMs_; }
    uint64_t lastTransitionMs() const { return lastTransitionMs_; }

    PhxRefreshResult initialize(uint32_t currentMilliHz, uint64_t nowMs,
                                bool lowModeSupported, bool highModeSupported) {
        if (!low_ || low_ >= high_ || !idleDelay_ || !lowModeSupported ||
            (currentMilliHz != low_ && currentMilliHz != high_) ||
            (currentMilliHz == high_ && !highModeSupported))
            return PhxRefreshResult::InvalidConfiguration;
        current_ = currentMilliHz;
        lastActivityMs_ = lastTransitionMs_ = lastObservedMs_ = nowMs;
        initialized_ = true;
        return PhxRefreshResult::None;
    }

    PhxRefreshResult observe(bool contentActive, uint64_t nowMs, bool lowModeSupported, bool highModeSupported,
                             bool queuesDrained, bool displayIdle, bool backendAck) {
        if (!initialized_ || !low_ || low_ >= high_) return PhxRefreshResult::InvalidConfiguration;
        if (nowMs < lastObservedMs_) return PhxRefreshResult::InvalidTimestamp;
        lastObservedMs_ = nowMs;
        if (contentActive) lastActivityMs_ = nowMs;

        uint32_t target = current_;
        if (contentActive) {
            target = high_;
        } else if (current_ == high_ && nowMs - lastActivityMs_ >= idleDelay_) {
            target = low_;
        }
        if (target == current_) return PhxRefreshResult::None;
        if ((target == low_ && !lowModeSupported) || (target == high_ && !highModeSupported))
            return PhxRefreshResult::UnsupportedMode;
        if (target == low_ && nowMs - lastTransitionMs_ < minLowDwell_)
            return PhxRefreshResult::Busy;
        if (!queuesDrained || !displayIdle) return PhxRefreshResult::Busy;
        if (!backendAck) return PhxRefreshResult::Timeout;
        current_ = target;
        lastTransitionMs_ = nowMs;
        return PhxRefreshResult::None;
    }

private:
    uint32_t low_, high_, current_{0};
    uint64_t idleDelay_, minLowDwell_, lastActivityMs_{0}, lastTransitionMs_{0}, lastObservedMs_{0};
    bool initialized_{false};
};

#endif
