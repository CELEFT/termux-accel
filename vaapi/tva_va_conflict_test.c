/*
 * tva_va_conflict_test.c - must one picture's slice parameter buffers agree?
 *
 * The synthetic PPS carries num_ref_idx_l0/l1_active_minus1.  When one
 * picture arrives with two VASliceParameterBufferH264 that disagree there is
 * no single correct default: the driver has to refuse instead of letting the
 * last buffer win.  This drives the public VA-API entry points and reads the
 * driver's own diagnostic on stderr to tell a conflict refusal apart from the
 * other ways an end-of-picture can fail.
 *
 * Needs: a running daemon and DISPLAY.  H.264 parameter-set recovery runs by
 * default (no TVA_VA_SPS_SYNTH required).
 *
 * Usage: tva_va_conflict_test conflict|same
 * Exit:  0 the expected diagnostic was (or was not) produced, 1 otherwise,
 *        2 setup failed.
 */
#define _GNU_SOURCE
#include <va/va.h>
#include <va/va_x11.h>

#include <X11/Xlib.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char captured[16384];

static void capture_begin(FILE **tf, int *saved)
{
    fflush(stderr);
    *saved = dup(2);
    *tf = tmpfile();
    if (*tf) dup2(fileno(*tf), 2);
}

static void capture_end(FILE *tf, int saved)
{
    fflush(stderr);
    if (saved >= 0) {
        dup2(saved, 2);
        close(saved);
    }
    if (!tf) return;
    rewind(tf);
    size_t n = fread(captured, 1, sizeof captured - 1, tf);
    captured[n] = '\0';
    fclose(tf);
}

int main(int argc, char **argv)
{
    if (argc < 2 || (strcmp(argv[1], "conflict") && strcmp(argv[1], "same"))) {
        fprintf(stderr, "usage: %s conflict|same\n", argv[0]);
        return 2;
    }
    int conflict = !strcmp(argv[1], "conflict");

    /* The reason is emitted through the driver's debug channel; this test
     * reads it back, so enable it before the driver initialises. */
    setenv("TVA_VA_DEBUG", "1", 1);

    Display *x = XOpenDisplay(NULL);
    if (!x) { fprintf(stderr, "XOpenDisplay failed\n"); return 2; }
    VADisplay dpy = vaGetDisplay(x);
    int major = 0, minor = 0;
    VAStatus st = vaInitialize(dpy, &major, &minor);
    if (st != VA_STATUS_SUCCESS) { fprintf(stderr, "vaInitialize: %s\n", vaErrorStr(st)); return 2; }

    VAConfigID cfg = VA_INVALID_ID;
    st = vaCreateConfig(dpy, VAProfileH264High, VAEntrypointVLD, NULL, 0, &cfg);
    if (st != VA_STATUS_SUCCESS) { fprintf(stderr, "vaCreateConfig: %s\n", vaErrorStr(st)); return 2; }

    VASurfaceID surf[2];
    st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, 1280, 720, surf, 2, NULL, 0);
    if (st != VA_STATUS_SUCCESS) { fprintf(stderr, "vaCreateSurfaces: %s\n", vaErrorStr(st)); return 2; }

    VAContextID ctx = VA_INVALID_ID;
    st = vaCreateContext(dpy, cfg, 1280, 720, VA_PROGRESSIVE, surf, 2, &ctx);
    if (st != VA_STATUS_SUCCESS) { fprintf(stderr, "vaCreateContext: %s\n", vaErrorStr(st)); return 2; }

    VAPictureParameterBufferH264 pic;
    memset(&pic, 0, sizeof pic);
    VASliceParameterBufferH264 s1, s2;
    memset(&s1, 0, sizeof s1);
    memset(&s2, 0, sizeof s2);
    s1.num_ref_idx_l0_active_minus1 = 0;
    s2.num_ref_idx_l0_active_minus1 = conflict ? 2 : 0;

    uint8_t data[] = { 0, 0, 0, 1, 0x65, 0x88 };
    VABufferID bp = VA_INVALID_ID, b1 = VA_INVALID_ID, b2 = VA_INVALID_ID, bd = VA_INVALID_ID;
    st = vaCreateBuffer(dpy, ctx, VAPictureParameterBufferType, sizeof pic, 1, &pic, &bp);
    if (st == VA_STATUS_SUCCESS)
        st = vaCreateBuffer(dpy, ctx, VASliceParameterBufferType, sizeof s1, 1, &s1, &b1);
    if (st == VA_STATUS_SUCCESS)
        st = vaCreateBuffer(dpy, ctx, VASliceParameterBufferType, sizeof s2, 1, &s2, &b2);
    if (st == VA_STATUS_SUCCESS)
        st = vaCreateBuffer(dpy, ctx, VASliceDataBufferType, sizeof data, 1, data, &bd);
    if (st != VA_STATUS_SUCCESS) { fprintf(stderr, "vaCreateBuffer: %s\n", vaErrorStr(st)); return 2; }

    FILE *tf = NULL;
    int saved = -1;
    capture_begin(&tf, &saved);

    vaBeginPicture(dpy, ctx, surf[0]);
    VABufferID bufs[] = { bp, b1, bd, b2 };
    vaRenderPicture(dpy, ctx, bufs, 4);
    st = vaEndPicture(dpy, ctx);

    capture_end(tf, saved);

    const char *joined = strstr(captured, "multi_slice_conflict") ? "yes" : "no";
    int ok = conflict ? (strcmp(joined, "yes") == 0)
                      : (strcmp(joined, "no") == 0);
    printf("  case=%s vaEndPicture=%s diagnostic(multi_slice_conflict)=%s -> %s\n",
           conflict ? "conflict" : "same", vaErrorStr(st), joined,
           ok ? "PASS" : "FAIL");

    /* Close VA and the link cleanly before exit: without vaTerminate() the
     * daemon tears down the MediaCodec session asynchronously on socket EOF,
     * and a test launched milliseconds later can race codec teardown. */
    vaDestroyContext(dpy, ctx);
    vaDestroySurfaces(dpy, surf, 2);
    vaDestroyConfig(dpy, cfg);
    vaTerminate(dpy);
    XCloseDisplay(x);
    return ok ? 0 : 1;
}
