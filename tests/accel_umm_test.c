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
    CHECK(accel_umm_register(3, &d, memfd, &id_b) == 0, "client 3 creates B");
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

int main(void)
{
    test_metadata_only();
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
