#ifndef PHX_MMIO_WINDOW_H
#define PHX_MMIO_WINDOW_H

#include <stdint.h>

// Non-owning BAR mapping view. The owner controls mapping lifetime; callbacks reject unaligned and out-of-range
// accesses before forming a volatile pointer.
struct PhxMmioWindow {
    volatile uint8_t *base{nullptr};
    uint64_t bytes{0};
};

inline bool phxMmioWindowRead32(void *context, uint64_t offset, uint32_t *value) {
    auto *window = static_cast<PhxMmioWindow *>(context);
    if (!window || !window->base || !value || (offset & 3u) || window->bytes < sizeof(uint32_t) ||
        offset > window->bytes - sizeof(uint32_t)) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(window->base);
    if (offset > UINTPTR_MAX - base) return false;
    const uintptr_t address = base + static_cast<uintptr_t>(offset);
    if (address & (alignof(uint32_t) - 1u)) return false;
    const volatile uint32_t *reg = reinterpret_cast<const volatile uint32_t *>(address);
    *value = *reg;
    return true;
}

inline bool phxMmioWindowWrite32(void *context, uint64_t offset, uint32_t value) {
    auto *window = static_cast<PhxMmioWindow *>(context);
    if (!window || !window->base || (offset & 3u) || window->bytes < sizeof(uint32_t) ||
        offset > window->bytes - sizeof(uint32_t)) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(window->base);
    if (offset > UINTPTR_MAX - base) return false;
    const uintptr_t address = base + static_cast<uintptr_t>(offset);
    if (address & (alignof(uint32_t) - 1u)) return false;
    volatile uint32_t *reg = reinterpret_cast<volatile uint32_t *>(address);
    *reg = value;
    return true;
}

#endif
