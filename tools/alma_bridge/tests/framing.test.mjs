import assert from 'node:assert/strict';
import { test } from 'node:test';

import {
  FRAME_ADPCM,
  FRAME_AUDIO,
  FRAME_JSON,
  FrameDecoder,
  FrameError,
  MAX_ADPCM_LEN,
  MAX_AUDIO_LEN,
  MAX_JSON_LEN,
  chunkBytes,
  encodeAdpcm,
  encodeFrame,
  encodeJson,
} from '../lib/framing.mjs';

test('encodes header as type + big-endian length', () => {
  const f = encodeJson({ t: 'pong' });
  assert.equal(f[0], FRAME_JSON);
  assert.equal(f.readUInt16BE(1), f.length - 3);
  assert.deepEqual(JSON.parse(f.subarray(3).toString()), { t: 'pong' });
});

test('decodes frames split byte by byte', () => {
  const bytes = Buffer.concat([encodeJson({ t: 'ping' }), encodeFrame(FRAME_AUDIO, Buffer.alloc(10, 7))]);
  const d = new FrameDecoder();
  const frames = [];
  for (const b of bytes) frames.push(...d.push(Buffer.from([b])));
  assert.equal(frames.length, 2);
  assert.deepEqual(JSON.parse(frames[0].payload), { t: 'ping' });
  assert.equal(frames[1].type, FRAME_AUDIO);
  assert.deepEqual(frames[1].payload, Buffer.alloc(10, 7));
});

test('decodes several frames merged in one chunk plus a partial tail', () => {
  const a = encodeJson({ t: 'a' });
  const b = encodeJson({ t: 'b' });
  const c = encodeJson({ t: 'c' });
  const d = new FrameDecoder();
  const first = d.push(Buffer.concat([a, b, c.subarray(0, 4)]));
  assert.deepEqual(first.map((f) => JSON.parse(f.payload).t), ['a', 'b']);
  const rest = d.push(c.subarray(4));
  assert.deepEqual(rest.map((f) => JSON.parse(f.payload).t), ['c']);
});

test('skips unknown frame types', () => {
  const d = new FrameDecoder();
  const frames = d.push(Buffer.concat([encodeFrame(0x7f, Buffer.alloc(5000)), encodeJson({ t: 'x' })]));
  assert.deepEqual(frames.map((f) => f.type), [FRAME_JSON]);
});

test('accepts maximum sizes', () => {
  const d = new FrameDecoder();
  assert.equal(d.push(encodeFrame(FRAME_JSON, Buffer.alloc(MAX_JSON_LEN, 0x20))).length, 1);
  assert.equal(d.push(encodeFrame(FRAME_AUDIO, Buffer.alloc(MAX_AUDIO_LEN))).length, 1);
});

test('rejects oversize JSON and audio from the header alone', () => {
  const json = Buffer.from([FRAME_JSON, 0x10, 0x01]); // 4097
  assert.throws(() => new FrameDecoder().push(json), FrameError);
  const audio = Buffer.from([FRAME_AUDIO, 0x08, 0x01]); // 2049
  assert.throws(() => new FrameDecoder().push(audio), FrameError);
});

function rng(seed) {
  let s = seed >>> 0 || 1;
  return () => {
    s ^= s << 13;
    s ^= s >>> 17;
    s ^= s << 5;
    return (s >>> 0) / 0x100000000;
  };
}

test('BLE-style stream: random frames reassemble across arbitrary chunk boundaries', () => {
  for (let seed = 1; seed <= 40; seed++) {
    const r = rng(seed);
    const sent = [];
    for (let i = 0; i < 30; i++) {
      const kind = Math.floor(r() * 3);
      if (kind === 0) sent.push({ type: FRAME_JSON, payload: Buffer.from(JSON.stringify({ t: 'x', i, s: '桌'.repeat(Math.floor(r() * 400)) })) });
      else if (kind === 1) sent.push({ type: FRAME_AUDIO, payload: Buffer.from(Array.from({ length: Math.floor(r() * MAX_AUDIO_LEN) }, () => Math.floor(r() * 256))) });
      else sent.push({ type: FRAME_ADPCM, payload: Buffer.from(Array.from({ length: 4 + Math.floor(r() * (MAX_ADPCM_LEN - 4)) }, () => Math.floor(r() * 256))) });
    }
    const stream = Buffer.concat(sent.map((f) => encodeFrame(f.type, f.payload)));
    // Packets of 1..244 bytes (MTU 23..247), several frames per packet at times.
    const d = new FrameDecoder();
    const got = [];
    for (let off = 0; off < stream.length; ) {
      const n = 1 + Math.floor(r() * 244);
      got.push(...d.push(stream.subarray(off, off + n)));
      off += n;
    }
    assert.equal(got.length, sent.length, `seed ${seed}`);
    got.forEach((f, i) => {
      assert.equal(f.type, sent[i].type);
      assert.deepEqual(f.payload, sent[i].payload);
    });
    assert.equal(d.buf.length, 0, 'nothing left over');
  }
});

test('chunkBytes splits at MTU-3 and round-trips', () => {
  const frame = encodeJson({ t: 'welcome', name: 'A Mac with a long name' });
  const parts = chunkBytes(frame, 20);
  assert.ok(parts.every((p) => p.length <= 20));
  assert.equal(parts.length, Math.ceil(frame.length / 20));
  assert.deepEqual(Buffer.concat(parts), frame);
  assert.throws(() => chunkBytes(frame, 0), RangeError);
});

test('ADPCM frames: maximum accepted, oversize rejected from the header', () => {
  assert.equal(new FrameDecoder().push(encodeAdpcm(Buffer.alloc(MAX_ADPCM_LEN))).length, 1);
  assert.throws(() => encodeAdpcm(Buffer.alloc(MAX_ADPCM_LEN + 1)), FrameError);
  assert.throws(() => new FrameDecoder().push(Buffer.from([FRAME_ADPCM, 0x08, 0x01])), FrameError);
});

test('encodeJson refuses payloads over 4096 bytes', () => {
  assert.throws(() => encodeJson({ t: 'x', s: 'a'.repeat(MAX_JSON_LEN) }), FrameError);
});
