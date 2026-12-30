# 启动简化与配置文件设计（acceld.conf）

> 状态：设计已确认，按本文实现。2026-12-30。
> 目标：把手工拼环境变量的启动方式简化为**默认零配置**，用一份配置文件控制
> 常用选项，同时保留全部现有环境变量与命令行参数作为覆盖手段。

## 1. 改造前的问题

在 Termux 原生侧启动 daemon 需要：

```sh
export LD_LIBRARY_PATH=/apex/com.android.i18n/lib64
TERMUX_ACCEL_VDEC_BACKEND=vdec.mediacodec \
TERMUX_ACCEL_VENC_BACKEND=venc.mediacodec \
TVA_MC_TRACE=1 \
.../build-ndk/acceld -v -t \
  > /data/data/com.termux/files/usr/tmp/acceld.log 2>&1 &
```

容易出错的地方：

- 路径长、参数多，全靠记忆；忘设后端变量会静默落到 `null` 合成后端（0 帧、无码流）。
- `LD_LIBRARY_PATH` 必须在 exec 之前设置，程序内部 `setenv` 来不及。
- 在容器里启动会因缺 gralloc-mapper 而 SIGABRT（`libui.so: LOG_ALWAYS_FATAL`）。
- 重启时旧的 acceld 占着锁，新实例直接退出，容易被误以为重启成功。

## 2. 目标体验

```sh
termux-accel-start            # 启动；默认配置下无需任何环境变量
termux-accel-restart          # 重启（优雅停止旧的 + 启动新的）
termux-accel-start --status   # 状态（进程 + socket + probe）
```

## 3. 配置文件

### 3.1 查找顺序（从高到低）

1. 命令行 `--config <path>`（脚本与 acceld 都支持）
2. 环境变量 `TERMUX_ACCEL_CONFIG`
3. `~/.config/termux-accel/acceld.conf`
4. `$PREFIX/etc/termux-accel.conf`（`PREFIX` 未设时用
   `/data/data/com.termux/files/usr`）
5. 内置默认值

显式指定的文件（1/2）不存在或不可读 → 报错退出；3/4 不存在 → 直接用默认值。
配置文件不存在是正常情况。

### 3.2 格式

- 纯文本，`key = value`，每行一条；`#` 之后为注释（整行或行尾）。
- 键和值两侧空白会被去掉；重复键以最后一次为准。
- 未知键：打印警告并忽略（不致命，向前兼容）。
- 非法值 / 超长值 / 格式错误行：报错退出（`--check-config` 可预先校验）。

示例见 `scripts/acceld.conf.example`。

### 3.3 键与默认值

| 键 | 默认值 | 说明 |
|---|---|---|
| `socket` | 空（沿用原默认 `/tmp/termux-accel/termux-accel.sock`） | socket 完整路径或目录（目录时自动追加 `termux-accel.sock`） |
| `log_file` | 空（`$SOCK_DIR/termux-accel.log`） | 启动脚本重定向日志用；acceld 本体不写文件 |
| `log_level` | `info` | `error` / `info` / `debug`（对应 `-q` / 默认 / `-v`） |
| `log_timestamp` | `yes` | 对应 `-t` |
| `trace` | `no` | 等价于 `TVA_MC_TRACE=1`（MediaCodec 后端 trace） |
| `backend.vdec` | `auto` | `auto` = 若编译进了非 null 的 VDEC 后端就自动选它，否则回落 null |
| `backend.venc` | `auto` | 同上（venc.mediacodec） |
| `backend.npu` / `backend.gpu` / `backend.cl` | `auto` | 当前无真实后端，auto 等同于回落 null |
| `bin` | `auto` | 启动脚本用：`auto` = 优先 `build-ndk/acceld`，其次 `$PATH`，最后 `build/acceld` |
| `ld_library_path` | `/apex/com.android.i18n/lib64` | 启动脚本在 `LD_LIBRARY_PATH` 中缺失该路径时追加（保留已有值，环境优先） |

布尔值接受 `yes/no`、`true/false`、`on/off`、`1/0`（不区分大小写）。

## 4. 优先级

`命令行参数 > 环境变量 > 配置文件 > 内置默认值`

- `--sock`、`TERMUX_ACCEL_SOCKET`、`TERMUX_ACCEL_SOCKET_DIR` 仍覆盖 `socket`。
- `-v/-q` 覆盖 `log_level`；`-t` 置 `log_timestamp=yes`。
- `TERMUX_ACCEL_<DEV>_BACKEND` 非空时覆盖 `backend.<dev>`。
- `TVA_MC_TRACE` 只要已存在就保持（值被后端视为存在即开启）；未设且 `trace=yes`
  时由 acceld 内部设置。
