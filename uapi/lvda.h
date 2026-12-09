/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_LVDA_H
#define _UAPI_LINUX_LVDA_H

/*
 * lvda userspace ABI. Single source of truth — the module #includes this
 * header directly; there is no second declaration.
 *
 * Model: the module registers ONE persistent DRM card at load time, holding a
 * fixed pool of virtual monitors that all start disconnected. LVDA_IOC_ADD
 * enables one at an exact mode (synthesizes its EDID, marks the connector
 * connected, fires a hotplug event); LVDA_IOC_REMOVE disables it. A monitor
 * is owned by the /dev/lvda file that added it and is disabled when that file
 * is closed — the open fd is the liveness signal (no heartbeat, no watchdog).
 */

#include <linux/types.h>
#include <linux/ioctl.h>

#define LVDA_IOC_MAGIC 'V'

#define LVDA_PROTOCOL_MAJOR 2
#define LVDA_PROTOCOL_MINOR 5
#define LVDA_PROTOCOL_PATCH 0

/* Feature flags for lvda_add.flags. */
#define LVDA_F_HDR   (1u << 0)   /* declare HDR10/PQ + BT.2020 + 10-bit in EDID */
#define LVDA_F_10BPC (1u << 1)   /* advertise 10-bit color depth even for SDR */
#define LVDA_F_ALL   (LVDA_F_HDR | LVDA_F_10BPC)

/*
 * Inclusive request bounds. Out-of-range dimensions or refresh fail ADD with
 * -EINVAL; a timing whose pixel clock exceeds even DisplayID fails with
 * -EOVERFLOW.
 */
#define LVDA_DIM_MIN          1u
#define LVDA_DIM_MAX          8192u
#define LVDA_REFRESH_MHZ_MIN  1000u
#define LVDA_REFRESH_MHZ_MAX  1000000u

/*
 * Physical-size bounds (millimetres) for lvda_add.phys_{width,height}_mm. Zero
 * derives the size from the pixel count at 96 DPI; a nonzero value is rounded
 * to the EDID 1 cm granularity.
 */
#define LVDA_PHYS_MM_MIN      10u
#define LVDA_PHYS_MM_MAX      2550u

/* Usable bytes of lvda_add.name (EDID monitor-name descriptor capacity). */
#define LVDA_CLIENT_ID_LEN      16u
#define LVDA_NAME_FIELD_LEN     16u
#define LVDA_NAME_MAX           13u
#define LVDA_CONNECTOR_NAME_LEN 32u

/*
 * Enable a virtual monitor on the persistent lvda card at an exact mode.
 * The monitor is owned by this open file; LVDA_IOC_REMOVE or close(2)
 * disables it. client_id only salts the EDID serial (stable identity across
 * reconnects) and is NOT a lookup key. monitor_id is the handle passed back
 * to LVDA_IOC_REMOVE; connector_name is the DRM connector (e.g. "Virtual-1")
 * a capturer targets. phys_width_mm/phys_height_mm set the EDID physical size
 * (0 = derive at 96 DPI); name sets the monitor name (empty = "lvda").
 */
struct lvda_add {
	/* IN */
	__u8  client_id[LVDA_CLIENT_ID_LEN];
	__u32 width;            /* 1..8192 */
	__u32 height;           /* 1..8192 */
	__u32 refresh_mhz;      /* 1000..1000000 (milli-Hz) */
	__u32 flags;            /* LVDA_F_* */
	__u32 phys_width_mm;    /* EDID physical width; 0 = derive at 96 DPI */
	__u32 phys_height_mm;   /* EDID physical height; 0 = derive at 96 DPI */
	__u8  name[LVDA_NAME_FIELD_LEN]; /* <=LVDA_NAME_MAX chars; "" = "lvda" */
	__u32 reserved[2];      /* MBZ */
	/* OUT */
	__u32 monitor_id;       /* handle for LVDA_IOC_REMOVE */
	__u32 drm_card_minor;   /* N in /dev/dri/cardN (persistent) */
	__u8  connector_name[LVDA_CONNECTOR_NAME_LEN];
};

struct lvda_remove {
	/* IN */
	__u32 monitor_id;       /* as returned by LVDA_IOC_ADD */
	__u32 reserved;         /* MBZ */
};

/*
 * Change the mode of a monitor this file added (protocol >= 2.5). The EDID is
 * re-synthesized with the same client_id, name and physical size requested
 * at ADD (a derived size is re-derived from the new pixel count), the
 * connector stays connected, and a hotplug event announces the new EDID. The
 * compositor picks the new mode up on its next probe; the monitor keeps its
 * connector, CRTC and identity. Errors are those of LVDA_IOC_ADD, plus
 * -EINVAL when monitor_id is not owned by this file.
 */
struct lvda_set_mode {
	/* IN */
	__u32 monitor_id;       /* as returned by LVDA_IOC_ADD */
	__u32 width;            /* 1..8192 */
	__u32 height;           /* 1..8192 */
	__u32 refresh_mhz;      /* 1000..1000000 (milli-Hz) */
	__u32 flags;            /* LVDA_F_* */
	__u32 reserved[3];      /* MBZ */
};

