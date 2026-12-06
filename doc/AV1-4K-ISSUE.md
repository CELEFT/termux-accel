# AV1 4K fails to decode through a VA-API → MediaCodec bridge (2K works, device supports 4K)

> **RESOLVED 2026-12-06 11:38.** Root cause confirmed and fixed; see
> "Resolution" at the end of this file. The report below is kept as the
> evidence trail, exactly as it was written before the cause was known.

Self-contained issue report. Everything below was measured; nothing is inferred
unless it is under "Hypotheses".

## 1. What the system is

Two processes on two sides of a PRoot boundary on an Android phone:

```
Debian/PRoot (aarch64)                    Termux native (Android)
ffmpeg / test client
  → libva
    → tva_drv_video.so   (custom libva driver)
       → AF_UNIX socket + memfd with two SPSC rings + 2 eventfds
                                    →  acceld  (daemon)
                                       → MediaCodec (NDK, C API)
                                          → hardware/software decoder
```

* The libva driver is custom and speaks a private protocol. It is not Mesa.
* The daemon is a normal Android NDK binary running in Termux.
* MediaCodec is driven through the NDK C API (`AMediaCodec_*`,
  `AMediaFormat_*`) in **ByteBuffer mode** (no Surface, no ImageReader).
* Communication: the client submits "units" on an uplink ring; the daemon feeds
  them to MediaCodec and returns finished frames on a downlink ring. Each
  submission carries a `seq` that the daemon passes to MediaCodec as
  `presentationTimeUs` and reads back from the output buffer, so frames can be
  paired with the exact submission that produced them.

## 2. Environment (measured)

| Item | Value |
|---|---|
| Device | vivo V2352A, Qualcomm SM8635 ("pineapple"), Android 14, SDK 34 |
| Kernel | 6.1.57-android14-11-maybe-dirty, aarch64 |
| Container | TMOE Debian (forky/sid) under PRoot, glibc 2.43 |
| NDK | r30 (30.0.16248370), target aarch64-linux-android, API 36 |
| libva | 1.23.0 |
| SELinux | untrusted_app_25 |
| /dev/dri | present but EACCES on open; **not used** |
| Display path | X11 `DISPLAY=:0` (vaGetDisplay), because DRM is denied |

## 3. What works and what does not (same binary, same daemon)

| Stream | Size | Result |
|---|---|---|
| H.264 baseline | 1280×720 | 90/90 frames, PASS |
| H.264 portrait | 810×1440 | 90/90, PASS |
| H.264 odd | 1282×722 | 90/90, PASS |
| HEVC Main | 2560×1440 | 30/30, PASS |
| HEVC Main | 3840×2160 | 30/30, PASS |
| **AV1** | **2560×1440** | **27/30, PASS** |
| **AV1** | **3840×2160** | **0 frames, FAIL** |

So: not "4K is too big" (HEVC 4K works), not "AV1 unsupported" (AV1 2K works).
It is specifically **AV1 + 3840×2160**.

## 4. The device itself CAN decode AV1 4K

A standalone NDK probe (run natively in Termux, no bridge involved) decodes the
exact same IVF file:

```
create: OK
configure: 0
start: 0
fed: 30 frames
out width 3840
out height 2160
out color-format 21          # COLOR_FormatYUV420SemiPlanar (NV12)
output: 30 buffer(s), largest 12441600 B     # 3840*2160*1.5 exactly
```

The probe's format contains ONLY:
`mime=video/av01`, `width`, `height`, `max-input-size=2MB`.
It calls `AMediaCodec_configure` **exactly once**, then `start`.

## 5. Reproducible difference: the failing path configures the codec 3 times

Daemon log, AV1 2560×1440 (**works**), 2 configurations:

```
[mc] configure: codec=0 mime=video/avc 1920x1080 declared=0x0
[mc] configure: started ok
[mc] context ready
[mc] configure: codec=4 mime=video/av01 2560x1440 declared=2560x1440
[mc] configure: started ok
[mc] reconfigured for declared 2560x1440
started ok count: 2
```

Daemon log, AV1 3840×2160 (**produces nothing**), 3 configurations:

```
[mc] configure: codec=0 mime=video/avc 1920x1080 declared=0x0
[mc] configure: started ok
[mc] context ready
[mc] configure: codec=4 mime=video/av01 3840x2160 declared=3840x2160
[mc] configure: started ok
[mc] reconfigured for declared 3840x2160
[mc] configure: codec=4 mime=video/av01 3840x2160 declared=3840x2160
[mc] configure: started ok
started ok count: 3
[4] session end: 0 results (0 B), 25 submissions
```

The third `configure` has **identical** `codec`, `mime`, `w`/`h` and
`declared` values as the second. The rebuild predicate is

