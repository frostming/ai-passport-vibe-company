import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { after, test } from 'node:test';

import { ADPCM_HEADER_LEN, AdpcmEncoder, AdpcmError, STEP_TABLE, decodeAdpcmFrame, decodeNibble } from '../lib/adpcm.mjs';
import { tempDir } from './helpers.mjs';

const dir = tempDir();
after(() => fs.rmSync(dir, { recursive: true, force: true }));

const frame = (predictor, index, bytes) => {
  const b = Buffer.alloc(ADPCM_HEADER_LEN + bytes.length);
  b.writeInt16LE(predictor, 0);
  b.writeUInt8(index, 2);
  Buffer.from(bytes).copy(b, ADPCM_HEADER_LEN);
  return b;
};
const samplesOf = (pcm) => Array.from({ length: pcm.length / 2 }, (_, i) => pcm.readInt16LE(i * 2));

function snrDb(ref, test) {
  let sig = 0;
  let err = 0;
  for (let i = 0; i < ref.length; i++) {
    sig += ref[i] ** 2;
    err += (ref[i] - test[i]) ** 2;
  }
  return 10 * Math.log10(sig / Math.max(err, 1));
}

function lcg(seed) {
  let s = seed;
  return () => ((s = (s * 1103515245 + 12345) & 0x7fffffff) / 0x7fffffff);
}

/** Speech-like test signal: gliding harmonics, amplitude envelope, noise. */
function testSignal(n, seed = 1) {
  const rnd = lcg(seed);
  const pcm = Buffer.alloc(n * 2);
  for (let i = 0; i < n; i++) {
    const t = i / 16000;
    const f = 140 + 60 * Math.sin(2 * Math.PI * 1.5 * t);
    const env = 0.3 + 0.7 * Math.abs(Math.sin(2 * Math.PI * 3 * t));
    let v = 0;
    for (let h = 1; h <= 5; h++) v += Math.sin(2 * Math.PI * f * h * t) / h;
    v = env * 9000 * v + (rnd() - 0.5) * 600;
    pcm.writeInt16LE(Math.max(-32768, Math.min(32767, Math.round(v))), i * 2);
  }
  return pcm;
}

test('step table is the standard 89-entry IMA table', () => {
  assert.equal(STEP_TABLE.length, 89);
  assert.equal(STEP_TABLE[0], 7);
  assert.equal(STEP_TABLE[88], 32767);
  assert.deepEqual([STEP_TABLE[8], STEP_TABLE[16], STEP_TABLE[44], STEP_TABLE[64]], [16, 34, 494, 3327]);
  for (let i = 1; i < STEP_TABLE.length; i++) assert.ok(STEP_TABLE[i] > STEP_TABLE[i - 1]);
});

test('reference vectors: hand-computed nibble expansion, low nibble first', () => {
  // predictor 0, index 0 (step 7); nibbles 7, F, 0, 8:
  //   7: +(0+7+3+1)=11, idx 8 (step 16)   F: -(2+16+8+4)=-19, idx 16 (step 34)
  //   0: +(34>>3)=-15, idx 15 (step 31)   8: -(31>>3)=-18, idx 14
  assert.deepEqual(samplesOf(decodeAdpcmFrame(frame(0, 0, [0xf7, 0x80]))), [11, -19, -15, -18]);
  // Clamping at both rails with the largest step (32767): nibble 7 then 0
  // (+4095, clamped again); nibble F then 0 (-32768, then +4095).
  assert.deepEqual(samplesOf(decodeAdpcmFrame(frame(32760, 88, [0x07]))), [32767, 32767]);
  assert.deepEqual(samplesOf(decodeAdpcmFrame(frame(-32760, 88, [0x0f]))), [-32768, -28673]);
  // Index clamps at 0: nibble 0 at index 0 keeps step 7 (diff 0 -> +0).
  assert.deepEqual(samplesOf(decodeAdpcmFrame(frame(100, 0, [0x00, 0x00]))), [100, 100, 100, 100]);
  // Empty body is a valid, empty frame.
  assert.equal(decodeAdpcmFrame(frame(5, 3, [])).length, 0);
});

test('frames are self-contained: the header resets decoder state', () => {
  const enc = new AdpcmEncoder();
  const pcm = testSignal(4096, 7);
  const a = enc.encodeFrame(pcm.subarray(0, 4096));
  const b = enc.encodeFrame(pcm.subarray(4096));
  // Decoding b alone gives the same result as decoding it after a.
  const alone = decodeAdpcmFrame(b);
  decodeAdpcmFrame(a);
  assert.deepEqual(decodeAdpcmFrame(b), alone);
  assert.equal(b.readUInt8(3), 0, 'reserved byte is zero');
  assert.ok(b.readUInt8(2) <= 88);
});

