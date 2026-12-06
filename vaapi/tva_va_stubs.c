/*
 * tva_va_stubs.c - GENERATED.  Do not edit by hand.
 *
 * SPDX-License-Identifier: MIT
 *
 * Regenerate with:  python3 gen-vtable-stubs.py > tva_va_stubs.c
 *
 * libva rejects a driver whose vtable has ANY NULL entry:
 *     libva error: No valid vtable entry for vaSetImagePalette
 *     libva error: <driver>.so init failed
 *     vaInitialize failed with error code 20
 * It does not skip the hole, so every hook needs a body even though
 * libva will never call most of them on a decode/encode-only driver.
 * The signatures come from <va/va_backend.h> so they cannot drift
 * from the libva this driver is built against.
 */
#include "tva_va.h"

/* Definitions may leave parameters unnamed; silence the rest. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

static VAStatus tva_unimpl_vaTerminate(VADriverContextP ctx)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaQueryConfigProfiles(VADriverContextP ctx, VAProfile *profile_list, int *num_profiles)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaQueryConfigEntrypoints(VADriverContextP ctx, VAProfile profile, VAEntrypoint *entrypoint_list, int *num_entrypoints)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaGetConfigAttributes(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib *attrib_list, int num_attribs)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaCreateConfig(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib *attrib_list, int num_attribs, VAConfigID *config_id)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaDestroyConfig(VADriverContextP ctx, VAConfigID config_id)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaQueryConfigAttributes(VADriverContextP ctx, VAConfigID config_id, VAProfile *profile, VAEntrypoint *entrypoint, VAConfigAttrib *attrib_list, int *num_attribs)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaCreateSurfaces(VADriverContextP ctx, int width, int height, int format, int num_surfaces, VASurfaceID *surfaces)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaDestroySurfaces(VADriverContextP ctx, VASurfaceID *surface_list, int num_surfaces)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaCreateContext(VADriverContextP ctx, VAConfigID config_id, int picture_width, int picture_height, int flag, VASurfaceID *render_targets, int num_render_targets, VAContextID *context)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaDestroyContext(VADriverContextP ctx, VAContextID context)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaCreateBuffer(VADriverContextP ctx, VAContextID context, VABufferType type, unsigned int size, unsigned int num_elements, void *data, VABufferID *buf_id)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaBufferSetNumElements(VADriverContextP ctx, VABufferID buf_id, unsigned int num_elements)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaMapBuffer(VADriverContextP ctx, VABufferID buf_id, void **pbuf)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaUnmapBuffer(VADriverContextP ctx, VABufferID buf_id)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaDestroyBuffer(VADriverContextP ctx, VABufferID buffer_id)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaBeginPicture(VADriverContextP ctx, VAContextID context, VASurfaceID render_target)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaRenderPicture(VADriverContextP ctx, VAContextID context, VABufferID *buffers, int num_buffers)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaEndPicture(VADriverContextP ctx, VAContextID context)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaSyncSurface(VADriverContextP ctx, VASurfaceID render_target)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaQuerySurfaceStatus(VADriverContextP ctx, VASurfaceID render_target, VASurfaceStatus *status)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaQuerySurfaceError(VADriverContextP ctx, VASurfaceID render_target, VAStatus error_status, void **error_info)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaPutSurface(VADriverContextP ctx, VASurfaceID surface, void* draw, short srcx, short srcy, unsigned short srcw, unsigned short srch, short destx, short desty, unsigned short destw, unsigned short desth, VARectangle *cliprects, unsigned int number_cliprects, unsigned int flags)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaQueryImageFormats(VADriverContextP ctx, VAImageFormat *format_list, int *num_formats)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaCreateImage(VADriverContextP ctx, VAImageFormat *format, int width, int height, VAImage *image)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaDeriveImage(VADriverContextP ctx, VASurfaceID surface, VAImage *image)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaDestroyImage(VADriverContextP ctx, VAImageID image)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaSetImagePalette(VADriverContextP ctx, VAImageID image, unsigned char *palette)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaGetImage(VADriverContextP ctx, VASurfaceID surface, int x, int y, unsigned int width, unsigned int height, VAImageID image)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaPutImage(VADriverContextP ctx, VASurfaceID surface, VAImageID image, int src_x, int src_y, unsigned int src_width, unsigned int src_height, int dest_x, int dest_y, unsigned int dest_width, unsigned int dest_height)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaQuerySubpictureFormats(VADriverContextP ctx, VAImageFormat *format_list, unsigned int *flags, unsigned int *num_formats)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaCreateSubpicture(VADriverContextP ctx, VAImageID image, VASubpictureID *subpicture)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaDestroySubpicture(VADriverContextP ctx, VASubpictureID subpicture)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaSetSubpictureImage(VADriverContextP ctx, VASubpictureID subpicture, VAImageID image)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaSetSubpictureChromakey(VADriverContextP ctx, VASubpictureID subpicture, unsigned int chromakey_min, unsigned int chromakey_max, unsigned int chromakey_mask)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaSetSubpictureGlobalAlpha(VADriverContextP ctx, VASubpictureID subpicture, float global_alpha)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaAssociateSubpicture(VADriverContextP ctx, VASubpictureID subpicture, VASurfaceID *target_surfaces, int num_surfaces, short src_x, short src_y, unsigned short src_width, unsigned short src_height, short dest_x, short dest_y, unsigned short dest_width, unsigned short dest_height, unsigned int flags)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaDeassociateSubpicture(VADriverContextP ctx, VASubpictureID subpicture, VASurfaceID *target_surfaces, int num_surfaces)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaQueryDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *attr_list, int *num_attributes)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaGetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *attr_list, int num_attributes)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaSetDisplayAttributes(VADriverContextP ctx, VADisplayAttribute *attr_list, int num_attributes)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaBufferInfo(VADriverContextP ctx, VABufferID buf_id, VABufferType *type, unsigned int *size, unsigned int *num_elements)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaLockSurface(VADriverContextP ctx, VASurfaceID surface, unsigned int *fourcc, unsigned int *luma_stride, unsigned int *chroma_u_stride, unsigned int *chroma_v_stride, unsigned int *luma_offset, unsigned int *chroma_u_offset, unsigned int *chroma_v_offset, unsigned int *buffer_name, void **buffer)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaUnlockSurface(VADriverContextP ctx, VASurfaceID surface)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaGetSurfaceAttributes(VADriverContextP dpy, VAConfigID config, VASurfaceAttrib *attrib_list, unsigned int num_attribs)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaCreateSurfaces2(VADriverContextP ctx, unsigned int format, unsigned int width, unsigned int height, VASurfaceID *surfaces, unsigned int num_surfaces, VASurfaceAttrib *attrib_list, unsigned int num_attribs)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaQuerySurfaceAttributes(VADriverContextP dpy, VAConfigID config, VASurfaceAttrib *attrib_list, unsigned int *num_attribs)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaAcquireBufferHandle(VADriverContextP ctx, VABufferID buf_id, VABufferInfo * buf_info)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaReleaseBufferHandle(VADriverContextP ctx, VABufferID buf_id)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaCreateMFContext(VADriverContextP ctx, VAMFContextID *mfe_context)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaMFAddContext(VADriverContextP ctx, VAMFContextID mf_context, VAContextID context)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaMFReleaseContext(VADriverContextP ctx, VAMFContextID mf_context, VAContextID context)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaMFSubmit(VADriverContextP ctx, VAMFContextID mf_context, VAContextID *contexts, int num_contexts)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaCreateBuffer2(VADriverContextP ctx, VAContextID context, VABufferType type, unsigned int width, unsigned int height, unsigned int *unit_size, unsigned int *pitch, VABufferID *buf_id)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaQueryProcessingRate(VADriverContextP ctx, VAConfigID config_id, VAProcessingRateParameter *proc_buf, unsigned int *processing_rate)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaExportSurfaceHandle(VADriverContextP ctx, VASurfaceID surface_id, uint32_t mem_type, uint32_t flags, void *descriptor)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaSyncSurface2(VADriverContextP ctx, VASurfaceID surface, uint64_t timeout_ns)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaSyncBuffer(VADriverContextP ctx, VABufferID buf_id, uint64_t timeout_ns)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaCopy(VADriverContextP ctx, VACopyObject *dst, VACopyObject *src, VACopyOption option)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

static VAStatus tva_unimpl_vaMapBuffer2(VADriverContextP ctx, VABufferID buf_id, void **pbuf, uint32_t flags)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

#pragma GCC diagnostic pop

/* Point every hook at a stub.  tva_va.c then overwrites the ones it
 * really implements, so adding an implementation can never leave a
 * NULL behind. */
