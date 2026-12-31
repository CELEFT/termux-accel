/*
 * accel_umm_test.c - unit tests for the experimental microkernel UMM
 *
 * SPDX-License-Identifier: MIT
 *
 * Pure host test (no device, no NDK): exercises the UBO registry, reference
 * accounting, fd duplication/closing, per-client disconnect cleanup and the
 * mk ops dispatch hooks.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "accel.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int fails;

#define CHECK(cond, name) do { \
    if (cond) printf("  %-36s PASS\n", name); \
    else { printf("  %-36s FAIL (line %d)\n", name, __LINE__); fails++; } \
} while (0)

static int count_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    if (!d)
        return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        n++;
    }
    closedir(d);
    return n;   /* includes the directory fd itself; only deltas matter */
}

static int fd_valid(int fd)
{
    return fd >= 0 && fcntl(fd, F_GETFD) >= 0;
}

static void fill_desc(tva_hw_frame_desc_t *d, uint32_t mem_type)
{
    memset(d, 0, sizeof(*d));
    d->mem_type = mem_type;
    d->fourcc = 0x3231564Eu;      /* 'NV12' */
    d->modifier = 0x123456789abcULL;
    d->width = 3840;
    d->height = 2160;
    d->stride[0] = 4032;
    d->stride[1] = 4032;
    d->offset[0] = 0;
    d->offset[1] = 4032 * 2160;
    d->has_fence = 0;
}

static void test_metadata_only(void)
{
    printf("metadata-only UBO\n");
    accel_umm_reset();
    tva_hw_frame_desc_t d, out;
    fill_desc(&d, TVA_MEM_MEMFD);
    uint64_t id = 0;
    CHECK(accel_umm_register(11, &d, -1, &id) == 0, "register memfd");
    CHECK(accel_umm_publish(id, -1) == 0, "publish id");
    CHECK(id != 0, "id is non-zero");
    CHECK(accel_umm_find(id, &out) == 0, "find");
    CHECK(out.ubo_id == id && out.mem_type == TVA_MEM_MEMFD &&
          out.width == 3840 && out.height == 2160 &&
          out.modifier == d.modifier && out.stride[0] == 4032,
          "descriptor fields preserved");

    int fd = 12345;
    CHECK(accel_umm_import(12, id, &out, &fd) == 0, "import by another client");
    CHECK(fd == -1, "no fd for metadata-only object");
    CHECK(accel_umm_retain(12, id) == 0, "retain");
    CHECK(accel_umm_release(12, id) == 0, "release one");
    CHECK(accel_umm_release(12, id) == 0, "release second");

    accel_umm_stats_t st;
    accel_umm_stats(&st);
    CHECK(st.live_objects == 1, "owner reference keeps object alive");
    CHECK(st.total_created == 1 && st.total_refs == 2,
          "stats count create/import+retain");

    CHECK(accel_umm_release(12, id) == -ENOENT, "releasing too much fails");
    CHECK(accel_umm_client_cleanup(11) == 1, "cleanup owner drops one");
    accel_umm_stats(&st);
    CHECK(st.live_objects == 0 && st.total_released == 1,
          "object freed at refcount zero");
}

static void test_dmabuf_fd_lifecycle(void)
{
    printf("dmabuf fd lifecycle\n");
    accel_umm_reset();
    int base = count_fds();

    int memfd = memfd_create("tva-umm-test", 0);
    CHECK(fd_valid(memfd), "memfd created");
    if (memfd < 0) return;
    if (ftruncate(memfd, 4096) < 0) { /* size is informational for the test */ }

    tva_hw_frame_desc_t d, out;
    fill_desc(&d, TVA_MEM_DMABUF);
    uint64_t id = 0;
    CHECK(accel_umm_register(7, &d, memfd, &id) == 0, "register dmabuf");
    CHECK(accel_umm_publish(id, -1) == 0, "publish id");
    close(memfd);
    CHECK(count_fds() == base + 1, "registry holds exactly one dup");

    int import_fd = -1;
    CHECK(accel_umm_import(8, id, &out, &import_fd) == 0, "import");
    CHECK(fd_valid(import_fd), "import returns valid dup");
    CHECK(out.mem_type == TVA_MEM_DMABUF && out.ubo_id == id,
          "import returns descriptor");
    CHECK(count_fds() == base + 2, "registry + importer hold two fds");
    close(import_fd);
    CHECK(count_fds() == base + 1, "closing import dup leaves registry fd");

    CHECK(accel_umm_release(8, id) == 0, "importer releases");
    CHECK(count_fds() == base + 1, "object fd still held by owner");
    CHECK(accel_umm_release(7, id) == 0, "owner releases");
    CHECK(count_fds() == base, "internal fd closed with last reference");

    accel_umm_stats_t st;
    accel_umm_stats(&st);
    CHECK(st.live_objects == 0, "no live objects");
    CHECK(st.total_fd_dups == 2, "two dups recorded (register + import)");
}

