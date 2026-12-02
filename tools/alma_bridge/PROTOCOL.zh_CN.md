<p align="right">
  <strong>简体中文</strong> · <a href="PROTOCOL.md">English</a>
</p>

# Alma Pager 线路协议 v2（蓝牙 LE）

本文是 AI Passport 卡片固件与本目录中 Mac 端桥接程序（[README](README.zh_CN.md)）之间的约定。
桥接实现即参考实现：`lib/framing.mjs`、`lib/adpcm.mjs`、`lib/sanitize.mjs`、`lib/server.mjs`，
以及 `ble/AlmaPagerBLE.swift` 中的 BLE 中心端。

v2 用蓝牙 LE 取代 v1 的 Wi-Fi/TCP 传输，卡片完全不需要配网。
JSON 消息集合不变，只有会话建立方式不同（见[与 v1 的差异](#与-v1-的差异)）。

## 蓝牙 LE 传输

卡片是 GATT 外设（peripheral），Mac 是中心设备（central）。

| 项目 | 取值 |
| --- | --- |
| 广播名称 | `AlmaPager-XXXX`（XXXX 为卡片 MAC 地址最后两个字节，大写十六进制） |
| 广播服务 | `a1a70001-5d8f-4c1e-9b7a-0a1a2a3a4a5a` |
| RX 特征（Mac 到卡片） | `a1a70002-5d8f-4c1e-9b7a-0a1a2a3a4a5a`，Write Without Response + Write |
| TX 特征（卡片到 Mac） | `a1a70003-5d8f-4c1e-9b7a-0a1a2a3a4a5a`，Notify |

- 两个特征（以及 TX 的 CCCD）都要求加密且经过认证的链路：LE Secure Connections，带 MITM 保护。
  卡片的 IO 能力为 DisplayOnly，因此首次访问会触发系统配对：卡片显示 6 位配对码（passkey），用户在 macOS 的配对对话框中输入。
  之后双方完成绑定（bond），再次连接不会弹窗。
- 桥接在发现服务后立即订阅 TX，正是这次订阅触发配对。卡片应在 TX 通知开启后再发送 `hello`。
- 蓝牙绑定是 v2 的安全边界，不再有应用层 token。
- 桥接同一时间只连接一张卡片：优先连接已记住的卡片，否则在约 1.5 秒内看到的广播中选信号最强的一个。

### 字节流

RX 和 TX 各自承载一条连续的字节流，使用下文的分帧格式。
一帧可能跨越多次 GATT 写入或通知；一次写入或通知也可能包含上一帧的结尾和下一帧的开头，或者多个完整帧。双方都必须重组。
写入方把字节流切成不超过 ATT MTU − 3 字节的片段（在 macOS 上桥接使用 `maximumWriteValueLength`）。
桥接优先使用带流控的 Write Without Response；如果 RX 特征不支持，或长时间拥塞，则退回 Write（带响应）。
链路断开时，双方丢弃未完成的半帧；下一次连接从 `hello` 开始一条新的字节流。

### 分帧

每一帧为 `[type u8][len u16 大端][payload：len 字节]`。

| 类型 | 负载 | 方向 | `len` 上限 |
| --- | --- | --- | --- |
| `0x01` | JSON 对象，UTF-8 | 双向 | 4096 |
| `0x02` | PCM16LE，16 kHz，单声道 | 仅卡片到桥接 | 2048 |
| `0x03` | IMA ADPCM，16 kHz，单声道（见下文） | 仅卡片到桥接 | 2048 |

- 未知类型的帧无论长度多少，都会被读出并忽略。
- 已知类型的帧 `len` 超过上限时，链路会被断开；桥接仅凭帧头即可判断。
- `0x01` 负载如果不是带字符串字段 `"t"` 的 JSON 对象，则被忽略。
- 桥接发送的 JSON 帧绝不超过 4096 字节；超长时先缩短文本。

### IMA ADPCM 帧（`0x03`）

```text
[predictor i16 小端][step index u8][保留 u8 = 0][N 字节 4 位编码]
```

- N 字节携带 2N 个采样。每个字节中低 4 位是较早的采样，高 4 位是较晚的采样。
- 每帧自包含：解码器从帧头的预测值和步长索引（0 到 88）开始，而不是延续上一帧。
  帧头的预测值是第一个编码之前的状态，本身不是一个采样。
- 使用标准 IMA ADPCM 表（89 项步长表，索引调整 `-1,-1,-1,-1,2,4,6,8`）。
  对每个编码 `c`，`step` 取当前索引对应的步长，重建方式为：

  ```text
  diff = step >> 3
  if (c & 4) diff += step
  if (c & 2) diff += step >> 1
  if (c & 1) diff += step >> 2
  predictor = clamp16(c & 8 ? predictor - diff : predictor + diff)
  index = clamp(index + indexTable[c], 0, 88)
  ```

  这与 Apple IMA4 解码器的展开方式一致；桥接的测试用 `afconvert` 逐个采样核对。
- 短于 4 字节或步长索引大于 88 的帧被忽略。2048 字节的帧容纳 4088 个采样（约 255 毫秒）；
  每帧约 1 KiB（2048 个采样，128 毫秒）比较适合 BLE。
- 桥接在语音识别前把 ADPCM 解码为 PCM16。同一段录音中可以混用 `0x02` 和 `0x03` 帧。

## 发往卡片的文本

桥接放进消息、用于显示的每个字符串都会经过清洗：

1. 去除 Markdown 语法（标题、强调、行内代码、代码围栏；链接和图片只保留文字；列表和引用标记、表格竖线、HTML 标签）。
2. 去除 emoji（Unicode `Extended_Pictographic`）、所有非 BMP 字符、变体选择符、零宽字符和控制字符。
3. 空白（包括换行和全角空格）合并为一个 ASCII 空格，并去掉首尾空白。
4. 按 Unicode 码点截断。发生截断时，最后保留的位置是 `…`（U+2026），因此结果不会超过上限。

| 字段 | 上限（码点） |
| --- | --- |
| 线程 `title` | 32 |
| 审批 `tool` | 32 |
| 审批 `detail` | 200 |
| 问题 `q` | 160 |
| 选项标签（`opts[]`） | 32 |
| 问题标题 `h` | 12 |
| `done` 的 `text` | 160 |
| `asr` 的 `text` | 200 |

一条 `question` 最多包含 4 个问题，每个问题最多 6 个选项；多余的被丢弃，`custom` 标志保留。
如果消息仍超过 4096 字节，桥接会继续缩短 `detail`、`q`、选项标签和 `done` 的 `text`（最短到几个码点），直到放得下。

标识符（`id`、`thread`）不会被修改，因为卡片要原样回传。Alma 的 id 目前是 19 到 40 字节的 ASCII；id 达到 64 字节或更长时，卡片可能丢弃该消息。

## 会话生命周期

```text
卡片                                     桥接
 |  （BLE 链路建立、已绑定、TX 已订阅）     |
 | -- hello {v:2, dev, fw} --------------> |
 |         （仅当是另一张新卡片时：         |
 |          在终端中 y/N 确认）             |
 | <-------- welcome {name} -------------- |  或断开链路
 | <-------- status {...} ---------------- |
 | <-- approval / question（待处理项）---- |  每个待处理项一条
 | <-------- done（积压）----------------- |  最多 5 条，见下文
 | -- ping（每 15 秒）-------------------> |
 | <---------------- pong ---------------- |
```

- `welcome` 之前只接受 `hello` 和 `ping`；其他 JSON 消息会导致链路断开。第二个 `hello` 被忽略。
- `hello.v` 必须为 `2`，`dev` 必须是不超过 64 个字符的非空字符串（使用稳定的标识，例如 MAC 地址），否则断开链路。
  如果带有 `token` 字段，会被忽略。
- 设备白名单：桥接把见到的第一个 `dev` 记在 `~/.config/alma-pager/devices.json`。已记住的 `dev` 立即收到 `welcome`。
  已记住至少一个设备时，如果连接的是另一个 `dev`，桥接会在发送 `welcome` 之前在终端询问（`[y/N]`）。
  回答 y：该设备也被记住。回答 n、120 秒内无人回答或没有交互式终端：链路被断开，不发送任何消息，
  并且在桥接重启之前不会再连接该外设。等待期间请继续发送 `ping`，空闲超时同样生效。
- `welcome` 为 `{"t":"welcome","name":"<Mac 名称>"}`。`name` 是 Alma 报告的 Mac 名称（`/api/health`），最多 32 个字符，取不到时退回主机名。
- 同一 `dev` 的新会话会替换旧会话。
- 心跳：卡片每 15 秒发送 `{"t":"ping"}`；桥接回复 `{"t":"pong"}`。超过 45 秒未收到任何数据的链路会被断开，
  桥接随后重新扫描；卡片应重新开始广播。

## 卡片到桥接

| 消息 | 含义 |
| --- | --- |
| `{"t":"hello","v":2,"dev":"<id>","fw":"<版本>"}` | 打开会话。 |
| `{"t":"ping"}` | 心跳。 |
| `{"t":"approve","id":"<requestId>","action":"allow_once"\|"deny"}` | 回复工具审批。其他 action 会得到失败的 `result`。 |
| `{"t":"answer","id":"<requestId>","answers":[...]}` | 回答问题，按顺序每个已显示的问题一项。 |
| `{"t":"decline","id":"<requestId>"}` | 拒绝回答问题。 |
| `{"t":"voice_begin","seq":<uint32>,"ctx":"answer"\|"thread","id":"<requestId 或 threadId>"}` | 开始录音，随后发送 `0x03`（或 `0x02`）帧。 |
| `{"t":"voice_end","seq":n}` | 结束录音并识别。 |
| `{"t":"voice_cancel","seq":n}` | 丢弃录音。 |
| `{"t":"voice_commit","seq":n}` | 把 `ctx:"thread"` 的识别结果作为新的用户消息发到对应线程。 |
| `{"t":"dismiss","id":"<id>"}` | 可选；桥接忽略。 |

未知消息类型被忽略。

### answers 条目

`answers` 中的每一项是以下之一：

- `{"sel":[i, ...]}`：从 0 开始的选项下标，对应发出的选项（前六个）。桥接提交原始、未截断的选项标签。
  重复下标会合并；空列表表示该题留空。单选题最多接受一个下标。
- `{"seq":n}`：使用本设备第 `n` 段录音的识别结果作为自定义回答。问题为 `custom:false` 时拒绝。
- `{"sel":[...],"seq":n}`：两者同时使用；合并后的选择仍须遵守单选限制，因此实际用于多选题。

如果 Alma 的请求有超过四个问题，卡片回答收到的四个，其余由桥接留空。条目少于已显示的问题时，末尾的问题同样留空。

### 语音

- 录音之外的音频帧被忽略。新的 `voice_begin` 会丢弃该链路上仍未结束的录音。
- 最多保留 30 秒，即解码后 960000 字节的 PCM16；之后的音频被丢弃，录音仍可用 `voice_end` 正常结束。
  16 kHz 下 IMA ADPCM 约需 8 KB/s，PCM16 需 32 KB/s；BLE 上优先使用 `0x03`。
- 每个 `voice_end` 恰好产生一条对应 `seq` 的 `asr` 消息。
- 识别结果按 `dev` + `seq` 保存最近 64 段，因此 `seq` 不应很快重复（计数器或基于时间的值均可）。
- `voice_commit` 每个 `seq` 只能成功一次，且仅用于 `ctx:"thread"`。桥接运行 `alma thread send <threadId>`，识别文本通过 stdin 传入。
- `ctx:"answer"` 没有 commit：卡片显示识别结果，用户确认后在 `answer` 中引用该 `seq`。

## 桥接到卡片

| 消息 | 含义 |
| --- | --- |
| `{"t":"welcome","name":"<Mac>"}` | 会话已打开。 |
| `{"t":"status","running":n,"pending":n,"alma":bool}` | 计数和 Alma 可达性。 |
| `{"t":"approval","id","thread","title","tool","detail"}` | 工具审批请求。 |
| `{"t":"question","id","thread","title","qs":[{"h","q","multi","custom","opts":[...]}]}` | 提问请求。 |
| `{"t":"done","thread","title","text","err":bool}` | 某个线程完成了一轮。 |
| `{"t":"gone","id":"<requestId>"}` | 该项在 Alma 中已不再待处理。 |
| `{"t":"asr","seq":n,"ok":true,"text":"..."}` | 识别结果。 |
| `{"t":"asr","seq":n,"ok":false,"err":"<原因>"}` | 识别失败。 |
| `{"t":"result","ref":"<requestId 或 seq>","ok":bool,"err":"<原因>"}` | `approve`、`answer`、`decline`、`voice_commit` 的结果（`ref` 为 `seq` 的字符串形式）。仅在 `ok` 为 false 时带 `err`。 |
| `{"t":"pong"}` | 心跳回复。 |

字段说明：

- `status.running` 统计正在生成的顶层 Alma 线程（不含子代理线程，除非桥接以 `--include-subagents` 运行）。
  `status.pending` 为审批数加问题数。`status.alma` 在 Alma API 无法访问时为 false；此时待处理项保留，不会报告为 `gone`。
  三个值中任一变化都会发送新的 `status`。
- `title` 是该项所属 Alma 线程的标题（未知时为 `"Alma"`）。
- `approval.tool` 和 `approval.detail` 尽力而为：bash 命令、ACP 工具名或请求消息。高风险请求在 `detail` 前加 `高风险: `。
- `done.text` 是最后一条助手回复；`err` 为 true 时是错误文本。被停止的一轮报告 `已停止`。
- 卡片自己成功回答后，待 Alma 移除该项，同样会收到 `gone`。卡片应忽略自己没有持有的 id 的 `gone`。
- 没有卡片连接时产生的 `done` 事件会排队（保留最近 5 条），并在下一次 `welcome` 后送达。审批和问题则总是根据当前状态重新发送。

### 原因字符串

`err` 是可直接显示的简短简体中文短语。当前取值如下；固件遇到未知原因时应原样显示，不要按字符串匹配。

| 原因 | 场景 |
| --- | --- |
| `请求已失效` | Alma 返回 409，或问题未知 |
| `无法连接 Alma` | Alma 无法访问 |
| `Alma 报错 <HTTP 状态码>` | Alma 返回其他错误 |
| `操作无效` | 非法 action 或无效的 `voice_begin` |
| `答案格式错误` | `answers` 结构不对 |
| `选项无效` | 下标越界或不是整数 |
| `此题只能单选` | 单选题给了多个选择 |
| `此题不支持自定义回答` | `custom:false` 的题使用了 `seq` |
| `语音答案已失效` | `answer` 引用的 `seq` 没有识别结果 |
| `录音已失效` | `seq` 未知或已取消 |
| `这段语音不是发给对话的` | 对 `ctx:"answer"` 的录音执行 `voice_commit` |
| `已经发送过了` | 重复 `voice_commit` |
| `发送失败` | `alma thread send` 失败 |
| `语音识别不可用` | whisper 模块或模型无法加载 |
| `没有听清` | 识别结果为空 |
| `录音太短` | 少于 0.3 秒 |
| `识别失败` | 识别过程出错 |

## 与 v1 的差异

- 传输：不再使用 Wi-Fi 上的 TCP、Bonjour（`_almapager._tcp`）和打印出的局域网地址。
  桥接保留 TCP 传输（`--transport tcp`，默认只监听回环地址），仅供模拟器和测试使用；它承载同样的字节流，但没有链路加密。
- `hello.v` 为 `2`。v1 的 `hello`（`v:1`）会导致链路断开。
- 已废弃：`pair` 和 `reject` 消息、`hello` 与 `welcome` 中的 `token` 字段，以及应用层的 6 位配对码。
  取而代之的是系统级 BLE 配对（配对码显示在卡片上），以及上文所述对额外设备的终端确认。
- 新增帧类型 `0x03`（IMA ADPCM）。`0x02` 仍然接受。
- 桥接侧：`devices.json` 只保存设备 id、时间戳、固件版本和用于重连的 macOS 外设标识；v1 的 token 哈希在下次写入文件时被删除。
