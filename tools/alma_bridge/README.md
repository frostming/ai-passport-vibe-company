<p align="right">
  <a href="README.zh_CN.md">简体中文</a> · <strong>English</strong>
</p>

# Alma Pager Bridge

The bridge runs on the Mac that runs the Alma desktop app. It polls Alma's
local API and talks to the AI Passport card over Bluetooth LE, so the card
works as a desk pager:

- tool-approval requests: approve once or deny from the card;
- Alma "ask user question" requests: pick options, or answer by voice;
- a notification whenever any thread finishes a turn or ends with an error;
- push-to-talk: the card streams audio (IMA ADPCM), the bridge transcribes it
  with Alma's bundled Whisper engine, and after the user confirms the text it
  becomes a custom answer or a new user message in a thread.

The card protocol (v2, Bluetooth LE) is specified in
[PROTOCOL.md](PROTOCOL.md). The card needs no Wi-Fi.

## Requirements

- macOS with Bluetooth, and the Alma desktop app running
  (`http://localhost:23001`). The bridge needs no Alma credentials; it only
  talks to localhost.
- Node.js 22 or newer. The bridge has no npm dependencies, so there is nothing
  to install.
- Xcode Command Line Tools (`xcode-select --install`) for `swiftc`: the
  Bluetooth part is a small Swift helper compiled on first start.
- For voice: a Whisper model downloaded in Alma (Settings, speech input). The
  bridge reuses Alma's `@fugood/whisper.node` module and Alma's model file.

## Run

From the repository root, in Terminal.app or iTerm2:

```bash
node tools/alma_bridge/bridge.mjs
```

On first start the bridge compiles `ble/AlmaPagerBLE.swift` with `swiftc -O`
into `~/.cache/alma-pager/` (a few seconds; outside the repository). It is
rebuilt automatically when the Swift source changes. The bridge then reports
the Bluetooth state and scans for cards advertising the Alma Pager service.
Stop it with Ctrl-C; the helper process stops with it.

Common options (`--help` lists all of them):

| Option | Default | Purpose |
| --- | --- | --- |
| `--transport <ble\|tcp>` | `ble` | `tcp` is only for the simulator and tests (env `ALMA_PAGER_TRANSPORT`) |
| `--name <text>` | | Only connect to cards whose advertised name contains `<text>`, e.g. `AlmaPager-1A2B` |
| `--cache-dir <dir>` | `~/.cache/alma-pager` | Where the compiled helper lives (env `ALMA_PAGER_CACHE_DIR`) |
| `--port <n>` / `--host <addr>` | `47110` / `127.0.0.1` | TCP transport only |
| `--backend <mode>` | `auto` | `auto` (Alma + T3 Code if installed), `alma`, `t3`, or `both` (env `ALMA_PAGER_BACKEND`) |
| `--alma-url <url>` | `http://localhost:23001` | Alma API (env `ALMA_URL`) |
| `--alma-cli <path>` | Alma's bundled CLI, then `alma` | Used for `thread send` |
| `--t3-url <url>` | from `server-runtime.json` | T3 Code server origin (env `T3_URL`) |
| `--t3-home <dir>` | `~/.t3` | T3 Code data directory (env `T3CODE_HOME`) |
| `--t3-cli <path>` | `~/.t3/bin/t3`, then `t3` | Used to issue/revoke a scoped session (env `T3CODE_CLI_PATH`) |
| `--t3-token <token>` | | Explicit T3 Code bearer token (env `T3_TOKEN`; skips CLI session minting) |
| `--whisper-module <dir>` | Alma's bundled `@fugood/whisper.node` | env `ALMA_PAGER_WHISPER_MODULE` |
| `--whisper-model <file>` | Alma's downloaded model, preferring `large-v3-turbo` | env `ALMA_PAGER_WHISPER_MODEL` |
| `--language <code>` | `zh` | Whisper language code (`en`, `auto`, ...) |
| `--devices-file <file>` | `~/.config/alma-pager/devices.json` | Remembered-device list |
| `--include-subagents` | off | Also notify when subagent threads finish |
| `--verbose` | off | Log every protocol message type and BLE details |
| `--list-devices` | | Print remembered devices and exit |
| `--forget-device [id]` | | Forget one device, or all without an id, and exit |
| `--trust-new-devices` | off | Allow a new card without asking; tests only |

The Whisper model loads on the first recording (a few seconds; the first
`asr` reply is slower), stays warm, and is released after 10 minutes without
speech.

## Bluetooth permission

macOS attributes Bluetooth use to the terminal app that runs the bridge, so
the first start asks whether Terminal (or iTerm2, ...) may use Bluetooth.
Choose Allow. If you denied it, the bridge logs `Bluetooth unauthorized`:
open System Settings, Privacy & Security, Bluetooth, enable your terminal app,
and restart the bridge.

Run the bridge from a real terminal app. A shell embedded in another app may
belong to an app that cannot ask for Bluetooth; macOS then stops the helper
immediately (crash reports `AlmaPagerBLE-*.ips` with namespace `TCC`) and the
bridge exits after three attempts with an explanation.

When Bluetooth is off the bridge logs `Bluetooth poweredOff` and resumes
scanning by itself once it is turned on.

## Pairing and remembered cards

1. Start the bridge and turn on the card. The bridge connects to it
   (advertised as `AlmaPager-XXXX`).
2. The card shows a six-digit passkey and macOS shows a pairing dialog. Type
   the passkey and confirm. This is ordinary Bluetooth pairing; the bond is
   kept by macOS and by the card, and later reconnects are silent.
3. The bridge remembers the first card that connects in
   `~/.config/alma-pager/devices.json` (mode 0600; device id, timestamps,
   firmware version, macOS peripheral id; no secrets).

