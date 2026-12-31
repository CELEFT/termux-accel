/*
 * accel_umm.c - experimental Unified Memory Manager (microkernel scaffolding)
 *
 * SPDX-License-Identifier: MIT
 *
 * Owns the daemon-side table of Unified Buffer Objects (UBOs): a duplicated
 * dmabuf/memfd fd, a 64-byte hardware frame descriptor and reference counts
 * attributed to client ids.  A client that disconnects is cleaned up with
 * accel_umm_client_cleanup(); when the last reference disappears the internal
 * fd is closed, which is what keeps ION/DMA-BUF memory from leaking on a
 * container crash.
 *
 * The implementation is plain POSIX/pthreads on purpose: it must build both
 * with the container host compiler (for the unit test) and with the NDK.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "accel.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <unistd.h>

struct umm_obj {
    int in_use;
    uint64_t id;
    tva_hw_frame_desc_t desc;
    int fd;                 /* owned dup, -1 for metadata-only */
    uint32_t refs;
    accel_umm_state_t state;    /* P0-B frame lifecycle */
    int fence_fd;               /* producer ACQUIRE fence, -1 = none */
    /* Consumer release fences pending before reuse (P0-B §2).  fds are
     * dup'd; closed by recycle() or when the object is freed. */
    int release_fd[ACCEL_UMM_MAX_RELEASE_FENCES];
    int n_release;
};