test('encode/decode round trip keeps SNR above 20 dB', () => {
  const pcm = testSignal(16000 * 2);
  const enc = new AdpcmEncoder();
  const parts = [];
  for (let i = 0; i < pcm.length; i += 4096) parts.push(decodeAdpcmFrame(enc.encodeFrame(pcm.subarray(i, i + 4096))));
  const out = Buffer.concat(parts);
  assert.equal(out.length, pcm.length);
  const snr = snrDb(samplesOf(pcm), samplesOf(out));
  assert.ok(snr > 20, `SNR ${snr.toFixed(1)} dB`);
  // 4:1 compression: 2048 samples -> 1028-byte payload.
  assert.equal(new AdpcmEncoder().encodeFrame(pcm.subarray(0, 4096)).length, 1028);
});

test('rejects short frames, bad step index, and odd sample counts', () => {
  assert.throws(() => decodeAdpcmFrame(Buffer.from([0, 0, 0])), AdpcmError);
  assert.throws(() => decodeAdpcmFrame(frame(0, 89, [0x11])), AdpcmError);
  assert.throws(() => new AdpcmEncoder().encodeFrame(Buffer.alloc(6)), AdpcmError);
});

const hasAfconvert = (() => {
  try {
    execFileSync('afconvert', ['-h'], { stdio: 'ignore' });
    return true;
  } catch (err) {
    return err.code !== 'ENOENT';
  }
})();

test('nibble decoder is bit-exact with macOS IMA4 (afconvert)', { skip: !hasAfconvert && 'afconvert not available' }, () => {
  const pcm = testSignal(16000, 3);
  const hdr = Buffer.alloc(44);
  hdr.write('RIFF', 0);
  hdr.writeUInt32LE(36 + pcm.length, 4);
  hdr.write('WAVEfmt ', 8);
  hdr.writeUInt32LE(16, 16);
  hdr.writeUInt16LE(1, 20);
  hdr.writeUInt16LE(1, 22);
  hdr.writeUInt32LE(16000, 24);
  hdr.writeUInt32LE(32000, 28);
  hdr.writeUInt16LE(2, 32);
  hdr.writeUInt16LE(16, 34);
  hdr.write('data', 36);
  hdr.writeUInt32LE(pcm.length, 40);
  const wav = path.join(dir, 'in.wav');
  const caf = path.join(dir, 'x.caf');
  const back = path.join(dir, 'back.wav');
  fs.writeFileSync(wav, Buffer.concat([hdr, pcm]));
  execFileSync('afconvert', ['-f', 'caff', '-d', 'ima4', wav, caf]);
  execFileSync('afconvert', ['-f', 'WAVE', '-d', 'LEI16', caf, back]);

  // Apple IMA4 packets: [u16 BE: predictor top 9 bits | step index 7 bits]
  // + 32 bytes (64 samples, low nibble first). The decoder keeps its previous
  // full-precision predictor when the top 9 bits agree (container rule).
  const c = fs.readFileSync(caf);
  let off = 8;
  let data;
  while (off < c.length) {
    const type = c.toString('ascii', off, off + 4);
    const size = Number(c.readBigInt64BE(off + 4));
    if (type === 'data') {
      data = c.subarray(off + 16, size < 0 ? c.length : off + 12 + size);
      break;
    }
    off += 12 + size;
  }
  assert.ok(data, 'CAF data chunk');
  const ours = [];
  for (let p = 0; p + 34 <= data.length; p += 34) {
    const h = data.readUInt16BE(p);
    const top = ((h & 0xff80) << 16) >> 16;
    const prev = ours.at(-1);
    const state = { predictor: prev !== undefined && (prev & ~0x7f) === top ? prev : top, index: h & 0x7f };
    for (let i = 0; i < 32; i++) {
      const byte = data[p + 2 + i];
      ours.push(decodeNibble(state, byte & 0x0f), decodeNibble(state, byte >> 4));
    }
  }
  const b = fs.readFileSync(back);
  const apple = samplesOf(b.subarray(b.indexOf('data') + 8));
  assert.equal(apple.length, 16000);
  assert.deepEqual(ours.slice(0, apple.length), apple);
});
