<p align="right">
  <a href="PROTOCOL.zh_CN.md">简体中文</a> · <strong>English</strong>
</p>

# Alma Pager Wire Protocol v2 (Bluetooth LE)

This is the contract between the AI Passport card firmware and the Mac-side
bridge in this folder ([README](README.md)). The bridge implementation is the
reference: `lib/framing.mjs`, `lib/adpcm.mjs`, `lib/sanitize.mjs`,
`lib/server.mjs`, and the BLE central in `ble/AlmaPagerBLE.swift`.

v2 replaces the v1 Wi-Fi/TCP transport with Bluetooth LE. The card needs no
Wi-Fi provisioning at all. The JSON message set is unchanged except for the
session opening (see [Changes from v1](#changes-from-v1)).

## Bluetooth LE transport

The card is the GATT peripheral and the Mac is the central.

| Item | Value |
| --- | --- |
| Advertised name | `AlmaPager-XXXX` (XXXX = last two bytes of the card's MAC, upper-case hex) |
| Advertised service | `a1a70001-5d8f-4c1e-9b7a-0a1a2a3a4a5a` |
| RX characteristic (Mac to card) | `a1a70002-5d8f-4c1e-9b7a-0a1a2a3a4a5a`, Write Without Response + Write |
| TX characteristic (card to Mac) | `a1a70003-5d8f-4c1e-9b7a-0a1a2a3a4a5a`, Notify |

- Both characteristics (and the TX CCCD) require an encrypted, authenticated
  link: LE Secure Connections with MITM protection. The card's IO capability
  is DisplayOnly, so the first access triggers OS pairing: the card shows a
  6-digit passkey and the user types it into the macOS pairing dialog.
  Afterwards the devices are bonded and reconnect without a prompt.
- The bridge subscribes to TX right after discovery; that subscription is
  what triggers pairing. The card should send `hello` once TX notifications
  are enabled.
- BLE bonding is the security boundary of v2. There are no application-level
  tokens.
- The bridge connects to one card at a time: a remembered card first,
  otherwise the strongest signal among advertisers seen within about 1.5 s.

### Byte stream

RX and TX each carry one continuous byte stream in the framing below. A frame
may span several GATT writes or notifications, and one write or notification
may contain the end of one frame and the start of the next, or several whole
frames. Both sides must reassemble. Writers split their stream into pieces of
at most ATT MTU − 3 bytes (on macOS the bridge uses
`maximumWriteValueLength`). The bridge prefers Write Without Response with
flow control and falls back to Write (with response) if the RX characteristic
lacks it or stays congested. A link drop discards any partial frame on both
sides; the next link starts a fresh stream with `hello`.

### Framing

Every frame is `[type u8][len u16 big-endian][payload: len bytes]`.

| Type | Payload | Direction | Max `len` |
| --- | --- | --- | --- |
| `0x01` | JSON object, UTF-8 | both | 4096 |
| `0x02` | PCM16LE, 16 kHz, mono | card to bridge only | 2048 |
| `0x03` | IMA ADPCM, 16 kHz, mono (below) | card to bridge only | 2048 |

- A frame of an unknown type is read and ignored, whatever its length.
- A known frame type whose `len` exceeds its maximum drops the link. The
  bridge decides from the header alone.
- A `0x01` payload that is not a JSON object with a string `"t"` is ignored.
- The bridge never sends a JSON frame over 4096 bytes; it shortens text first.

### IMA ADPCM frames (`0x03`)

```text
[predictor i16 LE][step index u8][reserved u8 = 0][N bytes of 4-bit codes]
```

- The N bytes carry 2N samples. In each byte the low nibble is the earlier
  sample, the high nibble the later one.
- Each frame is self-contained: the decoder starts from the header's
  predictor and step index (0 to 88), not from the previous frame. The header
  predictor is the state before the first code, not a sample of its own.
- Standard IMA ADPCM tables (89-entry step table, index adjustments
  `-1,-1,-1,-1,2,4,6,8`). Reconstruction, per code `c` with `step` from the
  current index:

  ```text
  diff = step >> 3
  if (c & 4) diff += step
  if (c & 2) diff += step >> 1
  if (c & 1) diff += step >> 2
  predictor = clamp16(c & 8 ? predictor - diff : predictor + diff)
  index = clamp(index + indexTable[c], 0, 88)
  ```

  This is the same expansion as Apple's IMA4 decoder; the bridge's tests check
  it sample for sample against `afconvert`.
- A frame shorter than 4 bytes or with a step index above 88 is ignored. A
  2048-byte frame holds 4088 samples (about 255 ms); about 1 KiB per frame
  (2048 samples, 128 ms) is a good fit for BLE.
- The bridge decodes to PCM16 before speech recognition. `0x02` and `0x03`
  frames may be mixed within one recording.

## Text sent to the card

Every string the bridge puts in a message for display is sanitized:

1. Markdown syntax is removed (headings, emphasis, inline code, code fences,
   links and images keep only their text, list and quote markers, table pipes,
   HTML tags).
2. Emoji (Unicode `Extended_Pictographic`), every non-BMP character, variation
   selectors, zero-width characters, and control characters are removed.
3. Whitespace, including newlines and the full-width space, collapses to one
   ASCII space; the result is trimmed.
4. The text is truncated by Unicode code point. When it is cut, the last
   kept position is `…` (U+2026), so the result never exceeds the limit.

| Field | Limit (code points) |
| --- | --- |
| thread `title` | 32 |
| approval `tool` | 32 |
| approval `detail` | 200 |
| question `q` | 160 |
| option label (`opts[]`) | 32 |
| question header `h` | 12 |
| `done` `text` | 160 |
| `asr` `text` | 200 |

A `question` carries at most 4 questions and at most 6 options per question;
extra ones are dropped, and the `custom` flag is kept. When a message would
still exceed 4096 bytes, the bridge shortens `detail`, `q`, option labels, and
`done` `text` further (down to a few code points) until it fits.

Identifiers (`id`, `thread`) are never altered, because the card echoes them
back. Alma ids are currently ASCII and 19 to 40 bytes long; the card may
discard a message whose id is 64 bytes or longer.

## Session lifecycle

```text
card                                   bridge
 |   (BLE link up, bonded, TX subscribed)  |
 | -- hello {v:2, dev, fw} --------------> |
 |        (only for a new, different card: |
 |         y/N confirmation in the terminal)|
 | <-------- welcome {name} -------------- |  or the link is dropped
 | <-------- status {...} ---------------- |
 | <-- approval / question (pending) ----- |  one per pending item
 | <-------- done (backlog) -------------- |  at most 5, see below
 | -- ping (every 15 s) -----------------> |
 | <---------------- pong ---------------- |
```

- Only `hello` and `ping` are accepted before `welcome`; any other JSON
  message drops the link. A second `hello` is ignored.
- `hello.v` must be `2` and `dev` a non-empty string of at most 64 characters
  (a stable id such as the MAC address), otherwise the link is dropped. A
  `token` field, if present, is ignored.
- Device allow-list: the bridge remembers the first `dev` it sees in
  `~/.config/alma-pager/devices.json`. A remembered `dev` gets `welcome`
  immediately. When a different `dev` connects while at least one device is
  remembered, the bridge asks in its terminal (`[y/N]`) before `welcome`.
  Yes: the device is remembered too. No, no answer within 120 s, or no
  interactive terminal: the link is dropped without any message, and the
  bridge does not reconnect to that peripheral until it restarts. Keep
  sending `ping` while waiting; the idle timeout applies.
- `welcome` is `{"t":"welcome","name":"<Mac name>"}`. `name` is the Mac name
  reported by Alma (`/api/health`), at most 32 characters, falling back to the
  host name.
- A new session with the same `dev` replaces the old one.
- Heartbeat: the card sends `{"t":"ping"}` every 15 s; the bridge answers
  `{"t":"pong"}`. A link that has received nothing for more than 45 s is
  disconnected and the bridge rescans; the card should go back to
  advertising.

## Card to bridge

| Message | Meaning |
| --- | --- |
| `{"t":"hello","v":2,"dev":"<id>","fw":"<version>"}` | Open the session. |
| `{"t":"ping"}` | Heartbeat. |
| `{"t":"approve","id":"<requestId>","action":"allow_once"\|"deny"}` | Answer a tool approval. Other actions get a failed `result`. |
| `{"t":"answer","id":"<requestId>","answers":[...]}` | Answer a question, one entry per displayed question, in order. |
| `{"t":"decline","id":"<requestId>"}` | Decline a question. |
| `{"t":"voice_begin","seq":<uint32>,"ctx":"answer"\|"thread","id":"<requestId or threadId>"}` | Start a recording; `0x03` (or `0x02`) frames follow. |
| `{"t":"voice_end","seq":n}` | Stop recording and transcribe. |
| `{"t":"voice_cancel","seq":n}` | Discard the recording. |
| `{"t":"voice_commit","seq":n}` | Send a `ctx:"thread"` transcript to its thread as a new user message. |
| `{"t":"dismiss","id":"<id>"}` | Optional; the bridge ignores it. |

Unknown message types are ignored.

### Answer entries

Each entry of `answers` is one of:

- `{"sel":[i, ...]}`: zero-based option indexes into the options as sent (the
  first six). The bridge posts the original, untruncated option labels.
  Duplicates are merged; an empty list leaves the question blank. A
  single-select question accepts at most one index.
- `{"seq":n}`: use the transcript of voice recording `n` from this device as a
  custom answer. Refused when the question has `custom:false`.
- `{"sel":[...],"seq":n}`: both; the combined selection must still respect
  single-select, so in practice this is for multi-select questions.

If Alma's request has more than four questions, the card answers the four it
received and the bridge leaves the rest blank. Fewer entries than displayed
questions also leave the trailing questions blank.

### Voice

- Audio frames outside a recording are ignored. A new `voice_begin` discards
  any recording still open on that link.
- At most 30 s are kept: 960000 bytes of decoded PCM16. Later audio is
  dropped and the recording still ends normally with `voice_end`. At 16 kHz,
  IMA ADPCM needs about 8 KB/s, PCM16 32 KB/s; prefer `0x03` over BLE.
- `voice_end` always produces exactly one `asr` message for that `seq`.
- Transcripts are kept per `dev` + `seq` for the 64 most recent recordings, so
  `seq` values should not repeat soon (a counter or time-based value works).
- `voice_commit` works once per `seq`, only for `ctx:"thread"`. The bridge runs
  `alma thread send <threadId>` with the transcript on stdin.
- For `ctx:"answer"` there is no commit: the card shows the transcript and,
  once the user confirms, references the `seq` inside `answer`.

## Bridge to card

| Message | Meaning |
| --- | --- |
| `{"t":"welcome","name":"<Mac>"}` | Session open. |
| `{"t":"status","running":n,"pending":n,"alma":bool}` | Counts and Alma reachability. |
| `{"t":"approval","id","thread","title","tool","detail"}` | A tool approval request. |
| `{"t":"question","id","thread","title","qs":[{"h","q","multi","custom","opts":[...]}]}` | A question request. |
| `{"t":"done","thread","title","text","err":bool}` | A thread finished a turn. |
| `{"t":"gone","id":"<requestId>"}` | The item is no longer pending in Alma. |
| `{"t":"asr","seq":n,"ok":true,"text":"..."}` | Transcript. |
| `{"t":"asr","seq":n,"ok":false,"err":"<reason>"}` | Recognition failed. |
| `{"t":"result","ref":"<requestId or seq>","ok":bool,"err":"<reason>"}` | Outcome of `approve`, `answer`, `decline`, or `voice_commit` (`ref` is the `seq` as a string). `err` only when `ok` is false. |
| `{"t":"pong"}` | Heartbeat reply. |

Field notes:

- `status.running` counts top-level Alma threads that are generating
  (subagent threads are excluded unless the bridge runs with
  `--include-subagents`). `status.pending` is approvals plus questions.
  `status.alma` is false while the Alma API cannot be reached; pending items
  are then kept, not reported as `gone`. A new `status` is sent whenever one of
  the three values changes.
- `title` is the title of the Alma thread the item belongs to (`"Alma"` when
  unknown).
- `approval.tool` and `approval.detail` are best-effort: the bash command, the
  ACP tool name, or the request message. A high-risk request gets a short
  Simplified Chinese "high risk" prefix in `detail`.
- `done.text` is the last assistant reply, or the error text when `err` is
  true. A turn that was stopped reports a short Simplified Chinese "stopped".
- `gone` is also sent after the card's own successful answer, once Alma drops
  the item. The card should ignore `gone` for ids it does not hold.
- `done` events produced while no card is connected are queued (the 5 most
  recent) and delivered after the next `welcome`. Approvals and questions are
  always replayed from current state instead.

### Reason strings

`err` values are short Simplified Chinese phrases intended for display as-is.
The current set covers: request expired or already handled (Alma returned
409, or the question is unknown), Alma unreachable, Alma error with an HTTP
status, invalid action, invalid answer format, invalid option, single choice
only, custom answer not allowed, voice answer expired, recording not meant for
a thread, already sent, send failed, speech recognition unavailable, nothing
recognized, recording too short, and recognition failed. The Chinese edition of
this document lists the exact strings. Firmware should display unknown reasons
verbatim rather than matching on them.

## Changes from v1

- Transport: TCP over Wi-Fi, Bonjour (`_almapager._tcp`) and the printed LAN
  addresses are gone. The bridge keeps a TCP transport (`--transport tcp`,
  loopback by default) only for the simulator and tests; it carries the same
  byte stream without link encryption.
- `hello.v` is `2`. A v1 `hello` (`v:1`) drops the link.
- Retired: the `pair` and `reject` messages, the `token` field of `hello` and
  `welcome`, and the six-digit application pairing code. OS-level BLE pairing
  (passkey shown on the card) replaces them, plus the terminal confirmation
  for an additional device described above.
- New frame type `0x03` (IMA ADPCM). `0x02` is still accepted.
- Bridge-side: `devices.json` now holds only device ids, timestamps, firmware
  versions, and the macOS peripheral identifier used to reconnect; v1 token
  hashes are dropped when the file is next written.
