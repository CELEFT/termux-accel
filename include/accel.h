/*
 * accel.h - termux-accel backend abstraction
 *
 * SPDX-License-Identifier: MIT
 *
 * "One decode" and "one inference" have the same shape: deliver a group of
 * input tensors, produce a group of output tensors.  Everything that differs
 * belongs in a backend, so the memory pool, the scheduler and the sync layer
 * are written once.
 *
 * Two things changed in protocol v2, and both fix real defects of v1:
 *
 *   1. Version negotiation is now a RANGE, not an equality test.  v1 required
 *      an exact match, which means shipping one new field would have forced
 *      both ends to upgrade in lockstep and broken every stale client.  The
 *      daemon accepts [MIN..MAX], takes the minimum, and downgrades its own
 *      behaviour accordingly.
 *
 *   2. The client can now SUBMIT work.  v1 was one-directional, so inference
 *      and encoding - both of which need the client to supply input - were
 *      structurally impossible.  v2 adds an uplink ring; a session carries
 *      submissions up and results down.
 */
#ifndef ACCEL_H
#define ACCEL_H

#include <stddef.h>
#include <stdint.h>

#include "tva.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------- control hello */
#define ACCEL_HELLO_MAGIC    0x4143434Cu   /* 'A','C','C','L' */
#define ACCEL_HELLO_VERSION_MAX 2u
#define ACCEL_HELLO_VERSION_MIN 1u

typedef enum {
    ACCEL_VDEC = 0,
    ACCEL_VENC,
    ACCEL_NPU,
    ACCEL_GPU,
    ACCEL_CL,
    ACCEL_DEVICE_MAX
} accel_device_t;

/* Capability bits the daemon reports back, so a client can adapt instead of
 * guessing from the version number. */
#define ACCEL_CAP_UPLINK     0x00000001u   /* an uplink ring is available */
#define ACCEL_CAP_FENCE      0x00000002u   /* fences are honoured */
#define ACCEL_CAP_MULTI_SLOT 0x00000004u   /* more than one frame in flight */
#define ACCEL_CAP_DMABUF     0x00000008u   /* session socket accepts DMABUF control requests */

/*
 * The v1 prefix.  EVERY version of the hello starts with exactly these 32
 * bytes, so a daemon can read the prefix alone, learn the client's version,
 * and only then decide how many more bytes to read.
 *
 * This matters more than it looks.  A version RANGE ("accept 1..2") is
 * meaningless if the receiver always reads the newest, largest struct: a real
 * v1 client sends 32 bytes and the daemon would block forever waiting for the
 * 16 that will never come.  Reading the prefix first is what makes range
 * negotiation an actual compatibility guarantee instead of a comment.
 */
struct accel_hello_v1 {
    uint32_t magic;
    uint32_t version;          /* 1 */
    uint32_t device;           /* accel_device_t */
    uint32_t want_slots;       /* downlink ring depth */
    uint64_t want_slot_size;   /* downlink payload bytes per slot */
    uint64_t token;            /* echoed back in the handoff meta */
};

struct accel_hello {
    struct accel_hello_v1 v1;

    /* ---- v2 extension.  Read ONLY when the negotiated version >= 2.
     * Zero means "no uplink wanted", which is also what a v1 client implies
     * by having no field to say otherwise. ---- */
    uint64_t want_up_slots;
    uint64_t want_up_slot_size;
};

/* Compile-time proof that the extension really does sit after the prefix:
 * if someone reorders the struct, this fails instead of silently reading a
 * different field out of a short packet. */
_Static_assert(offsetof(struct accel_hello, want_up_slots) ==
               sizeof(struct accel_hello_v1),
               "the v2 extension must follow the v1 prefix exactly");

/* How many bytes of hello a given version actually sends. */
#define ACCEL_HELLO_BYTES(ver) \
    ((ver) >= 2 ? sizeof(struct accel_hello) : sizeof(struct accel_hello_v1))

