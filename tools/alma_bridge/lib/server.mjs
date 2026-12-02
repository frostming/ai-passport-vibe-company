// Bridge core: card sessions on top of a transport (BLE or TCP), the Alma
// poller, and protocol handling. Everything external (transport, Alma client,
// ASR, device confirmation prompt, thread sender) is injected so tests can run
// it against mocks.

import os from 'node:os';

import { AdpcmError, decodeAdpcmFrame } from './adpcm.mjs';
import { FrameDecoder, FrameError, FRAME_ADPCM, FRAME_AUDIO, FRAME_JSON, encodeJson } from './framing.mjs';
import { buildApprovalMessage, buildAsrMessage, buildDoneMessage, buildQuestionMessage } from './sanitize.mjs';
import { AlmaState, interpretRunStatus } from './state.mjs';
import { AnswerError, mapAnswers } from './answers.mjs';
import { AlmaHttpError } from './alma_client.mjs';
import { DEVICE_DECISION } from './devices.mjs';
import { TcpTransport } from './transport_tcp.mjs';
import { silentLogger } from './log.mjs';

export const PROTOCOL_VERSION = 2;
export const MAX_VOICE_BYTES = 960_000; // 30 s of PCM16LE 16 kHz mono
const MAX_VOICE_TEXTS = 64;
const MAX_DONE_BACKLOG = 5;
const BUSY_RECHECKS = 3;

export const REASONS = Object.freeze({
  expired: '\u8bf7\u6c42\u5df2\u5931\u6548',
  offline: '\u65e0\u6cd5\u8fde\u63a5 Alma',
  almaError: 'Alma \u62a5\u9519',
  badAction: '\u64cd\u4f5c\u65e0\u6548',
  voiceExpired: '\u5f55\u97f3\u5df2\u5931\u6548',
  notThread: '\u8fd9\u6bb5\u8bed\u97f3\u4e0d\u662f\u53d1\u7ed9\u5bf9\u8bdd\u7684',
  sent: '\u5df2\u7ecf\u53d1\u9001\u8fc7\u4e86',
  sendFailed: '\u53d1\u9001\u5931\u8d25',
});

function almaErrorReason(err) {
  if (err instanceof AlmaHttpError) return err.status === 409 ? REASONS.expired : `${REASONS.almaError} ${err.status}`;
  return REASONS.offline;
}

const isUint = (v) => Number.isInteger(v) && v >= 0 && v <= 0xffffffff;

class Session {
  constructor(bridge, link) {
    this.bridge = bridge;
    this.link = link;
    this.decoder = new FrameDecoder();
    this.phase = 'new'; // new | auth | confirm | ready | closed
    this.dev = null;
    this.lastRx = Date.now();
    this.voice = null;
    this.peer = link.peer;
    link.on('data', (chunk) => this.onData(chunk));
    link.on('close', () => this.onClose());
  }

  send(obj) {
    if (this.phase === 'closed') return;
    try {
      this.link.write(encodeJson(obj));
      this.bridge.log.debug(`-> ${this.dev ?? this.peer} ${obj.t}`);
    } catch (err) {
      this.bridge.log.warn(`drop ${obj.t} message: ${err.message}`);
    }
  }

  close(reason) {
    if (this.phase === 'closed') return;
    this.bridge.log.info(`closing ${this.dev ?? this.peer}: ${reason}`);
    const wasReady = this.phase === 'ready';
    this.phase = 'closed';
    this.voice = null;
    this.release(wasReady);
    this.link.close(reason);
  }

  release(wasReady) {
    if (wasReady && this.bridge.sessions.get(this.dev) === this) {
      this.bridge.sessions.delete(this.dev);
      this.bridge.log.info(`device ${this.dev} disconnected`);
    }
  }

  onClose() {
    this.bridge.conns.delete(this);
    const wasReady = this.phase === 'ready';
    this.phase = 'closed';
    this.voice = null;
    this.release(wasReady);
  }

