# 可交付成品差距（gap to ship）

> 更新于 2027-01-02，基线 commit `564b88f`。状态源仍是 `HANDOFF.md` §1.4；
> 本文只回答一个问题：**离「普通用户可以直接拿去用的成品」还差什么**。

## 0. 判定基准

把「可交付成品」定义为下面几条，任何一条不满足都算差距：

1. 普通用户按文档装好（容器 + Termux 原生 daemon）后，**常用链路稳定可用**：
   `ffmpeg -hwaccel vaapi` 解码（H.264/HEVC/VP8/VP9/AV1）、H.264 编码、
   Chrome/Chromium 硬解播放、`vaExportSurfaceHandle` 导出。
2. 失败是**明确的**：要么报错，要么 fail-closed，不能随机丢帧/卡死/崩溃。
3. 性能达到可用的底线（至少不因架构性拷贝而到不了 1080p60 / 4K30 的预算）。
4. 可移植性有交代：不只是一台机器能跑。
5. 工程化齐全：可复现的验收命令、无文档漂移、无未记录的限制。

## 1. 已经可交付的部分（真机实测）

- **解码主链路五种编码**（MediaCodec 后端）：H.264/HEVC/VP8/VP9/AV1 全部
  ffmpeg VA-API 实测；H.264 与 HEVC（常见流）**零配置**。
- **编码 H.264**（720p 30/30）。
- **最小 VPP**（NV12 缩放/裁剪/填充，像素级验证）。
- **dma-buf 导出**：`vaExportSurfaceHandle(DRM_PRIME_2)`（`check-export` 28 PASS）。
- **Chrome 端到端硬解播放（Vulkan 合成）**：720p/1080p/10 分钟 soak PASS。
- **ImageReader 输出模式**（新，受控开关 `TVA_MC_OUTPUT=image-reader`）：
  全编码矩阵与 ByteBuffer 基线一致，H.264 逐字节一致；默认路径不变。
- **并发**：2 个 ffmpeg 会话同时跑各 90/90 帧；多会话后 daemon fd 稳定。
- **验收脚本**：`scripts/check-vaapi-reader.sh`（本轮新增）。

## 2. 差距清单

### G1（P0，新发现）：驱动没有线程安全保护 —— 偶发解码失败

- **现象**：同一条 `ffmpeg -hwaccel_output_format vaapi ... -vf hwdownload` 命令
  重复运行，约 **5–17%** 的运行会在随机帧数处失败（约 150 次重复里 10 次）：
  - `[tva-va] SyncSurface(N): no frame arrived`（伴随 `frame seq=X has no surface`
    —— 同一个 seq 被驱动处理了两次），或
  - `[AVHWFramesContext] Failed to read image from surface 0x1: 7 (invalid VABufferID)`
    （`vaGetImage` 找不到 image 的 buffer）。
- **不是 reader 模式特有**：默认 ByteBuffer 模式的 daemon 同样复现（20 次 1 次）。
- **根因（证据充分，待修）**：`vaapi/tva_va.c` 全文件**没有任何锁**
  （`pthread|mutex` 出现 0 次）。ffmpeg 默认多线程时，**解码线程**与
  **hwdownload filter 线程**共用同一个 VADisplay 并发调用驱动：
  两边同时 `drain_once` 会 double-peek 同一个下行环槽（trace 实测 daemon 只发了
  50 个唯一 seq，驱动收到 51 次，多出的一次是重复的 seq=43）；同时
  `pend` 表 / `id_alloc_buf` / `d_buf` 等共享结构互斥缺失，导致上面两种错误。
- **对照实验**：`-threads 1` 25/25 通过、`-threads 2` 20/20 通过，
  而默认线程 20 次 1 失败、`-filter_threads 1` 25 次 4 失败
  （说明 filter 线程单独限 1 不够，竞态仍在解码侧）。
- **临时规避**：`ffmpeg -threads 1 ...`（或任何单线程调用 VA-API 的应用）。
  `../scripts/check-vaapi-reader.sh` 的像素比对偶发会因此失败，重跑即过。
- **修法方向**：给驱动加一把递归互斥锁，包住 vtable 入口（至少
  Begin/Render/EndPicture、SyncSurface、Derive/Get/PutImage、Create/Destroy/Map/UnmapBuffer、
  Create/DestroyImage、QuerySurfaceStatus、ExportSurfaceHandle 等）；
  或先给 `drain_once`+`pend` 表、buffer/image id 分配器加锁并加并发回归测试。

### G2（P0）：Chrome 的 GL 合成路径回落软解

- 默认 Chrome 走 GL 合成时 `PickDecoderOutputFormat` 需要 NV12→AR24 的
  ImageProcessor，而 tva VPP 只广告 NV12 → 拿不到 ImageProcessor → 回落软解。
- 现状有 `scripts/chrome-tva.sh` 默认加 Vulkan 合成开关可以绕过；
  但任何不带这些 flag 的 Chrome 启动会悄悄软解（帧数 0）。
- 差：VPP 增加 AR24/BGR4 输出格式（surface 格式、转换、导出/属性广告）。

### G3（P0）：真零拷贝与 fence（C3 未做）

- 当前路径：MediaCodec 输出 → daemon（读 AImage/ByteBuffer）→ 拷入 memfd 环
  → 驱动再拷进 dma-buf 后备 surface。两次拷贝。
