import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { after, test } from 'node:test';

import { ASR_REASONS, WhisperAsr, cleanTranscript, resolveModelPath } from '../lib/asr.mjs';
import { tempDir } from './helpers.mjs';

const dir = tempDir();
after(() => fs.rmSync(dir, { recursive: true, force: true }));
const model = path.join(dir, 'ggml-test.bin');
fs.writeFileSync(model, 'x');

function fakeModule(results) {
  const calls = { init: 0, transcribe: [], release: 0 };
  const mod = {
    initWhisper: async (opts) => {
      calls.init += 1;
      calls.initOpts = opts;
      return {
        transcribeData: (ab, options) => {
          calls.transcribe.push({ bytes: ab.byteLength, options });
          return { promise: Promise.resolve({ result: results.shift() ?? '' }) };
        },
        release: async () => {
          calls.release += 1;
        },
      };
    },
  };
  return { mod, calls };
}

const pcm = (seconds) => Buffer.alloc(Math.round(seconds * 32000));

test('resolves the model path from flag, Alma info, or default', () => {
  assert.equal(resolveModelPath({ explicit: '/m.bin' }), '/m.bin');
  assert.equal(
    resolveModelPath({ almaInfo: { modelsDir: '/d', downloadedModels: ['base', 'large-v3-turbo'] } }),
    '/d/ggml-large-v3-turbo.bin',
  );
  assert.equal(resolveModelPath({ almaInfo: { modelsDir: '/d', downloadedModels: ['small'] } }), '/d/ggml-small.bin');
  assert.match(resolveModelPath({}), /whisper_models\/ggml-large-v3-turbo\.bin$/);
});

test('cleans whisper artifacts', () => {
  assert.equal(cleanTranscript(' [BLANK_AUDIO] 你好 (music) 世界 '), '你好 世界');
  assert.equal(cleanTranscript('（笑）好的'), '好的');
  assert.equal(cleanTranscript('选 (A) 方案'), '选 (A) 方案');
});

test('loads lazily once, passes the language, keeps the model warm', async () => {
  const { mod, calls } = fakeModule([' 你好 ', '第二句']);
  const asr = new WhisperAsr({ modulePath: 'fake', modelPath: model, language: 'zh', loader: () => mod });
  assert.equal(calls.init, 0);
  assert.deepEqual(await asr.transcribe(pcm(1)), { ok: true, text: '你好' });
  assert.deepEqual(await asr.transcribe(pcm(1)), { ok: true, text: '第二句' });
  assert.equal(calls.init, 1);
  assert.equal(calls.initOpts.filePath, model);
  assert.equal(calls.transcribe[0].bytes, 32000);
  assert.equal(calls.transcribe[0].options.language, 'zh');
  assert.equal('prompt' in calls.transcribe[0].options, false);
  await asr.release();
  assert.equal(calls.release, 1);
});

test('releases after the idle period and reloads on demand', async () => {
  const { mod, calls } = fakeModule(['a', 'b']);
  const asr = new WhisperAsr({ modulePath: 'fake', modelPath: model, idleMs: 30, loader: () => mod });
  await asr.transcribe(pcm(1));
  await new Promise((r) => setTimeout(r, 80));
  assert.equal(calls.release, 1);
  await asr.transcribe(pcm(1));
  assert.equal(calls.init, 2);
  await asr.release();
});

test('reports unavailable, short, and empty audio with card-ready reasons', async () => {
  const missing = new WhisperAsr({ modulePath: 'fake', modelPath: path.join(dir, 'nope.bin'), loader: () => ({}) });
  assert.deepEqual(await missing.transcribe(pcm(1)), { ok: false, err: ASR_REASONS.unavailable });
  const badModule = new WhisperAsr({ modulePath: '/no/such/module', modelPath: model });
  assert.deepEqual(await badModule.transcribe(pcm(1)), { ok: false, err: ASR_REASONS.unavailable });
  const { mod } = fakeModule(['[BLANK_AUDIO]']);
  const asr = new WhisperAsr({ modulePath: 'fake', modelPath: model, loader: () => mod });
  assert.deepEqual(await asr.transcribe(pcm(0.1)), { ok: false, err: ASR_REASONS.tooShort });
  assert.deepEqual(await asr.transcribe(pcm(1)), { ok: false, err: ASR_REASONS.empty });
  await asr.release();
});
