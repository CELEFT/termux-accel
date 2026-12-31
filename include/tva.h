/*
 * tva.h - termux-accel shared-memory IPC (protocol v2: bidirectional)
 *
 * SPDX-License-Identifier: MIT
 *
 * v1 had ONE ring: the daemon produced, the client consumed.  That covers
 * decode and encode-output, but it cannot express inference at all: an NPU
 * or VENC client must SUBMIT work, not just receive it.  v2 therefore puts
 * TWO independent rings inside one mapping:
 *
 *   TVA_RING_DOWN  daemon -> client   (decode results, inference outputs)
 *   TVA_RING_UP    client -> daemon   (bitstreams, inference inputs)
 *
 * Each ring keeps the v1 sequence discipline unchanged, so the ownership
 * proof carries over verbatim.  One memfd, one mapping, one handoff message,
 * two eventfds - the control-plane cost does not double.
 *
 * Ring ownership semantics (do NOT change):
 *
 *   slot[i].seq initialised to i
 *   producer publishes : seq = p + 1     (p = position just written)
 *   consumer releases  : seq = p + N     (N = that ring's nslots)
 *
 * Single producer, single consumer per ring; lock free; a slow consumer can
 * never be overwritten.
 *
 * Layout inside the mapping:
 *
 *   [ control block 4096 B ][ ring DOWN slots ][ ring UP slots ]
 *                             ^ring[0].offset   ^ring[1].offset
 */
#ifndef TVA_H
#define TVA_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TVA_MAGIC        0x54564132u   /* 'T','V','A','2' - v1 was ...31 */
#define TVA_VERSION      2u

#define TVA_CTRL_BYTES   4096
#define TVA_SLOT_HDR     64
#define TVA_SLOT_MAXDIM  4
#define TVA_SLOT_MAXTENSOR 4

#define TVA_MAX_RINGS    2
#define TVA_RING_DOWN    0
#define TVA_RING_UP      1

/* ---- tensor descriptor (stub; the rings do not use it yet) ------------ */
enum tva_etype  { TVA_E_U8 = 0, TVA_E_I8, TVA_E_F16, TVA_E_BF16, TVA_E_F32, TVA_E_I32 };
enum tva_layout { TVA_L_LINEAR = 0, TVA_L_NV12, TVA_L_I420, TVA_L_TILED };

struct tva_tensor {
    uint32_t etype;
    uint32_t layout;
    uint32_t ndim;
    uint32_t _rsvd;
    uint32_t dims[TVA_SLOT_MAXDIM];
    uint64_t stride[TVA_SLOT_MAXDIM];
    uint64_t offset;
    uint64_t bytes;
    uint64_t fence;
};

struct tva_tensor_table {
    uint32_t count;
    uint32_t _rsvd;
    struct tva_tensor tensors[TVA_SLOT_MAXTENSOR];
};

/* ---- experimental microkernel UMM descriptors (accel_mk) --------------
 *
 * A hardware frame shared between engines (VDEC -> VideoPipe/GPU) is described
 * by this 64-byte descriptor.  The actual fd travels separately (SCM_RIGHTS on
 * a control channel or a per-session side socket); the UMM registry on the
 * daemon side owns a dup of it and hands out new dups per import.
 */
typedef enum {
    TVA_MEM_MEMFD  = 0,   /* existing CPU shared-memory pool / fallback */
    TVA_MEM_DMABUF = 1,   /* zero-copy AHardwareBuffer / DMA-BUF frame */
} tva_mem_type_t;

typedef struct {
    uint64_t ubo_id;        /* microkernel-global Unified Buffer Object id */
    uint32_t mem_type;      /* tva_mem_type_t */
    uint32_t fourcc;        /* e.g. DRM_FORMAT_NV12 / DRM_FORMAT_ABGR8888 */
    uint64_t modifier;      /* hardware compression modifier (UBWC/AFBC) */
    uint32_t width;
    uint32_t height;
    uint32_t stride[3];
    uint32_t offset[3];
    int32_t  has_fence;     /* a sync_file fd accompanies the transport */
} tva_hw_frame_desc_t;

_Static_assert(sizeof(tva_hw_frame_desc_t) == 64,
               "tva_hw_frame_desc_t is a 64-byte wire descriptor");

