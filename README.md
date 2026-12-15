# OBS LKVM (`obs-lkvm.dll`)

开源、轻量级 **OBS Studio 33+ 原生 Local KVM（本地键鼠 + 共享内存画面底座）插件**。

- **极简零冗余依赖**：仅依赖 OBS SDK、Qt6（由 OBS 自带）与 Windows 系统 DLL，**零 OpenCV / 零 DirectML / 零 ONNX Runtime**，单文件 `obs-lkvm.dll`（`< 2 MB`），x64 **SSE2 基线编译**兼容老旧 CPU。
- **原生硬件 HID 驱动**：支持 **CH9329（成品串口键鼠模块，免刷固件即插即用，绝对/相对/键盘全支持）**、**ESP32 / 自定义单片机开放二进制协议（Wi-Fi UDP `24800` / USB-UART `921600`，详见 [docs/ESP32_HID_PROTOCOL.md](docs/ESP32_HID_PROTOCOL.md)）** 与 `Observe` 仅观察模式；连接后自动探测固件鼠标能力（纯相对鼠固件自动提示切换「相对(FPS)」）。
- **进程内三级优先级仲裁（`HidArbiter`）**：
  - **Priority 1 — 人工直通**：默认直接在 **OBS 主预览区**一键直通操控（免弹窗，带边界高亮提示，默认右 `Ctrl` 切换），亦支持勾选「独立窗」开启 `obs_display` GPU 零拷贝独立全屏 KVM 窗口；未连接真实 HID 硬件或处于 F7 急停时自动拦截直通入口并在断线时即时撤防；
  - **Priority 2 — 自动接管租约**：兼容 `Script Bridge` / 高优先级接管客户端（带 `ttl_ms` 看门狗与断线自动恢复原鼠标模式）；
  - **Priority 3 — 外部脚本网关**：本地回环 `127.0.0.1:24901` TCP NDJSON + UDP JSON 控制接口（默认 `24901` 以避开独立 LocalKVM 的 `24900`，可在面板自定义）；
  - **全局 `F7` 急停**：任意时刻毫秒级锁止全部层级并执行 `release_all`。
- **共享内存画面导出（`LocalKVM_Frame_v1`）**：纯 C++20 异步 BGRA → 紧凑 BGR24（1080p `< 1 ms`），关闭导出时**零 GPU 读回开销**，支持 `writer_pid` 冲突防覆盖。
- **Wake-on-LAN（WOL）**：自动过滤虚拟/代理网卡，直接从物理 IPv4 网卡发送 102 字节魔术包。

---

## 一、与其他 OBS 视频滤镜 / Script Bridge 插件共存与联动

