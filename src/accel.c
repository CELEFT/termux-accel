/*
 * accel.c - backend registry, version negotiation, and the synthetic backend
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "accel.h"
#include "tva.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ----------------------------------------------------------------- names */
static const char *const device_names[ACCEL_DEVICE_MAX] = {
    [ACCEL_VDEC] = "VDEC", [ACCEL_VENC] = "VENC", [ACCEL_NPU] = "NPU",
    [ACCEL_GPU]  = "GPU",  [ACCEL_CL]   = "CL",
};

/* Preferred backend name per device.  Registering an implementation under
 * one of these names is all it takes to become the default for that device;
 * nothing else in the tree has to change. */
static const char *const device_default[ACCEL_DEVICE_MAX] = {
    [ACCEL_VDEC] = "null", [ACCEL_VENC] = "null", [ACCEL_NPU] = "null",
    [ACCEL_GPU]  = "null", [ACCEL_CL]   = "null",
};

const char *accel_device_name(accel_device_t dev)
{
    if (dev >= 0 && dev < ACCEL_DEVICE_MAX && device_names[dev])
        return device_names[dev];
    return "?";
}

const char *accel_backend_env_name(accel_device_t dev, char *buf, size_t cap)
{
    snprintf(buf, cap, "TERMUX_ACCEL_%s_BACKEND", accel_device_name(dev));
    return buf;
}

/* -------------------------------------------------------------- registry */
#define ACCEL_MAX_BACKENDS 16
static const accel_backend_ops_t *g_backends[ACCEL_MAX_BACKENDS];
static int g_backend_count = 0;

int accel_backend_register(const accel_backend_ops_t *ops)
{
    if (!ops || !ops->name || !ops->execute)
        return -1;
    if (g_backend_count >= ACCEL_MAX_BACKENDS)
        return -1;
    for (int i = 0; i < g_backend_count; i++)
        if (!strcmp(g_backends[i]->name, ops->name))
            return 0;            /* first registration wins: deterministic */
    g_backends[g_backend_count++] = ops;
    return 0;
}

int accel_backend_count(void) { return g_backend_count; }

const accel_backend_ops_t *accel_backend_at(int idx)
{
    if (idx < 0 || idx >= g_backend_count)
        return NULL;
    return g_backends[idx];
}

const accel_backend_ops_t *accel_backend_by_name(const char *name)
{
    if (!name || !*name)
        return NULL;
    for (int i = 0; i < g_backend_count; i++)
        if (!strcmp(g_backends[i]->name, name))
            return g_backends[i];
    return NULL;
}

const accel_backend_ops_t *accel_backend_select_ex(accel_device_t dev,
                                                   const char **how)
{
    char envname[64];
    accel_backend_env_name(dev, envname, sizeof(envname));

    const char *want = getenv(envname);
    if (want && *want) {
        const accel_backend_ops_t *ops = accel_backend_by_name(want);
        if (ops) {
            if (how) *how = "environment request";
            return ops;
        }
        if (how) *how = "environment named an unknown backend; fell back";
        /* An unavailable request must NOT fail the session: the contract
         * promises a working software path.  Fall through. */
    }

    const accel_backend_ops_t *dflt = accel_backend_by_name(device_default[dev]);
    if (dflt) {
        if (how) *how = "device default";
        return dflt;
    }
    for (int i = 0; i < g_backend_count; i++)
        if (g_backends[i]->device == dev) {
            if (how) *how = "first backend for this device";
            return g_backends[i];
        }
    if (how) *how = "generic fallback";
    return g_backend_count ? g_backends[0] : NULL;
}

const accel_backend_ops_t *accel_backend_select(accel_device_t dev)
{
    return accel_backend_select_ex(dev, NULL);
}

/* ---------------------------------------------------- version negotiation */
uint32_t accel_hello_check(const struct accel_hello *h,
                           uint32_t *ver_out, const char **why)
{
    if (!h || !ver_out || !why)
        return ACCEL_ST_INTERNAL;
    if (h->v1.magic != ACCEL_HELLO_MAGIC) { *why = "bad magic"; return ACCEL_ST_BAD_MAGIC; }
    if (h->v1.device >= ACCEL_DEVICE_MAX) { *why = "unknown device"; return ACCEL_ST_BAD_DEVICE; }

    /* RANGE, not equality.  A client newer than us is clamped down; a client
     * older than MIN is refused.  Either way one side can be upgraded alone,
     * which equality could never allow. */
    if (h->v1.version < ACCEL_HELLO_VERSION_MIN) {
        *why = "client version below the supported minimum";
        return ACCEL_ST_BAD_VERSION;
    }
    uint32_t ver = h->v1.version > ACCEL_HELLO_VERSION_MAX
                       ? ACCEL_HELLO_VERSION_MAX : h->v1.version;

    if (h->v1.want_slots < 2 || h->v1.want_slots > ACCEL_MAX_SLOTS) {
        *why = "downlink depth out of range (2..32)";
        return ACCEL_ST_BAD_GEOM;
    }
    if (h->v1.want_slot_size < ACCEL_MIN_SLOT_SIZE ||
        h->v1.want_slot_size > ACCEL_MAX_SLOT_SIZE) {
        *why = "downlink slot size out of range (4 KiB..64 MiB)";
        return ACCEL_ST_BAD_GEOM;
    }

    /* Uplink geometry only exists from v2.  A v1 client leaves these zero,
     * which is exactly how "no uplink" is expressed, so nothing special is
     * needed - but do not trust a v1 client to have sent zeros if it is
     * actually a v2 struct from a future build. */
    if (ver >= 2 && h->want_up_slots) {
        if (h->want_up_slots < 2 || h->want_up_slots > ACCEL_MAX_SLOTS) {
            *why = "uplink depth out of range (2..32)";
            return ACCEL_ST_BAD_GEOM;
        }
        if (h->want_up_slot_size < ACCEL_MIN_SLOT_SIZE ||
            h->want_up_slot_size > ACCEL_MAX_SLOT_SIZE) {
            *why = "uplink slot size out of range (4 KiB..64 MiB)";
            return ACCEL_ST_BAD_GEOM;
        }
    } else {
        /* A client that does not want an uplink is fine; a client that wants
         * one but is too old to have asked is a client that will never send
         * input, so the daemon must not wait for it. */
    }

    *ver_out = ver;
    *why = "ok";
    return ACCEL_ST_OK;
}