/* ---- one ring's descriptor (exactly 256 B, cacheline separated) ------- */
struct tva_ring_desc {
    /* geometry: written once at setup, then read-only */
    uint32_t nslots;
    uint32_t slot_stride;
    uint64_t slot_size;
    uint64_t offset;            /* from the start of the mapping */

    /* counters: each side owns its own */
    uint64_t produced;
    uint64_t consumed;
    uint64_t starved_ns;        /* consumer waited for data */
    uint64_t blocked_ns;        /* producer waited for a free slot */

    /* ownership words - one cacheline each, so the two sides never share */
    uint64_t head __attribute__((aligned(64)));   /* producer-owned */
    uint64_t tail __attribute__((aligned(64)));   /* consumer-owned */

    uint8_t  _pad[64];
};

/* ---- control block (start of the mapping) ----------------------------- */
struct tva_ctl {
    uint32_t magic;
    uint32_t version;
    uint32_t nrings;
    uint32_t flags;

    uint64_t map_size;
    uint64_t total_produced;
    uint64_t total_consumed;
    uint64_t _rsvd;

    struct tva_ring_desc ring[TVA_MAX_RINGS];
};

/* ---- slot header: exactly TVA_SLOT_HDR bytes -------------------------- */
struct tva_slot {
    uint64_t seq;
    uint32_t len;
    uint32_t flags;
    uint64_t stamp;
    uint32_t tensor_count;
    uint32_t _rsvd;
    uint8_t  _pad[TVA_SLOT_HDR - 32];
};

#define TVA_SLOT_DATA(s)  ((uint8_t *)(s) + TVA_SLOT_HDR)

/* ---- configuration ---------------------------------------------------- */
struct tva_cfg {
    uint64_t slot_size;        /* DOWNLINK payload bytes per slot */
    uint32_t nslots;           /* DOWNLINK ring depth */
    uint64_t up_slot_size;     /* UPLINK payload bytes per slot; 0 = no uplink */
    uint32_t up_nslots;        /* UPLINK ring depth; 0 = no uplink */
};

/* ---- channel handle --------------------------------------------------- */
typedef struct tva_channel tva_channel;

/* Which side allocated the pool.  The allocating side ("server", i.e. the
 * Termux daemon) PRODUCES down and CONSUMES up; the attaching side
 * ("client", i.e. the container bridge) is the mirror image. */
typedef enum { TVA_ROLE_SERVER = 0, TVA_ROLE_CLIENT } tva_role_t;

int tva_layout_compute(const struct tva_cfg *cfg,
                       uint32_t stride_out[TVA_MAX_RINGS],
                       uint64_t map_size_out[static 1]);

/* Server: allocate the pool (memfd) + one eventfd per ring, and map it. */
int  tva_create(const struct tva_cfg *cfg, tva_channel **out);
int  tva_channel_fds(tva_channel *ch, int *memfd_out,
                     int *efd_down_out, int *efd_up_out);
const char *tva_channel_name(tva_channel *ch);

/* Client: adopt the fds received over the socket. */
int  tva_attach(int memfd, int efd_down, int efd_up, tva_channel **out);

void tva_close(tva_channel *ch);

tva_role_t tva_role(tva_channel *ch);
struct tva_ctl *tva_ctl_of(tva_channel *ch);
struct tva_ring_desc *tva_ring_of(tva_channel *ch, int ring);

/* Role gates.  Asking to produce into a ring this side does not own, or to
 * consume from one it does not read, is a programming error and returns 0. */
int tva_can_produce(tva_channel *ch, int ring);
int tva_can_consume(tva_channel *ch, int ring);
int tva_ring_enabled(tva_channel *ch, int ring);

/* Payload pointer for a ring position (both sides may compute it). */
void *tva_slot_at(tva_channel *ch, int ring, uint64_t pos);

/* ---- producer API ----------------------------------------------------- */
void *tva_produce_begin(tva_channel *ch, int ring, size_t len,
                        uint64_t *pos_out, uint32_t timeout_ms);
int   tva_produce_commit(tva_channel *ch, int ring, void *slot,
                         size_t len, uint64_t pos);