struct lvda_version {
	__u8 major;
	__u8 minor;
	__u8 patch;
	__u8 flags;             /* supported LVDA_F_* bits */
};

#define LVDA_IOC_ADD      _IOWR(LVDA_IOC_MAGIC, 1, struct lvda_add)
#define LVDA_IOC_REMOVE   _IOW (LVDA_IOC_MAGIC, 2, struct lvda_remove)
#define LVDA_IOC_VERSION  _IOR (LVDA_IOC_MAGIC, 3, struct lvda_version)
#define LVDA_IOC_SET_MODE _IOW (LVDA_IOC_MAGIC, 4, struct lvda_set_mode)

/*
 * Presentation events (protocol >= 2.3).
 *
 * These are DRM driver-private ioctls issued on the lvda DRM card
 * (/dev/dri/cardN), not on /dev/lvda. Both need CAP_SYS_ADMIN, the same
 * privilege drmModeGetFB2() needs to return buffer handles. An older module
 * rejects them with EINVAL.
 *
 * Each CRTC keeps two monotonic counters:
 *   - sequence advances once per completed atomic commit that touches the
 *     CRTC, its primary plane or its cursor plane (page flips, cursor moves,
 *     modesets), after the commit's flip has completed;
 *   - frame_sequence (>= 2.5) advances only on the commits among those that
 *     change what the primary plane shows: a different framebuffer, source
 *     or destination rectangle, or visibility, a modeset, a colour-management
 *     or VRR change, or a connector property change. Cursor-only commits and
 *     re-commits of the same framebuffer leave it alone.
 * A capturer waits with LVDA_DRM_WAIT_PRESENT, then takes the newest
 * presented framebuffer with LVDA_DRM_GET_FRAME. Missed sequences are
 * coalesced: GET_FRAME always returns the newest one. A capturer that
 * composites the cursor itself wakes on `sequence` and calls GET_FRAME only
 * when frame_sequence moved; one that does not draw the cursor can wait on
 * frame_sequence alone with LVDA_PRESENT_REQ_FRAME.
 *
 * Protocol 2.4 adds, without breaking 2.3 callers:
 *   - LVDA_PRESENT_PENDING in lvda_wait_present.flags: a newer commit has
 *     been submitted for the CRTC but has not been presented yet;
 *   - per-plane sync_file fences in lvda_frame, on request. The struct grew
 *     from 112 to 144 bytes. The DRM core zero-fills the tail for a caller
 *     built against 2.3 and copies back only the bytes that caller passed, so
 *     old binaries keep working and never receive fences. A caller built
 *     against 2.4 running on a 2.3 module gets its own input tail back
 *     unchanged; it must trust sync_file_fds only when LVDA_FRAME_SYNC_FILES
 *     is set in flags.
 *
 * Protocol 2.5 grows lvda_wait_present from 32 to 48 bytes the same way:
 * the old `reserved` word becomes `request`, and frame_sequence follows. A
 * 2.5 caller must trust frame_sequence only when LVDA_PRESENT_FRAME_SEQ is
 * set in flags; an older module rejects a nonzero request with EINVAL.
 */
#define LVDA_DRM_IOCTL_BASE    'd'   /* == DRM_IOCTL_BASE */
#define LVDA_DRM_COMMAND_BASE  0x40  /* == DRM_COMMAND_BASE */
#define LVDA_DRM_WAIT_PRESENT  0x00
#define LVDA_DRM_GET_FRAME     0x01

#define LVDA_PRESENT_MAX_TIMEOUT_MS 1000u

/* lvda_wait_present.flags (OUT) */
#define LVDA_PRESENT_CHANGED (1u << 0)  /* waited-on counter differs from the input */
#define LVDA_PRESENT_TIMEOUT (1u << 1)  /* timed out (or query) unchanged */
#define LVDA_PRESENT_PENDING (1u << 2)  /* >= 2.4: newer commit not presented yet */
#define LVDA_PRESENT_FRAME_SEQ (1u << 3) /* >= 2.5: frame_sequence was filled */

/* lvda_wait_present.request (IN, >= 2.5) */
#define LVDA_PRESENT_REQ_FRAME (1u << 0)  /* wait on frame_sequence, not sequence */
#define LVDA_PRESENT_REQ_ALL   LVDA_PRESENT_REQ_FRAME

/* lvda_frame.flags (OUT): exactly one of READY / EMPTY is set. */
#define LVDA_FRAME_READY (1u << 0)  /* descriptors below are valid */
#define LVDA_FRAME_EMPTY (1u << 1)  /* CRTC off or no visible primary fb */
#define LVDA_FRAME_SYNC_FILES (1u << 2) /* >= 2.4: sync_file_fds were filled */