/* The daemon's answer, sent as a fixed 64-byte struct immediately before the
 * fd handoff, so the client knows what it actually got before it maps. */
#define ACCEL_REPLY_MAGIC  0x41434C52u   /* 'A','C','L','R' */

struct accel_reply {
    uint32_t magic;
    uint32_t status;           /* 0 = ok, else the session is refused */
    uint32_t version;          /* negotiated version (<= the client's) */
    uint32_t caps;             /* ACCEL_CAP_* */

    uint32_t slots;            /* granted downlink depth */
    uint32_t up_slots;         /* granted uplink depth; 0 = none */
    uint32_t backend_len;      /* bytes of backend name following this struct */
    uint32_t reasons_len;      /* bytes of human-readable text following it */

    uint64_t slot_size;
    uint64_t up_slot_size;
    uint64_t token;
    uint64_t _rsvd;
};

/* Status codes.  Kept stable; a client branches on them. */
#define ACCEL_ST_OK          0u
#define ACCEL_ST_BAD_MAGIC   1u
#define ACCEL_ST_BAD_VERSION 2u
#define ACCEL_ST_BAD_DEVICE  3u
#define ACCEL_ST_BAD_GEOM    4u
#define ACCEL_ST_NO_BACKEND  5u
#define ACCEL_ST_INTERNAL    6u

/* ---------------------------------------------------------- probe digest --
 *
 * The synthetic backend echoes this digest of a submission, and the probe and
 * client recompute it, so a match proves that an answer belongs to THIS
 * request rather than merely that some answer arrived.
 *
 * Sampled on purpose: every 64th byte plus the length.  A full bytewise pass
 * over a 3 MB submission costs ~5 ms of serial multiply chain, which would
 * dominate any throughput measurement and turn the numbers into a report on
 * the digest rather than on the transport.  Sampling keeps the property that
 * a different submission yields a different digest, at 1/64 the cost.
 *
 * All three sides call THIS function, so the definition cannot drift.
 */
static inline uint64_t accel_probe_digest(const void *buf, size_t len)
{
    const uint8_t *b = (const uint8_t *)buf;
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (size_t i = 0; i < len; i += 64)
        h = (h ^ b[i]) * 1099511628211ull;
    h ^= (uint64_t)len;
    return h;
}

/* ------------------------------------------------------------ frame header */
/* Every buffer on either ring starts with this header.  `seq` is the request
 * identity and it is the load-bearing field: it lets the consumer pair a
 * result with the submission that caused it WITHOUT knowing the backend's
 * output order.  Decoders reorder; an NPU may complete out of order.  Pairing
 * by arrival order silently misorders video, which is a class of bug that is
 * only visible once it is on screen.
 *
 * A submission and its result share the same `seq`.  On the uplink the header
 * carries the request; on the downlink it carries the answer. */
#define ACCEL_FRAME_MAGIC  0x46524D32u   /* 'F','R','M','2' */

struct accel_frame_hdr {
    uint32_t magic;
    uint32_t kind;          /* ACCEL_KIND_* */
    uint64_t seq;           /* submission index, starts at 1 */
    uint64_t len;           /* total payload bytes, including this header */
    uint64_t fence;         /* dma-fence for the buffer, 0 = CPU-complete */
};

/* Payload kinds.  The two protocol kinds below are load-bearing; everything
 * from ACCEL_KIND_BACKEND up belongs to a backend. */
#define ACCEL_KIND_RAW      0u   /* synthetic, from the fallback backend */
#define ACCEL_KIND_ECHO     1u   /* answer to a submission, seq paired */
#define ACCEL_KIND_VIDEO    2u   /* a decoded frame (NV12) */
#define ACCEL_KIND_FORMAT   3u   /* geometry descriptor; see below */
#define ACCEL_KIND_EOS      4u   /* end of stream marker */
#define ACCEL_KIND_BACKEND  16u  /* backend-specific kinds start here */