  onData(chunk) {
    if (this.phase === 'closed') return;
    this.lastRx = Date.now();
    let frames;
    try {
      frames = this.decoder.push(chunk);
    } catch (err) {
      if (err instanceof FrameError) return this.close(err.message);
      throw err;
    }
    for (const f of frames) {
      if (this.phase === 'closed') return;
      if (f.type === FRAME_AUDIO) this.onAudio(f.payload);
      else if (f.type === FRAME_ADPCM) {
        let pcm;
        try {
          pcm = decodeAdpcmFrame(f.payload);
        } catch (err) {
          if (!(err instanceof AdpcmError)) throw err;
          this.bridge.log.debug(`${this.dev ?? this.peer}: ${err.message}`);
          continue;
        }
        this.onAudio(pcm);
      } else if (f.type === FRAME_JSON) {
        let msg;
        try {
          msg = JSON.parse(f.payload.toString('utf8'));
        } catch {
          this.bridge.log.debug(`invalid JSON from ${this.peer}`);
          continue;
        }
        if (!msg || typeof msg !== 'object' || typeof msg.t !== 'string') continue;
        this.onMessage(msg).catch((err) => this.bridge.log.warn(`handling ${msg.t}: ${err.stack ?? err}`));
      }
    }
  }

  async onMessage(msg) {
    this.bridge.log.debug(`<- ${this.dev ?? this.peer} ${msg.t}`);
    if (msg.t === 'ping') return this.send({ t: 'pong' });
    if (this.phase !== 'ready') {
      if (msg.t === 'hello' && this.phase === 'new') return this.onHello(msg);
      if (msg.t === 'hello') return;
      return this.close(`"${msg.t}" before welcome`);
    }
    switch (msg.t) {
      case 'approve':
        return this.onApprove(msg);
      case 'answer':
        return this.onAnswer(msg);
      case 'decline':
        return this.onDecline(msg);
      case 'voice_begin':
        return this.onVoiceBegin(msg);
      case 'voice_end':
        return this.onVoiceEnd(msg);
      case 'voice_cancel':
        if (this.voice && this.voice.seq === msg.seq) this.voice = null;
        return;
      case 'voice_commit':
        return this.onVoiceCommit(msg);
      case 'dismiss':
      case 'hello':
        return;
      default:
        this.bridge.log.debug(`ignoring unknown message type ${msg.t}`);
    }
  }

  async onHello(msg) {
    const dev = typeof msg.dev === 'string' ? msg.dev.trim() : '';
    if (msg.v !== PROTOCOL_VERSION || !dev || dev.length > 64) return this.close('bad hello');
    // v2: the BLE bond authenticates the link; any "token" field is ignored
    // and never logged.
    this.phase = 'auth';
    this.dev = dev;
    const fw = typeof msg.fw === 'string' ? msg.fw.slice(0, 64) : '';
    const { devices, log } = this.bridge;
    const info = { fw, link: this.link.kind === 'ble' ? this.link.id : undefined };
    const decision = devices.decide(dev);
    if (decision === DEVICE_DECISION.confirm) {
      this.phase = 'confirm';
      let allowed = false;
      try {
        allowed = await this.bridge.confirmDevice({ dev, fw, peer: this.peer, known: devices.list().map((d) => d.dev) });
      } catch (err) {
        log.warn(`device confirmation failed: ${err.message}`);
      }
      if (this.phase !== 'confirm') return; // the card went away meanwhile
      if (!allowed) {
        log.info(`device ${dev} not allowed`);
        this.link.block?.();
        return this.close('device not allowed');
      }
      this.phase = 'auth';
    }
    devices.remember(dev, info);
    if (decision === DEVICE_DECISION.first) log.info(`remembered ${dev} as this bridge's card (${devices.file})`);
    else if (decision === DEVICE_DECISION.confirm) log.info(`device ${dev} allowed and remembered`);
    this.bridge.onDeviceRemembered?.();
    log.info(`device ${dev} connected via ${this.link.kind} (fw ${fw || '?'})`);
    const name = await this.bridge.macName();
    if (this.phase !== 'auth') return;
    this.send({ t: 'welcome', name });
    this.bridge.activate(this);
  }

