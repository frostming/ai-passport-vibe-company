#!/usr/bin/env node
// Transport-level test tool: simulates a card over the TCP transport
// (`bridge.mjs --transport tcp`). The real card uses Bluetooth LE; the frames
// and JSON messages are identical, only the byte pipe differs. To mimic BLE
// it can deliver every write in small chunks (--chunk).
//
// It prints every message it receives and can stream a WAV file as PCM (0x02)
// or IMA ADPCM (0x03) for speech recognition. It never answers questions or
// approvals, and it only sends a voice message to a thread when --commit is
// given explicitly.

import fs from 'node:fs';
import net from 'node:net';
import os from 'node:os';
import { parseArgs } from 'node:util';

import { AdpcmEncoder } from './lib/adpcm.mjs';
import { FRAME_JSON, FrameDecoder, MAX_AUDIO_LEN, chunkBytes, encodeAdpcm, encodeAudio, encodeJson } from './lib/framing.mjs';

const HELP = `Usage: node tools/alma_bridge/sim_device.mjs [options]

  --host <addr>       Bridge address (default 127.0.0.1)
  --port <n>          Bridge port (default 47110)
  --dev <id>          Device id (default sim-<hostname>)
  --wav <file>        After welcome, stream this WAV (PCM16LE 16 kHz mono)
  --codec <c>         Audio frames: adpcm (0x03, default) or pcm (0x02)
  --chunk <n>         Split every write into n-byte pieces, like a BLE
                      writer with MTU n+3 (default: whole frames)
  --ctx <c>           Voice context: answer (default) or thread
  --id <id>           requestId/threadId for the voice context (default sim-test)
  --commit            For --ctx thread: send the transcript to the thread.
                      Off by default, so nothing is sent.
  --exit-after <s>    Exit after this many seconds (default: run until Ctrl-C)
  -h, --help          Show this help
`;

/** 2048 samples (128 ms) per ADPCM frame: 4 + 1024 bytes. */
export const ADPCM_FRAME_SAMPLES = 2048;

export function readWavPcm(file) {
  const buf = fs.readFileSync(file);
  if (buf.toString('ascii', 0, 4) !== 'RIFF' || buf.toString('ascii', 8, 12) !== 'WAVE') throw new Error('not a WAV file');
  let off = 12;
  let fmt = null;
  while (off + 8 <= buf.length) {
    const id = buf.toString('ascii', off, off + 4);
    const size = buf.readUInt32LE(off + 4);
    const body = off + 8;
    if (id === 'fmt ') {
      fmt = { format: buf.readUInt16LE(body), channels: buf.readUInt16LE(body + 2), rate: buf.readUInt32LE(body + 4), bits: buf.readUInt16LE(body + 14) };
    } else if (id === 'data') {
      if (!fmt || fmt.format !== 1 || fmt.channels !== 1 || fmt.rate !== 16000 || fmt.bits !== 16) {
        throw new Error(`need PCM16LE 16 kHz mono, got ${JSON.stringify(fmt)}`);
      }
      return buf.subarray(body, Math.min(buf.length, body + size));
    }
    off = body + size + (size & 1);
  }
  throw new Error('WAV has no data chunk');
}

/** Encode PCM16LE into audio frames for the given codec. */
export function audioFrames(pcm, codec) {
  const frames = [];
  if (codec === 'pcm') {
    for (let i = 0; i + 1 < pcm.length; i += MAX_AUDIO_LEN) frames.push(encodeAudio(pcm.subarray(i, Math.min(pcm.length, i + MAX_AUDIO_LEN))));
    return frames;
  }
  const enc = new AdpcmEncoder();
  const bytesPerFrame = ADPCM_FRAME_SAMPLES * 2;
  const usable = pcm.length - (pcm.length % 4); // whole sample pairs
  for (let i = 0; i < usable; i += bytesPerFrame) frames.push(encodeAdpcm(enc.encodeFrame(pcm.subarray(i, Math.min(usable, i + bytesPerFrame)))));
  return frames;
}

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

