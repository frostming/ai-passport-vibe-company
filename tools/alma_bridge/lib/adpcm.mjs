// IMA ADPCM (4-bit, mono) for protocol v2 frame type 0x03.
//
// Frame payload: [predictor i16 LE][step index u8][reserved u8][N bytes]
// The N bytes hold 2N samples, low nibble first. Every frame is
// self-contained: the decoder state is reset from the 4-byte header.

export const ADPCM_HEADER_LEN = 4;

export const STEP_TABLE = Object.freeze([
  7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
  130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060,
  1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132,
  7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
]);

export const INDEX_TABLE = Object.freeze([-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8]);

export class AdpcmError extends Error {
  constructor(message) {
    super(message);
    this.name = 'AdpcmError';
  }
}

const clamp16 = (v) => (v > 32767 ? 32767 : v < -32768 ? -32768 : v);
const clampIndex = (i) => (i < 0 ? 0 : i > 88 ? 88 : i);

/** Decode one nibble; mutates state {predictor, index}; returns the sample. */
export function decodeNibble(state, nibble) {
  const step = STEP_TABLE[state.index];
  let diff = step >> 3;
  if (nibble & 4) diff += step;
  if (nibble & 2) diff += step >> 1;
  if (nibble & 1) diff += step >> 2;
  state.predictor = clamp16(nibble & 8 ? state.predictor - diff : state.predictor + diff);
  state.index = clampIndex(state.index + INDEX_TABLE[nibble]);
  return state.predictor;
}

/** Encode one sample; mutates state exactly like the decoder would. */
export function encodeSample(state, sample) {
  const step = STEP_TABLE[state.index];
  let diff = sample - state.predictor;
  let nibble = 0;
  if (diff < 0) {
    nibble = 8;
    diff = -diff;
  }
  if (diff >= step) {
    nibble |= 4;
    diff -= step;
  }
  if (diff >= step >> 1) {
    nibble |= 2;
    diff -= step >> 1;
  }
  if (diff >= step >> 2) nibble |= 1;
  decodeNibble(state, nibble); // keep encoder and decoder in lockstep
  return nibble;
}

/**
 * Decode a 0x03 frame payload to PCM16LE. Throws AdpcmError on a payload
 * shorter than the header or a step index above 88.
 */
export function decodeAdpcmFrame(payload) {
  if (payload.length < ADPCM_HEADER_LEN) throw new AdpcmError(`ADPCM frame too short: ${payload.length}`);
  const state = { predictor: payload.readInt16LE(0), index: payload.readUInt8(2) };
  if (state.index > 88) throw new AdpcmError(`bad ADPCM step index: ${state.index}`);
  const n = payload.length - ADPCM_HEADER_LEN;
  const out = Buffer.alloc(n * 4);
  for (let i = 0; i < n; i++) {
    const byte = payload[ADPCM_HEADER_LEN + i];
    out.writeInt16LE(decodeNibble(state, byte & 0x0f), i * 4);
    out.writeInt16LE(decodeNibble(state, byte >> 4), i * 4 + 2);
  }
  return out;
}

/**
 * Stateful encoder used by the simulator and tests. encodeFrame() takes an
 * even number of PCM16LE samples (a Buffer) and returns a 0x03 payload whose
 * header carries the encoder state at the start of the frame.
 */
export class AdpcmEncoder {
  constructor() {
    this.state = null;
  }

  encodeFrame(pcm) {
    const samples = pcm.length >> 1;
    if (samples % 2) throw new AdpcmError('ADPCM frames need an even number of samples');
    if (!this.state) this.state = { predictor: samples ? pcm.readInt16LE(0) : 0, index: 0 };
    const out = Buffer.alloc(ADPCM_HEADER_LEN + samples / 2);
    out.writeInt16LE(this.state.predictor, 0);
    out.writeUInt8(this.state.index, 2);
    out.writeUInt8(0, 3);
    for (let i = 0; i < samples; i += 2) {
      const lo = encodeSample(this.state, pcm.readInt16LE(i * 2));
      const hi = encodeSample(this.state, pcm.readInt16LE(i * 2 + 2));
      out[ADPCM_HEADER_LEN + i / 2] = lo | (hi << 4);
    }
    return out;
  }
}
