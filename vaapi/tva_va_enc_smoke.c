/*
 * tva_va_enc_smoke.c - drive a real ENCODE through the public VA-API
 *
 * SPDX-License-Identifier: MIT
 *
 * The encode counterpart of tva_va_smoke.c, and written to the same rule: the
 * verdict requires OUTPUT, not successful calls.  Every step of an encode can
 * return VA_STATUS_SUCCESS while the coded buffer stays empty, so a run that
 * reads no bitstream is a FAIL even when nothing reported an error.
 *
 * Usage: tva_va_enc_smoke [frames] [width] [height]
 *
 * Environment: same as tva_va_smoke (LIBVA_DRIVER_NAME=tva, DISPLAY, ...).
 * Exit: 0 if every frame produced a bitstream, 1 otherwise, 2 on setup failure.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <va/va.h>
#include <va/va_x11.h>
#include <va/va_enc_h264.h>

#include <X11/Xlib.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    int frames = (argc > 1) ? atoi(argv[1]) : 10;
    unsigned int w = (argc > 2) ? (unsigned int)atoi(argv[2]) : 1280;
    unsigned int h = (argc > 3) ? (unsigned int)atoi(argv[3]) : 720;
    /* Optional dump so an independent decoder can check the bitstream.
     * Writing it is the whole point of the encode path: a stream that only
     * vaSyncSurface accepts has not been shown to be decodable. */
    const char *out_path = getenv("TVA_VA_ENC_SMOKE_OUT");
    FILE *out = NULL;
    if (out_path && *out_path) {
        out = fopen(out_path, "wb");
        if (!out) {
            fprintf(stderr, "cannot open %s for writing\n", out_path);
            return 2;
        }
    }
    /* H.264 counts in macroblocks, so a frame whose height is not a multiple
     * of 16 would make the slice parameters describe something else. */
    if (w % 16 || h % 16) {
        fprintf(stderr, "width and height must be multiples of 16\n");
        return 2;
    }

    Display *x = XOpenDisplay(NULL);
    if (!x) { fprintf(stderr, "XOpenDisplay failed (set DISPLAY)\n"); return 2; }
    VADisplay dpy = vaGetDisplay(x);
    if (!dpy) { fprintf(stderr, "vaGetDisplay failed\n"); return 2; }

    int major = 0, minor = 0;
    VAStatus st = vaInitialize(dpy, &major, &minor);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaInitialize: %s\n", vaErrorStr(st));
        return 2;
    }
    printf("driver     %s\n", vaQueryVendorString(dpy));
    printf("encode     H.264 High %ux%u, %d frame(s)\n", w, h, frames);

    VAConfigAttrib attrs[2];
    attrs[0].type = VAConfigAttribRTFormat;
    attrs[0].value = VA_RT_FORMAT_YUV420;
    attrs[1].type = VAConfigAttribRateControl;
    attrs[1].value = VA_RC_CBR;

    VAConfigID cfg = VA_INVALID_ID;
    st = vaCreateConfig(dpy, VAProfileH264High, VAEntrypointEncSlice,
                        attrs, 2, &cfg);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaCreateConfig(EncSlice): %s\n", vaErrorStr(st));
        return 2;
    }

    /* One surface PER FRAME.
     *
     * Reusing a small ring of surfaces is what a real encoder does, but it is
     * only legal while the application knows which ones are still in flight.
     * A smoke test that submits the whole batch before collecting anything
     * would be overwriting in-flight input, so give every frame its own. */
    if (frames < 1 || frames > 64) {
        fprintf(stderr, "frames must be 1..64\n");
        return 2;
    }
    VASurfaceID *surf = calloc((size_t)frames, sizeof(*surf));
    VABufferID  *coded = calloc((size_t)frames, sizeof(*coded));
    int         *oksub = calloc((size_t)frames, sizeof(*oksub));
    if (!surf || !coded || !oksub) { fprintf(stderr, "oom\n"); return 2; }

    st = vaCreateSurfaces(dpy, VA_RT_FORMAT_YUV420, w, h, surf,
                          (unsigned int)frames, NULL, 0);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaCreateSurfaces: %s\n", vaErrorStr(st));
        return 2;
    }
    VAContextID ctx = VA_INVALID_ID;
    st = vaCreateContext(dpy, cfg, (int)w, (int)h, VA_PROGRESSIVE, surf,
                         frames, &ctx);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "vaCreateContext: %s\n", vaErrorStr(st));
        return 2;
    }

    const unsigned int mbs_x = w / 16, mbs_y = h / 16;
    int submitted = 0, failed = 0, ok_frames = 0;
    size_t total_bits = 0;
    unsigned char first_head[6];
    int head_len = 0;

    /* ---- phase 1: submit every frame without waiting ---------------------
     * This is how an encoder is actually driven, and it is the only shape that
     * exercises uplink backpressure and seq pairing across several frames in
     * flight at once.  Submit-then-wait would hide both. */
    for (int i = 0; i < frames; i++) {
        VASurfaceID sv = surf[i];

        /* Paint a moving gradient through the same derive+map path an
         * application uses, so the encoder gets real pixels. */
        VAImage img;
        st = vaDeriveImage(dpy, sv, &img);
        if (st != VA_STATUS_SUCCESS) {
            fprintf(stderr, "frame %d: vaDeriveImage: %s\n", i, vaErrorStr(st));
            failed++;
            continue;
        }
        void *pix = NULL;
        if (vaMapBuffer(dpy, img.buf, &pix) == VA_STATUS_SUCCESS && pix) {
            for (unsigned int r = 0; r < h; r++) {
                unsigned char *row = (unsigned char *)pix + (size_t)r * img.pitches[0];
                for (unsigned int c = 0; c < w; c++)
                    row[c] = (unsigned char)((c + r + i * 4) & 0xff);
            }
            unsigned char *uv = (unsigned char *)pix + (size_t)img.pitches[0] * h;
            for (unsigned int r = 0; r < h / 2; r++)
                for (unsigned int c = 0; c < w; c++)
                    uv[(size_t)r * img.pitches[1] + c] = 128;
            vaUnmapBuffer(dpy, img.buf);
        }
        vaDestroyImage(dpy, img.image_id);

        /* Output buffer.  The application allocates it and hands it to the
         * driver through the picture parameter buffer's coded_buf. */
        coded[i] = VA_INVALID_ID;
        st = vaCreateBuffer(dpy, ctx, VAEncCodedBufferType,
                            w * h * 3 / 2, 1, NULL, &coded[i]);
        if (st != VA_STATUS_SUCCESS) {
            fprintf(stderr, "frame %d: coded buffer: %s\n", i, vaErrorStr(st));
            failed++;
            continue;
        }

        VAEncSequenceParameterBufferH264 seq;
        memset(&seq, 0, sizeof(seq));
        seq.level_idc = 40;
        seq.intra_period = 30;
        seq.intra_idr_period = 30;
        seq.ip_period = 1;
        seq.bits_per_second = 4000000;
        seq.max_num_ref_frames = 2;
        seq.picture_width_in_mbs = (uint16_t)mbs_x;
        seq.picture_height_in_mbs = (uint16_t)mbs_y;

        VAEncPictureParameterBufferH264 pic;
        memset(&pic, 0, sizeof(pic));
        pic.coded_buf = coded[i];
        pic.frame_num = (uint16_t)i;
        pic.pic_init_qp = 26;
        pic.num_ref_idx_l0_active_minus1 = 0;
        pic.num_ref_idx_l1_active_minus1 = 0;
        /* These live in the named union `pic_fields.bits`, not at the top
         * level - reading them as direct members does not compile. */
        pic.pic_fields.bits.idr_pic_flag = (i == 0);
        pic.pic_fields.bits.reference_pic_flag = 1;

        VAEncSliceParameterBufferH264 slice;
        memset(&slice, 0, sizeof(slice));
        slice.macroblock_address = 0;
        slice.num_macroblocks = mbs_x * mbs_y;

        VABufferID bufs[3];
        vaCreateBuffer(dpy, ctx, VAEncSequenceParameterBufferType,
                       sizeof(seq), 1, &seq, &bufs[0]);
        vaCreateBuffer(dpy, ctx, VAEncPictureParameterBufferType,
                       sizeof(pic), 1, &pic, &bufs[1]);
        vaCreateBuffer(dpy, ctx, VAEncSliceParameterBufferType,
                       sizeof(slice), 1, &slice, &bufs[2]);

        st = vaBeginPicture(dpy, ctx, sv);
        if (st == VA_STATUS_SUCCESS)
            st = vaRenderPicture(dpy, ctx, bufs, 3);
        if (st == VA_STATUS_SUCCESS)
            st = vaEndPicture(dpy, ctx);
        for (int b = 0; b < 3; b++)
            vaDestroyBuffer(dpy, bufs[b]);

        if (st != VA_STATUS_SUCCESS) {
            fprintf(stderr, "frame %d: picture failed: %s\n", i, vaErrorStr(st));
            failed++;
            continue;
        }
        oksub[i] = 1;
        submitted++;
    }
    printf("submitted  %d/%d frames\n", submitted, frames);

    /* ---- phase 2: collect ------------------------------------------------ */
    for (int i = 0; i < frames; i++) {
        if (!oksub[i])
            continue;

        st = vaSyncSurface(dpy, surf[i]);
        if (st != VA_STATUS_SUCCESS) {
            fprintf(stderr, "frame %d: vaSyncSurface: %s\n", i, vaErrorStr(st));
            /* One failing frame is representative: every later one pays the
             * same timeout for the same reason.  The rest still count as
             * failed, so the verdict stays honest. */
            failed += frames - i;
            fprintf(stderr, "           (stopping: the first frame already "
                            "produced nothing)\n");
            break;
        }

        void *cb = NULL;
        st = vaMapBuffer(dpy, coded[i], &cb);
        if (st == VA_STATUS_SUCCESS && cb) {
            VACodedBufferSegment *seg = (VACodedBufferSegment *)cb;
            size_t got = 0;
            for (int guard = 0; seg && guard < 64; guard++) {
                got += seg->size;
                if (out && seg->size && seg->buf)
                    fwrite(seg->buf, 1, seg->size, out);
                if (head_len < 6 && seg->size) {
                    const unsigned char *p = seg->buf;
                    for (size_t k = 0; k < seg->size && head_len < 6; k++)
                        first_head[head_len++] = p[k];
                }
                seg = seg->next;
            }
            if (got) { ok_frames++; total_bits += got; }
            else fprintf(stderr, "frame %d: coded buffer was empty\n", i);
            vaUnmapBuffer(dpy, coded[i]);
        } else {
            fprintf(stderr, "frame %d: vaMapBuffer(coded): %s\n", i, vaErrorStr(st));
            failed++;
        }
    }

    if (out) {
        fclose(out);
        printf("dumped     %s\n", out_path);
    }
    printf("frames     %d/%d produced a bitstream, %zu bytes total\n",
           ok_frames, frames, total_bits);
    if (head_len) {
        printf("head       ");
        for (int i = 0; i < head_len; i++) printf("%02x", first_head[i]);
        /* 00 00 00 01 or 00 00 01 is what makes it Annex-B and therefore
         * feedable to any decoder without a container. */
        int sc = (head_len >= 4 && first_head[0] == 0 && first_head[1] == 0 &&
                  ((first_head[2] == 1) ||
                   (first_head[2] == 0 && first_head[3] == 1)));
        printf("  %s\n", sc ? "(Annex-B start code: yes)" : "(NO start code!)");
    }

    vaDestroyContext(dpy, ctx);
    vaDestroySurfaces(dpy, surf, (int)frames);
    vaDestroyConfig(dpy, cfg);
    vaTerminate(dpy);
    XCloseDisplay(x);

    int ok = (failed == 0) && (ok_frames == frames);
    free(surf); free(coded); free(oksub);
    printf("result     %s (%d/%d frames, %d failed)\n",
           ok ? "PASS" : "FAIL", ok_frames, frames, failed);
    if (!ok && failed == 0)
        printf("           every call succeeded but NO BITSTREAM came back.  With the\\n"
               "           null backend that is expected: it never emits\\n"
               "           ACCEL_KIND_ENCBITS.  A real verdict needs\\n"
               "           TERMUX_ACCEL_VENC_BACKEND=venc.mediacodec on the Termux side.\\n");
    return ok ? 0 : 1;
}