/*
 * Geometry descriptor.  A decoder's output is NOT simply width x height: the
 * hardware aligns the buffer (Qualcomm Venus aligns width to 128 and height
 * to 32), so a 1080p frame arrives in a 1920x1088 buffer, and the visible
 * region is given separately as a crop rectangle.  Without these four numbers
 * the consumer cannot compute where the interleaved UV plane starts, and it
 * will read chroma out of luma - which shows up as a green/pink smear, not as
 * an obvious error.
 *
 * Sent as a payload of kind ACCEL_KIND_FORMAT before the first video frame
 * and again after every output format change.  The consumer MUST apply the
 * newest one it has seen; a mid-stream resolution change otherwise leaves it
 * parsing every following frame with stale geometry.
 */
#define ACCEL_LAYOUT_NV12  0u
#define ACCEL_LAYOUT_I420  1u   /* should never reach the wire: normalised */

struct accel_video_fmt {
    uint32_t width, height;         /* the decoder's reported size */
    uint32_t buf_w, buf_h;          /* the allocated buffer geometry */
    uint32_t stride;                /* bytes per luma row */
    uint32_t slice_height;          /* luma rows in the buffer */
    int32_t  crop_l, crop_t, crop_r, crop_b;   /* visible region, inclusive */
    uint32_t color_format;          /* the raw MediaCodec value, for logs */
    uint32_t layout;                /* ACCEL_LAYOUT_* of what follows */
    uint32_t _rsvd[6];              /* keep this 64 bytes; room to grow */
};

/* ---------------------------------------------------------------- encode */
/*
 * Encode is the mirror image of decode and reuses the same two rings: the
 * client pushes raw frames up, the daemon pushes bitstreams down.  Only two
 * small headers and three payload kinds are new, so no protocol version bump
 * is needed - the session's `device` already selects the backend, so a
 * backend that cannot encode is never handed these kinds.
 *
 * The kinds start at ACCEL_KIND_BACKEND because they belong to the backend,
 * not to the transport.
 */
#define ACCEL_KIND_ENCCFG    (ACCEL_KIND_BACKEND + 0u)  /* up:   encoder setup */
#define ACCEL_KIND_ENCFRAME  (ACCEL_KIND_BACKEND + 1u)  /* up:   one raw frame */
#define ACCEL_KIND_ENCBITS   (ACCEL_KIND_BACKEND + 2u)  /* down: bitstream     */
#define ACCEL_KIND_DECCFG    (ACCEL_KIND_BACKEND + 3u)  /* up:   decoder setup */
#define ACCEL_KIND_UBO_NEW   (ACCEL_KIND_BACKEND + 4u)  /* experimental: UBO descriptor created  */
#define ACCEL_KIND_UBO_REF   (ACCEL_KIND_BACKEND + 5u)  /* experimental: UBO descriptor imported */
#define ACCEL_KIND_UBO_REL   (ACCEL_KIND_BACKEND + 6u)  /* experimental: UBO reference released  */

/* Experimental microkernel control payload for the UBO kinds above.  A backend
 * or transport that adopts UBOs sends this as the slot payload; the fd (when
 * mem_type == TVA_MEM_DMABUF) is delivered separately.  Not yet consumed by
 * any backend: the registry exists so the transport can be wired next. */
struct accel_ubo_msg {
    uint64_t ubo_id;
    uint32_t client_id;
    uint32_t flags;
    uint32_t _rsvd[12];
};

/* Codec numbers rather than MIME strings: a fixed-width wire field keeps the
 * struct byte-identical on both ends, and only the daemon needs the MIME. */
#define ACCEL_CODEC_UNKNOWN 0xFFFFFFFFu  /* let the backend sniff it */
#define ACCEL_CODEC_H264  0u
#define ACCEL_CODEC_HEVC  1u
#define ACCEL_CODEC_VP8   2u
#define ACCEL_CODEC_VP9   3u
#define ACCEL_CODEC_AV1   4u