  async onApprove(msg) {
    const id = String(msg.id ?? '');
    if (!id || (msg.action !== 'allow_once' && msg.action !== 'deny')) {
      return this.send({ t: 'result', ref: id, ok: false, err: REASONS.badAction });
    }
    try {
      await this.bridge.alma.answerApproval(id, msg.action);
      this.bridge.log.info(`approval ${id}: ${msg.action}`);
      this.send({ t: 'result', ref: id, ok: true });
    } catch (err) {
      this.bridge.log.warn(`approval ${id} failed: ${err.message}`);
      this.send({ t: 'result', ref: id, ok: false, err: almaErrorReason(err) });
    }
  }

  async onAnswer(msg) {
    const id = String(msg.id ?? '');
    const item = this.bridge.state.questions.get(id);
    if (!item) return this.send({ t: 'result', ref: id, ok: false, err: REASONS.expired });
    let response;
    try {
      response = mapAnswers(item, msg.answers, (seq) => this.bridge.voiceText(this.dev, seq)?.text);
    } catch (err) {
      if (err instanceof AnswerError) return this.send({ t: 'result', ref: id, ok: false, err: err.reason });
      throw err;
    }
    try {
      await this.bridge.alma.answerQuestion(id, response);
      this.bridge.log.info(`question ${id} answered`);
      this.send({ t: 'result', ref: id, ok: true });
    } catch (err) {
      this.bridge.log.warn(`answer ${id} failed: ${err.message}`);
      this.send({ t: 'result', ref: id, ok: false, err: almaErrorReason(err) });
    }
  }

  async onDecline(msg) {
    const id = String(msg.id ?? '');
    try {
      await this.bridge.alma.answerQuestion(id, { action: 'decline' });
      this.bridge.log.info(`question ${id} declined`);
      this.send({ t: 'result', ref: id, ok: true });
    } catch (err) {
      this.bridge.log.warn(`decline ${id} failed: ${err.message}`);
      this.send({ t: 'result', ref: id, ok: false, err: almaErrorReason(err) });
    }
  }

  onVoiceBegin(msg) {
    if (!isUint(msg.seq) || (msg.ctx !== 'answer' && msg.ctx !== 'thread') || typeof msg.id !== 'string' || !msg.id) {
      if (isUint(msg.seq)) this.send({ t: 'asr', seq: msg.seq, ok: false, err: REASONS.badAction });
      return;
    }
    this.voice = { seq: msg.seq, ctx: msg.ctx, id: msg.id, chunks: [], bytes: 0, full: false };
    this.bridge.asr.warmUp?.();
  }

  onAudio(payload) {
    const v = this.voice;
    if (!v || v.full) return;
    if (v.bytes + payload.length > MAX_VOICE_BYTES) {
      v.full = true;
      this.bridge.log.debug(`voice ${v.seq}: 30 s limit reached, dropping further audio`);
      return;
    }
    v.chunks.push(payload);
    v.bytes += payload.length;
  }

  async onVoiceEnd(msg) {
    const v = this.voice;
    if (!v || v.seq !== msg.seq) {
      if (isUint(msg.seq)) this.send({ t: 'asr', seq: msg.seq, ok: false, err: REASONS.voiceExpired });
      return;
    }
    this.voice = null;
    const pcm = Buffer.concat(v.chunks, v.bytes);
    const result = await this.bridge.asr.transcribe(pcm);
    if (result.ok) {
      this.bridge.rememberVoice(this.dev, v.seq, { text: result.text, ctx: v.ctx, id: v.id });
      this.bridge.log.info(`voice ${v.seq} (${v.ctx}) transcribed: ${result.text.length} chars`);
    }
    this.send(buildAsrMessage(v.seq, result));
  }

