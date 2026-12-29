#ifndef PHX_HOST_TRANSFER_RANGE_H
#define PHX_HOST_TRANSFER_RANGE_H

#include <stddef.h>
#include <stdint.h>

// Validate a tightly packed image copied from/to a host buffer with row padding. `span` is
// the addressable interval including inter-row padding but excluding trailing padding after
// the last row. This is C-compatible so the Vulkan C plugin and offline tests use one check.
static inline int phx_host_transfer_range(size_t buffer_size, size_t offset, size_t row_bytes,
                                         uint32_t width, uint32_t height, size_t bytes_per_pixel,
                                         size_t *span, uint32_t *buffer_row_length)
{
    if (!span || !buffer_row_length || !width || !height || !bytes_per_pixel) return -1;
    if ((size_t)width > SIZE_MAX / bytes_per_pixel) return -1;
    const size_t pixel_bytes = (size_t)width * bytes_per_pixel;
    if (row_bytes < pixel_bytes || row_bytes % bytes_per_pixel) return -1;
    if (offset % 4 || offset % bytes_per_pixel) return -1;
    const size_t row_pixels = row_bytes / bytes_per_pixel;
    if (row_pixels > UINT32_MAX) return -1;
    const size_t preceding_rows = (size_t)height - 1;
    if (preceding_rows && row_bytes > (SIZE_MAX - pixel_bytes) / preceding_rows) return -1;
    const size_t required = preceding_rows * row_bytes + pixel_bytes;
    if (offset > buffer_size || required > buffer_size - offset) return -1;
    *span = required;
    *buffer_row_length = (uint32_t)row_pixels;
    return 0;
}

#endif