```c
changed = (dcfg.width  != (uint32_t)c->declared_w) ||
          (dcfg.height != (uint32_t)c->declared_h) ||
          (new_codec   != c->codec_id);
```

and `c->declared_w/h` and `c->codec_id` were already updated to exactly those
values before the check on the previous DECCFG, so `changed` should be false.
The origin of the third configure has not been located yet.

## 6. Failure mode (measured)

* 19–25 uplink units are submitted and **accepted** by the daemon.
* Trace line per queued unit shows the input fits: `in_len=179865 cap=8847360`.
* MediaCodec emits **no output at all** — not even an
  `INFO_OUTPUT_FORMAT_CHANGED`, so the client never receives a geometry frame.
* No error anywhere: the daemon logs no `execute failed`, no `dequeueOutputBuffer`
  error, no `frame exceeds slot`; the session simply ends when the client times out.
* Forcing queue depth / pipeline depth changes nothing.

## 7. The current configure code (verbatim)

`mc_configure()` — builds the codec from `c->w`, `c->h`, `c->codec_id`:

```c
static int mc_configure(struct mc_ctx *c, const struct accel_hello *hello)
{
    AMediaFormat *fmt = AMediaFormat_new();
    if (!fmt) {
        snprintf(c->why, sizeof(c->why), "AMediaFormat_new failed");
        return -1;
    }

    /* Take the codec from the client when it said so; otherwise start with
     * H.264 and re-derive from the first unit.  A wrong guess fails at the
     * first parameter set, not silently. */
    c->codec_id = (c->declared_codec >= 0) ? c->declared_codec : MC_H264;

    /* The declared size, or a 1080p guess.
     *
     * This is the P0.1 fix.  MediaCodec's adaptive-playback ceiling is
     * max(w,1920) x max(h,1088) of what is configured HERE, and a stream
     * above it decodes to zero frames with no error at all.  Guessing 1080p
     * is what silently killed an 810x1440 portrait clip. */
    if (c->declared_w > 0 && c->declared_h > 0) {
        c->w = c->declared_w;
        c->h = c->declared_h;
    } else {
        c->w = 1920;
        c->h = 1080;
        if (hello && hello->v1.want_slot_size >= 1920ull * 1088ull * 3 / 2) {
            /* keep the defaults; the client's slot size suggests 1080p-class */
        }
    }

    /* Unconditional, and deliberately so: "no codec was ever configured" and
     * "a codec was configured and produced nothing" are indistinguishable in
     * the daemon log without this, and that ambiguity cost two debugging
     * rounds.  It fires once or twice per session. */
    fprintf(stderr, "[mc] configure: codec=%d mime=%s %dx%d declared=%dx%d\n",
            c->codec_id, mc_mime(c->codec_id) ? mc_mime(c->codec_id) : "?",
            c->w, c->h, c->declared_w, c->declared_h);

    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mc_mime(c->codec_id));
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, c->w);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, c->h);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 2 * 1024 * 1024);

    /* adaptive playback: declare the largest size that may appear later, so
     * the codec pre-allocates its output pool and a mid-stream resolution
     * change does not need a reconfigure.  Smaller wastes memory; smaller
     * than the stream forces a reconfigure. */
    /* Adaptive playback is a property of the NAL-based codecs: their SPS can
     * announce a new size mid-stream and the decoder must already own a big
     * enough pool.  AV1, VP8 and VP9 carry no such thing, and constraining
     * those decoders with an exactly-sized ceiling is at best ignored and at
     * worst rejects the stream.  Measured: AV1 2560x1440 decodes, AV1
     * 3840x2160 produces nothing at all, and the only config difference
     * between them is these numbers. */
    if (c->codec_id == MC_H264 || c->codec_id == MC_HEVC) {
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_WIDTH,
                              c->w > 1920 ? c->w : 1920);
        AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_HEIGHT,
                              c->h > 1088 ? c->h : 1088);
    }

    /* "low-latency" as a literal string, not AMEDIAFORMAT_KEY_LOW_LATENCY:
     * that symbol is introduced in API 30 while this builds against 29.  The
     * key is just a string; writing it avoids raising the build API and
     * avoids weak-symbol checks.  Older devices ignore unknown keys, which is
     * the pre-existing behaviour and never an error.
     *
     * Why it matters: MediaCodec normally holds 2-3 inputs back, so a
     * consumer that keeps only 3 frames in flight deadlocks against it -
     * each side waits for the other.  DMD_NO_LOW_LATENCY=1 disables the key
     * for decoder diagnostics. */
    if (!getenv("DMD_NO_LOW_LATENCY"))
        AMediaFormat_setInt32(fmt, "low-latency", 1);

    /* Decode order instead of display order.  With B-frames and display
     * order the first frame only emerges after the 4th input, which is the
     * same mutual wait in a different costume.  Forcing this cuts the lag
     * from 4 to 1, so no drain/rebuild is needed.  Vendor extension: absent
     * from NDK headers, ignored elsewhere. */
    if (!getenv("DMD_NO_PICTURE_ORDER"))
        AMediaFormat_setInt32(fmt, "vendor.qti-ext-dec-picture-order.enable", 1);

    c->codec = AMediaCodec_createDecoderByType(mc_mime(c->codec_id));
    if (!c->codec) {
        snprintf(c->why, sizeof(c->why), "no decoder for %s",
                 mc_mime(c->codec_id));
        fprintf(stderr, "[mc] configure FAILED: createDecoderByType\n");
        AMediaFormat_delete(fmt);
        return -1;
    }

    media_status_t st = AMediaCodec_configure(c->codec, fmt, NULL, NULL, 0);
    AMediaFormat_delete(fmt);
    if (st != AMEDIA_OK) {
        /* CRITICAL: once createDecoderByType succeeds, Codec2 has already
         * started its callback thread.  Deleting the codec without stopping
         * it destroys a mutex that thread is using, and the process dies with
         * SIGABRT inside Codec2's own thread.  The blast radius is the whole
         * device: the watchdog restarts into the same failure and hardware
         * decoding is dead everywhere, including codecs that were fine.
         *
         * stop() on a codec that never started is safe - the NDK allows it in
         * the Configured state and returns an error code without crashing.
         * The return value is deliberately ignored: the only goal is letting
         * Codec2 reap its callback thread. */
        AMediaCodec_stop(c->codec);
        AMediaCodec_delete(c->codec);
        c->codec = NULL;
        snprintf(c->why, sizeof(c->why), "configure failed (%d)", (int)st);
        fprintf(stderr, "[mc] configure FAILED: AMediaCodec_configure=%d\n", (int)st);
        return -1;
    }

    st = AMediaCodec_start(c->codec);
    if (st != AMEDIA_OK) {
        AMediaCodec_stop(c->codec);
        AMediaCodec_delete(c->codec);
        c->codec = NULL;
        snprintf(c->why, sizeof(c->why), "start failed (%d)", (int)st);
        fprintf(stderr, "[mc] configure FAILED: AMediaCodec_start=%d\n", (int)st);
        return -1;
    }
    fprintf(stderr, "[mc] configure: started ok\n");
    return 0;
}
```