static void test_client_disconnect_cleanup(void)
{
    printf("client disconnect cleanup\n");
    accel_umm_reset();
    int base = count_fds();
    int memfd = memfd_create("tva-umm-clean", 0);
    if (memfd < 0) { CHECK(0, "memfd created"); return; }

    tva_hw_frame_desc_t d, out;
    fill_desc(&d, TVA_MEM_DMABUF);
    uint64_t id_a = 0, id_b = 0;
    CHECK(accel_umm_register(3, &d, memfd, &id_a) == 0, "client 3 creates A");
    CHECK(accel_umm_publish(id_a, -1) == 0, "publish A");
    CHECK(accel_umm_register(3, &d, memfd, &id_b) == 0, "client 3 creates B");
    CHECK(accel_umm_publish(id_b, -1) == 0, "publish B");
    CHECK(id_a != id_b, "ids are distinct");

    int fd = -1;
    CHECK(accel_umm_import(9, id_a, &out, &fd) == 0, "client 9 imports A");
    CHECK(fd_valid(fd), "client 9 got fd");
    close(fd);

    CHECK(accel_umm_client_cleanup(9) == 1, "cleanup client 9 drops 1 ref");
    CHECK(accel_umm_find(id_a, &out) == 0, "A alive while client 3 holds it");

    CHECK(accel_umm_client_cleanup(3) == 2, "cleanup client 3 drops A+B refs");
    accel_umm_stats_t st;
    accel_umm_stats(&st);
    CHECK(st.live_objects == 0, "all objects freed on disconnect");
    CHECK(accel_umm_client_cleanup(3) == 0, "second cleanup is a no-op");
    close(memfd);
    CHECK(count_fds() == base, "no fd leaked after cleanup");
}

static void test_invalid_inputs(void)
{
    printf("invalid inputs\n");
    accel_umm_reset();
    tva_hw_frame_desc_t d, out;
    fill_desc(&d, TVA_MEM_DMABUF);
    uint64_t id = 0;
    int fd = -1;

    CHECK(accel_umm_register(1, NULL, -1, &id) == -EINVAL,
          "register NULL desc rejected");
    CHECK(accel_umm_register(1, &d, -1, NULL) == -EINVAL,
          "register NULL id_out rejected");
    d.mem_type = 99;
    CHECK(accel_umm_register(1, &d, -1, &id) == -EINVAL,
          "register bad mem_type rejected");
    CHECK(accel_umm_import(1, 0xdeadbeefULL, &out, &fd) == -ENOENT,
          "import unknown id rejected");
    CHECK(accel_umm_find(123, NULL) == -EINVAL, "find NULL rejected");
    CHECK(accel_umm_release(1, 123) == -ENOENT,
          "release unknown rejected");
    CHECK(accel_umm_client_cleanup(4242) == 0,
          "cleanup of unknown client is a no-op");

    /* negative fd is not a valid fd to dup: register must refuse */
    d.mem_type = TVA_MEM_DMABUF;
    CHECK(accel_umm_register(1, &d, 9999, &id) < 0,
          "register bad fd rejected");
}

static void test_exhaustion(void)
{
    printf("table exhaustion\n");
    accel_umm_reset();
    tva_hw_frame_desc_t d;
    fill_desc(&d, TVA_MEM_MEMFD);
    int ok = 0;
    for (int i = 0; i < ACCEL_UMM_MAX_UBOS; i++) {
        uint64_t id;
        if (accel_umm_register(1, &d, -1, &id) == 0)
            ok++;
    }
    CHECK(ok == ACCEL_UMM_MAX_UBOS, "fills exactly MAX_UBOS slots");
    uint64_t id;
    CHECK(accel_umm_register(1, &d, -1, &id) == -ENOMEM,
          "one past MAX_UBOS is ENOMEM");
    accel_umm_reset();
}