  async onVoiceCommit(msg) {
    const ref = String(msg.seq ?? '');
    const entry = isUint(msg.seq) ? this.bridge.voiceText(this.dev, msg.seq) : undefined;
    if (!entry) return this.send({ t: 'result', ref, ok: false, err: REASONS.voiceExpired });
    if (entry.ctx !== 'thread') return this.send({ t: 'result', ref, ok: false, err: REASONS.notThread });
    if (entry.committed) return this.send({ t: 'result', ref, ok: false, err: REASONS.sent });
    entry.committed = true;
    const r = await this.bridge.sendToThread(entry.id, entry.text);
    if (r.ok) {
      this.bridge.log.info(`voice ${msg.seq} sent to thread ${entry.id}`);
      this.send({ t: 'result', ref, ok: true });
    } else {
      entry.committed = false;
      this.bridge.log.warn(`send to thread ${entry.id} failed: ${r.detail}`);
      this.send({ t: 'result', ref, ok: false, err: REASONS.sendFailed });
    }
  }
}

export class Bridge {
  /**
   * @param deps.alma           AlmaClient-like
   * @param deps.asr            {transcribe(pcm), warmUp?(), release?()}
   * @param deps.devices        DeviceStore-like allow-list
   * @param deps.confirmDevice  async ({dev, fw, peer, known}) => boolean, asked
   *                            when a new device connects while another one
   *                            is remembered
   * @param deps.sendToThread   async (threadId, text) => {ok, detail}
   * @param deps.transport      TcpTransport / BleTransport; defaults to TCP on
   *                            host:port (tests and the simulator)
   */
  constructor({
    alma,
    asr,
    devices,
    confirmDevice,
    sendToThread,
    transport,
    log = silentLogger,
    host = '127.0.0.1',
    port = 47110,
    pollIntervalMs = 2000,
    idleTimeoutMs = 45_000,
    includeSubagents = false,
  }) {
    Object.assign(this, { alma, asr, devices, confirmDevice, sendToThread, log, pollIntervalMs, idleTimeoutMs });
    this.transport = transport ?? new TcpTransport({ host, port, log });
    this.state = new AlmaState({ includeSubagents });
    this.sessions = new Map(); // dev -> ready Session
    this.conns = new Set(); // every open Session, including unauthenticated ones
    this.voiceTexts = new Map(); // `${dev}:${seq}` -> {text, ctx, id, committed}
    this.finishing = new Map(); // threadId -> recheck count
    this.doneBacklog = [];
    this.cachedName = null;
    this.pollTimer = null;
    this.idleTimer = null;
    this.polling = null;
    this.stopped = false;
  }

  /** TCP port when the transport is TCP (tests, simulator). */
  get port() {
    return this.transport.port;
  }

  async start() {
    this.transport.prefer?.(this.devices.links());
    await this.transport.start((link) => {
      if (this.stopped) return link.close('bridge stopping');
      const s = new Session(this, link);
      this.conns.add(s);
      this.log.debug(`link from ${s.peer}`);
    });
    this.idleTimer = setInterval(() => this.reapIdle(), Math.min(5000, this.idleTimeoutMs / 3));
    await this.pollOnce();
    this.schedulePoll();
  }

  onDeviceRemembered() {
    this.transport.prefer?.(this.devices.links());
  }

  async stop() {
    this.stopped = true;
    clearTimeout(this.pollTimer);
    clearInterval(this.idleTimer);
    for (const s of [...this.conns]) s.close('bridge stopping');
    await this.polling;
    await this.transport.stop();
    await this.asr?.release?.();
    await this.alma?.close?.();
  }

  schedulePoll() {
    if (this.stopped) return;
    this.pollTimer = setTimeout(async () => {
      await this.pollOnce();
      this.schedulePoll();
    }, this.pollIntervalMs);
  }

  reapIdle() {
    const now = Date.now();
    for (const s of this.allSessions()) {
      if (now - s.lastRx > this.idleTimeoutMs) s.close('idle timeout');
    }
  }

  allSessions() {
    return [...this.conns];
  }

