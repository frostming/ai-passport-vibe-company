<p align="right">
  <strong>简体中文</strong> · <a href="README.md">English</a>
</p>

# Alma Pager 桥接程序

桥接程序运行在装有 Alma 桌面应用的 Mac 上。它轮询 Alma 的本地 API，并通过蓝牙 LE 与 AI Passport 卡片通信，让卡片成为桌面寻呼机：

- 工具审批请求：在卡片上允许一次或拒绝；
- Alma 的“向用户提问”请求：选择选项，或用语音回答；
- 任意线程完成一轮或出错结束时发出通知；
- 按住说话：卡片上传音频（IMA ADPCM），桥接用 Alma 自带的 Whisper 引擎转写，用户确认文字后，作为自定义回答，或作为新的用户消息发到某个线程。

卡片协议（v2，蓝牙 LE）见 [PROTOCOL.zh_CN.md](PROTOCOL.zh_CN.md)。卡片不需要 Wi-Fi。

## 环境要求

- 带蓝牙的 macOS，并且 Alma 桌面应用正在运行（`http://localhost:23001`）。桥接不需要 Alma 凭据，只访问 localhost。
- Node.js 22 或更高版本。桥接没有 npm 依赖，无需安装任何东西。
- Xcode Command Line Tools（`xcode-select --install`），用于 `swiftc`：蓝牙部分是一个小的 Swift 辅助程序，首次启动时编译。
- 语音功能：需在 Alma 中下载 Whisper 模型（设置中的语音输入）。桥接复用 Alma 的 `@fugood/whisper.node` 模块和模型文件。

## 运行

在仓库根目录，于“终端”或 iTerm2 中执行：

```bash
node tools/alma_bridge/bridge.mjs
```

首次启动时，桥接用 `swiftc -O` 把 `ble/AlmaPagerBLE.swift` 编译到 `~/.cache/alma-pager/`（需要几秒；不在仓库内）。
Swift 源码变化后会自动重新编译。随后桥接报告蓝牙状态，并扫描广播 Alma Pager 服务的卡片。
按 Ctrl-C 停止，辅助进程随之停止。

常用选项（`--help` 列出全部）：

| 选项 | 默认值 | 用途 |
| --- | --- | --- |
| `--transport <ble\|tcp>` | `ble` | `tcp` 仅用于模拟器和测试（环境变量 `ALMA_PAGER_TRANSPORT`） |
| `--name <text>` | | 只连接广播名称包含 `<text>` 的卡片，例如 `AlmaPager-1A2B` |
| `--cache-dir <dir>` | `~/.cache/alma-pager` | 编译好的辅助程序存放位置（环境变量 `ALMA_PAGER_CACHE_DIR`） |
| `--port <n>` / `--host <addr>` | `47110` / `127.0.0.1` | 仅用于 TCP 传输 |
| `--alma-url <url>` | `http://localhost:23001` | Alma API（环境变量 `ALMA_URL`） |
| `--alma-cli <path>` | Alma 自带 CLI，其次是 `alma` | 用于 `thread send` |
| `--whisper-module <dir>` | Alma 自带的 `@fugood/whisper.node` | 环境变量 `ALMA_PAGER_WHISPER_MODULE` |
| `--whisper-model <file>` | Alma 已下载的模型，优先 `large-v3-turbo` | 环境变量 `ALMA_PAGER_WHISPER_MODEL` |
| `--language <code>` | `zh` | Whisper 语言代码（`en`、`auto` 等） |
| `--devices-file <file>` | `~/.config/alma-pager/devices.json` | 已记住的设备列表 |
| `--include-subagents` | 关 | 子代理线程完成时也通知 |
| `--verbose` | 关 | 记录每条协议消息的类型和蓝牙细节 |
| `--list-devices` | | 打印已记住的设备后退出 |
| `--forget-device [id]` | | 忘记一个设备；不带 id 时忘记全部；然后退出 |
| `--trust-new-devices` | 关 | 新卡片无需确认即可连接；仅限测试 |

Whisper 模型在第一次录音时加载（需要几秒，第一次 `asr` 回复较慢），之后保持常驻，10 分钟无语音后释放。

## 蓝牙权限