static int g_export_calls, g_import_calls, g_cleanup_calls;
static uint32_t g_cleanup_client;
static int fake_export(void *ctx, void *buf, tva_hw_frame_desc_t *out, int *fd)
{
    (void)ctx; (void)buf; (void)out; (void)fd;
    g_export_calls++;
    return 0;
}
static int fake_import(void *ctx, const tva_hw_frame_desc_t *d, int fd, int f)
{
    (void)ctx; (void)d; (void)fd; (void)f;
    g_import_calls++;
    return 0;
}
static void fake_cleanup(void *ctx, uint32_t client_id)
{
    (void)ctx;
    g_cleanup_calls++;
    g_cleanup_client = client_id;
}

static void test_mk_ops(void)
{
    printf("mk ops dispatch\n");
    accel_umm_reset();
    CHECK(accel_mk_register(NULL) == -EINVAL, "NULL ops rejected");
    CHECK(accel_mk_export_ubo(NULL, NULL, NULL, NULL) == -ENOSYS,
          "no ops -> ENOSYS export");
    CHECK(accel_mk_import_ubo(NULL, NULL, -1, -1) == -ENOSYS,
          "no ops -> ENOSYS import");

    static const accel_mk_ops_t ops = {
        .export_ubo = fake_export,
        .import_ubo = fake_import,
        .cleanup_client = fake_cleanup,
    };
    CHECK(accel_mk_register(&ops) == 0, "register mk ops");
    CHECK(accel_mk_ops() == &ops, "registered ops visible");
    CHECK(accel_mk_export_ubo(NULL, NULL, NULL, NULL) == 0 &&
          g_export_calls == 1, "export dispatched");
    CHECK(accel_mk_import_ubo(NULL, NULL, -1, -1) == 0 &&
          g_import_calls == 1, "import dispatched");
    accel_mk_cleanup_client(NULL, 77);
    CHECK(g_cleanup_calls == 1 && g_cleanup_client == 77,
          "cleanup dispatched with client id");
}


/*
 * test_lifecycle_contract - the P0-B ownership contract (roadmap §3 B4),
 * exercised against the registry as it exists today.  Everything here must
 * keep holding once hardware frames arrive; new failures are contract breaks,
 * not test bugs.
 */