  async macName() {
    if (this.cachedName) return this.cachedName;
    try {
      const h = await this.alma.health();
      if (typeof h?.name === 'string' && h.name.trim()) this.cachedName = h.name.trim().slice(0, 32);
    } catch {
      // Fall back to the host name below without caching it.
    }
    return this.cachedName ?? os.hostname().replace(/\.local$/, '').slice(0, 32);
  }

  broadcast(obj) {
    for (const s of this.sessions.values()) s.send(obj);
  }

  itemMessage({ kind, item }) {
    const title = this.state.threadTitle(item.threadId);
    if (kind === 'approval') {
      if (!item.metadata && !item.title && !item.message) this.log.debug(`unknown approval shape: ${Object.keys(item).join(',')}`);
      return buildApprovalMessage(item, title);
    }
    return buildQuestionMessage(item, title);
  }

  activate(session) {
    const old = this.sessions.get(session.dev);
    if (old && old !== session) old.close('replaced by a new connection');
    session.phase = 'ready';
    this.sessions.set(session.dev, session);
    session.send(this.state.status());
    for (const entry of this.state.pendingItems()) session.send(this.itemMessage(entry));
    const backlog = this.doneBacklog.splice(0);
    for (const done of backlog) session.send(done);
  }

  rememberVoice(dev, seq, entry) {
    const key = `${dev}:${seq}`;
    this.voiceTexts.delete(key);
    this.voiceTexts.set(key, entry);
    while (this.voiceTexts.size > MAX_VOICE_TEXTS) this.voiceTexts.delete(this.voiceTexts.keys().next().value);
  }

  voiceText(dev, seq) {
    return this.voiceTexts.get(`${dev}:${seq}`);
  }

  pollOnce() {
    if (!this.polling) {
      this.polling = this.doPoll().finally(() => {
        this.polling = null;
      });
    }
    return this.polling;
  }

  async doPoll() {
    let diff;
    try {
      let snap;
      if (typeof this.alma.snapshot === 'function') {
        snap = await this.alma.snapshot();
      } else {
        const [threads, approvals, questions] = await Promise.all([
          this.alma.listThreads(),
          this.alma.toolApprovals(),
          this.alma.userQuestions(),
        ]);
        snap = { threads, approvals, questions };
      }
      const wasReachable = this.state.reachable;
      diff = this.state.update(snap);
      if (!wasReachable && typeof this.alma.snapshot !== 'function') this.log.info('Alma is reachable');
    } catch (err) {
      if (this.state.reachable || !this.state.initialized) this.log.warn(`Backend unreachable: ${err.message}`);
      diff = this.state.markUnreachable();
      this.cachedName = null;
    }
    for (const id of diff.gone) this.broadcast({ t: 'gone', id });
    for (const entry of diff.added) this.broadcast(this.itemMessage(entry));
    if (diff.statusChanged) this.broadcast(this.state.status());
    for (const id of diff.finished) this.finishing.set(id, 0);
    await this.checkFinishing();
  }

  async checkFinishing() {
    for (const [id, tries] of [...this.finishing]) {
      if (this.state.threads.get(id)?.generating) {
        this.finishing.delete(id); // a follow-up turn started; wait for that one
        continue;
      }
      let info;
      try {
        info = interpretRunStatus(await this.alma.runStatus(id));
      } catch (err) {
        if (err instanceof AlmaHttpError && err.status === 404) {
          this.finishing.delete(id);
          continue;
        }
        info = null;
      }
      if (info === null || (info.busy && tries < BUSY_RECHECKS)) {
        if (tries >= BUSY_RECHECKS) this.finishing.delete(id);
        else this.finishing.set(id, tries + 1);
        continue;
      }
      this.finishing.delete(id);
      const done = buildDoneMessage({ threadId: id, title: this.state.threadTitle(id), text: info.text, err: info.err });
      this.log.info(`thread ${id} finished (${info.state}${info.err ? ', error' : ''})`);
      if (this.sessions.size) this.broadcast(done);
      else {
        this.doneBacklog.push(done);
        if (this.doneBacklog.length > MAX_DONE_BACKLOG) this.doneBacklog.shift();
      }
    }
  }
}
