// End-to-end: mocked Alma HTTP server + real bridge + simulated card over the
// TCP transport (the session logic is shared with the BLE transport).

import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { after, before, describe, test } from 'node:test';

import { AdpcmEncoder, decodeAdpcmFrame } from '../lib/adpcm.mjs';
import { AlmaClient } from '../lib/alma_client.mjs';
import { DeviceStore } from '../lib/devices.mjs';
import { FRAME_ADPCM, FRAME_JSON, chunkBytes, encodeAdpcm, encodeFrame, encodeJson } from '../lib/framing.mjs';
import { Bridge, MAX_VOICE_BYTES, REASONS } from '../lib/server.mjs';
import { CardClient, sleep, startMockAlma, tempDir } from './helpers.mjs';

const question = {
  requestId: 'user-question-1',
  source: 'claude',
  threadId: 'thread-a',
  questions: [
    {
      header: '方案',
      question: '**用哪个**方案？',
      multiSelect: false,
      allowCustomAnswer: true,
      options: [{ label: '可以，开干 (Recommended)', description: 'd' }, { label: '再想想', description: 'd' }],
    },
    { header: '范围', question: '包括哪些？', multiSelect: true, options: [{ label: 'A' }, { label: 'B' }, { label: 'C' }] },
  ],
  metadata: { isSubagent: false },
};
const approval = {
  requestId: 'tool-approval-1',
  source: 'bash',
  title: 'Allow Bash Command?',
  message: 'ls -la',
  type: 'warning',
  threadId: 'thread-a',
  metadata: { command: 'ls -la' },
};