void accel_reply_fill(struct accel_reply *r, uint32_t status, uint32_t ver,
                      const accel_backend_ops_t *ops,
                      uint32_t slots, uint64_t slot_size,
                      uint32_t up_slots, uint64_t up_slot_size,
                      uint64_t token)
{
    if (!r)
        return;
    memset(r, 0, sizeof(*r));
    r->magic     = ACCEL_REPLY_MAGIC;
    r->status    = status;
    r->version   = ver;
    r->slots     = slots;
    r->slot_size = slot_size;
    r->up_slots     = up_slots;
    r->up_slot_size = up_slot_size;
    r->token     = token;
    r->backend_len = ops ? (uint32_t)strlen(ops->name) : 0;

    if (status == ACCEL_ST_OK) {
        if (up_slots)
            r->caps |= ACCEL_CAP_UPLINK;
        if (slots > 1)
            r->caps |= ACCEL_CAP_MULTI_SLOT;
    }
}

/* -------------------------------------------------------- null backend --- */
/*
 * Writes a valid accel_frame_hdr and a rolling body.
 *
 * Two modes, and the second one is the point of v2:
 *
 *   - no submission (in == NULL): emit a synthetic frame.  This is the link
 *     health path, and it works on a session with no uplink.
 *   - with a submission: echo a frame that carries the submission's seq and
 *     a checksum of its bytes.  A client can then verify that the request it
 *     sent is the request that came back, which is what proves the uplink
 *     ring, the daemon's read side and the pairing by seq all work.
 */
/*
 * One entry point, two behaviours, and the distinction is load-bearing:
 *
 *   in != NULL  -> echo.  Accept the submission and answer it with a frame
 *                  carrying the SAME seq and a digest of its bytes, so the
 *                  client can verify request/answer pairing rather than mere
 *                  arrival.
 *   in == NULL  -> generate.  A free-running frame for sessions with no
 *                  uplink.  Only ever reached through execute(); the drain
 *                  path uses poll_output, which this backend does not
 *                  provide, precisely so a generator can never be asked to
 *                  "drain" and invent a frame nobody requested.
 */
static int null_fill(void *ctx, accel_task_t *t)
{
    (void)ctx;
    if (!t || !t->out || t->out_cap < sizeof(struct accel_frame_hdr))
        return -1;

    /* A generated frame must still carry a real, non-zero identity: seq 0 is
     * the "unset" sentinel and a consumer would reject it. */
    if (!t->in || !t->in_len) {
        if (t->seq == 0)
            return -1;
    }

    struct accel_frame_hdr h;
    h.magic = ACCEL_FRAME_MAGIC;
    h.kind  = t->in ? 1u : 0u;     /* 1 = echo of a submission */
    h.seq   = t->seq;
    h.len   = t->out_cap;
    h.fence = 0;

    memcpy(t->out, &h, sizeof(h));
    uint8_t *p = (uint8_t *)t->out + sizeof(h);
    size_t n = t->out_cap - sizeof(h);

    /* A sampled digest of the submission, so the echo is genuinely tied to
     * the request rather than to its length.  Shared definition: see
     * accel_probe_digest() in accel.h. */
    uint64_t sum = 0;
    if (t->in && t->in_len)
        sum = accel_probe_digest(t->in, t->in_len);

    memset(p, (int)(t->seq & 0xff), n);
    if (n >= sizeof(sum))
        memcpy(p, &sum, sizeof(sum));

    t->out_len  = t->out_cap;
    t->flags   |= ACCEL_TF_PRODUCED;

    /* Declare the submission consumed.  Without this the caller cannot tell
     * "handled it" from "could not take it", and would replay the same
     * submission forever - the exact failure the two-flag contract exists to
     * make impossible. */
    if (t->in && t->in_len)
        t->flags |= ACCEL_TF_ACCEPTED;
    return 0;
}

static int null_init(void) { return 0; }
static int null_ctx_create(void **ctx, const struct accel_hello *hello)
{
    (void)hello;
    *ctx = NULL;
    return 0;
}
static int null_sync(void *ctx, uint32_t timeout_ms) { (void)ctx; (void)timeout_ms; return 0; }
static void null_ctx_destroy(void *ctx) { (void)ctx; }
static int null_health(void) { return 0; }

static const accel_backend_ops_t backend_null = {
    .name = "null",
    .device = ACCEL_VDEC,
    /* The synthetic backend can always run free, so it never requires the
     * client to submit anything first. */
    .needs_input = 0,
    .init = null_init,
    .context_create = null_ctx_create,
    .execute = null_fill,
    /* Deliberately NULL: it completes synchronously and has nothing to
     * collect later.  The daemon reads this to decide whether draining is
     * even meaningful. */
    .poll_output = NULL,
    .sync = null_sync,
    .context_destroy = null_ctx_destroy,
    .health = null_health,
};

int accel_register_null_backend(void)
{
    return accel_backend_register(&backend_null);
}