`obs-lkvm` 使用完全独立的插件名（`obs-lkvm.dll`）、滤镜 ID（`obs_lkvm_filter`）、停靠窗口 ID（`obs_lkvm_dock`）与配置目录（`%LOCALAPPDATA%\ObsLkvm\`），可与任意第三方 OBS 滤镜或自动化插件安全共存于同一 OBS 进程：

### 推荐配置步骤
1. **滤镜顺序（非常重要）**：在采集卡或窗口捕获源的「滤镜」列表中，将 **`OBS LKVM (SHM & KVM)` 放在最顶部**。
   - 在 `OBS LKVM` 面板点击「挂载」时，插件会自动将滤镜置顶；这样可确保下游叠加层滤镜不会污染 `LocalKVM_Frame_v1` 共享内存与独立 KVM 窗口。
2. **开启 Priority 2 自动接管联动**：
   - 在 `OBS LKVM` 停靠窗口：配置并连接 ESP32 / CH9329，确认「4. 本地网关」处于监听状态（默认 `127.0.0.1:24901`）。
   - 在支持 Script Bridge 协议的外部客户端或插件中，将桥接目标设为 `127.0.0.1:24901`。
   - 当 TCP 会话发出 `start`（带 `"priority": 2` 或 `"game_type"` / `"ttl_ms"`）时，`obs-lkvm` 会自动将该会话升级为 **Priority 2 自动接管租约**，自动执行 `release_all` 并切入 `absolute` 绝对鼠标，同时压制其他 Priority 3 外部脚本；结束（`end`）、断线或超过 `ttl_ms`（默认 `2000 ms`）未续期时自动 `release_all` 并恢复原鼠标模式（如 `relative`）。

---

## 二、HID 硬件接入方式与开放协议

| 后端驱动 | 适用硬件 | 鼠标支持 | 说明 |
|---|---|---|---|
| **CH9329 串口** | 市面通用 CH9329 USB 串口键鼠模块（推荐新手） | 绝对 + 相对 + 键盘 | **免刷固件、插上即用**，默认芯片工作模式 00，波特率支持自动探测（9600 / 115200） |
| **ESP32-Serial / ESP32-UDP** | 配套 ESP32 硬件或任意按开放协议自制的单片机 | 由固件 `PONG` 自动上报 | 串口默认 `921600`（DTR=ON/RTS=OFF），UDP 默认 `24800`（`<=512 B` 帧打包 + 局域网广播发现） |
| **Observe 观察** | 无物理硬件 | 无输出 | 仅用于纯 SHM 画面导出或调试，不会输出任何键鼠信号，且不允许进入直通 |

> **关于 ESP32 固件与开放协议**：本仓库**仅开源 OBS 上位机驱动与通信协议规范**，不包含具体单片机固件源码。如需自行开发 ESP32-S3 / RP2040 / STM32 等兼容固件，请直接查阅字节级协议文档：**[docs/ESP32_HID_PROTOCOL.md](docs/ESP32_HID_PROTOCOL.md)**。

---

## 三、采集卡推荐设置（MS2130 / MS2310）

- OBS 添加「视频采集设备」，选择采集卡；
- **视频格式**：优先 `YUY2`（或 `NV12` / `XRGB`），避免 MJPEG 额外压缩延迟；
- **分辨率 / 帧率**：与目标机输出保持一致（如 `1920x1080 @ 60 FPS`）；
- **色彩空间 / 范围**：`Rec. 709` + `完整 (Full)` 或与采集卡实际输出一致；
- **缓冲**：选择「禁用」以获得最低画面延迟。

---

## 四、共享内存协议：`LocalKVM_Frame_v1`

- Win32 页文件映射名：默认 `LocalKVM_Frame_v1`（无 `Global\` 前缀，总大小 `33,554,496 B` = 64B 头部 + 2 × 16 MiB 双槽）。
- 64 字节小端头部布局：

| 偏移 | 类型 | 字段 | 说明 |
|---|---|---|---|
| `0..3` | `char[4]` | `magic` | 固定 `"LKVM"` |
| `4..7` | `uint32` | `version` | 固定 `1` |
| `8..11` | `uint32` | `slot_size` | 固定 `16,777,216`（16 MiB） |
| `12..15` | `uint32` | `active_slot` | `0` 或 `1`（最新可读槽） |
| `16..19` | `uint32` | `width` | 画面宽度（px） |
| `20..23` | `uint32` | `height` | 画面高度（px） |
| `24..27` | `uint32` | `fmt_code` | `1` = 紧凑自顶向下 `BGR24` |
| `28..31` | `uint32` | `data_len` | `width * height * 3` |
| `32..39` | `uint64` | `seq` | 单调递增帧号（从 1 起） |
| `40..47` | `uint64` | `timestamp_ns` | Windows QPC 单调纳秒（兼容 Python `time.perf_counter_ns()`） |
| `48..51` | `uint32` | `writer_pid` | 当前写入进程 PID（关闭时清零；打开时若检测到存活外部 PID 则拒绝覆盖） |
| `52..63` | `uint8[12]` | `reserved` | 保留清零 |

---

## 五、`127.0.0.1:24901` 本地控制网关协议

- **传输层与防走私安全门禁**：仅监听 `127.0.0.1`（`SO_EXCLUSIVEADDRUSE`，最多 `16` 个并发 TCP 客户端），同端口支持 **TCP NDJSON**（`TCP_NODELAY`，单行最大 64 KiB）与 **UDP JSON**；首行非 JSON 对象或命中 HTTP 请求行/头特征时立即断开连接，防御浏览器 `fetch()` 跨协议 CSRF 走私。
- **鉴权与高危指令门禁**：
  - 未配置 Token 时，常规键鼠与 P2 接管租约开箱可用；但 `force: true`、`set_policy`、`set_passthrough`、`toggle_passthrough` 等高危提权/状态切换指令默认拒绝（返回 `privileged_op_requires_auth`），需配置 Token 并完成认证后方可执行；
  - 配置 Token 后，未鉴权 `ping` 仅返回最小健康包（`auth_required: true`），不泄露硬件状态；其余指令需先发送 `{"op":"auth","token":"..."}` 或在请求中附带 `"token"`。
- **全局 `F7` 急停**：后台监控线程以 5 ms 轮询检测全局 `F7` 上升沿（无论 OBS 是否聚焦或是否处于直通态），触发后立即异步锁止全部 P1/P2/P3 层级并下发 `release_all`。
- **支持指令**：
  - 状态与策略：`ping`、`get_status`、`set_policy`、`set_passthrough`、`toggle_passthrough`、`set_mouse_mode`、`release_all`
  - 接管租约：`start`、`heartbeat`、`end`
  - 键鼠输入：`move_px`（支持 `"noreply": true`）、`move_abs`、`move_rel`、`mouse_down`、`mouse_up`、`click`、`wheel`、`key_down`、`key_up`、`key_tap`、`type_text`、`send_input`
- **自动 Priority 2 租约规则**：
  - TCP 会话发送 `start` 且包含 `"priority": 2`，或包含 `"game_type"` / `"ttl_ms"` 且未显式指定 `"priority": 3` 时，自动升级为 Priority 2 租约；
  - `ttl_ms` 默认 `2000 ms`（限幅 `500..10000 ms`），任意 `heartbeat` 或输入指令自动续期；
  - 遇 P1 人工直通返回 `human_active`，遇 F7 急停返回 `emergency_stopped`，P3 在 P2 租约期内返回 `takeover_active`。

---

## 六、安装、编译与发布打包

### 1. 直接安装（推荐 — GitHub Releases 预编译包）

1. 先完全关闭 **OBS Studio**（`obs64.exe`）；
2. 从 GitHub Releases 下载对应版本压缩包与 `SHA256SUMS.txt`，校验哈希：
   ```powershell
   Get-FileHash .\obs-lkvm-v1.0.2-windows-x64.zip -Algorithm SHA256
   ```
3. **标准安装**：解压 `obs-lkvm-v1.0.2-windows-x64.zip`，双击 `Install-OBS-LKVM.bat`（自动校验 `obs-lkvm.dll` 的 SHA-256 并安装到 `C:\ProgramData\obs-studio\plugins\obs-lkvm\bin\64bit\`；卸载双击 `Uninstall-OBS-LKVM.bat`）。
4. **OBS Portable 绿色版**：下载 `obs-lkvm-v1.0.2-obs-portable-overlay-x64.zip`，直接解压覆盖到 OBS Portable 根目录即可。

### 2. 从源码构建与发布打包

```powershell
# 1. 拉取公开上游 SDK（OBS 33.0.3 头文件/导入库 + obs-deps Qt6 + nlohmann/json.hpp）
#    需在 Visual Studio 2022 x64 开发者命令行下执行，或通过 --msvc-bin-dir 指定 MSVC 工具目录
python -B .\scripts\setup_sdk.py --out-dir .\third_party --clean-downloads

# 2. Release 编译（x64 SSE2 基线、/Brepro、/GUARD:CF、/CETCOMPAT）
#    若复用本机已有 SDK 目录，可通过 -ThirdPartyDir 或 $env:OBS_LKVM_THIRD_PARTY_DIR 指定
.\scripts\build.ps1 -Config Release -Clean

# 3. 一键执行单测 + PE64/SSE2 审计 + 跨进程联调 + 确定性 GitHub Release 打包（输出到 dist/）
python -B .\scripts\build_release_package.py --with-interop

# 4. 本地开发快捷部署 / 卸载（先关闭 obs64.exe）
.\scripts\deploy_obs_lkvm.ps1 -Config Release
.\scripts\uninstall_obs_lkvm.ps1
```

## 相关文档与许可证

- 开放硬件协议规范：[docs/ESP32_HID_PROTOCOL.md](docs/ESP32_HID_PROTOCOL.md)
- 更新日志：[CHANGELOG.md](CHANGELOG.md)
- 安全策略与校验说明：[SECURITY.md](SECURITY.md)
- 第三方开源许可声明：[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)
- 本项目许可证：[MIT](LICENSE)