describe('bridge over TCP', () => {
  let mock;
  let bridge;
  let dir;
  let confirmPrompts;
  let sent;
  let asrCalls;
  let lastPcm;
  const clients = [];

  const client = async () => {
    const c = new CardClient(bridge.port);
    clients.push(c);
    await c.connect();
    return c;
  };

  const authed = async (dev = 'card-1') => {
    const c = await client();
    c.send({ t: 'hello', v: 2, dev, fw: 't' });
    await c.next('welcome');
    await c.next('status');
    return c;
  };

  before(async () => {
    dir = tempDir();
    mock = await startMockAlma();
    mock.data.threads = [
      { id: 'thread-a', title: '桌面寻呼机', isGenerating: true, parentThreadId: null },
      { id: 'thread-b', title: 'Other', isGenerating: false, parentThreadId: null },
      { id: 'sub-1', title: 'sub', isGenerating: true, parentThreadId: 'thread-a' },
    ];
    mock.data.questions = [question];
    mock.data.approvals = [approval];
    confirmPrompts = [];
    sent = [];
    asrCalls = [];
    bridge = new Bridge({
      alma: new AlmaClient({ baseUrl: mock.url, timeoutMs: 1000 }),
      devices: new DeviceStore(path.join(dir, 'devices.json')),
      asr: {
        transcribe: async (pcm) => {
          asrCalls.push(pcm.length);
          lastPcm = pcm;
          return pcm.length ? { ok: true, text: '**语音**答案 🎤' } : { ok: false, err: '录音太短' };
        },
      },
      confirmDevice: async (req) => {
        confirmPrompts.push(req);
        return req.dev !== 'evil';
      },
      sendToThread: async (threadId, text) => {
        sent.push({ threadId, text });
        return { ok: true };
      },
      host: '127.0.0.1',
      port: 0,
      pollIntervalMs: 40,
    });
    await bridge.start();
  });

  after(async () => {
    for (const c of clients) c.close();
    await bridge.stop();
    await mock.close();
    fs.rmSync(dir, { recursive: true, force: true });
  });

  test('hello v2: first device is remembered without a prompt; welcome then full state', async () => {
    const c = await client();
    // A leftover v1 token is ignored; hello arrives split across odd chunks.
    const hello = encodeJson({ t: 'hello', v: 2, dev: 'card-1', token: 'f'.repeat(32), fw: '0.2' });
    for (const piece of [hello.subarray(0, 1), hello.subarray(1, 2), hello.subarray(2, 9), hello.subarray(9)]) {
      c.raw(piece);
      await sleep(5);
    }
    const welcome = await c.next('welcome');
    assert.deepEqual(welcome, { t: 'welcome', name: 'Test Mac' });
    assert.equal(confirmPrompts.length, 0);
    assert.deepEqual(bridge.devices.list().map((d) => [d.dev, d.fw]), [['card-1', '0.2']]);
    assert.ok(!fs.readFileSync(path.join(dir, 'devices.json'), 'utf8').includes('f'.repeat(32)), 'token must not be stored');
    assert.equal(c.messages.some((m) => m.t === 'pair' || m.t === 'reject'), false);
    assert.deepEqual(await c.next('status'), { t: 'status', running: 1, pending: 2, alma: true });
    const ap = await c.next('approval');
    assert.deepEqual(ap, { t: 'approval', id: 'tool-approval-1', thread: 'thread-a', title: '桌面寻呼机', tool: 'Bash', detail: 'ls -la' });
    const qm = await c.next('question');
    assert.equal(qm.id, 'user-question-1');
    assert.equal(qm.qs[0].q, '用哪个方案？');
    assert.deepEqual(qm.qs[1].opts, ['A', 'B', 'C']);
    c.send({ t: 'ping' });
    await c.next('pong');
    c.close();
  });

  test('a remembered device gets welcome directly; a new connection replaces the old one', async () => {
    const first = await authed();
    const before = confirmPrompts.length;
    const second = await client();
    second.send({ t: 'hello', v: 2, dev: 'card-1', fw: 't' });
    const w = await second.next('welcome');
    assert.equal('token' in w, false);
    assert.equal(confirmPrompts.length, before);
    await first.waitClosed();
    second.close();
  });

  test('a different device needs confirmation: refused closes without welcome, allowed is remembered', async () => {
    const evil = await client();
    evil.send({ t: 'hello', v: 2, dev: 'evil', fw: 'x' });
    await evil.waitClosed();
    assert.equal(evil.messages.some((m) => m.t === 'welcome' || m.t === 'status'), false);
    assert.deepEqual(confirmPrompts.at(-1), { dev: 'evil', fw: 'x', peer: confirmPrompts.at(-1).peer, known: ['card-1'] });
    assert.equal(bridge.devices.decide('evil'), 'confirm');

    const c2 = await client();
    c2.send({ t: 'hello', v: 2, dev: 'card-2', fw: 'y' });
    assert.equal((await c2.next('welcome')).name, 'Test Mac');
    assert.equal(confirmPrompts.at(-1).dev, 'card-2');
    assert.equal(bridge.devices.decide('card-2'), 'known');
    c2.close();
    const n = confirmPrompts.length;
    const again = await authed('card-2');
    assert.equal(confirmPrompts.length, n, 'no second prompt once remembered');
    again.close();
  });

  test('messages before welcome, v1 or bad hello, and oversize frames close the connection', async () => {
    const early = await client();
    early.send({ t: 'answer', id: 'x', answers: [] });
    await early.waitClosed();

    const v1 = await client();
    v1.send({ t: 'hello', v: 1, dev: 'card-1', token: '0'.repeat(32) });
    await v1.waitClosed();
    assert.equal(v1.messages.length, 0);

    const noDev = await client();
    noDev.send({ t: 'hello', v: 2, dev: '' });
    await noDev.waitClosed();

    const big = await authed();
    big.raw(Buffer.from([FRAME_JSON, 0xff, 0xff]));
    await big.waitClosed();
  });

  test('ignores unknown frame types and invalid JSON', async () => {
    const c = await authed();
    c.raw(encodeFrame(0x09, Buffer.alloc(100)));
    c.raw(encodeFrame(FRAME_JSON, Buffer.from('{nope')));
    c.send({ t: 'something_new' });
    c.send({ t: 'ping' });
    await c.next('pong');
    c.close();
  });

  test('answers a question with option indexes using original labels', async () => {
    const c = await authed();
    mock.posts.length = 0;
    c.send({ t: 'answer', id: 'user-question-1', answers: [{ sel: [0] }, { sel: [2, 0] }] });
    assert.deepEqual(await c.next('result'), { t: 'result', ref: 'user-question-1', ok: true });
    assert.deepEqual(mock.posts[0], {
      path: '/api/handoff/user-questions',
      body: { requestId: 'user-question-1', response: { action: 'accept', answers: [{ selected: ['可以，开干 (Recommended)'] }, { selected: ['C', 'A'] }] } },
    });
    c.send({ t: 'answer', id: 'user-question-1', answers: [{ sel: [0, 1] }, { sel: [0] }] });
    assert.deepEqual(await c.next('result'), { t: 'result', ref: 'user-question-1', ok: false, err: '此题只能单选' });
    c.send({ t: 'answer', id: 'nope', answers: [{ sel: [0] }] });
    assert.deepEqual(await c.next('result'), { t: 'result', ref: 'nope', ok: false, err: REASONS.expired });
    c.close();
  });

  test('voice answer: audio -> asr -> answer by seq', async () => {
    const c = await authed();
    mock.posts.length = 0;
    c.send({ t: 'voice_begin', seq: 41, ctx: 'answer', id: 'user-question-1' });
    for (let i = 0; i < 5; i++) c.sendAudio(Buffer.alloc(2048));
    c.send({ t: 'voice_end', seq: 41 });
    assert.deepEqual(await c.next('asr'), { t: 'asr', seq: 41, ok: true, text: '语音答案' });
    assert.equal(asrCalls.at(-1), 5 * 2048);
    c.send({ t: 'answer', id: 'user-question-1', answers: [{ seq: 41 }, { sel: [1] }] });
    assert.deepEqual(await c.next('result'), { t: 'result', ref: 'user-question-1', ok: true });
    assert.deepEqual(mock.posts[0].body.response.answers, [{ selected: ['**语音**答案 🎤'] }, { selected: ['B'] }]);
    c.close();
  });

  test('ADPCM voice (0x03) is decoded to PCM16 before ASR; frames chunked BLE-style', async () => {
    const c = await authed();
    const samples = 3 * 2048 + 512;
    const pcm = Buffer.alloc(samples * 2);
    for (let i = 0; i < samples; i++) pcm.writeInt16LE(Math.round(8000 * Math.sin((2 * Math.PI * 440 * i) / 16000)), i * 2);
    const enc = new AdpcmEncoder();
    const payloads = [];
    for (let i = 0; i < pcm.length; i += 4096) payloads.push(enc.encodeFrame(pcm.subarray(i, i + 4096)));
    const stream = Buffer.concat([
      encodeJson({ t: 'voice_begin', seq: 77, ctx: 'answer', id: 'user-question-1' }),
      ...payloads.map((p) => encodeAdpcm(p)),
      encodeFrame(FRAME_ADPCM, Buffer.from([0, 0])), // malformed: shorter than the header, ignored
      encodeFrame(FRAME_ADPCM, Buffer.from([0, 0, 89, 0, 0x77])), // bad step index, ignored
      encodeJson({ t: 'voice_end', seq: 77 }),
    ]);
    for (const piece of chunkBytes(stream, 182)) c.raw(piece); // MTU 185
    assert.deepEqual(await c.next('asr'), { t: 'asr', seq: 77, ok: true, text: '语音答案' });
    assert.equal(asrCalls.at(-1), samples * 2);
    assert.deepEqual(lastPcm, Buffer.concat(payloads.map((p) => decodeAdpcmFrame(p))));
    c.close();
  });

  test('voice cancel, unknown seq, and the 30 s cap', async () => {
    const c = await authed();
    c.send({ t: 'voice_begin', seq: 5, ctx: 'answer', id: 'q' });
    c.sendAudio(Buffer.alloc(100));
    c.send({ t: 'voice_cancel', seq: 5 });
    c.send({ t: 'voice_end', seq: 5 });
    assert.deepEqual(await c.next('asr'), { t: 'asr', seq: 5, ok: false, err: REASONS.voiceExpired });

    c.send({ t: 'voice_begin', seq: 6, ctx: 'answer', id: 'q' });
    const frames = Math.ceil(MAX_VOICE_BYTES / 2048) + 20;
    for (let i = 0; i < frames; i++) c.sendAudio(Buffer.alloc(2048));
    c.send({ t: 'voice_end', seq: 6 });
    await c.next('asr');
    assert.ok(asrCalls.at(-1) <= MAX_VOICE_BYTES);
    assert.ok(asrCalls.at(-1) > MAX_VOICE_BYTES - 2048);
    c.close();
  });

  test('voice to thread: commit sends once via the thread sender', async () => {
    const c = await authed();
    c.send({ t: 'voice_begin', seq: 7, ctx: 'thread', id: 'thread-b' });
    c.sendAudio(Buffer.alloc(2048));
    c.send({ t: 'voice_end', seq: 7 });
    await c.next('asr');
    c.send({ t: 'voice_commit', seq: 7 });
    assert.deepEqual(await c.next('result'), { t: 'result', ref: '7', ok: true });
    assert.deepEqual(sent.at(-1), { threadId: 'thread-b', text: '**语音**答案 🎤' });
    c.send({ t: 'voice_commit', seq: 7 });
    assert.deepEqual(await c.next('result'), { t: 'result', ref: '7', ok: false, err: REASONS.sent });
    c.send({ t: 'voice_commit', seq: 41 }); // ctx answer, belongs to a question
    assert.equal((await c.next('result')).err, REASONS.notThread);
    c.send({ t: 'voice_commit', seq: 999 });
    assert.equal((await c.next('result')).err, REASONS.voiceExpired);
    assert.equal(sent.length, 1);
    c.close();
  });

  test('approve and decline post the right actions; 409 maps to expired', async () => {
    const c = await authed();
    mock.posts.length = 0;
    c.send({ t: 'approve', id: 'tool-approval-1', action: 'allow_once' });
    assert.deepEqual(await c.next('result'), { t: 'result', ref: 'tool-approval-1', ok: true });
    c.send({ t: 'approve', id: 'unknown', action: 'deny' });
    assert.deepEqual(await c.next('result'), { t: 'result', ref: 'unknown', ok: false, err: REASONS.expired });
    c.send({ t: 'approve', id: 'tool-approval-1', action: 'allow_always' });
    assert.equal((await c.next('result')).err, REASONS.badAction);
    c.send({ t: 'decline', id: 'user-question-1' });
    assert.deepEqual(await c.next('result'), { t: 'result', ref: 'user-question-1', ok: true });
    assert.deepEqual(
      mock.posts.map((p) => p.body),
      [
        { requestId: 'tool-approval-1', response: { action: 'allow_once' } },
        { requestId: 'unknown', response: { action: 'deny' } },
        { requestId: 'user-question-1', response: { action: 'decline' } },
      ],
    );
    c.close();
  });

  test('gone, done, error done, and status updates flow from polling', async () => {
    const c = await authed();
    mock.data.runStatus['thread-a'] = { id: 'thread-a', state: 'done', busy: false, reply: { text: '## 完成\n已经**改好了** ✅' } };
    mock.data.approvals = [];
    mock.data.threads = mock.data.threads.map((t) => (t.id === 'thread-a' ? { ...t, isGenerating: false } : t));
    assert.deepEqual(await c.next('gone'), { t: 'gone', id: 'tool-approval-1' });
    assert.deepEqual(await c.next('done'), { t: 'done', thread: 'thread-a', title: '桌面寻呼机', text: '完成 已经改好了', err: false });
    assert.deepEqual(await c.next((m) => m.t === 'status' && m.pending === 1), { t: 'status', running: 0, pending: 1, alma: true });

    mock.data.threads = mock.data.threads.map((t) => (t.id === 'thread-b' ? { ...t, isGenerating: true } : t));
    await c.next((m) => m.t === 'status' && m.running === 1);
    mock.data.runStatus['thread-b'] = { id: 'thread-b', state: 'error', busy: false, error: 'API Error: 403' };
    mock.data.threads = mock.data.threads.map((t) => (t.id === 'thread-b' ? { ...t, isGenerating: false } : t));
    assert.deepEqual(await c.next('done'), { t: 'done', thread: 'thread-b', title: 'Other', text: 'API Error: 403', err: true });

    mock.data.questions = [...mock.data.questions, { ...question, requestId: 'user-question-2' }];
    const q2 = await c.next((m) => m.t === 'question' && m.id === 'user-question-2');
    assert.equal(q2.qs.length, 2);
    await c.next((m) => m.t === 'status' && m.pending === 2);
    c.close();
  });

  test('done waits while run-status is still busy (follow-up turn)', async () => {
    const c = await authed();
    mock.data.runStatus['thread-b'] = { id: 'thread-b', state: 'running', busy: true };
    mock.data.threads = mock.data.threads.map((t) => (t.id === 'thread-b' ? { ...t, isGenerating: true } : t));
    await c.next((m) => m.t === 'status' && m.running === 1);
    mock.data.threads = mock.data.threads.map((t) => (t.id === 'thread-b' ? { ...t, isGenerating: false } : t));
    await sleep(60);
    assert.equal(c.messages.some((m) => m.t === 'done'), false);
    mock.data.runStatus['thread-b'] = { id: 'thread-b', state: 'done', busy: false, reply: { text: 'ok' } };
    assert.equal((await c.next('done')).text, 'ok');
    c.close();
  });

  test('Alma going away flips the status flag; done is kept for a disconnected card', async () => {
    let c = await authed();
    mock.down = true;
    // Items are kept while Alma is unreachable; only the flag changes.
    assert.deepEqual(await c.next((m) => m.t === 'status' && m.alma === false), { t: 'status', running: 0, pending: 2, alma: false });
    assert.equal(c.messages.some((m) => m.t === 'gone'), false);
    mock.down = false;
    await c.next((m) => m.t === 'status' && m.alma === true);
    c.close();
    await sleep(60);

    mock.data.runStatus['thread-b'] = { id: 'thread-b', state: 'done', busy: false, reply: { text: '离线时完成' } };
    mock.data.threads = mock.data.threads.map((t) => (t.id === 'thread-b' ? { ...t, isGenerating: true } : t));
    await sleep(100);
    mock.data.threads = mock.data.threads.map((t) => (t.id === 'thread-b' ? { ...t, isGenerating: false } : t));
    await sleep(150);
    c = await authed();
    assert.equal((await c.next('done')).text, '离线时完成');
    c.close();
  });
});

describe('idle timeout', () => {
  test('closes a silent connection, keeps a pinging one', async () => {
    const mock = await startMockAlma();
    const dir = tempDir();
    const bridge = new Bridge({
      alma: new AlmaClient({ baseUrl: mock.url }),
      devices: new DeviceStore(path.join(dir, 'd.json')),
      asr: { transcribe: async () => ({ ok: false, err: 'x' }) },
      confirmDevice: async () => true,
      sendToThread: async () => ({ ok: true }),
      host: '127.0.0.1',
      port: 0,
      pollIntervalMs: 1000,
      idleTimeoutMs: 300,
    });
    await bridge.start();
    const silent = new CardClient(bridge.port);
    const alive = new CardClient(bridge.port);
    await silent.connect();
    await alive.connect();
    const pinger = setInterval(() => alive.send({ t: 'ping' }), 80);
    await silent.waitClosed(2000);
    assert.equal(alive.closed, false);
    clearInterval(pinger);
    alive.close();
    await bridge.stop();
    await mock.close();
    fs.rmSync(dir, { recursive: true, force: true });
  });
});
