#ifndef PHX_FRONTEND_ADAPTER_H
#define PHX_FRONTEND_ADAPTER_H

#include <stdint.h>

enum class PhxFrontendKind : uint8_t { PhxAMDFB, IONDRVFramebuffer, AppleParavirtGPU };
enum class PhxFrontendState : uint8_t { Detached, Prepared, Published, Failed };
enum class PhxFrontendResult : uint8_t { None, InvalidState, BackendFailed, Busy };

// Adapter boundary shared by native and offline frontends. Platform-specific IOGraphics ABI calls stay behind ops;
// the model never claims that an unavailable Recovery binary or private Apple protocol is present.
struct PhxFrontendOps {
    bool (*prepare)(void *context){nullptr};
    bool (*publish)(void *context){nullptr};
    bool (*drain)(void *context){nullptr};
    bool (*setMode)(void *context, unsigned mode){nullptr};
    void (*unpublish)(void *context){nullptr};
    void *context{nullptr};
};

class PhxFrontendAdapter {
public:
    PhxFrontendAdapter(PhxFrontendKind kind, const PhxFrontendOps &ops) : kind_(kind), ops_(ops) {}
    PhxFrontendKind kind() const { return kind_; }
    PhxFrontendState state() const { return state_; }
    unsigned activeMode() const { return mode_; }

    PhxFrontendResult start() {
        if (state_ != PhxFrontendState::Detached || !ops_.prepare || !ops_.publish || !ops_.unpublish)
            return PhxFrontendResult::InvalidState;
        if (!ops_.prepare(ops_.context)) {
            ops_.unpublish(ops_.context); // backend callback also releases a partially prepared frontend
            state_ = PhxFrontendState::Failed;
            return PhxFrontendResult::BackendFailed;
        }
        state_ = PhxFrontendState::Prepared;
        if (!ops_.publish(ops_.context)) {
            ops_.unpublish(ops_.context);
            state_ = PhxFrontendState::Failed;
            return PhxFrontendResult::BackendFailed;
        }
        state_ = PhxFrontendState::Published;
        return PhxFrontendResult::None;
    }

    PhxFrontendResult setMode(unsigned next) {
        if (state_ != PhxFrontendState::Published || !ops_.setMode) return PhxFrontendResult::InvalidState;
        if (!ops_.drain || !ops_.drain(ops_.context)) return PhxFrontendResult::Busy;
        if (!ops_.setMode(ops_.context, next)) {
            if (!ops_.setMode(ops_.context, mode_)) {
                ops_.unpublish(ops_.context);
                state_ = PhxFrontendState::Failed;
            }
            return PhxFrontendResult::BackendFailed;
        }
        mode_ = next;
        return PhxFrontendResult::None;
    }

    PhxFrontendResult stop() {
        if (state_ != PhxFrontendState::Published || !ops_.unpublish) return PhxFrontendResult::InvalidState;
        if (!ops_.drain || !ops_.drain(ops_.context)) return PhxFrontendResult::Busy;
        ops_.unpublish(ops_.context);
        state_ = PhxFrontendState::Detached;
        return PhxFrontendResult::None;
    }

private:
    PhxFrontendKind kind_;
    PhxFrontendOps ops_;
    PhxFrontendState state_{PhxFrontendState::Detached};
    unsigned mode_{0};
};

using PhxAMDFBFrontendAdapter = PhxFrontendAdapter;
using PhxIONDRVFrontendAdapter = PhxFrontendAdapter;
using PhxAppleParavirtGPUFrontendAdapter = PhxFrontendAdapter;

#endif
