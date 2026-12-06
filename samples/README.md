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

**所以硬件和传输都是好的，缺的只是 AV1 的 sequence header 合成器。**

### 复现

```sh
# 通过 smoke 路径（参数集来自码流本身）
vaapi/tva_va_smoke samples/real_av1_4k_60f.ivf 3840 2160 av1

# ffmpeg 路径（当前失败，应为合成器接入后的验收命令）
ffmpeg -init_hw_device vaapi=va::0 -hwaccel vaapi -hwaccel_device va \
       -i samples/real_av1_4k_60f.ivf -an -f null -
```
