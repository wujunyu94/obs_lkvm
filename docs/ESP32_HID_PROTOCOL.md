# OBS LKVM Open HID Binary Wire Protocol (ESP32 / MCU)

> 本文档定义 `obs-lkvm` 插件（Host 上位机）与外部 HID 硬件控制器（如 ESP32-S3、RP2040、STM32 等单片机，Device 设备端）之间的**开放二进制通信协议**。  
> `obs-lkvm` 仓库仅包含上位机驱动与本协议规范，**不包含任何具体固件源码**；任何按本协议实现的串口或 Wi-Fi UDP 设备均可直接接入 `obs-lkvm` 使用。

---

## 1. 传输层规范

支持两种传输通道，帧格式与操作码完全一致：

### 1.1 USB-UART 串口（`esp32_serial`）
- **波特率**：默认 `921600` bps（可在面板自定义），`8N1`、无硬件流控。
- **控制线**：上位机打开串口时固定设置 `DTR = ON`、`RTS = OFF`（兼容原生 USB CDC 与常见自动下载电路，避免误触发复位）。
- **串口优先排序**：枚举 Windows COM 口时，优先前置常见 USB-UART / ESP32 桥接芯片 VID：`0x303A`（Espressif）、`0x1A86`（WCH）、`0x10C4`（CP210x）、`0x0403`（FTDI）。
- **流式同步**：串口为字节流，设备端与上位机均按帧头 `0xAA 0x55` + `len` + `CRC-8` 进行滑窗解析；若 CRC 校验失败，向后滑动寻找下一个 `0xAA 0x55` 自动重同步。

### 1.2 Wi-Fi UDP（`esp32_udp`）
- **端口**：默认 `24800`（可在面板自定义）。
- **局域网自动发现**：当上位机 UDP 目标主机为空或设为 `auto` 时，上位机通过物理局域网网卡向子网定向广播（或 `255.255.255.255`）发送 `OP_PING("DISC")`；设备端向来源 IP:Port 回复 `RSP_PONG` 即可自动锁定设备 IP。
- **单包上限与拼包**：单个 UDP 数据报长度不超过 **`512` 字节**。上位机可将多个完整二进制帧首尾拼接进同一个 UDP 包发送，但**绝不跨包拆分单个帧**；设备端应对收到的每个 UDP 数据报循环解析直至末尾。

### 1.3 心跳、保活与节流约定
- **握手建链**：上位机打开传输层后发送 `OP_PING`（payload `"LKVM"`），在 `800 ms` 内收到合法 `RSP_PONG` 即判定在线。
- **周期保活**：上位机每 `2.5 s` 发送一次 `OP_PING`；若连续 `8.5 s` 未收到任何有效帧则判定掉线并自动退避重连。
- **鼠标合并节流**：上位机默认以 `125 Hz` 合并发送高频鼠标移动（绝对坐标采用 *latest-wins*，相对位移累加合并），并在发送按键/滚轮等离散事件前优先刷出待发坐标，确保点击落点准确。

---

## 2. 二进制帧格式与 CRC-8

每条消息采用固定帧头 + 长度 + 载荷 + 1 字节 CRC-8 的紧凑二进制封装：

```text
Offset  Size   Field     Description
------  -----  --------  ---------------------------------------------
0       1 B    SYNC0     固定 0xAA
1       1 B    SYNC1     固定 0x55
2       1 B    OP        操作码（1 字节无符号整数）
3       1 B    LEN       PAYLOAD 长度（0 .. 255）
4       LEN B  PAYLOAD   原始二进制载荷或 UTF-8 JSON（LEN=0 时省略）
4+LEN   1 B    CRC8      CRC-8/SMBus，校验范围：[OP, LEN, PAYLOAD...]
```

- 最小帧长：`5` 字节（`LEN = 0`）；最大帧长：`260` 字节（`LEN = 255`）。
- **CRC-8/SMBus 参数**：`poly = 0x07`，`init = 0x00`，`refin = false`，`refout = false`，`xorout = 0x00`。

### CRC-8 参考实现（C / Python）

```c
uint8_t crc8_smbus(const uint8_t *data, size_t len) {
    uint8_t crc = 0x00;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}
```

```python
def crc8_smbus(data: bytes) -> int:
    crc = 0
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if (crc & 0x80) else (crc << 1) & 0xFF
    return crc
```

---

## 3. 上位机 → 设备端 操作码（Host → Device）

多字节整数统一使用 **大端序（Big-Endian）**。

| Opcode | 名称 | `LEN` | Payload 布局 | 说明 |
|---|---|---|---|---|
| `0x01` | `OP_KEY_EVENT` | `2` | `[usage:u8][pressed:u8]` | USB HID 键盘键码（Usage Page `0x07`：`0x04..0xA4` 普通键，`0xE0..0xE7` 修饰键）；`pressed`: `1`=按下，`0`=抬起 |
| `0x02` | `OP_MOUSE_BUTTON` | `2` | `[mask:u8][pressed:u8]` | 鼠标按键位掩码 + 状态（`1`=按下，`0`=抬起），见下方位定义 |
| `0x03` | `OP_MOUSE_ABS_MOVE` | `4` | `[x:i16 BE][y:i16 BE]` | 绝对鼠标坐标，范围 `-32768 .. 32767`（见第 3.1 节）；纯相对鼠固件可静默忽略 |
| `0x04` | `OP_MOUSE_REL_MOVE` | `4` | `[dx:i16 BE][dy:i16 BE]` | 相对鼠标位移，范围 `-32768 .. 32767`（设备端按 USB HID 报告单次上限拆分发送） |
| `0x05` | `OP_MOUSE_WHEEL` | `2` | `[dx:i8][dy:i8]` | 鼠标滚轮（`-127 .. 127`）：`dx`=水平滚轮，`dy`=垂直滚轮（`+`向上 / `-`向下） |
| `0x06` | `OP_RELEASE_ALL` | `0` | *(空)* | 立即释放所有已按下的键盘键与鼠标键（防止退出直通、断线或 F7 急停时卡键） |
| `0x07` | `OP_SET_MOUSE_MODE` | `1` | `[relative:u8]` | `0`=绝对鼠标模式，`1`=相对鼠标模式；纯相对鼠固件可静默忽略 |
| `0x10` | `OP_PING` | `0..N` | 可选探测标签（如 `"LKVM"` / `"DISC"`） | 心跳探测，设备端须回复 `0x90 RSP_PONG` |
| `0x15` | `OP_GET_DIAG` | `0` | *(空)* | 可选诊断查询，设备端回复 `0x95 RSP_DIAG` |