The DECCFG branch inside `mc_execute()` — the only place that rebuilds the codec:

```c
        if (dh.magic == ACCEL_FRAME_MAGIC && dh.kind == ACCEL_KIND_DECCFG) {
            if (in_len < sizeof(dh) + sizeof(struct accel_dec_cfg)) {
                snprintf(c->why, sizeof(c->why), "short DECCFG (%zu)", in_len);
                c->failed = 1;
                return -1;
            }
            struct accel_dec_cfg dcfg;
            memcpy(&dcfg, in + sizeof(dh), sizeof(dcfg));
            int new_codec = (dcfg.codec == ACCEL_CODEC_UNKNOWN)
                                ? c->codec_id : mc_from_wire(dcfg.codec);
            if (new_codec < 0)
                new_codec = c->codec_id;
            int changed = (dcfg.width  != (uint32_t)c->declared_w) ||
                          (dcfg.height != (uint32_t)c->declared_h) ||
                          (new_codec   != c->codec_id);
            c->declared_w = (int)dcfg.width;
            c->declared_h = (int)dcfg.height;
            c->declared_codec = new_codec;
            c->cfg_seen = 1;
            if (changed && c->codec) {
                /* configure() again is not a thing: the ceiling is baked in,
                 * so the codec is rebuilt.  stop() first - deleting a started
                 * codec races Codec2's callback thread (see mc_configure). */
                AMediaCodec_stop(c->codec);
                AMediaCodec_delete(c->codec);
                c->codec = NULL;
                c->csd_len = 0;
                c->csd_submitted = 0;
                c->fmt_dirty = 1;
                c->codec_id = new_codec;
                if (mc_configure(c, NULL) < 0) {
                    c->failed = 1;
                    return -1;
                }
                fprintf(stderr, "[mc] reconfigured for declared %ux%u\n",
                        c->declared_w, c->declared_h);
            }
            t->flags |= ACCEL_TF_ACCEPTED;
            return 0;
        }
```

`mc_context_create()` — the first configuration, made with a GUESS before the
client has declared anything:

```c
static int mc_context_create(void **ctx_out, const struct accel_hello *hello)
{
    struct mc_ctx *c = calloc(1, sizeof(*c));
    if (!c)
        return -1;
    c->layout = -1;
    c->color_format = -1;
    c->declared_codec = -1;

    if (mc_configure(c, hello) < 0) {
        fprintf(stderr, "[mc] context creation FAILED (configure)\n");
        free(c);
        return -1;
    }
    fprintf(stderr, "[mc] context ready\n");
    *ctx_out = c;
    return 0;
}
```

