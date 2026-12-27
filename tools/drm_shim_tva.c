/*
 * drm_shim_tva.c - LD_PRELOAD shim that gives Chrome a fake DRM render node.
 *
 * Chrome's VaapiWrapper enumerates /dev/dri with drmGetDevices2() and gives up
 * on VA-API when no device is found.  Inside an Android app's SELinux domain
 * (untrusted_app_25) /dev/dri cannot be listed and its nodes cannot be opened,
 * while the tva driver does not use DRM at all: it talks to acceld over a Unix
 * socket.  This shim answers the libdrm queries Chrome and libva-drm make with
 * a fake render node, so Chrome reaches vaInitialize() and (with
 * LIBVA_DRIVER_NAME=tva) loads the tva driver.
 *
 * Build:
 *   cc -O2 -Wall -Wextra -shared -fPIC -o libtva_drm_shim.so tools/drm_shim_tva.c
 *
 * Use:
 *   LD_PRELOAD=/path/libtva_drm_shim.so \
 *   LIBVA_DRIVER_NAME=tva LIBVA_DRIVERS_PATH=/path/to/vaapi \
 *   google-chrome ...
 *
 * This is a workaround, not a DRM implementation: it lies about a render node
 * that cannot actually be used for DRM ioctls.  Anything beyond enumeration
 * and version/capability queries is not intercepted.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <xf86drm.h>

#define FAKE_NODE_PATH "/tmp/tva_fake_render_node"

__attribute__((constructor)) static void tva_shim_init(void)
{
    int fd = open(FAKE_NODE_PATH, O_CREAT | O_RDWR, 0600);
    if (fd >= 0) close(fd);
    if (getenv("TVA_SHIM_DEBUG"))
        dprintf(2, "[tva-shim] loaded pid=%d\n", (int)getpid());
}

static drmDevicePtr make_device(void)
{
    drmDevicePtr d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->nodes = calloc(DRM_NODE_MAX, sizeof(char *));
    if (!d->nodes) { free(d); return NULL; }
    d->nodes[DRM_NODE_RENDER] = strdup(FAKE_NODE_PATH);
    d->available_nodes = 1 << DRM_NODE_RENDER;
    d->bustype = DRM_BUS_PLATFORM;
    return d;
}

static void free_device(drmDevicePtr d)
{
    if (!d) return;
    if (d->nodes) {
        for (int i = 0; i < DRM_NODE_MAX; i++) free(d->nodes[i]);
        free(d->nodes);
    }
    free(d);
}

int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
    (void)flags;
    if (devices == NULL) return 1;          /* count query */
    if (max_devices < 1) return -1;
    devices[0] = make_device();
    if (!devices[0]) return -1;
    return 1;
}

int drmGetDevices(drmDevicePtr devices[], int max_devices)
{
    return drmGetDevices2(0, devices, max_devices);
}

void drmFreeDevices(drmDevicePtr devices[], int count)
{
    if (!devices) return;
    for (int i = 0; i < count; i++) {
        free_device(devices[i]);
        devices[i] = NULL;
    }
}

int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
    (void)fd; (void)flags;
    if (!device) return -1;
    *device = make_device();
    return *device ? 0 : -1;
}

int drmGetDevice(int fd, drmDevicePtr *device)
{
    return drmGetDevice2(fd, 0, device);
}

void drmFreeDevice(drmDevicePtr *device)
{
    if (device && *device) {
        free_device(*device);
        *device = NULL;
    }
}

int drmGetNodeTypeFromFd(int fd)
{
    (void)fd;
    return DRM_NODE_RENDER;
}

drmVersionPtr drmGetVersion(int fd)
{
    (void)fd;
    drmVersionPtr v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->version_major = 1;
    v->version_minor = 0;
    v->version_patchlevel = 0;
    v->name = strdup("tva");
    v->date = strdup("");
    v->desc = strdup("");
    if (!v->name || !v->date || !v->desc) {
        free(v->name); free(v->date); free(v->desc); free(v);
        return NULL;
    }
    v->name_len = (int)strlen(v->name);
    v->date_len = 0;
    v->desc_len = 0;
    return v;
}

void drmFreeVersion(drmVersionPtr v)
{
    if (!v) return;
    free(v->name);
    free(v->date);
    free(v->desc);
    free(v);
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
    (void)fd; (void)capability;
    if (value) *value = 0;
    return 0;
}

int drmGetMagic(int fd, drm_magic_t *magic)
{
    (void)fd;
    if (magic) *magic = 0;
    return 0;
}

int drmAuthMagic(int fd, drm_magic_t magic)
{
    (void)fd; (void)magic;
    return 0;
}