macOS 把蓝牙使用记在运行桥接的终端应用名下，因此首次启动时会询问“终端”（或 iTerm2 等）是否可以使用蓝牙。请选择“允许”。
如果已经拒绝，桥接会记录 `Bluetooth unauthorized`：打开“系统设置 > 隐私与安全性 > 蓝牙”，启用你的终端应用，然后重启桥接。

请在真正的终端应用中运行桥接。嵌在其他应用里的 shell 可能属于一个无法申请蓝牙权限的应用；
这时 macOS 会立即终止辅助程序（崩溃报告 `AlmaPagerBLE-*.ips`，namespace 为 `TCC`），桥接尝试三次后退出并给出说明。

蓝牙关闭时，桥接记录 `Bluetooth poweredOff`，蓝牙重新打开后会自动恢复扫描。

## 配对与记住的卡片

1. 启动桥接并打开卡片。桥接会连接它（广播名为 `AlmaPager-XXXX`）。
2. 卡片显示 6 位配对码，macOS 弹出配对对话框。输入配对码并确认。这是普通的蓝牙配对，
   绑定信息由 macOS 和卡片保存，之后重连不再弹窗。
3. 桥接把第一张连上的卡片记在 `~/.config/alma-pager/devices.json`（权限 0600；保存设备 id、时间戳、固件版本和 macOS 外设标识，不含任何密钥）。

如果已记住一张卡片，又有另一张卡片连接，终端会询问
`New card <id> (...) wants to connect; remembered: <ids>. Allow and remember it? [y/N]`。
输入 `y` 会把它也记住。其他回答、120 秒内无人回答或没有交互式终端，都会拒绝它，并且桥接在重启前忽略这张卡片。

要从头开始，运行 `node tools/alma_bridge/bridge.mjs --forget-device`（全部）或 `--forget-device <id>`（单个）。
这只清除桥接的列表；要同时删除蓝牙绑定，请在“系统设置 > 蓝牙”中点开该卡片的信息按钮，选择“忘记此设备”（并在卡片上清除绑定）。

