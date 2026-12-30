# 真实码流样本

`testdata/` 里的流由 `scripts/gen-test-streams.sh` 用 `testsrc2` **合成图案**生成 —— 
适合测尺寸、帧数、边界，但不代表真实内容。

这里放的是**真实视频**转出的基本流，用于验证真实内容上的行为。

## real_av1_4k_60f.ivf

- 来源：YouTube 下载的 AV1 4K 30fps webm，用 `ffmpeg -c:v copy -f ivf` 转封装
- 规格：AV1 Main，3840×2160，60 帧，611 KB
- 用途：验证 AV1 参数集合成

### 它证明了什么（2026-12-06 实测）

| 路径 | 结果 |
|---|---|
| `tva_va_smoke samples/real_av1_4k_60f.ivf 3840 2160 av1` | **PASS，60/60，luma 48,507,687** |
| `ffmpeg -hwaccel vaapi`（同一文件转出的 webm） | `codec=4 3840x2160 profile=32` → `SyncSurface(1)` 超时，0 帧 |

同一 daemon、同一驱动、同一段内容。差别只在参数集有没有到达 MediaCodec。

**后续（2026-12-27）**：AV1 的 ffmpeg 路径已通过 `TVA_VA_PS_FILE=<正在解码的 IVF>`
（整 temporal unit 提交，`tva_av1_stream.c`）打通，实测 4K stored=60，无需再依赖
sequence header 合成器。

### 复现（2026-12-30 复测通过）

```sh
export LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0 TVA_VA_SLOT_BYTES=13000000

# 通过 smoke 路径（参数集来自码流本身）
vaapi/tva_va_smoke samples/real_av1_4k_60f.ivf 3840 2160 av1

# ffmpeg 路径（TVA_VA_PS_FILE 指向正在解码的 IVF；不要强制 -f av1）
TVA_VA_PS_FILE=samples/real_av1_4k_60f.ivf TVA_VA_DEBUG=1 \
  ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
         -i samples/real_av1_4k_60f.ivf -an -f null -
# 判定：日志中 "stored frame" 出现 60 次
```