/*
 * Decoder setup.  The mirror of accel_enc_cfg, and it exists for the same
 * reason: the hello carries ring geometry, not picture size.
 *
 * Why this is NOT optional.  MediaCodec caps adaptive playback at
 * max(w,1920) x max(h,1088) of the size declared at configure() time, and a
 * stream that exceeds that ceiling decodes to ZERO frames while reporting NO
 * error anywhere.  A backend that declares 1920x1080 therefore turns an
 * 810x1440 portrait clip into "handshake fine, not one frame, nothing in any
 * log".  The client knows the real size - it got it from the SPS before it
 * created its decoder context - so it says so here, before the first unit.
 *
 * `codec` may be ACCEL_CODEC_UNKNOWN, which tells the backend to keep sniffing
 * the bitstream; that is what a client without SPS parsing has to do.
 */
struct accel_dec_cfg {
    uint32_t codec;         /* ACCEL_CODEC_* or ACCEL_CODEC_UNKNOWN */
    uint32_t width;
    uint32_t height;
    uint32_t profile;       /* VAProfile, informational */
    uint32_t _rsvd[12];     /* keep this 64 bytes; room to grow */
};

/*
 * Encoder setup.
 *
 * MediaCodec cannot be configured from the hello.  Bitrate, GOP and profile
 * are properties of the STREAM, and a VA-API client only learns them when it
 * creates its encoder configuration - by which time the session is already
 * up.  So the first uplink unit of an encode session carries this struct and
 * the backend builds the codec from it.
 *
 * Idempotent on purpose: sending it again reconfigures, which is exactly what
 * a mid-stream parameter change needs.
 */
struct accel_enc_cfg {
    uint32_t codec;         /* ACCEL_CODEC_* */
    uint32_t width;
    uint32_t height;
    uint32_t bitrate;       /* bits per second */
    uint32_t framerate;     /* frames per second; 0 = leave it to the codec */
    uint32_t gop_seconds;   /* I-frame interval */
    uint32_t profile;       /* VAProfile, for logs and codec choice */
    uint32_t level;
    uint32_t rc_mode;       /* VA_RC_*, informational */
    uint32_t _rsvd[7];      /* keep this 64 bytes; room to grow */
};

/*
 * One raw frame: this header, then the pixels, sent as kind
 * ACCEL_KIND_ENCFRAME.
 *
 * `stride` is the producer's row pitch and is NOT necessarily `width`: every
 * VA surface this project allocates is 64-byte aligned, and MediaCodec's own
 * stride is 128-aligned on Qualcomm.  Sending it explicitly is what stops the
 * encoder from chewing row padding as if it were pixels.
 */
struct accel_enc_frame {
    uint32_t width, height;
    uint32_t stride;
    uint32_t layout;        /* ACCEL_LAYOUT_* of the payload */
    uint32_t uv_offset;     /* byte offset of UV plane; 0 = stride * height */
    uint32_t _rsvd[3];      /* keep this 32 bytes */
};

/* ---------------------------------------------- experimental microkernel --
 *
 * Unified Memory Manager (UMM) + per-backend hooks for the user-space
 * microkernel direction (see doc/MICROKERNEL-EXPERIMENT.md).  Everything in
 * this section is experimental and additive: the existing memfd rings and the
 * vdec/venc backends are unchanged when no backend provides mk ops.
 *
 * The daemon owns the only reference to the duplicated dmabuf fd; clients get
 * their own dup on import and must close it.  Client disconnect calls
 * accel_umm_client_cleanup(client_id), which drops every reference that client
 * held and closes objects whose refcount reaches zero.
 */