If a different card connects while one is remembered, the terminal asks
`New card <id> (...) wants to connect; remembered: <ids>. Allow and remember it? [y/N]`.
`y` remembers it as well. Anything else, no answer within 120 seconds, or no
interactive terminal refuses it, and the bridge ignores that card until it
restarts.

To start over, run `node tools/alma_bridge/bridge.mjs --forget-device` (all)
or `--forget-device <id>` (one). That clears the bridge's list only; to remove
the Bluetooth bond too, use System Settings, Bluetooth, the card's info
button, Forget This Device (and clear the bond on the card).

The application-level pairing code and tokens of protocol v1 are retired;
see [PROTOCOL.md](PROTOCOL.md#changes-from-v1).

## Simulator and testing

`sim_device.mjs` is a transport-level test tool: it acts as a card over the
TCP transport (the real card uses BLE; frames and messages are the same). It
prints every message, can stream a WAV file as IMA ADPCM (`--codec adpcm`,
default) or PCM (`--codec pcm`), and can split its writes into BLE-sized
pieces (`--chunk 182` mimics MTU 185). It never answers questions or
approvals, and it sends a transcript to a thread only with an explicit
`--commit`.

```bash
# Terminal 1
node tools/alma_bridge/bridge.mjs --transport tcp --verbose
# Terminal 2: watch status and events
node tools/alma_bridge/sim_device.mjs
# Speech recognition with a synthetic clip (16 kHz mono PCM16 WAV), sent as ADPCM
say -v Tingting -o /tmp/clip.aiff "帮我把会议纪要整理一下"
afconvert -f WAVE -d LEI16@16000 -c 1 /tmp/clip.aiff /tmp/clip.wav
node tools/alma_bridge/sim_device.mjs --wav /tmp/clip.wav --chunk 182 --exit-after 30
```

The first device id the bridge sees is remembered; use a scratch
`--devices-file` on the bridge if you do not want the simulator in your real
list.

Automated tests use a mocked Alma server, the TCP transport, and a fake BLE
helper process; they never touch the running Alma app or real Bluetooth. One
test compiles the Swift helper and runs its `--self-test` (skipped without
`swiftc`); one compares the ADPCM decoder with `afconvert` (skipped without
it).

```bash
node --test tools/alma_bridge/tests/
```

## Troubleshooting

| Symptom | Check |
| --- | --- |
| `Bluetooth unauthorized` | Privacy & Security, Bluetooth: enable the terminal app, restart the bridge. |
| `BLE helper was stopped by macOS before Bluetooth started` | The bridge runs inside an app that cannot ask for Bluetooth; start it from Terminal.app or iTerm2. |
| `Cannot build the BLE helper` | Install the Xcode Command Line Tools; the message includes the `swiftc` error. |
| Scanning, but no card is found | Card advertising and in range; not connected to another Mac; `--name` filter matches; `--verbose` lists every advertiser with the service. |
| Pairing dialog never appears, or the link drops after about 60 s | The passkey was not confirmed in time; turn the card off and on. After re-flashing the card, remove the old bond on the Mac (Forget This Device). |
| A new card is refused | Answer `y` in the terminal, or `--forget-device` first. |
| `status.alma` is false | Alma is not running or uses another port; try `curl http://localhost:23001/api/health`, or pass `--alma-url`. |
| Voice says recognition unavailable | No Whisper model in Alma, or the module path changed after an Alma update; see the log line `ASR unavailable: ...` and set `--whisper-module` / `--whisper-model`. |
| Lots of `whisper_...` / `ggml_...` lines | Native diagnostics from the Whisper engine on stderr. Bridge logs go to stdout, so `2>/dev/null` hides only the engine output. |
| Transcript in the wrong language | The bundled binding currently ignores the language setting, so Whisper detects the language itself. Speak a full sentence; very short clips are harder to classify. |
| No `done` after a turn | Only top-level threads are reported unless `--include-subagents` is set; a turn that is immediately followed by another (queued message) reports when the last one ends. |
| Sending to a thread fails | Run `alma thread send <id> hello` by hand; pass `--alma-cli` if the bundled CLI moved. |

## Layout

| Path | Role |
| --- | --- |
| `bridge.mjs` | CLI entry point and wiring |
| `sim_device.mjs` | Card simulator over the TCP transport |
| `ble/AlmaPagerBLE.swift` | CoreBluetooth central helper (compiled on demand) |
| `lib/transport_ble.mjs` | BLE transport: helper process to links |
| `lib/ble_helper.mjs` | Helper build cache and stdio JSON protocol |
| `lib/transport_tcp.mjs` | TCP transport (simulator, tests) and the link interface |
| `lib/framing.mjs` | Frame encoder and stream decoder |
| `lib/adpcm.mjs` | IMA ADPCM codec |
| `lib/devices.mjs` | Remembered-device allow-list |
| `lib/confirm.mjs` | Terminal confirmation for a new card |
| `lib/sanitize.mjs` | Text cleanup, truncation, message builders |
| `lib/alma_client.mjs` | Alma HTTP client and `thread send` runner |
| `lib/t3_client.mjs` | T3 Code HTTP + WebSocket RPC client and id/schema adapter |
| `lib/backends.mjs` | Multi-backend aggregator (Alma and/or T3 Code) |
| `lib/state.mjs` | Snapshot diff (new/gone items, finished turns) |
| `lib/answers.mjs` | Card answers to Alma answer bodies |
| `lib/asr.mjs` | Lazy Whisper engine |
| `lib/server.mjs` | Sessions, protocol handling, polling |
| `tests/` | `node:test` suites and the fake BLE helper |