- `TERMUX_ACCEL_BIN` / `TERMUX_ACCEL_LOG` / `TERMUX_ACCEL_PROBE` /
  `TERMUX_ACCEL_ARGS` / `TERMUX_ACCEL_START_WAIT` 继续覆盖脚本侧配置。

## 5. acceld 侧改动

`src/accel_cfg.c` + `include/accel_cfg.h`（纯 C、无新依赖、可单测）：

- `accel_cfg_init()`：写入内置默认值。
- `accel_cfg_resolve_path()`：按 §3.1 查找并返回实际路径（可能为空）。
- `accel_cfg_load()`：解析文件，校验键与值；错误给出 `文件:行号: 原因`。

`src/acceld.c`：

- 启动时先注册后端，再预扫描 `--config`、加载配置并应用（日志级别/时间戳、
  trace、后端 `auto` 解析）。
- 新增选项：
  - `--config <path>`：指定配置文件
  - `--print-config`：按 `key = value` 输出**最终生效值**（含后端实际解析结果）后退出
  - `--check-config`：校验配置；格式/值错误返回非 0，成功打印 OK
- `--list-backends` 与日志里的后端选择会反映配置结果。

后端 `auto` 的解析规则：跳过 `null` 后备后端，在该设备名下找第一个注册的
非 null 后端；用 `setenv(..., 0)` 写入，因此已有环境变量仍优先。找不到就保持
未设置（回落到原逻辑的 null）。

## 6. 启动脚本改动（`scripts/termux-accel-start.sh`）

1. 解析脚本选项：`--restart`、`--status`、`--force`、`--config <path>`、`--help`；
   其余参数与 `TERMUX_ACCEL_ARGS` 一起传给 acceld。
2. 用与 C 相同的查找顺序找配置文件，读取 `bin`、`ld_library_path`、`log_file`、
   `socket`（脚本内用一小段 awk 解析，不 `source` 任意文件）。
3. `bin=auto` 时优先 `build-ndk/acceld`，再 `$PATH`，再 `build/acceld`；
   `accel-probe` 优先取同目录下的，再 `$PATH`，再 `build/accel-probe`。
4. 若 `LD_LIBRARY_PATH` 不包含配置的 `ld_library_path`，追加到其后并 export
   （加载器在 main 前读取；保留已有值以免破坏 Turnip 等环境）。
5. **PRoot 检测**：检测到 `TMOE_PROOT=true` 或 `PROOT_TMP_DIR` 非空时拒绝启动并提示
   去 Termux 原生侧（`--force` 可绕过，供测试用）。
6. `--restart`：先优雅停止旧实例（与 `termux-accel-stop` 一致，等 10s 后 SIGKILL），
   再启动新实例；避免“新实例发现旧锁直接退出”的假重启。
7. 启动后等待 socket 出现并跑真实 `accel-probe`，就绪才返回 0；失败打印日志尾部。
8. `--status`：打印进程、socket、probe 结果；健康返回 0，否则 1。

`termux-accel-stop.sh` 同步读取配置里的 `socket`（环境变量仍优先），否则自定义
socket 时停脚本清理路径不对。

### 启动日志

脚本执行 `nohup "$BIN" [--config <file>] $ARGS >>"$LOG" 2>&1 &`，日志追加写入。
与之前一样，启动日志里包含 `listening on <path>` 与 `listening endpoint: ...`。

## 7. 测试与验收

- 新增 `tests/accel_cfg_test.c`（`make test-cfg`，并入 `make check`）：
  默认值、各键解析、注释/空白/行尾注释、布尔写法、非法值报错、未知键忽略、
  查找顺序（explicit / env / HOME / PREFIX）、超长值拒绝。
- `make check` 全绿；`syntax-backends` 保持干净；`build-ndk.sh` 交叉编译通过。
- 真机验收：
  1. 不设任何 `TERMUX_ACCEL_*` / `TVA_MC_TRACE` 环境变量，在 Termux 原生侧执行
     `scripts/termux-accel-start.sh`，新实例自动带起 vdec/venc 后端并监听默认 socket；
  2. `tva_va_smoke` H.264 90/90 与 AV1 4K 60/60 通过；编码 smoke 通过（默认 auto）；
  3. `scripts/termux-accel-restart.sh`（或 `--restart`）后 pid 变化且 probe 健康；
  4. `acceld --print-config` / `--check-config` 输出正确；
  5. 容器内执行启动脚本被 PRoot 检测拒绝；
  6. 旧的环境变量写法仍然生效（覆盖配置）。

## 8. 不改动的部分

- IPC 协议（`tva.h` / `accel.h` 的环、握手与版本协商）不变。
- 现有后端实现、`--umm-stats` 等参数不变。
- 现有环境变量与命令行参数语义不变，只是不再必需。