- ImageReader 输出模式（C2 后半）已经拿到了 codec 的线性 AHardwareBuffer，
  但 payload 仍是 CPU 序列化到环槽里；**尚未**把 AHB 的 dma-buf fd 交给驱动/VA surface。
- `fence` 恒 0：现有 CPU 路径安全（`vaSyncSurface` 返回时像素已写完），
  但这是零拷贝/GPU 直读的前置条件，还没有 sync_file 语义与测试。
- 差：C3 设计 + 线协议扩展（不破坏 hello/handoff ABI）+ 驱动侧 surface 直接
  采用导入的 dma-buf + `AImage_deleteAsync(releaseFenceFd)` 回收。

### G4（P0）：可移植性只验证过一台机器

- 全部真机结论来自 vivo V2352A / 高通 SM8635 / Android 14。
- Qualcomm 专属：`vendor.qti-vdec-ubwc=0`、`vendor.qti-ext-dec-picture-order.enable`、
  `KEY_COLOR_FORMAT=19` 线性输出；其它 SoC（MTK/三星/Exynos/Mali）未测，
  reader 模式在别的厂商上可能拿到 tiled/UBWC 类输出（当前会因平面几何检查失败而报错）。
- 差：至少在另一台设备跑一遍 smoke/ffmpeg/Chrome；把厂商相关开关集中并加探测。

### G5（P1）：功能/覆盖边界（详见 HANDOFF §3 与 NEXT-AGENT P1）

- AV1 仍必须 `TVA_VA_PS_FILE=<当前 IVF>`（VA-API 缺 refresh_frame_flags/order hint）。
- HEVC tiles / SPS 级 RPS 表 / long-term 流 fail-closed（需 PS 文件）。
- VP8 的 ffmpeg 路径依赖重建帧前缀。
- 不支持 4K 以上；多层/多 slice 参数集合成缺失。
- 编码只有 H.264；VPP 仅有 NV12 缩放/裁剪/填充，无滤镜、无 P010 等。
- `vaAcquireBufferHandle` 仍 NOT_IMPLEMENTED（`check-coverage` 1 UNSUPP）。

### G6（P2）：性能没有目标化验收

- 现有数字只有 smoke 全帧同步：H.264 720p ~92 fps、HEVC 2K ~46 fps、
  AV1 4K 真实视频 ~46 fps、VP9 ~96 fps、VP8 ~209 fps。
- 没有「1080p60 实时」「4K30 实时」（尤其 Chrome 播放）的硬指标与回归；
  没有原生 vs proot 对照；没有批量归还/大页等的实测收益。
- 没有 CPU 占用、端到端延迟（提交→可显示）数据。

### G7（P2）：工程化与交付形态

- 没有 CI/自动化设备回归：所有真机检查靠人工跑 `scripts/harness.sh`、
  `check-vaapi*`、`scripts/chrome-play-check.mjs`。本轮补了
  `scripts/check-vaapi-reader.sh` 让 reader 模式可一键复验。
- 安装仍要手工：NDK 交叉编译 daemon + 容器内编译驱动 + 配 `LD_LIBRARY_PATH`；
  无预编译包（Termux 包 / 发布 tarball / 一键安装脚本）。
- 文档漂移风险：`使用文档.md` / `README.md` 的「状态」与 `HANDOFF.md` 需人工同步
  （本轮已同步到 2027-01-02 状态，但长期仍靠自觉）。
- 无崩溃报告/日志轮转等运维设施。

### G8（未来，Vulkan Video）

- Phase 4 未开始（`vkvideo/` ICD + acceld 侧 vk backend）。不阻塞当前 VA-API 成品。

## 3. 建议的下一步顺序

1. **修 G1（线程安全）** — 这是唯一会「随机失败」的 p0，用户体验最伤；
   先加驱动级互斥锁 + 并发回归用例（两个线程同时 submit/sync 的 C 测试）。
2. **G3 真零拷贝（C3）** 与 fence 一起做：reader 帧 AHB fd 经 UMM/SCM_RIGHTS 给驱动，
   VA surface 直接作为导入 dma-buf 的视图；`AImage_deleteAsync` 释放。
3. **G4 第二台设备验证**（拿到非高通机就做，至少确认 fail-closed 而不是错画面）。
4. **G2 Chrome GL 路径**（VPP 增加 AR24）——影响不使用脚本默认参数的 Chrome 用户。
5. G5 覆盖边界按需补；G6/G7 随发布准备推进。

## 4. 复现/验证命令（本轮用过的）

```sh
# 回归基线（容器内）
export LIBVA_DRIVERS_PATH=$PWD/vaapi LIBVA_DRIVER_NAME=tva DISPLAY=:0
make -C vaapi check-vaapi && make -C vaapi check-coverage && make -C vaapi check-export
sh scripts/check-vaapi-reader.sh        # daemon 需带 TVA_MC_OUTPUT=image-reader

# G1 复现：重复 20 次 hwdownload 解码，观察随机帧数失败
for i in $(seq 1 20); do
  ffmpeg -v error -init_hw_device vaapi=va::0 -hwaccel vaapi \
    -hwaccel_output_format vaapi -hwaccel_device va \
    -f h264 -i testdata/h264_baseline.h264 \
    -vf hwdownload,format=nv12 -f rawvideo -y /tmp/f.yuv || echo "failed at $i"
done
# 对照：加 -threads 1 应 0 失败
```