/* ---- consumer API ----------------------------------------------------- */
const void *tva_peek(tva_channel *ch, int ring, size_t *len_out,
                     uint64_t *pos_out, uint32_t timeout_ms);
int   tva_release(tva_channel *ch, int ring, const void *slot, uint64_t pos);
void *tva_consume_begin(tva_channel *ch, int ring, size_t *len_out,
                        uint64_t *pos_out, uint32_t timeout_ms);

/* ---- wakeup (per ring) ------------------------------------------------ */
int tva_notify(tva_channel *ch, int ring);
int tva_drain(tva_channel *ch, int ring);
int tva_wait(tva_channel *ch, int ring, uint32_t timeout_ms);

/* ---- misc ------------------------------------------------------------- */
uint64_t tva_now_ns(void);
void     tva_sleep_ns(uint64_t ns);

/* ---- per-session control-plane dma-buf allocation ---------------------
 *
 * After the handshake, the same Unix socket stays open for the lifetime of
 * the session.  A client that sees ACCEL_CAP_DMABUF in the reply may send
 * this fixed-size request; the daemon answers with the response struct and
 * `count` dma-buf fds attached via SCM_RIGHTS in the same message.
 *
 * The hello/reply/handoff layouts are deliberately untouched: an old daemon
 * does not advertise the capability and a new driver never sends the request
 * to it; an old driver simply never sends anything.
 */
#define TVA_CTL_MAGIC      0x54444354u   /* 'T','D','C','T' */
#define TVA_CTL_OP_ALLOC   1u
#define TVA_CTL_MAX_FDS    16u

struct tva_ctl_alloc_req {
    uint32_t magic;         /* TVA_CTL_MAGIC */
    uint32_t op;            /* TVA_CTL_OP_ALLOC */
    uint32_t width;         /* visible width, even */
    uint32_t height;        /* visible height, even */
    uint32_t fourcc;        /* DRM_FORMAT_NV12 == VA_FOURCC_NV12 */
    uint32_t count;         /* 1..TVA_CTL_MAX_FDS */
    uint32_t _rsvd[2];
};

struct tva_ctl_alloc_resp {
    uint32_t magic;         /* TVA_CTL_MAGIC */
    uint32_t status;        /* 0 = ok, else failure */
    uint32_t count;         /* number of fds attached to this message */
    uint32_t stride;        /* luma row stride in bytes */
    uint32_t uv_offset;     /* byte offset of the interleaved UV plane */
    uint32_t size;          /* total dma-buf size from fstat */
    uint32_t alloc_h;       /* allocated (possibly aligned) height */
    uint32_t _rsvd;
};

_Static_assert(sizeof(struct tva_ctl_alloc_req) == 32,
               "tva_ctl_alloc_req must stay 32 bytes");
_Static_assert(sizeof(struct tva_ctl_alloc_resp) == 32,
               "tva_ctl_alloc_resp must stay 32 bytes");

/* ---- fd handoff over a Unix socket ------------------------------------ */
#define TVA_HANDOFF_FDS 3      /* memfd, eventfd(down), eventfd(up) */

struct tva_handoff_meta {
    uint64_t slot_size;
    uint64_t map_size;
    uint32_t nslots;
    uint32_t version;
    uint64_t token;

    /* Endpoint identity, filled by the daemon from stat() of its own socket
     * path.  The peer stats the path it connected to and reconciles.  A
     * mismatch means the path does NOT lead to the endpoint that answered -
     * the classic single-file bind-mount staleness, where a restart changes
     * the inode and the container keeps talking to an orphan.  Zero means
     * "not reported"; the peer then skips the check. */
    uint64_t ep_dev;
    uint64_t ep_ino;

    /* uplink ring geometry (v2); up_nslots == 0 means no uplink */
    uint64_t up_slot_size;
    uint32_t up_nslots;
    uint32_t _rsvd;
};

int tva_send_handoff(int sock, const int fds[TVA_HANDOFF_FDS],
                     const struct tva_handoff_meta *meta);
int tva_recv_handoff(int sock, int fds_out[TVA_HANDOFF_FDS],
                     struct tva_handoff_meta *meta);

int tva_selftest(void);

#ifdef __cplusplus
}
#endif
#endif /* TVA_H */