void tva_va_fill_vtable(struct VADriverVTable *vt)
{
    vt->vaTerminate = tva_unimpl_vaTerminate;
    vt->vaQueryConfigProfiles = tva_unimpl_vaQueryConfigProfiles;
    vt->vaQueryConfigEntrypoints = tva_unimpl_vaQueryConfigEntrypoints;
    vt->vaGetConfigAttributes = tva_unimpl_vaGetConfigAttributes;
    vt->vaCreateConfig = tva_unimpl_vaCreateConfig;
    vt->vaDestroyConfig = tva_unimpl_vaDestroyConfig;
    vt->vaQueryConfigAttributes = tva_unimpl_vaQueryConfigAttributes;
    vt->vaCreateSurfaces = tva_unimpl_vaCreateSurfaces;
    vt->vaDestroySurfaces = tva_unimpl_vaDestroySurfaces;
    vt->vaCreateContext = tva_unimpl_vaCreateContext;
    vt->vaDestroyContext = tva_unimpl_vaDestroyContext;
    vt->vaCreateBuffer = tva_unimpl_vaCreateBuffer;
    vt->vaBufferSetNumElements = tva_unimpl_vaBufferSetNumElements;
    vt->vaMapBuffer = tva_unimpl_vaMapBuffer;
    vt->vaUnmapBuffer = tva_unimpl_vaUnmapBuffer;
    vt->vaDestroyBuffer = tva_unimpl_vaDestroyBuffer;
    vt->vaBeginPicture = tva_unimpl_vaBeginPicture;
    vt->vaRenderPicture = tva_unimpl_vaRenderPicture;
    vt->vaEndPicture = tva_unimpl_vaEndPicture;
    vt->vaSyncSurface = tva_unimpl_vaSyncSurface;
    vt->vaQuerySurfaceStatus = tva_unimpl_vaQuerySurfaceStatus;
    vt->vaQuerySurfaceError = tva_unimpl_vaQuerySurfaceError;
    vt->vaPutSurface = tva_unimpl_vaPutSurface;
    vt->vaQueryImageFormats = tva_unimpl_vaQueryImageFormats;
    vt->vaCreateImage = tva_unimpl_vaCreateImage;
    vt->vaDeriveImage = tva_unimpl_vaDeriveImage;
    vt->vaDestroyImage = tva_unimpl_vaDestroyImage;
    vt->vaSetImagePalette = tva_unimpl_vaSetImagePalette;
    vt->vaGetImage = tva_unimpl_vaGetImage;
    vt->vaPutImage = tva_unimpl_vaPutImage;
    vt->vaQuerySubpictureFormats = tva_unimpl_vaQuerySubpictureFormats;
    vt->vaCreateSubpicture = tva_unimpl_vaCreateSubpicture;
    vt->vaDestroySubpicture = tva_unimpl_vaDestroySubpicture;
    vt->vaSetSubpictureImage = tva_unimpl_vaSetSubpictureImage;
    vt->vaSetSubpictureChromakey = tva_unimpl_vaSetSubpictureChromakey;
    vt->vaSetSubpictureGlobalAlpha = tva_unimpl_vaSetSubpictureGlobalAlpha;
    vt->vaAssociateSubpicture = tva_unimpl_vaAssociateSubpicture;
    vt->vaDeassociateSubpicture = tva_unimpl_vaDeassociateSubpicture;
    vt->vaQueryDisplayAttributes = tva_unimpl_vaQueryDisplayAttributes;
    vt->vaGetDisplayAttributes = tva_unimpl_vaGetDisplayAttributes;
    vt->vaSetDisplayAttributes = tva_unimpl_vaSetDisplayAttributes;
    vt->vaBufferInfo = tva_unimpl_vaBufferInfo;
    vt->vaLockSurface = tva_unimpl_vaLockSurface;
    vt->vaUnlockSurface = tva_unimpl_vaUnlockSurface;
    vt->vaGetSurfaceAttributes = tva_unimpl_vaGetSurfaceAttributes;
    vt->vaCreateSurfaces2 = tva_unimpl_vaCreateSurfaces2;
    vt->vaQuerySurfaceAttributes = tva_unimpl_vaQuerySurfaceAttributes;
    vt->vaAcquireBufferHandle = tva_unimpl_vaAcquireBufferHandle;
    vt->vaReleaseBufferHandle = tva_unimpl_vaReleaseBufferHandle;
    vt->vaCreateMFContext = tva_unimpl_vaCreateMFContext;
    vt->vaMFAddContext = tva_unimpl_vaMFAddContext;
    vt->vaMFReleaseContext = tva_unimpl_vaMFReleaseContext;
    vt->vaMFSubmit = tva_unimpl_vaMFSubmit;
    vt->vaCreateBuffer2 = tva_unimpl_vaCreateBuffer2;
    vt->vaQueryProcessingRate = tva_unimpl_vaQueryProcessingRate;
    vt->vaExportSurfaceHandle = tva_unimpl_vaExportSurfaceHandle;
    vt->vaSyncSurface2 = tva_unimpl_vaSyncSurface2;
    vt->vaSyncBuffer = tva_unimpl_vaSyncBuffer;
    vt->vaCopy = tva_unimpl_vaCopy;
    vt->vaMapBuffer2 = tva_unimpl_vaMapBuffer2;
}
