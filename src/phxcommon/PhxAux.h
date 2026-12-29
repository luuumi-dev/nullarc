#ifndef PHX_AUX_H
#define PHX_AUX_H

#include <stdint.h>
#include <string.h>

enum class PhxAuxReply : uint8_t { Ack, Nack, Defer, Timeout };
enum class PhxAuxError : uint8_t { None, InvalidTransport, InvalidAddress, InvalidLength,
                                   InvalidRetryBudget, Nack, DeferExhausted, Timeout };

struct PhxAuxTransport {
    PhxAuxReply (*transfer)(void *context, uint32_t address, uint8_t *data, uint8_t length, bool write){nullptr};
    void *context{nullptr};
};

struct PhxAuxOutcome {
    PhxAuxError error{PhxAuxError::None};
    uint16_t attempts{0};
    uint8_t deferRetries{0};
};

// One callback is one transport attempt. Reads commit to the caller's buffer only after ACK;
// DEFER retries are bounded and NACK/timeout leave caller data unchanged.
inline PhxAuxOutcome phxAuxTransfer(const PhxAuxTransport &transport, uint32_t address,
                                    uint8_t *data, uint8_t length, bool write, uint8_t maxDeferRetries) {
    if (!transport.transfer) return {PhxAuxError::InvalidTransport,0,0};
    if (address > 0xFFFFF) return {PhxAuxError::InvalidAddress,0,0};
    if (!data || !length || length > 16) return {PhxAuxError::InvalidLength,0,0};
    if ((uint32_t)length - 1 > 0xFFFFF - address) return {PhxAuxError::InvalidAddress,0,0};
    if (maxDeferRetries > 32) return {PhxAuxError::InvalidRetryBudget,0,0};

    uint8_t staging[16]{};
    for (uint16_t attempt = 1; attempt <= (uint16_t)maxDeferRetries + 1; ++attempt) {
        if (write) memcpy(staging, data, length);
        const PhxAuxReply reply = transport.transfer(transport.context, address, staging, length, write);
        if (reply == PhxAuxReply::Ack) {
            if (!write) memcpy(data, staging, length);
            return {PhxAuxError::None,attempt,(uint8_t)(attempt - 1)};
        }
        if (reply == PhxAuxReply::Nack) return {PhxAuxError::Nack,attempt,(uint8_t)(attempt - 1)};
        if (reply == PhxAuxReply::Timeout) return {PhxAuxError::Timeout,attempt,(uint8_t)(attempt - 1)};
        if (reply != PhxAuxReply::Defer) return {PhxAuxError::Timeout,attempt,(uint8_t)(attempt - 1)};
        if (attempt > maxDeferRetries)
            return {PhxAuxError::DeferExhausted,attempt,maxDeferRetries};
    }
    return {PhxAuxError::DeferExhausted,0,maxDeferRetries};
}

#endif