typedef struct accel_mk_ops {
    /* Export a native hardware buffer as a UBO; the implementation calls
     * accel_umm_register() with the fd it produced. */
    int  (*export_ubo)(void *ctx, void *native_buf,
                       tva_hw_frame_desc_t *out_desc, int *out_fd);
    /* Import an existing UBO into this backend (zero-copy consume). */
    int  (*import_ubo)(void *ctx, const tva_hw_frame_desc_t *desc,
                       int dmabuf_fd, int fence_fd);
    /* Client disconnect or hardware fault: release backend-side resources. */
    void (*cleanup_client)(void *ctx, uint32_t client_id);
} accel_mk_ops_t;

int  accel_mk_register(const accel_mk_ops_t *ops);
const accel_mk_ops_t *accel_mk_ops(void);
int  accel_mk_export_ubo(void *ctx, void *native_buf,
                         tva_hw_frame_desc_t *out_desc, int *out_fd);
int  accel_mk_import_ubo(void *ctx, const tva_hw_frame_desc_t *desc,
                         int dmabuf_fd, int fence_fd);
void accel_mk_cleanup_client(void *ctx, uint32_t client_id);

#define ACCEL_UMM_MAX_UBOS  256
#define ACCEL_UMM_MAX_REFS  1024

typedef struct accel_umm_stats {
    uint64_t live_objects;
    uint64_t total_created;
    uint64_t total_released;
    uint64_t total_refs;
    uint64_t total_fd_dups;
    uint64_t cleanup_dropped;
} accel_umm_stats_t;

/* Frame lifecycle state (P0-B contract, doc/FRAME-SYNC-DESIGN.md §2).
 *
 *   register  -> PRODUCER_OWNED   (the producer is writing the frame)
 *   publish   -> READY            (write complete; import is now allowed)
 *   release*  -> (refs drop)      ... last ref frees the object back to FREE
 *
 * import before publish is rejected (-EAGAIN): consuming a frame the
 * producer has not finished writing is the exact "half frame read" the
 * contract forbids.  ACCEL_CAP_FENCE stays unset until the fence plumbing
 * has device tests; the fence slots here are scaffolding, not a capability. */
typedef enum {
    ACCEL_UMM_FREE = 0,
    ACCEL_UMM_PRODUCER_OWNED,
    ACCEL_UMM_READY,
    /* refs reached zero while consumer release fences are still pending:
     * the dma-buf fd stays open until accel_umm_recycle() closes them.
     * Skipped entirely on the CPU path (no fences -> immediate FREE). */
    ACCEL_UMM_RELEASE_PENDING,
} accel_umm_state_t;

/* Consumer release fences pending before the buffer may be reused. */
#define ACCEL_UMM_MAX_RELEASE_FENCES 8

/* Register a new UBO owned by client_id; it starts in PRODUCER_OWNED.
 * `dmabuf_fd` may be -1 for metadata only; otherwise the registry dups it
 * and the caller keeps its own fd. */
int  accel_umm_register(int32_t client_id, const tva_hw_frame_desc_t *desc,
                        int dmabuf_fd, uint64_t *ubo_id_out);
/* PRODUCER_OWNED -> READY.  `fence_fd` is the producer ACQUIRE fence - the
 * sync_file that signals when the frame content is safe to consume (e.g.
 * AImageReader_acquireNextImageAsync's out fence) - or -1 when the write is
 * CPU-complete.  The registry dup-holds it and hands a fresh dup to every
 * consumer via accel_umm_acquire_fence(); it is NOT moved.
 * Note: AHardwareBuffer_unlock's out fence only covers CPU access done
 * through lock/unlock and is NOT a MediaCodec producer fence. */
int  accel_umm_publish(uint64_t ubo_id, int fence_fd);
/* Consumer-side dup of the producer ACQUIRE fence (one per consumer; the
 * registry keeps the original until the object is freed).  *fd_out is -1
 * when CPU-complete.  The consumer polls it before reading and closes it
 * after waiting. */
int  accel_umm_acquire_fence(uint64_t ubo_id, int *fd_out);
/* Forwarding helper (single-consumer phase): moves the producer fence out
 * instead of dup'ing.  A second take reports CPU-complete. */