## 8. What has already been ruled out (each with evidence)

| Hypothesis | Evidence it is wrong |
|---|---|
| Device cannot decode AV1 4K | native probe: 30 buffers, 12,441,600 B each |
| 4K is too large for the transport | HEVC 4K passes 30/30 through the same path |
| Downlink slot too small | slot granted = 13,000,000 B, 4K NV12 = 12,441,600 B |
| Input buffer too small | trace shows `cap=8847360` for `in_len=179865` |
| DECCFG not delivered / not applied | log shows `mime=video/av01 3840x2160 declared=3840x2160` |
| `MAX_WIDTH`/`MAX_HEIGHT` keys | already restricted to H.264/HEVC; AV1 4K still fails |
| Vendor keys `low-latency` / `vendor.qti-ext-dec-picture-order.enable` | restarted the daemon with `DMD_NO_LOW_LATENCY=1 DMD_NO_PICTURE_ORDER=1`; AV1 4K still fails |
| Daemon crash / OOM | process alive throughout, same inode, 3.7 GB free |
| Extra 32-byte transport header fed to the decoder | already stripped before the decoder sees any byte; AV1 2K was fixed by exactly this, AV1 4K unaffected |
| Configure exactly once (build for 4K directly) | **attempted and reverted** — the implementation left the session with no codec at all (all four formats zero frames, daemon logged one hello and no session end). Reverted to the state described above. The idea itself is untested. |

## 9. Hypotheses still open

1. **The third rebuild destroys the decoder.** A 4K AV1 decoder is built, then
   immediately torn down and rebuilt; the second instance accepts input and
   never produces output. If so the fix is to find and remove the redundant
   rebuild, or to skip rebuild when nothing changed.
2. **Two instances of the codec compete for a limited resource** (e.g.
   Codec2/HW decoder instances or secure buffers) at 4K only, and the survivor
   is in a broken state.
3. **The DECCFG-driven rebuild is itself the problem at 4K** regardless of the
   third one — i.e. configure-once may still be the right fix, but it must be
   implemented so that a codec always exists (the earlier attempt failed at
   that, not at the idea).

## 10. What would settle it

1. Locate the source of the third `configure` call (it is logged between
   `[mc] reconfigured for declared 3840x2160` and the end of the session, with
   no other log line in between).
2. Print a stack/identity at each `mc_configure` entry (e.g. a caller tag:
   `context_create` / `deccfg` / `first-unit`) — that alone would name it.
3. Compare `AMediaCodec` behaviour when the decoder is built once for 4K versus
   built-then-rebuilt, on the same device.

## 11. Files

| Path | Role |
|---|---|
| `src/backend_mediacodec.c` | daemon-side MediaCodec decode backend (the file in question) |
| `vaapi/tva_va.c` | the libva driver (client side) |
| `include/accel.h` | wire protocol: `ACCEL_KIND_DECCFG`, `struct accel_dec_cfg` |
| `doc/REVIEW-2026-12-06.md` | running log of measurements and corrections |


---

## Resolution (2026-12-06)

The third configure came from the `sniff_codec()` branch, as suspected. It
looked for an Annex-B start code inside the AV1 OBU payload; a 4K frame has
more bytes than a 2K one, so it was more likely to contain `00 00 01`, and the
byte after it then read as an H.264 or HEVC NAL type. That produced a
"different codec" verdict and rebuilt the freshly configured AV1 decoder.
`mc_configure()` restored `codec_id` from `declared_codec`, which is why the
rebuild showed up as a third configure with identical parameters.

Fix (`a554e7e`):

* **A1** — sniff runs only when no DECCFG arrived, or when it declared
  `ACCEL_CODEC_UNKNOWN`. An explicit declaration is authoritative.
* **A2** — `mc_configure()` logs a caller tag and a sequence number, so a
  rebuild names itself.
* **A3** — AV1 / VP8 / VP9 payloads are submitted whole; they are no longer
  scanned for start codes, which was also splitting OBUs into bogus units.
* **A4** — the rebuild path stops and deletes only a non-NULL codec.

Measured after the fix, all seven cases PASS with frames stored == synced ==
VCL units:

| Case | Frames |
|---|---|
| H.264 1280×720 / 810×1440 / 1282×722 | 90/90 each |
| HEVC 2560×1440 / 3840×2160 | 30/30 each |
| AV1 2560×1440 | **30/30** (was 27/30) |
| AV1 3840×2160 | **30/30** (was 0) |

AV1 2K improved as well: A3 stopped splitting its OBUs.