协议 v1 的应用层配对码和 token 已废弃，见 [PROTOCOL.zh_CN.md](PROTOCOL.zh_CN.md#与-v1-的差异)。

## 模拟器与测试

`sim_device.mjs` 是传输层测试工具：它通过 TCP 传输扮演卡片（真实卡片使用 BLE；帧和消息相同）。
它打印收到的每条消息，可以把 WAV 文件以 IMA ADPCM（`--codec adpcm`，默认）或 PCM（`--codec pcm`）上传，
也可以把写入切成 BLE 大小的片段（`--chunk 182` 模拟 MTU 185）。
它从不回答问题或审批，只有显式传入 `--commit` 时才会把识别文本发到线程。

```bash
# 终端 1
node tools/alma_bridge/bridge.mjs --transport tcp --verbose
# 终端 2：观察 status 和事件
node tools/alma_bridge/sim_device.mjs
# 用合成语音测试识别（16 kHz 单声道 PCM16 WAV），以 ADPCM 发送
say -v Tingting -o /tmp/clip.aiff "帮我把会议纪要整理一下"
afconvert -f WAVE -d LEI16@16000 -c 1 /tmp/clip.aiff /tmp/clip.wav
node tools/alma_bridge/sim_device.mjs --wav /tmp/clip.wav --chunk 182 --exit-after 30
```

桥接会记住它见到的第一个设备 id；如果不想让模拟器进入真实列表，请给桥接传一个临时的 `--devices-file`。

自动化测试使用模拟的 Alma 服务器、TCP 传输和一个假的 BLE 辅助进程，不会触及正在运行的 Alma，也不使用真实蓝牙。
其中一项测试会编译 Swift 辅助程序并运行它的 `--self-test`（没有 `swiftc` 时跳过）；另一项把 ADPCM 解码器与 `afconvert` 对比（没有时跳过）。

```bash
node --test tools/alma_bridge/tests/
```

## 故障排查

| 现象 | 检查 |
| --- | --- |
| `Bluetooth unauthorized` | “隐私与安全性 > 蓝牙”中启用终端应用，然后重启桥接。 |
| `BLE helper was stopped by macOS before Bluetooth started` | 桥接运行在无法申请蓝牙权限的应用里；改从“终端”或 iTerm2 启动。 |
| `Cannot build the BLE helper` | 安装 Xcode Command Line Tools；消息中包含 `swiftc` 的错误输出。 |
| 一直在扫描，但找不到卡片 | 卡片正在广播且在范围内；没有连着另一台 Mac；`--name` 过滤条件匹配；`--verbose` 会列出每个广播该服务的设备。 |
| 配对对话框没有出现，或约 60 秒后链路断开 | 没有及时确认配对码；把卡片关机再开机。卡片重新烧录后，请先在 Mac 上删除旧的绑定（忘记此设备）。 |
| 新卡片被拒绝 | 在终端中回答 `y`，或先运行 `--forget-device`。 |
| `status.alma` 为 false | Alma 未运行或使用了其他端口；试试 `curl http://localhost:23001/api/health`，或传入 `--alma-url`。 |
| 语音提示识别不可用 | Alma 中没有 Whisper 模型，或 Alma 更新后模块路径变了；查看日志中的 `ASR unavailable: ...`，并设置 `--whisper-module` / `--whisper-model`。 |
| 大量 `whisper_...` / `ggml_...` 输出 | 这是 Whisper 引擎写到 stderr 的原生诊断信息。桥接日志写到 stdout，所以 `2>/dev/null` 只会隐藏引擎输出。 |
| 识别成了别的语言 | 当前自带的绑定会忽略语言设置，由 Whisper 自行判断语言。请说完整的句子；太短的片段更难判断。 |
| 一轮结束后没有 `done` | 默认只报告顶层线程（除非设置 `--include-subagents`）；紧接着又开始下一轮（排队的消息）时，在最后一轮结束后才报告。 |
| 发送到线程失败 | 手动运行 `alma thread send <id> hello`；如果自带 CLI 位置变了，传入 `--alma-cli`。 |

## 目录结构

| 路径 | 作用 |
| --- | --- |
| `bridge.mjs` | 命令行入口与组装 |
| `sim_device.mjs` | 基于 TCP 传输的卡片模拟器 |
| `ble/AlmaPagerBLE.swift` | CoreBluetooth 中心端辅助程序（按需编译） |
| `lib/transport_ble.mjs` | BLE 传输：把辅助进程转换为链路 |
| `lib/ble_helper.mjs` | 辅助程序编译缓存与 stdio JSON 协议 |
| `lib/transport_tcp.mjs` | TCP 传输（模拟器、测试）及链路接口定义 |
| `lib/framing.mjs` | 帧编码与字节流解码 |
| `lib/adpcm.mjs` | IMA ADPCM 编解码 |
| `lib/devices.mjs` | 已记住设备的白名单 |
| `lib/confirm.mjs` | 新卡片的终端确认 |
| `lib/sanitize.mjs` | 文本清洗、截断、消息构造 |
| `lib/alma_client.mjs` | Alma HTTP 客户端和 `thread send` 执行器 |
| `lib/t3_client.mjs` | T3 Code HTTP + WebSocket RPC 客户端与 ID/协议适配器 |
| `lib/backends.mjs` | 多后端聚合器（Alma 和/或 T3 Code） |
| `lib/state.mjs` | 快照对比（新增/消失项、完成的轮次） |
| `lib/answers.mjs` | 卡片回答到 Alma 回答体的映射 |
| `lib/asr.mjs` | 惰性加载的 Whisper 引擎 |
| `lib/server.mjs` | 会话、协议处理、轮询 |
| `tests/` | `node:test` 测试套件和假的 BLE 辅助进程 |
a HTTP 客户端和 `thread send` 执行器 |
| `lib/state.mjs` | 快照对比（新增/消失项、完成的轮次） |
| `lib/answers.mjs` | 卡片回答到 Alma 回答体的映射 |
| `lib/asr.mjs` | 惰性加载的 Whisper 引擎 |
| `lib/server.mjs` | 会话、协议处理、轮询 |
| `tests/` | `node:test` 测试套件和假的 BLE 辅助进程 |

| `tests/` | `node:test` 测试套件和假的 BLE 辅助进程 |