/* lvda_frame.request (IN, >= 2.4) */
#define LVDA_FRAME_REQ_SYNC_FILES (1u << 0)  /* export per-plane write fences */
#define LVDA_FRAME_REQ_ALL        LVDA_FRAME_REQ_SYNC_FILES

#define LVDA_FRAME_MAX_PLANES 4u

/*
 * Wait until crtc_id's presentation sequence differs from `sequence`, or
 * timeout_ms passes. timeout_ms == 0 is a non-blocking query. Returns the
 * newest sequence and its CLOCK_MONOTONIC completion time either way.
 * PENDING (>= 2.4) means another commit for this CRTC is in flight, so a
 * newer presentation will follow within about one refresh period.
 * With LVDA_PRESENT_REQ_FRAME (>= 2.5) the wait compares frame_sequence
 * instead, and `sequence` is output only.
 */
struct lvda_wait_present {
	__u32 crtc_id;          /* IN: DRM CRTC object id */
	__u32 timeout_ms;       /* IN: 0..LVDA_PRESENT_MAX_TIMEOUT_MS */
	__u64 sequence;         /* IN: last seen; OUT: newest */
	__u64 timestamp_ns;     /* OUT: CLOCK_MONOTONIC time of `sequence` */
	__u32 flags;            /* OUT: LVDA_PRESENT_* */
	__u32 request;          /* IN: LVDA_PRESENT_REQ_* (MBZ before 2.5) */
	/* protocol >= 2.5 */
	__u64 frame_sequence;   /* IN: last seen (REQ_FRAME); OUT: newest */
	__u64 reserved;         /* MBZ */
};

/*
 * Export the newest presented primary-plane framebuffer of crtc_id. The
 * sequence, timestamp, layout and DMA-BUFs all describe the same
 * presentation. A PRIME-imported buffer (the usual case: the compositor
 * renders on a GPU and scans out here) is returned as its original DMA-BUF,
 * so the encoder reads the render GPU's memory with no copy. dma_buf_fds
 * are close-on-exec and owned by the caller; unused entries are -1.
 *
 * With LVDA_FRAME_REQ_SYNC_FILES (>= 2.4), sync_file_fds[i] is a
 * close-on-exec sync_file for the unsignalled write fences on plane i's
 * buffer, or -1 when there are none. Waiting on it before reading covers
 * writes already started when GET_FRAME ran, not ones that start later.
 * The atomic commit already waits for the producer's fences before the
 * frame is presented, so -1 is the normal result; a fence appears only
 * when the producer has started writing the buffer again since it was
 * presented.
 */
struct lvda_frame {
	__u32 crtc_id;          /* IN: DRM CRTC object id */
	__u32 flags;            /* OUT: LVDA_FRAME_* */
	__u64 sequence;         /* OUT: presentation sequence of this frame */
	__u64 timestamp_ns;     /* OUT: CLOCK_MONOTONIC time of `sequence` */
	__u64 modifier;         /* OUT: DRM_FORMAT_MOD_INVALID if implicit */
	__u32 width;            /* OUT */
	__u32 height;           /* OUT */
	__u32 fourcc;           /* OUT: DRM_FORMAT_* */
	__u32 plane_count;      /* OUT: valid entries in the arrays below */
	__s32 dma_buf_fds[LVDA_FRAME_MAX_PLANES];  /* OUT */
	__u32 pitches[LVDA_FRAME_MAX_PLANES];      /* OUT */
	__u32 offsets[LVDA_FRAME_MAX_PLANES];      /* OUT */
	__u32 reserved[4];      /* MBZ */
	/* protocol >= 2.4 */
	__u32 request;          /* IN: LVDA_FRAME_REQ_* */
	__s32 sync_file_fds[LVDA_FRAME_MAX_PLANES]; /* IN: MBZ; OUT: fence or -1 */
	__u32 reserved2[3];     /* MBZ */
};

#define DRM_IOCTL_LVDA_WAIT_PRESENT \
	_IOWR(LVDA_DRM_IOCTL_BASE, LVDA_DRM_COMMAND_BASE + LVDA_DRM_WAIT_PRESENT, \
	      struct lvda_wait_present)
#define DRM_IOCTL_LVDA_GET_FRAME \
	_IOWR(LVDA_DRM_IOCTL_BASE, LVDA_DRM_COMMAND_BASE + LVDA_DRM_GET_FRAME, \
	      struct lvda_frame)

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct lvda_add)     == 104, "lvda_add ABI drift");
_Static_assert(sizeof(struct lvda_remove)  == 8,  "lvda_remove ABI drift");
_Static_assert(sizeof(struct lvda_version) == 4,  "lvda_version ABI drift");
_Static_assert(sizeof(struct lvda_set_mode) == 32, "lvda_set_mode ABI drift");
_Static_assert(sizeof(struct lvda_wait_present) == 48, "lvda_wait_present ABI drift");
_Static_assert(sizeof(struct lvda_frame)   == 144, "lvda_frame ABI drift");
#endif

#endif /* _UAPI_LINUX_LVDA_H */