int  accel_umm_take_fence(uint64_t ubo_id, int *fd_out);
/* Consumer release fence: dup'd into the pending set.  Call it when the
 * consumer has queued the buffer for reuse (GPU release fence) - before or
 * after accel_umm_release(); the buffer is reusable only once every pending
 * fence has been signaled and accel_umm_recycle() has run.  Valid fences
 * only (-1 means "no GPU read happened"); cap ACCEL_UMM_MAX_RELEASE_FENCES. */
int  accel_umm_release_fence(uint64_t ubo_id, int fence_fd);
/* Number of consumer release fences still pending. */
int  accel_umm_pending_release(uint64_t ubo_id, int *n_out);
/* RELEASE_PENDING -> FREE: requires refs == 0; closes every pending release
 * fence.  The CPU path (no fences) frees itself at the last release and
 * recycle is not needed. */
int  accel_umm_recycle(uint64_t ubo_id);
/* Current lifecycle state. */
int  accel_umm_state(uint64_t ubo_id, accel_umm_state_t *state_out);
/* Import: adds one reference for client_id, returns the full descriptor and
 * (when present) a fresh dup of the fd.  Caller must close *fd_out. */
int  accel_umm_import(int32_t client_id, uint64_t ubo_id,
                      tva_hw_frame_desc_t *desc_out, int *fd_out);
int  accel_umm_retain(int32_t client_id, uint64_t ubo_id);
int  accel_umm_release(int32_t client_id, uint64_t ubo_id);
/* Metadata lookup without taking a reference. */
int  accel_umm_find(uint64_t ubo_id, tva_hw_frame_desc_t *desc_out);
/* Drop all references held by client_id; returns how many were dropped.
 * Object fds are closed when their last reference goes away. */
int  accel_umm_client_cleanup(int32_t client_id);
void accel_umm_stats(accel_umm_stats_t *out);
/* Test helper: release every object and reset counters. */
void accel_umm_reset(void);

/* --------------------------------------------------------------- backend */
/*
 * Task flags.  A real backend is an ASYNCHRONOUS PIPELINE, not a function:
 * MediaCodec accepts a bitstream unit and may emit zero, one, or several
 * frames later, and it applies backpressure when its input buffers are full.
 * A single "call execute, get a result" contract cannot express that, so the
 * task carries two independent facts instead of one return code:
 *
 *   ACCEL_TF_ACCEPTED  the submission was consumed; the caller may release
 *                      its uplink slot.  If clear, the caller MUST leave the
 *                      submission in the ring and try again later - dropping
 *                      it would silently destroy the reference chain and
 *                      corrupt every following frame.
 *
 *   ACCEL_TF_PRODUCED  a result was written into task->out; the caller
 *                      commits the downlink slot.  If clear, nothing was
 *                      ready: the caller must NOT commit (the ring never
 *                      advanced, so simply retrying is correct).
 *
 * A backend that produces without needing input (the synthetic one) leaves
 * ACCEL_TF_ACCEPTED clear and sets ACCEL_TF_PRODUCED.
 *
 * "Nothing to drain" is also signalled by execute() returning 0 with neither
 * flag set, which is what lets the serve loop interleave input and output
 * without a second thread in the daemon.
 */
#define ACCEL_TF_ACCEPTED  0x00000001u
#define ACCEL_TF_PRODUCED  0x00000002u

typedef struct accel_task {
    void    *out;           /* slot to write into; never NULL */
    size_t   out_cap;
    size_t   out_len;       /* backend sets this when it produces */

    const void *in;         /* the submission, or NULL to mean "drain" */
    size_t   in_len;

    uint64_t seq;
    uint32_t device;
    uint32_t flags;         /* ACCEL_TF_* on return */
    uint64_t fence_in;
    uint64_t timeout_ms;
} accel_task_t;

