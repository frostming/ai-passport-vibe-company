// Speech recognition with Alma's bundled whisper.cpp binding. The model is
// loaded lazily, kept warm, and released after an idle period.

import fs from 'node:fs';
import path from 'node:path';
import { createRequire } from 'node:module';

export const DEFAULT_WHISPER_MODULE =
  '/Applications/Alma.app/Contents/Resources/alma-server/lib/node_modules/@fugood/whisper.node';
export const DEFAULT_MODEL_NAME = 'large-v3-turbo';
export const DEFAULT_MODELS_DIR = path.join(
  process.env.HOME ?? '',
  'Library',
  'Application Support',
  'alma',
  'whisper_models',
);

export const ASR_REASONS = Object.freeze({
  unavailable: '\u8bed\u97f3\u8bc6\u522b\u4e0d\u53ef\u7528',
  empty: '\u6ca1\u6709\u542c\u6e05',
  failed: '\u8bc6\u522b\u5931\u8d25',
  tooShort: '\u5f55\u97f3\u592a\u77ed',
});

export class AsrUnavailableError extends Error {}

/**
 * Pick the model file: explicit path > Alma's configured/downloaded model >
 * default path. `almaInfo` is the /api/whisper/models response (optional).
 */
export function resolveModelPath({ explicit, almaInfo, configuredModel } = {}) {
  if (explicit) return explicit;
  const dir = typeof almaInfo?.modelsDir === 'string' ? almaInfo.modelsDir : DEFAULT_MODELS_DIR;
  const downloaded = Array.isArray(almaInfo?.downloadedModels) ? almaInfo.downloadedModels : [];
  let name = DEFAULT_MODEL_NAME;
  if (configuredModel && downloaded.includes(configuredModel)) name = configuredModel;
  else if (downloaded.length && !downloaded.includes(name)) name = downloaded[0];
  return path.join(dir, `ggml-${name}.bin`);
}

/** Strip whisper artifacts such as "[BLANK_AUDIO]" or "(music)". */
export function cleanTranscript(text) {
  return String(text ?? '')
    .replace(/\[[^\]]*\]/g, ' ')
    .replace(/[(\uff08][^)\uff09]*[)\uff09]/g, (m) => (/^[(\uff08]\s*(music|\u97f3\u4e50|\u7b11|laugh)/i.test(m) ? ' ' : m))
    .replace(/\s+/g, ' ')
    .trim();
}

export class WhisperAsr {
  /**
   * @param opts.modulePath   path to @fugood/whisper.node
   * @param opts.modelPath    () => Promise<string> | string
   * @param opts.language     'zh', 'en', 'auto', ...
   * @param opts.idleMs       release the model after this idle time
   * @param opts.loader       test hook: (modulePath) => module
   */
  constructor({ modulePath = DEFAULT_WHISPER_MODULE, modelPath, language = 'zh', idleMs = 10 * 60_000, useGpu = true, loader, log } = {}) {
    this.modulePath = modulePath;
    this.modelPath = modelPath;
    this.language = language;
    this.idleMs = idleMs;
    this.useGpu = useGpu;
    this.loader = loader ?? ((p) => createRequire(import.meta.url)(p));
    this.log = log ?? (() => {});
    this.ctxPromise = null;
    this.queue = Promise.resolve();
    this.idleTimer = null;
  }

  /** Start loading in the background; errors surface on the next transcribe. */
  warmUp() {
    this.ensureLoaded().catch(() => {});
  }

  ensureLoaded() {
    if (!this.ctxPromise) {
      this.ctxPromise = this.load().catch((err) => {
        this.ctxPromise = null;
        throw err;
      });
    }
    this.touch();
    return this.ctxPromise;
  }

  async load() {
    const modelPath = typeof this.modelPath === 'function' ? await this.modelPath() : this.modelPath;
    if (!modelPath || !fs.existsSync(modelPath)) throw new AsrUnavailableError(`whisper model not found: ${modelPath}`);
    let mod;
    try {
      mod = this.loader(this.modulePath);
    } catch (err) {
      throw new AsrUnavailableError(`cannot load whisper module ${this.modulePath}: ${err.message}`);
    }
    const init = mod?.initWhisper ?? mod?.default?.initWhisper;
    if (typeof init !== 'function') throw new AsrUnavailableError('whisper module has no initWhisper()');
    const started = Date.now();
    this.log(`ASR: loading ${path.basename(modelPath)}...`);
    const ctx = await init({ filePath: modelPath, useGpu: this.useGpu });
    this.log(`ASR: model ready in ${((Date.now() - started) / 1000).toFixed(1)} s`);
    return ctx;
  }

  touch() {
    clearTimeout(this.idleTimer);
    this.idleTimer = setTimeout(() => this.release('idle'), this.idleMs);
    this.idleTimer.unref?.();
  }

  async release(why = 'shutdown') {
    clearTimeout(this.idleTimer);
    const p = this.ctxPromise;
    this.ctxPromise = null;
    if (!p) return;
    try {
      const ctx = await p;
      await ctx.release();
      this.log(`ASR: model released (${why})`);
    } catch {
      // A failed load has nothing to release.
    }
  }

  /**
   * Transcribe PCM16LE 16 kHz mono. Resolves {ok:true,text} or {ok:false,err}
   * (err is a short Chinese reason for the card). Jobs run one at a time.
   */
  transcribe(pcm) {
    const job = this.queue.then(() => this.runJob(pcm));
    this.queue = job.catch(() => {});
    return job;
  }

  async runJob(pcm) {
    if (pcm.length < 16000 * 2 * 0.3) return { ok: false, err: ASR_REASONS.tooShort };
    let ctx;
    try {
      ctx = await this.ensureLoaded();
    } catch (err) {
      this.log(`ASR unavailable: ${err.message}`);
      return { ok: false, err: ASR_REASONS.unavailable };
    }
    try {
      const ab = pcm.buffer.slice(pcm.byteOffset, pcm.byteOffset + pcm.length);
      // No initial prompt: with this binding it can make whisper return nothing.
      const options = { language: this.language };
      const started = Date.now();
      const { promise } = ctx.transcribeData(ab, options);
      const r = await promise;
      this.touch();
      const text = cleanTranscript(r?.result);
      this.log(`ASR: ${(pcm.length / 32000).toFixed(1)} s audio in ${((Date.now() - started) / 1000).toFixed(1)} s`);
      if (!text) return { ok: false, err: ASR_REASONS.empty };
      return { ok: true, text };
    } catch (err) {
      this.log(`ASR failed: ${err.message}`);
      return { ok: false, err: ASR_REASONS.failed };
    }
  }
}