### 3.1 绝对坐标映射公式（`OP_MOUSE_ABS_MOVE`）

上位机使用像素中心采样，将分辨率 `width × height` 的像素坐标 `(x, y)` 线性映射到有符号 16 位整数 `[-32768, 32767]`：

```text
ax = clamp(round(((x + 0.5) / width)  * 65535.0 - 32768.0), -32768, 32767)
ay = clamp(round(((y + 0.5) / height) * 65535.0 - 32768.0), -32768, 32767)
```

设备端若底层 USB HID 绝对鼠标描述符范围为 `[0, 32767]`，按如下方式还原即可：

```c
uint16_t hid_x = (uint16_t)(((int32_t)ax + 32768) >> 1); // 0 .. 32767
uint16_t hid_y = (uint16_t)(((int32_t)ay + 32768) >> 1); // 0 .. 32767
```

### 3.2 鼠标按键位掩码（`OP_MOUSE_BUTTON`）

| Bit | 掩码值 | 按键 |
|---|---|---|
| bit 0 | `0x01` | 左键（Left） |
| bit 1 | `0x02` | 右键（Right） |
| bit 2 | `0x04` | 中键（Middle） |
| bit 3 | `0x08` | 侧键后退（Back / X1） |
| bit 4 | `0x10` | 侧键前进（Forward / X2） |

### 3.3 帧字节示例

- **`OP_RELEASE_ALL`（`0x06`, `LEN=0`）**：
  `AA 55 06 00 <crc8([06, 00])>`
- **`OP_MOUSE_REL_MOVE`（`dx=+10, dy=-5`）**：
  `AA 55 04 04 00 0A FF FB <crc8([04, 04, 00, 0A, FF, FB])>`
- **`OP_PING`（`"LKVM"`）**：
  `AA 55 10 04 4C 4B 56 4D <crc8([10, 04, 4C, 4B, 56, 4D])>`

---

## 4. 设备端 → 上位机 响应码（Device → Host）

载荷均为 UTF-8 编码的紧凑 JSON 字符串（长度 `<= 255` 字节，建议控制在 `250` 字节以内）。

| Opcode | 名称 | 说明 |
|---|---|---|
| `0x90` | `RSP_PONG` | 对 `OP_PING` 的心跳应答（必需），携带 USB 就绪状态、固件版本与鼠标能力声明 |
| `0x91` | `RSP_CONFIG` | 可选配置/状态应答（上位机按与 `RSP_PONG` 相同的 JSON 字段解析） |
| `0x95` | `RSP_DIAG` | 可选诊断计数应答（上位机可同步刷新 `usb` / `abs_mouse` 状态） |
| `0xFF` | `RSP_ERR` | 可选错误应答，例如 `{"error":"..."}` |

### 4.1 `RSP_PONG` JSON 字段约定（推荐规范）

最简兼容应答（仅需 3 个字段即可完整工作）：

```json
{"fw":"1.0.0","usb":1,"abs_mouse":true}
```

纯相对鼠标固件示例：

```json
{"fw":"1.0.0-rel","usb":1,"abs_mouse":false}
```

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `usb` 或 `usb_ready` | `bool` / `0\|1` | **推荐** | 目标被控机 USB HID 是否已枚举且未挂起就绪（`1`/`true` 表示就绪） |
| `fw` 或 `fw_version` | `string` | 推荐 | 固件版本标识字符串（显示于插件状态提示与一键体检报告） |
| `abs_mouse` | `bool` / `0\|1` | 推荐 | 是否支持 `0x03` 绝对鼠标移动（亦兼容 `supports_abs_mouse` / `mouse_abs` / `abs`，或反向布尔 `rel_only` / `relative_only`） |

> **能力自动识别与 UI 联动**：
> - 当设备显式返回 `"abs_mouse": false`（或 `"rel_only": true`）时，`obs-lkvm` 会自动标记该设备为**仅支持相对鼠标**，在面板与体检弹窗中提示用户切换至「相对(FPS)」模式，并禁用绝对鼠标实测按钮；
> - 若设备未返回上述显式能力字段，上位机默认认为支持绝对 + 相对鼠标（除非 `fw` 版本号包含 `-rel` / `-idf` 纯相对鼠标识）。

---

## 5. 合规与开源边界说明

- 本协议仅定义上位机与 HID 控制器之间的通用输入控制帧与状态回报格式；
- 任何第三方实现者可自由使用标准 USB HID 描述符（如 TinyUSB、Arduino USBHID、Zephyr 等）构建兼容固件接入 `obs-lkvm`。