typedef struct accel_backend_ops {
    const char *name;
    accel_device_t device;

    /* Does this backend need the client to submit work before it can produce
     * anything?  A decoder says 1 (bitstreams arrive on the uplink); a
     * synthetic generator says 0 (it can run free).  The daemon uses this to
     * decide whether an uplink-less session is legitimate. */
    int  needs_input;

    int  (*init)(void);
    int  (*context_create)(void **ctx, const struct accel_hello *hello);

    /* Feed a submission.  task->in is non-NULL.  A backend that ACCEPTS it
     * sets ACCEL_TF_ACCEPTED; one that can also finish synchronously sets
     * ACCEL_TF_PRODUCED and fills task->out.
     *
     * A backend may also treat in == NULL as "generate something with no
     * input" (the synthetic backend does).  That is how the health path
     * works with no uplink at all. */
    int  (*execute)(void *ctx, accel_task_t *task);

    /* Collect ONE asynchronously-completed result into task->out.  NULL when
     * the backend never produces asynchronously.
     *
     * This is deliberately a SEPARATE entry point, not a NULL-input call to
     * execute().  Conflating the two is a real bug: a generator asked to
     * "drain" happily manufactures another frame, so the daemon's drain loop
     * invents results that no submission ever asked for.  Separating them
     * makes "I have nothing pending" (leave flags clear) expressible, which
     * the merged form could not do. */
    int  (*poll_output)(void *ctx, accel_task_t *task);

    int  (*sync)(void *ctx, uint32_t timeout_ms);
    void (*context_destroy)(void *ctx);
    int  (*health)(void);

    /* Experimental microkernel hooks; NULL for existing backends. */
    const accel_mk_ops_t *mk;
} accel_backend_ops_t;

/* -------------------------------------------------------------- registry */
int accel_backend_register(const accel_backend_ops_t *ops);
int accel_backend_count(void);
const accel_backend_ops_t *accel_backend_at(int idx);
const accel_backend_ops_t *accel_backend_by_name(const char *name);

/* Resolve a device to a backend:
 *   1. TERMUX_ACCEL_<DEV>_BACKEND names a registered backend -> use it
 *   2. otherwise the default for that device
 *   3. otherwise any backend for that device
 *   4. otherwise the first registered backend
 * Never returns NULL once anything is registered: a missing backend must not
 * fail a session, because the contract promises a working software path. */
const accel_backend_ops_t *accel_backend_select(accel_device_t dev);
/* Same, but reports how the choice was made (for logs and diagnostics). */
const accel_backend_ops_t *accel_backend_select_ex(accel_device_t dev,
                                                   const char **how);

const char *accel_backend_env_name(accel_device_t dev, char *buf, size_t cap);
const char *accel_device_name(accel_device_t dev);

/* The synthetic backend.  It is not a toy: it exercises pool sizing, the fd
 * handoff, sequence ownership, zero-copy visibility and release accounting,
 * and does so with no codec, no driver and no SELinux permission.  It is what
 * makes link health testable before any hardware backend exists. */
int accel_register_null_backend(void);

#define ACCEL_MAX_SLOTS       32u
#define ACCEL_MAX_SLOT_SIZE   (64ull * 1024ull * 1024ull)
#define ACCEL_MIN_SLOT_SIZE   4096ull

/* Validates the hello against this build's limits and negotiates a version.
 * Returns 0 and fills `ver_out` on success, or an ACCEL_ST_* status. */
uint32_t accel_hello_check(const struct accel_hello *h,
                           uint32_t *ver_out, const char **why);

/* Fills a reply from a validated hello + the chosen backend. */
void accel_reply_fill(struct accel_reply *r, uint32_t status, uint32_t ver,
                      const accel_backend_ops_t *ops,
                      uint32_t slots, uint64_t slot_size,
                      uint32_t up_slots, uint64_t up_slot_size,
                      uint64_t token);

#ifdef __cplusplus
}
#endif
#endif /* ACCEL_H */
