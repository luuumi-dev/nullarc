/*
 * PhxVideoABI.h — versioned VCN video exchange between the PhxBringup kext and RADV (780M-Audit V3).
 *
 * Selectors 40..43 are outside the v1.0..1.13 table (0..8), the scanout block (9..14), the import/scanx block
 * (21..26), topology 30 and the debug block (100..113) in both clients (PhxNativeABI.h and Mesa
 * ac_darwin_kext.h), so an old client never reaches them. The capability is advertised only through
 * PHXN_INFO_VIDEO in n48n_info.flags and QueryVideoCaps.ready, which stay 0 until the VCN engine self-test
 * passes. Until then QueryVideoCaps returns a versioned, all-zero capability record and every other video
 * selector answers kIOReturnUnsupported.
 *
 * Plain C/C++ header, little-endian, natural alignment, no packing; every reserved field must be 0.
 */
#ifndef PHX_VIDEO_ABI_H
#define PHX_VIDEO_ABI_H

#include <stdint.h>

#ifdef __cplusplus
#define PHXN_VIDEO_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define PHXN_VIDEO_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

#define PHXN_VIDEO_ABI_VERSION 1u
#define PHXN_VIDEO_MAX_IBS     8u
#define PHXN_VIDEO_MAX_BOS     8u

enum {
    PHXN_SEL_VIDEO_CAPS   = 40,  /* struct in: phxn_video_caps (abi_version, size)   struct out: phxn_video_caps */
    PHXN_SEL_VIDEO_SUBMIT = 41,  /* struct in: phxn_video_submit_in   out: [0] seq (ticket) */
    PHXN_SEL_VIDEO_WAIT   = 42,  /* in: [0] generation [1] instance [2] queue [3] seq   struct out: phxn_video_ticket */
    PHXN_SEL_VIDEO_DRAIN  = 43,  /* in: [0] generation [1] instance [2] session [3] flags 0   out: [0] status [1] outstanding */
};

/* directions */
#define PHXN_VIDEO_DIR_DECODE (1u << 0)
#define PHXN_VIDEO_DIR_ENCODE (1u << 1)
/* verified profiles in phxn_video_caps.profiles */
#define PHXN_VIDEO_PROFILE_VCN4_0   (1u << 0)
#define PHXN_VIDEO_PROFILE_VCN4_0_5 (1u << 1)
/* codecs in phxn_video_caps.codecs */
#define PHXN_VIDEO_CODEC_H264 (1u << 0)
/* formats in phxn_video_caps.formats */
#define PHXN_VIDEO_FMT_NV12 (1u << 0)
#define PHXN_VIDEO_FMT_P010 (1u << 1)
/* verified capabilities in phxn_video_caps.flags */
#define PHXN_VIDEO_CAP_WRITE_MEMORY (1u << 0)
/* BO reference flags */
#define PHXN_VIDEO_BO_READ  (1u << 0)
#define PHXN_VIDEO_BO_WRITE (1u << 1)

/* ticket states (phxn_video_ticket.state) */
#define PHXN_VIDEO_TICKET_PENDING    0u
#define PHXN_VIDEO_TICKET_COMPLETE   1u
#define PHXN_VIDEO_TICKET_FAILED     2u
#define PHXN_VIDEO_TICKET_DEVICELOST 3u

struct phxn_video_caps {
    uint32_t abi_version;          /* in/out: PHXN_VIDEO_ABI_VERSION */
    uint32_t size;                 /* in/out: sizeof(struct phxn_video_caps) */
    uint32_t generation;           /* engine generation; 0 while Off */
    uint32_t ip_version;           /* major << 16 | minor << 8 | revision from IP discovery */
    uint32_t instance_mask;        /* verified instances (bit 0 only in the first version) */
    uint32_t raw_firmware_version; /* ucode_version from the firmware header, 0 until verified */
    uint32_t ready;                /* 1 only after the engine self-test passed */
    uint32_t ring_mask;            /* rings verified usable */
    uint32_t directions;           /* PHXN_VIDEO_DIR_* verified */
    uint32_t profiles;             /* PHXN_VIDEO_PROFILE_* verified */
    uint32_t codecs;               /* PHXN_VIDEO_CODEC_* verified */
    uint32_t formats;              /* PHXN_VIDEO_FMT_* verified */
    uint32_t flags;                /* PHXN_VIDEO_CAP_* verified */
    uint32_t max_width, max_height;
    uint32_t max_dpb_slots;
    uint32_t align_width, align_height;
    uint32_t reserved[6];
};

struct phxn_video_ib {
    uint64_t va;                   /* GPU VA of the IB, within a mapped BO and covered by bos[] */
    uint32_t bytes;                /* dwords multiple 4, non-zero */
    uint32_t flags;                /* 0 in the first version */
};

struct phxn_video_bo {
    uint32_t handle;               /* client BO handle */
    uint32_t flags;                /* PHXN_VIDEO_BO_READ | PHXN_VIDEO_BO_WRITE */
    uint64_t va;                   /* GPU VA base of the referenced range */
    uint64_t offset;               /* byte offset inside the BO */
    uint64_t size;                 /* byte length of the referenced range */
};

struct phxn_video_submit_in {
    uint32_t abi;                  /* PHXN_VIDEO_ABI_VERSION */
    uint32_t size;                 /* sizeof(struct phxn_video_submit_in) */
    uint32_t generation;           /* must match phxn_video_caps.generation */
    uint32_t ctx_id;               /* PhxBringup context id */
    uint32_t instance;             /* VCN instance (0 in the first version) */
    uint32_t direction;            /* PHXN_VIDEO_DIR_DECODE or _ENCODE */
    uint32_t session_id;           /* non-zero, fixed per stream generation */
    uint32_t codec;                /* PHXN_VIDEO_CODEC_* */
    uint32_t num_ibs;              /* 1..PHXN_VIDEO_MAX_IBS */
    uint32_t num_bos;              /* 1..PHXN_VIDEO_MAX_BOS */
    uint64_t wait_seq;             /* syncobj/timeline point to wait before the packet, 0 = none */
    uint32_t reserved[4];
    struct phxn_video_ib ibs[PHXN_VIDEO_MAX_IBS];
    struct phxn_video_bo bos[PHXN_VIDEO_MAX_BOS];
};

struct phxn_video_ticket {
    uint32_t generation;
    uint32_t instance;
    uint32_t queue;
    uint32_t state;                /* PHXN_VIDEO_TICKET_* */
    uint64_t seq;
};

PHXN_VIDEO_STATIC_ASSERT(sizeof(struct phxn_video_caps) == 96, "phxn_video_caps is 96 B");
PHXN_VIDEO_STATIC_ASSERT(sizeof(struct phxn_video_ib) == 16, "phxn_video_ib is 16 B");
PHXN_VIDEO_STATIC_ASSERT(sizeof(struct phxn_video_bo) == 32, "phxn_video_bo is 32 B");
PHXN_VIDEO_STATIC_ASSERT(sizeof(struct phxn_video_submit_in) == 448, "phxn_video_submit_in is 448 B");
PHXN_VIDEO_STATIC_ASSERT(sizeof(struct phxn_video_ticket) == 24, "phxn_video_ticket is 24 B");

#endif /* PHX_VIDEO_ABI_H */