async function main() {
  const { values: o } = parseArgs({
    options: {
      host: { type: 'string', default: '127.0.0.1' },
      port: { type: 'string', default: '47110' },
      dev: { type: 'string', default: `sim-${os.hostname().split('.')[0]}` },
      wav: { type: 'string' },
      codec: { type: 'string', default: 'adpcm' },
      chunk: { type: 'string' },
      ctx: { type: 'string', default: 'answer' },
      id: { type: 'string', default: 'sim-test' },
      commit: { type: 'boolean', default: false },
      'exit-after': { type: 'string' },
      help: { type: 'boolean', short: 'h' },
    },
  });
  if (o.help) return console.log(HELP);
  if (o.ctx !== 'answer' && o.ctx !== 'thread') throw new Error('--ctx must be answer or thread');
  if (o.codec !== 'adpcm' && o.codec !== 'pcm') throw new Error('--codec must be adpcm or pcm');
  const chunk = o.chunk ? Number(o.chunk) : 0;
  if (o.chunk && !(Number.isInteger(chunk) && chunk > 0)) throw new Error('--chunk must be a positive integer');
  const pcm = o.wav ? readWavPcm(o.wav) : null;

  const sock = net.connect(Number(o.port), o.host);
  const write = (buf) => {
    if (!chunk) return sock.write(buf);
    for (const piece of chunkBytes(buf, chunk)) sock.write(piece);
  };
  const send = (obj) => write(encodeJson(obj));
  const decoder = new FrameDecoder();
  const seq = Math.floor(Date.now() / 1000) % 100000;
  let ping;

  const streamVoice = async () => {
    const frames = audioFrames(pcm, o.codec);
    const bytes = frames.reduce((n, f) => n + f.length, 0);
    console.log(`>> voice_begin seq=${seq} ctx=${o.ctx} id=${o.id} (${(pcm.length / 32000).toFixed(1)} s, ${o.codec}, ${frames.length} frames, ${bytes} bytes)`);
    send({ t: 'voice_begin', seq, ctx: o.ctx, id: o.id });
    for (let i = 0; i < frames.length; i++) {
      write(frames[i]);
      if (i % 16 === 15) await sleep(5);
    }
    send({ t: 'voice_end', seq });
    console.log(`>> voice_end seq=${seq}`);
  };

  sock.on('connect', () => {
    console.log(`connected to ${o.host}:${o.port} as ${o.dev}${chunk ? ` (writes split into ${chunk}-byte pieces)` : ''}`);
    send({ t: 'hello', v: 2, dev: o.dev, fw: 'sim-2.0' });
    ping = setInterval(() => send({ t: 'ping' }), 15_000);
  });
  sock.on('data', (data) => {
    for (const f of decoder.push(data)) {
      if (f.type !== FRAME_JSON) continue;
      const msg = JSON.parse(f.payload.toString('utf8'));
      console.log(`<< ${JSON.stringify(msg)}`);
      if (msg.t === 'welcome' && pcm) streamVoice().catch((err) => console.error(err));
      if (msg.t === 'asr' && msg.seq === seq && msg.ok && o.ctx === 'thread') {
        if (o.commit) {
          console.log(`>> voice_commit seq=${seq} (sending to thread ${o.id})`);
          send({ t: 'voice_commit', seq });
        } else {
          console.log('   not committing (pass --commit to send it to the thread)');
        }
      }
    }
  });
  sock.on('close', () => {
    clearInterval(ping);
    console.log('connection closed');
    process.exit(0);
  });
  sock.on('error', (err) => {
    console.error(`socket error: ${err.message}`);
    process.exitCode = 1;
  });
  if (o['exit-after']) {
    setTimeout(() => {
      sock.end();
      setTimeout(() => process.exit(0), 200);
    }, Number(o['exit-after']) * 1000);
  }
}

if (import.meta.url === `file://${process.argv[1]}` || process.argv[1]?.endsWith('sim_device.mjs')) {
  main().catch((err) => {
    console.error(err.message);
    process.exit(1);
  });
}
