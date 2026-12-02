// Wire framing for the Alma Pager protocol v2:
// [type u8][len u16 big-endian][payload len bytes], carried as one continuous
// byte stream (TCP, or the BLE RX/TX characteristics). A frame may span many
// transport packets and one packet may hold several frames.

export const FRAME_JSON = 0x01;
export const FRAME_AUDIO = 0x02; // PCM16LE 16 kHz mono
export const FRAME_ADPCM = 0x03; // IMA ADPCM 16 kHz mono, see adpcm.mjs
export const MAX_JSON_LEN = 4096;
export const MAX_AUDIO_LEN = 2048;
export const MAX_ADPCM_LEN = 2048;
export const HEADER_LEN = 3;

const KNOWN = new Map([
  [FRAME_JSON, MAX_JSON_LEN],
  [FRAME_AUDIO, MAX_AUDIO_LEN],
  [FRAME_ADPCM, MAX_ADPCM_LEN],
]);

export class FrameError extends Error {
  constructor(message) {
    super(message);
    this.name = 'FrameError';
  }
}

export function encodeFrame(type, payload) {
  const body = Buffer.isBuffer(payload) ? payload : Buffer.from(payload);
  if (body.length > 0xffff) throw new FrameError(`payload too large: ${body.length}`);
  const header = Buffer.alloc(HEADER_LEN);
  header.writeUInt8(type, 0);
  header.writeUInt16BE(body.length, 1);
  return Buffer.concat([header, body]);
}

export function encodeJson(obj) {
  const payload = Buffer.from(JSON.stringify(obj), 'utf8');
  if (payload.length > MAX_JSON_LEN) {
    throw new FrameError(`JSON frame too large: ${payload.length} bytes`);
  }
  return encodeFrame(FRAME_JSON, payload);
}

export function encodeAudio(pcm) {
  if (pcm.length > MAX_AUDIO_LEN) throw new FrameError(`audio frame too large: ${pcm.length}`);
  return encodeFrame(FRAME_AUDIO, pcm);
}

export function encodeAdpcm(payload) {
  if (payload.length > MAX_ADPCM_LEN) throw new FrameError(`ADPCM frame too large: ${payload.length}`);
  return encodeFrame(FRAME_ADPCM, payload);
}

/** Split a buffer into chunks of at most n bytes (what a BLE writer does). */
export function chunkBytes(buf, n) {
  if (!(n > 0)) throw new RangeError(`bad chunk size: ${n}`);
  const out = [];
  for (let i = 0; i < buf.length; i += n) out.push(buf.subarray(i, Math.min(buf.length, i + n)));
  return out;
}

/**
 * Incremental decoder. push() accepts arbitrary transport chunks and returns
 * the complete frames found so far. Throws FrameError on an oversize known
 * frame; the caller must then drop the link. Unknown frame types are skipped.
 */
export class FrameDecoder {
  constructor() {
    this.buf = Buffer.alloc(0);
  }

  push(chunk) {
    this.buf = this.buf.length ? Buffer.concat([this.buf, chunk]) : Buffer.from(chunk);
    const frames = [];
    while (this.buf.length >= HEADER_LEN) {
      const type = this.buf.readUInt8(0);
      const len = this.buf.readUInt16BE(1);
      const max = KNOWN.get(type);
      if (max !== undefined && len > max) throw new FrameError(`oversize frame type ${type}: ${len}`);
      if (this.buf.length < HEADER_LEN + len) break;
      const payload = this.buf.subarray(HEADER_LEN, HEADER_LEN + len);
      this.buf = this.buf.subarray(HEADER_LEN + len);
      if (max !== undefined) frames.push({ type, payload: Buffer.from(payload) });
    }
    return frames;
  }
}