static void test_lifecycle_contract(void)
{
    printf("lifecycle contract (P0-B)\n");
    accel_umm_reset();
    int base = count_fds();
    int memfd = memfd_create("tva-umm-life", 0);
    if (memfd < 0) { CHECK(0, "memfd created"); return; }

    tva_hw_frame_desc_t d, out;
    fill_desc(&d, TVA_MEM_DMABUF);
    uint64_t id = 0;
    int ifd = -1;

    /* --- double release: the second must fail and must not underflow --- */
    CHECK(accel_umm_register(1, &d, memfd, &id) == 0, "register");
    CHECK(accel_umm_publish(id, -1) == 0, "publish id");
    CHECK(accel_umm_import(2, id, &out, &ifd) == 0, "client 2 imports");
    CHECK(accel_umm_release(2, id) == 0, "first release ok");
    CHECK(accel_umm_release(2, id) == -ENOENT, "second release is ENOENT");
    CHECK(accel_umm_find(id, &out) == 0, "object alive while owner holds it");
    close(ifd);
    CHECK(accel_umm_release(1, id) == 0, "owner releases");
    CHECK(accel_umm_find(id, &out) == -ENOENT, "freed when last ref drops");

    /* --- duplicate import from one client: two refs, two releases --- */
    CHECK(accel_umm_register(1, &d, memfd, &id) == 0, "register again");
    CHECK(accel_umm_publish(id, -1) == 0, "publish id");
    CHECK(accel_umm_import(2, id, &out, &ifd) == 0, "import #1");
    int ifd2 = -1;
    CHECK(accel_umm_import(2, id, &out, &ifd2) == 0, "import #2");
    close(ifd); close(ifd2);
    CHECK(accel_umm_release(2, id) == 0, "release ref #1");
    CHECK(accel_umm_find(id, &out) == 0, "still alive with one ref left");
    CHECK(accel_umm_release(2, id) == 0, "release ref #2");
    CHECK(accel_umm_release(2, id) == -ENOENT, "no third ref to release");
    CHECK(accel_umm_release(1, id) == 0, "owner frees it");
    CHECK(accel_umm_find(id, &out) == -ENOENT, "gone after all refs drop");

    /* --- stale handles: ids are monotonic, never reused --- */
    uint64_t id_old = 0, id_new = 0;
    CHECK(accel_umm_register(1, &d, memfd, &id_old) == 0, "register old");
    CHECK(accel_umm_publish(id_old, -1) == 0, "publish old");
    CHECK(accel_umm_release(1, id_old) == 0, "owner frees old");
    CHECK(accel_umm_register(1, &d, memfd, &id_new) == 0, "register new");
    CHECK(accel_umm_publish(id_new, -1) == 0, "publish new");
    CHECK(id_new > id_old, "new id is greater (monotonic, no reuse)");
    CHECK(accel_umm_release(1, id_old) == -ENOENT,
          "stale handle release is ENOENT");
    CHECK(accel_umm_import(3, id_old, &out, &ifd) == -ENOENT,
          "stale handle import is ENOENT");
    CHECK(accel_umm_import(3, id_new, &out, &ifd) == 0,
          "live handle still importable");
    close(ifd);
    CHECK(accel_umm_release(3, id_new) == 0, "importer releases new");
    CHECK(accel_umm_release(1, id_new) == 0, "owner releases new");

    /* --- out-of-order release: free exactly when the LAST ref drops --- */
    CHECK(accel_umm_register(1, &d, memfd, &id) == 0, "register OOO target");
    CHECK(accel_umm_publish(id, -1) == 0, "publish id");
    CHECK(accel_umm_import(2, id, &out, &ifd) == 0, "OOO import a");
    CHECK(accel_umm_import(3, id, &out, &ifd2) == 0, "OOO import b");
    int ifd3 = -1;
    CHECK(accel_umm_import(4, id, &out, &ifd3) == 0, "OOO import c");
    close(ifd); close(ifd2); close(ifd3);
    CHECK(accel_umm_release(3, id) == 0, "middle consumer releases first");
    CHECK(accel_umm_find(id, &out) == 0, "still alive");
    CHECK(accel_umm_release(4, id) == 0, "last consumer releases next");
    CHECK(accel_umm_find(id, &out) == 0, "owner ref keeps it alive");
    CHECK(accel_umm_release(1, id) == 0, "owner releases before consumer");
    CHECK(accel_umm_find(id, &out) == 0, "still alive for consumer a");
    CHECK(accel_umm_release(2, id) == 0, "final consumer releases");
    CHECK(accel_umm_find(id, &out) == -ENOENT, "freed only at the last drop");

    /* --- churn: register/import/cleanup loop leaks no fds or objects --- */
    const int churn = 64;
    for (int i = 0; i < churn; i++) {
        uint64_t cid;
        if (accel_umm_register(1, &d, memfd, &cid) != 0) { CHECK(0, "churn reg"); break; }
        accel_umm_publish(cid, -1);
        int fd_i = -1;
        if (accel_umm_import(50 + (i % 4), cid, &out, &fd_i) == 0) {
            /* importer may vanish without releasing: disconnect cleans up */
            if (i % 2 == 0) accel_umm_release(50 + (i % 4), cid);
            close(fd_i);
        }
        accel_umm_client_cleanup(50 + (i % 4));
        accel_umm_release(1, cid);
    }
    accel_umm_stats_t st;
    accel_umm_stats(&st);
    CHECK(st.live_objects == 0, "churn leaves no live objects");
    CHECK(count_fds() == base + 1,
          "churn leaks no fds (only the test memfd remains)");
    CHECK(st.cleanup_dropped >= churn / 2, "cleanup counter tracked");

    /* --- disconnect during in-flight refs frees exactly the right object --- */
    CHECK(accel_umm_register(1, &d, memfd, &id) == 0, "register target");
    CHECK(accel_umm_publish(id, -1) == 0, "publish id");
    CHECK(accel_umm_register(9, &d, memfd, &(uint64_t){0}) == 0,
          "register unrelated");
    CHECK(accel_umm_import(9, id, &out, &ifd) == 0, "client 9 in-flight");
    close(ifd);
    CHECK(accel_umm_client_cleanup(9) >= 1, "in-flight refs cleaned");
    CHECK(accel_umm_find(id, &out) == 0, "owner ref survives client 9 exit");
    CHECK(accel_umm_release(1, id) == 0, "owner releases target");
    CHECK(count_fds() == base + 1, "fd hygiene restored");

    close(memfd);
    accel_umm_reset();
    CHECK(count_fds() == base, "reset closes everything");
}