struct umm_ref {
    int in_use;
    int32_t client_id;
    uint64_t ubo_id;
    uint32_t count;         /* aggregated references by one client */
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct umm_obj g_objs[ACCEL_UMM_MAX_UBOS];
static struct umm_ref g_refs[ACCEL_UMM_MAX_REFS];
static uint64_t g_next_id = 1;
static accel_umm_stats_t g_stats;

static const accel_mk_ops_t *g_mk_ops;

static struct umm_obj *find_obj(uint64_t id)
{
    if (!id)
        return NULL;
    for (int i = 0; i < ACCEL_UMM_MAX_UBOS; i++)
        if (g_objs[i].in_use && g_objs[i].id == id)
            return &g_objs[i];
    return NULL;
}

static struct umm_ref *find_ref(int32_t client_id, uint64_t ubo_id)
{
    for (int i = 0; i < ACCEL_UMM_MAX_REFS; i++)
        if (g_refs[i].in_use && g_refs[i].client_id == client_id &&
            g_refs[i].ubo_id == ubo_id)
            return &g_refs[i];
    return NULL;
}

static struct umm_ref *alloc_ref(int32_t client_id, uint64_t ubo_id)
{
    for (int i = 0; i < ACCEL_UMM_MAX_REFS; i++) {
        if (!g_refs[i].in_use) {
            g_refs[i].in_use = 1;
            g_refs[i].client_id = client_id;
            g_refs[i].ubo_id = ubo_id;
            g_refs[i].count = 0;
            return &g_refs[i];
        }
    }
    return NULL;
}

static void drop_ref_count(struct umm_obj *o, uint32_t n)
{
    if (n > o->refs)
        n = o->refs;
    o->refs -= n;
    if (o->refs == 0) {
        if (o->n_release > 0) {
            /* GPU consumers still hold (unsignaled) release fences: keep the
             * dma-buf open until accel_umm_recycle() closes them. */
            o->state = ACCEL_UMM_RELEASE_PENDING;
            return;
        }
        if (o->fd >= 0)
            close(o->fd);
        o->fd = -1;
        if (o->fence_fd >= 0)
            close(o->fence_fd);
        o->fence_fd = -1;
        o->state = ACCEL_UMM_FREE;
        o->in_use = 0;
        g_stats.total_released++;
    }
}

int accel_umm_register(int32_t client_id, const tva_hw_frame_desc_t *desc,
                       int dmabuf_fd, uint64_t *ubo_id_out)
{
    if (!desc || !ubo_id_out)
        return -EINVAL;
    if (desc->mem_type != TVA_MEM_MEMFD && desc->mem_type != TVA_MEM_DMABUF)
        return -EINVAL;

    int dupfd = -1;
    if (dmabuf_fd >= 0) {
        dupfd = fcntl(dmabuf_fd, F_DUPFD_CLOEXEC, 0);
        if (dupfd < 0)
            return -errno;
    }

    pthread_mutex_lock(&g_lock);

    struct umm_obj *o = NULL;
    for (int i = 0; i < ACCEL_UMM_MAX_UBOS; i++) {
        if (!g_objs[i].in_use) {
            o = &g_objs[i];
            break;
        }
    }
    if (!o) {
        pthread_mutex_unlock(&g_lock);
        if (dupfd >= 0)
            close(dupfd);
        return -ENOMEM;
    }

    struct umm_ref *r = alloc_ref(client_id, 0);
    if (!r) {
        pthread_mutex_unlock(&g_lock);
        if (dupfd >= 0)
            close(dupfd);
        return -ENOMEM;
    }

    o->in_use = 1;
    o->id = g_next_id++;
    if (g_next_id == 0)
        g_next_id = 1;          /* id 0 means "none" */
    o->desc = *desc;
    o->desc.ubo_id = o->id;
    o->fd = dupfd;
    o->refs = 1;
    o->state = ACCEL_UMM_PRODUCER_OWNED;
    o->fence_fd = -1;
    o->n_release = 0;
    memset(o->release_fd, 0xff, sizeof(o->release_fd));

    r->ubo_id = o->id;
    r->count = 1;

    g_stats.live_objects++;
    g_stats.total_created++;
    if (dupfd >= 0)
        g_stats.total_fd_dups++;

    *ubo_id_out = o->id;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_state(uint64_t ubo_id, accel_umm_state_t *state_out)
{
    if (!state_out)
        return -EINVAL;
    pthread_mutex_lock(&g_lock);
    struct umm_obj *o = find_obj(ubo_id);
    if (!o) {
        pthread_mutex_unlock(&g_lock);
        return -ENOENT;
    }
    *state_out = o->state;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_publish(uint64_t ubo_id, int fence_fd)
{
    pthread_mutex_lock(&g_lock);
    struct umm_obj *o = find_obj(ubo_id);
    if (!o) {
        pthread_mutex_unlock(&g_lock);
        return -ENOENT;
    }
    if (o->state != ACCEL_UMM_PRODUCER_OWNED) {
        pthread_mutex_unlock(&g_lock);
        return -EINVAL;         /* double publish / publish after release */
    }
    int held = -1;
    if (fence_fd >= 0) {
        held = fcntl(fence_fd, F_DUPFD_CLOEXEC, 0);
        if (held < 0) {
            pthread_mutex_unlock(&g_lock);
            return -errno;
        }
    }
    o->fence_fd = held;
    o->state = ACCEL_UMM_READY;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_acquire_fence(uint64_t ubo_id, int *fd_out)
{
    if (!fd_out)
        return -EINVAL;
    pthread_mutex_lock(&g_lock);
    struct umm_obj *o = find_obj(ubo_id);
    if (!o || !o->in_use) {
        pthread_mutex_unlock(&g_lock);
        return -ENOENT;
    }
    if (o->fence_fd < 0) {
        *fd_out = -1;           /* CPU-complete: nothing to wait on */
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    int dup = fcntl(o->fence_fd, F_DUPFD_CLOEXEC, 0);
    if (dup < 0) {
        pthread_mutex_unlock(&g_lock);
        return -errno;
    }
    *fd_out = dup;              /* one dup PER consumer; original stays */
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_release_fence(uint64_t ubo_id, int fence_fd)
{
    if (fence_fd < 0)
        return -EINVAL;
    pthread_mutex_lock(&g_lock);
    struct umm_obj *o = find_obj(ubo_id);
    if (!o || !o->in_use) {
        pthread_mutex_unlock(&g_lock);
        return -ENOENT;
    }
    if (o->n_release >= ACCEL_UMM_MAX_RELEASE_FENCES) {
        pthread_mutex_unlock(&g_lock);
        return -ENOMEM;
    }
    int dup = fcntl(fence_fd, F_DUPFD_CLOEXEC, 0);
    if (dup < 0) {
        pthread_mutex_unlock(&g_lock);
        return -errno;
    }
    o->release_fd[o->n_release++] = dup;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_pending_release(uint64_t ubo_id, int *n_out)
{
    if (!n_out)
        return -EINVAL;
    pthread_mutex_lock(&g_lock);
    struct umm_obj *o = find_obj(ubo_id);
    if (!o || !o->in_use) {
        pthread_mutex_unlock(&g_lock);
        return -ENOENT;
    }
    *n_out = o->n_release;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_recycle(uint64_t ubo_id)
{
    pthread_mutex_lock(&g_lock);
    struct umm_obj *o = find_obj(ubo_id);
    if (!o || !o->in_use) {
        pthread_mutex_unlock(&g_lock);
        return -ENOENT;
    }
    if (o->refs != 0 || o->state != ACCEL_UMM_RELEASE_PENDING) {
        pthread_mutex_unlock(&g_lock);
        return -EINVAL;         /* consumers still hold it / wrong state */
    }
    for (int i = 0; i < o->n_release; i++)
        if (o->release_fd[i] >= 0)
            close(o->release_fd[i]);
    o->n_release = 0;
    memset(o->release_fd, 0xff, sizeof(o->release_fd));
    o->state = ACCEL_UMM_FREE;
    o->in_use = 0;
    if (o->fence_fd >= 0)
        close(o->fence_fd);     /* registry copy of the ACQUIRE fence */
    o->fence_fd = -1;
    if (o->fd >= 0)
        close(o->fd);
    o->fd = -1;
    g_stats.total_released++;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_take_fence(uint64_t ubo_id, int *fd_out)
{
    if (!fd_out)
        return -EINVAL;
    pthread_mutex_lock(&g_lock);
    struct umm_obj *o = find_obj(ubo_id);
    if (!o || !o->in_use) {
        pthread_mutex_unlock(&g_lock);
        return -ENOENT;
    }
    if (o->fence_fd < 0) {
        *fd_out = -1;           /* CPU-complete: nothing to move */
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    *fd_out = o->fence_fd;      /* move: the forwarder closes it after send */
    o->fence_fd = -1;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_import(int32_t client_id, uint64_t ubo_id,
                     tva_hw_frame_desc_t *desc_out, int *fd_out)
{
    if (!desc_out || !fd_out)
        return -EINVAL;

    pthread_mutex_lock(&g_lock);
    struct umm_obj *o = find_obj(ubo_id);
    if (o && o->state != ACCEL_UMM_READY) {
        /* P0-B: consuming a frame the producer has not published is
         * the half-frame read the contract forbids. */
        pthread_mutex_unlock(&g_lock);
        return -EAGAIN;
    }
    if (!o) {
        pthread_mutex_unlock(&g_lock);
        return -ENOENT;
    }
    struct umm_ref *r = find_ref(client_id, ubo_id);
    if (!r)
        r = alloc_ref(client_id, ubo_id);
    if (!r) {
        pthread_mutex_unlock(&g_lock);
        return -ENOMEM;
    }

    int dupfd = -1;
    if (o->fd >= 0) {
        dupfd = fcntl(o->fd, F_DUPFD_CLOEXEC, 0);
        if (dupfd < 0) {
            int e = errno;
            pthread_mutex_unlock(&g_lock);
            return -e;
        }
    }

    o->refs++;
    r->count++;
    *desc_out = o->desc;
    desc_out->ubo_id = o->id;
    *fd_out = dupfd;

    g_stats.total_refs++;
    if (dupfd >= 0)
        g_stats.total_fd_dups++;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_retain(int32_t client_id, uint64_t ubo_id)
{
    pthread_mutex_lock(&g_lock);
    struct umm_obj *o = find_obj(ubo_id);
    if (!o) {
        pthread_mutex_unlock(&g_lock);
        return -ENOENT;
    }
    struct umm_ref *r = find_ref(client_id, ubo_id);
    if (!r)
        r = alloc_ref(client_id, ubo_id);
    if (!r) {
        pthread_mutex_unlock(&g_lock);
        return -ENOMEM;
    }
    o->refs++;
    r->count++;
    g_stats.total_refs++;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_release(int32_t client_id, uint64_t ubo_id)
{
    pthread_mutex_lock(&g_lock);
    struct umm_obj *o = find_obj(ubo_id);
    struct umm_ref *r = find_ref(client_id, ubo_id);
    if (!o || !r || !r->count) {
        pthread_mutex_unlock(&g_lock);
        return -ENOENT;
    }
    r->count--;
    if (!r->count)
        r->in_use = 0;
    drop_ref_count(o, 1);
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_find(uint64_t ubo_id, tva_hw_frame_desc_t *desc_out)
{
    if (!desc_out)
        return -EINVAL;
    pthread_mutex_lock(&g_lock);
    struct umm_obj *o = find_obj(ubo_id);
    if (!o) {
        pthread_mutex_unlock(&g_lock);
        return -ENOENT;
    }
    *desc_out = o->desc;
    pthread_mutex_unlock(&g_lock);
    return 0;
}

int accel_umm_client_cleanup(int32_t client_id)
{
    int dropped = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < ACCEL_UMM_MAX_REFS; i++) {
        struct umm_ref *r = &g_refs[i];
        if (!r->in_use || r->client_id != client_id)
            continue;
        int32_t n = (int32_t)r->count;
        struct umm_obj *o = find_obj(r->ubo_id);
        r->in_use = 0;
        r->count = 0;
        if (o)
            drop_ref_count(o, (uint32_t)n);
        dropped += n;
    }
    g_stats.cleanup_dropped += (uint64_t)dropped;
    pthread_mutex_unlock(&g_lock);
    return dropped;
}

void accel_umm_stats(accel_umm_stats_t *out)
{
    if (!out)
        return;
    pthread_mutex_lock(&g_lock);
    uint64_t live = 0;
    for (int i = 0; i < ACCEL_UMM_MAX_UBOS; i++)
        if (g_objs[i].in_use)
            live++;
    *out = g_stats;
    out->live_objects = live;
    pthread_mutex_unlock(&g_lock);
}

void accel_umm_reset(void)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < ACCEL_UMM_MAX_UBOS; i++) {
        if (g_objs[i].in_use && g_objs[i].fd >= 0)
            close(g_objs[i].fd);
        if (g_objs[i].in_use && g_objs[i].fence_fd >= 0)
            close(g_objs[i].fence_fd);
        for (int k = 0; k < g_objs[i].n_release; k++)
            if (g_objs[i].release_fd[k] >= 0)
                close(g_objs[i].release_fd[k]);
        g_objs[i].n_release = 0;
        memset(g_objs[i].release_fd, 0xff, sizeof(g_objs[i].release_fd));
        g_objs[i].in_use = 0;
        g_objs[i].fd = -1;
        g_objs[i].fence_fd = -1;
        g_objs[i].refs = 0;
        g_objs[i].state = ACCEL_UMM_FREE;
    }
    memset(g_refs, 0, sizeof(g_refs));
    memset(&g_stats, 0, sizeof(g_stats));
    g_next_id = 1;
    pthread_mutex_unlock(&g_lock);
}

/* ---------------------------------------------------------- mk ops hooks */
int accel_mk_register(const accel_mk_ops_t *ops)
{
    if (!ops)
        return -EINVAL;
    pthread_mutex_lock(&g_lock);
    if (!g_mk_ops)
        g_mk_ops = ops;       /* first registration wins */
    pthread_mutex_unlock(&g_lock);
    return 0;
}

const accel_mk_ops_t *accel_mk_ops(void)
{
    return g_mk_ops;
}

int accel_mk_export_ubo(void *ctx, void *native_buf,
                        tva_hw_frame_desc_t *out_desc, int *out_fd)
{
    if (!g_mk_ops || !g_mk_ops->export_ubo)
        return -ENOSYS;
    return g_mk_ops->export_ubo(ctx, native_buf, out_desc, out_fd);
}

int accel_mk_import_ubo(void *ctx, const tva_hw_frame_desc_t *desc,
                        int dmabuf_fd, int fence_fd)
{
    if (!g_mk_ops || !g_mk_ops->import_ubo)
        return -ENOSYS;
    return g_mk_ops->import_ubo(ctx, desc, dmabuf_fd, fence_fd);
}

void accel_mk_cleanup_client(void *ctx, uint32_t client_id)
{
    if (g_mk_ops && g_mk_ops->cleanup_client)
        g_mk_ops->cleanup_client(ctx, client_id);
}