/*
 * test_state_machine - the P0-B lifecycle gates now enforced by the
 * registry: PRODUCER_OWNED -> publish -> READY -> import; a frame the
 * producer has not published cannot be imported; the producer fence fd is
 * dup'd on publish and moved out exactly once by take_fence.
 */
static void test_state_machine(void)
{
    int ifd = -1;
    printf("frame state machine (P0-B gates)\n");
    accel_umm_reset();
    int base = count_fds();
    int memfd = memfd_create("tva-umm-state", 0);
    int fence = memfd_create("tva-umm-fence", 0);
    if (memfd < 0 || fence < 0) { CHECK(0, "memfds created"); return; }

    tva_hw_frame_desc_t d, out;
    fill_desc(&d, TVA_MEM_DMABUF);
    uint64_t id = 0;
    accel_umm_state_t st;

    CHECK(accel_umm_register(1, &d, memfd, &id) == 0, "register");
    CHECK(accel_umm_state(id, &st) == 0 && st == ACCEL_UMM_PRODUCER_OWNED,
          "state starts PRODUCER_OWNED");

    CHECK(accel_umm_import(2, id, &out, &(int){-1}) == -EAGAIN,
          "import before publish rejected (-EAGAIN)");
    CHECK(accel_umm_publish(0xdeadbeefULL, -1) == -ENOENT,
          "publish unknown id rejected");
    CHECK(accel_umm_publish(id, 9999) == -EBADF,
          "publish with invalid fence fd rejected");

    CHECK(accel_umm_publish(id, fence) == 0, "publish with producer fence");
    CHECK(accel_umm_publish(id, -1) == -EINVAL, "double publish rejected");
    CHECK(accel_umm_state(id, &st) == 0 && st == ACCEL_UMM_READY,
          "state is READY after publish");

    int taken = -1;
    CHECK(accel_umm_take_fence(id, &taken) == 0 && taken >= 0,
          "take_fence moves the fence out");
    CHECK(fcntl(taken, F_GETFD) & FD_CLOEXEC, "moved fence has CLOEXEC");
    int taken2 = -2;
    CHECK(accel_umm_take_fence(id, &taken2) == 0 && taken2 == -1,
          "second take sees CPU-complete (-1)");
    close(taken);

    CHECK(accel_umm_import(2, id, &out, &ifd) == 0,
          "import allowed once READY");
    close(ifd);
    CHECK(accel_umm_release(2, id) == 0, "consumer releases");
    CHECK(accel_umm_state(id, &st) == 0 && st == ACCEL_UMM_READY,
          "state stays READY while owner holds refs");

    CHECK(accel_umm_release(1, id) == 0, "owner releases");
    CHECK(accel_umm_state(id, &st) == -ENOENT, "freed object has no state");
    CHECK(count_fds() == base + 2,
          "fence fd closed with the object (test memfds remain)");

    /* metadata-only objects follow the same gate */
    uint64_t meta_id = 0;
    fill_desc(&d, TVA_MEM_MEMFD);
    CHECK(accel_umm_register(1, &d, -1, &meta_id) == 0, "register metadata");
    CHECK(accel_umm_import(2, meta_id, &out, &ifd) == -EAGAIN,
          "metadata import before publish rejected");
    CHECK(accel_umm_publish(meta_id, -1) == 0, "publish metadata");
    CHECK(accel_umm_import(2, meta_id, &out, &ifd) == 0 && ifd == -1,
          "metadata import after publish (no fd)");

    close(memfd); close(fence);
    accel_umm_reset();
}


/*
 * test_async_fences - P0-B2: producer ACQUIRE fence is dup'd per consumer
 * (never moved), consumer RELEASE fences park the object in
 * RELEASE_PENDING, and recycle() is the only path back to FREE.  Plain
 * memfds stand in for sync fds: this exercises the fd ownership and state
 * machinery, not kernel fence signaling (device-tested in the probe).
 */
static void test_async_fences(void)
{
    printf("async fences (P0-B2)\n");
    accel_umm_reset();
    int base = count_fds();
    int memfd = memfd_create("tva-umm-async", 0);
    int acq = memfd_create("tva-umm-acq", 0);
    int rel1 = memfd_create("tva-umm-rel1", 0);
    int rel2 = memfd_create("tva-umm-rel2", 0);
    if (memfd < 0 || acq < 0 || rel1 < 0 || rel2 < 0) {
        CHECK(0, "memfds created");
        return;
    }

    tva_hw_frame_desc_t d, out;
    fill_desc(&d, TVA_MEM_DMABUF);
    uint64_t id = 0;
    int a1 = -1, a2 = -1, ifd = -1;

    CHECK(accel_umm_register(1, &d, memfd, &id) == 0, "register");
    CHECK(accel_umm_publish(id, acq) == 0, "publish with ACQUIRE fence");
    CHECK(accel_umm_state(id, &(accel_umm_state_t){0}) == 0,
          "state readable");

    /* two consumers each get their own dup of the ACQUIRE fence */
    CHECK(accel_umm_acquire_fence(id, &a1) == 0 && a1 >= 0,
          "consumer 1 acquire fence dup");
    CHECK(accel_umm_acquire_fence(id, &a2) == 0 && a2 >= 0,
          "consumer 2 acquire fence dup");
    CHECK(a1 != a2, "dups are distinct fds");
    close(a1); close(a2);
    int a3 = -1;
    CHECK(accel_umm_acquire_fence(id, &a3) == 0 && a3 >= 0,
          "registry still holds the original after consumer dups");
    close(a3);

    int ifd1 = -1, ifd2 = -1;
    CHECK(accel_umm_import(2, id, &out, &ifd1) == 0, "consumer 1 imports");
    CHECK(accel_umm_import(3, id, &out, &ifd2) == 0, "consumer 2 imports");
    close(ifd1); close(ifd2);

    /* consumers submit their GPU release fences, then release */
    CHECK(accel_umm_release_fence(id, rel1) == 0, "consumer 1 release fence");
    CHECK(accel_umm_release_fence(id, rel2) == 0, "consumer 2 release fence");
    CHECK(accel_umm_release(2, id) == 0, "consumer 1 releases");
    CHECK(accel_umm_state(id, &(accel_umm_state_t){0}) == 0,
          "object alive (consumer 2 + pending fences)");

    int n = -1;
    CHECK(accel_umm_pending_release(id, &n) == 0 && n == 2,
          "two release fences pending");
    CHECK(accel_umm_release(3, id) == 0, "consumer 2 releases");
    CHECK(accel_umm_release(1, id) == 0, "owner releases (last ref)");
    CHECK(accel_umm_state(id, &(accel_umm_state_t){0}) == 0,
          "state readable after last release");
    accel_umm_state_t st = ACCEL_UMM_FREE;
    accel_umm_state(id, &st);
    CHECK(st == ACCEL_UMM_RELEASE_PENDING,
          "RELEASE_PENDING with fences pending");
    CHECK(accel_umm_find(id, &out) == 0,
          "dma-buf fd still open in RELEASE_PENDING");

    CHECK(accel_umm_recycle(id) == 0, "recycle closes pending fences");
    CHECK(accel_umm_find(id, &out) == -ENOENT, "freed only after recycle");
    CHECK(accel_umm_recycle(id) == -ENOENT, "double recycle rejected");
    CHECK(count_fds() == base + 4,
          "no fd leak (4 test memfds remain)");

    /* recycle guards */
    uint64_t id2 = 0;
    CHECK(accel_umm_register(1, &d, memfd, &id2) == 0, "register guard obj");
    CHECK(accel_umm_publish(id2, -1) == 0, "publish guard (CPU-complete)");
    CHECK(accel_umm_import(2, id2, &out, &ifd) == 0, "import guard");
    close(ifd);
    CHECK(accel_umm_recycle(id2) == -EINVAL,
          "recycle with refs>0 rejected");
    CHECK(accel_umm_release(2, id2) == 0, "consumer releases (no fences)");
    CHECK(accel_umm_release(1, id2) == 0,
          "last release with no fences -> immediate FREE (CPU path)");
    CHECK(accel_umm_recycle(id2) == -ENOENT,
          "CPU path needs no recycle");

    close(memfd); close(acq); close(rel1); close(rel2);
    accel_umm_reset();
    CHECK(count_fds() == base, "all fds back to baseline");
}

int main(void)
{
    test_metadata_only();
    test_state_machine();
    test_async_fences();
    test_lifecycle_contract();
    test_dmabuf_fd_lifecycle();
    test_client_disconnect_cleanup();
    test_invalid_inputs();
    test_exhaustion();
    test_mk_ops();

    if (fails) {
        printf("\nRESULT: FAIL (%d)\n", fails);
        return 1;
    }
    printf("\nRESULT: PASS\n");
    return 0;
}
