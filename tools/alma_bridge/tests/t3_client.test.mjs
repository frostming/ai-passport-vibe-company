// Unit and end-to-end tests for T3 Code backend support (T3Client + MultiBackend).

import assert from 'node:assert/strict';
import crypto from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import path from 'node:path';
import { after, describe, test } from 'node:test';

import { AlmaClient, AlmaHttpError } from '../lib/alma_client.mjs';
import { MultiBackend } from '../lib/backends.mjs';
import { DeviceStore } from '../lib/devices.mjs';
import { Bridge } from '../lib/server.mjs';
import {
  T3Client,
  extractT3RunStatus,
  isT3Subagent,
  isT3ThreadRunning,
  normalizeT3Approval,
  normalizeT3Question,
  shortId,
  toT3UserInputAnswers,
} from '../lib/t3_client.mjs';
import { CardClient, sleep, startMockAlma, tempDir } from './helpers.mjs';

const dir = tempDir('t3-pager-test-');
after(() => fs.rmSync(dir, { recursive: true, force: true }));

/** Minimal RFC 6455 WebSocket server (only enough for JSON text frames over loopback). */
function attachWsRpcServer(httpServer, onRequest) {
  httpServer.on('upgrade', (req, socket) => {
    const url = new URL(req.url, 'http://127.0.0.1');
    const key = req.headers['sec-websocket-key'];
    if (url.pathname !== '/ws' || !key || url.searchParams.get('orchestrationProtocol') !== '2') {
      socket.write('HTTP/1.1 400 Bad Request\r\n\r\n');
      socket.destroy();
      return;
    }
    const accept = crypto
      .createHash('sha1')
      .update(key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11')
      .digest('base64');
    socket.write(
      'HTTP/1.1 101 Switching Protocols\r\n' +
        'Upgrade: websocket\r\n' +
        'Connection: Upgrade\r\n' +
        `Sec-WebSocket-Accept: ${accept}\r\n\r\n`,
    );

    const sendText = (text) => {
      const data = Buffer.from(text, 'utf8');
      let hdr;
      if (data.length < 126) {
        hdr = Buffer.from([0x81, data.length]);
      } else if (data.length < 65536) {
        hdr = Buffer.alloc(4);
        hdr[0] = 0x81;
        hdr[1] = 126;
        hdr.writeUInt16BE(data.length, 2);
      } else {
        hdr = Buffer.alloc(10);
        hdr[0] = 0x81;
        hdr[1] = 127;
        hdr.writeBigUInt64BE(BigInt(data.length), 2);
      }
      socket.write(Buffer.concat([hdr, data]));
    };

    let buf = Buffer.alloc(0);
    socket.on('data', (chunk) => {
      buf = Buffer.concat([buf, chunk]);
      while (buf.length >= 2) {
        const opcode = buf[0] & 0x0f;
        const masked = (buf[1] & 0x80) !== 0;
        let len = buf[1] & 0x7f;
        let off = 2;
        if (len === 126) {
          if (buf.length < 4) return;
          len = buf.readUInt16BE(2);
          off = 4;
        } else if (len === 127) {
          if (buf.length < 10) return;
          len = Number(buf.readBigUInt64BE(2));
          off = 10;
        }
        const maskLen = masked ? 4 : 0;
        if (buf.length < off + maskLen + len) return;
        const mask = masked ? buf.subarray(off, off + 4) : null;
        off += maskLen;
        const payload = Buffer.from(buf.subarray(off, off + len));
        buf = buf.subarray(off + len);
        if (mask) for (let i = 0; i < payload.length; i += 1) payload[i] ^= mask[i & 3];
        if (opcode === 0x8) {
          socket.end();
          return;
        }
        if (opcode === 0x1) {
          const reqMsg = JSON.parse(payload.toString('utf8'));
          const reply = onRequest(reqMsg, url.searchParams.get('wsTicket'));
          sendText(JSON.stringify(reply));
        }
      }
    });
  });
}

/** Mock T3 Code HTTP + WebSocket server. */
async function startMockT3() {
  const mock = {
    token: 't3-test-token',
    tickets: new Set(),
    threads: [], // OrchestrationV2ThreadShell[]
    details: {}, // threadId -> { projection }
    dispatched: [],
    down: false,
    failNextDispatch: null,
  };
  const server = http.createServer((req, res) => {
    const send = (status, obj) => {
      res.writeHead(status, { 'Content-Type': 'application/json' });
      res.end(JSON.stringify(obj));
    };
    if (mock.down) return send(503, { error: 'down' });
    const url = new URL(req.url, 'http://127.0.0.1');
    if (req.method === 'GET' && url.pathname === '/api/auth/session') {
      return send(200, { authenticated: false, auth: { policy: 'desktop-managed-local' } });
    }
    if (req.headers.authorization !== `Bearer ${mock.token}`) {
      return send(401, { _tag: 'EnvironmentAuthInvalidError', code: 'auth_invalid' });
    }
    if (req.method === 'POST' && url.pathname === '/api/auth/websocket-ticket/rpc') {
      const ticket = `ticket-${crypto.randomBytes(6).toString('hex')}`;
      mock.tickets.add(ticket);
      return send(200, { ticket, expiresAt: new Date(Date.now() + 60_000).toISOString() });
    }
    if (req.headers['x-t3-orchestration-protocol'] !== '2') {
      return send(426, { code: 'orchestration_protocol_incompatible' });
    }
    if (req.method === 'GET' && url.pathname === '/api/orchestration/shell') {
      return send(200, { schemaVersion: 2, snapshotSequence: 1, threads: mock.threads, archivedThreads: [], projects: [] });
    }
    const m = url.pathname.match(/^\/api\/orchestration\/threads\/([^/]+)$/);
    if (req.method === 'GET' && m) {
      const id = decodeURIComponent(m[1]);
      const d = mock.details[id];
      return d ? send(200, { snapshotSequence: 1, projection: d }) : send(404, { error: 'not found' });
    }
    send(404, { error: 'not found' });
  });

  attachWsRpcServer(server, (msg, ticket) => {
    assert.ok(mock.tickets.has(ticket), 'wsTicket must be valid');
    assert.equal(msg._tag, 'Request');
    assert.equal(msg.tag, 'orchestration.dispatchCommand');
    mock.dispatched.push(msg.payload);
    if (mock.failNextDispatch) {
      const err = mock.failNextDispatch;
      mock.failNextDispatch = null;
      return {
        _tag: 'Exit',
        requestId: msg.id,
        exit: { _tag: 'Failure', cause: [{ _tag: 'Fail', error: { cause: err } }] },
      };
    }
    return { _tag: 'Exit', requestId: msg.id, exit: { _tag: 'Success', value: { sequence: 1 } } };
  });

  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  mock.url = `http://127.0.0.1:${server.address().port}`;
  mock.close = () => new Promise((r) => server.close(r));
  return mock;
}

describe('T3 helpers', () => {
  test('shortId is deterministic and fits within the 63-byte card id limit', () => {
    const longId = 'runtime-request:provider:claudeAgent:' + 'x'.repeat(300);
    const a = shortId('t3r', longId);
    const b = shortId('t3r', longId);
    assert.equal(a, b);
    assert.ok(a.startsWith('t3r:'));
    assert.ok(Buffer.byteLength(a) < 64);
    assert.notEqual(a, shortId('t3r', longId + '1'));
  });

  test('detects running and subagent T3 threads', () => {
    assert.equal(isT3ThreadRunning({ status: 'running' }), true);
    assert.equal(isT3ThreadRunning({ status: 'completed', activityRunStatus: 'waiting' }), true);
    assert.equal(isT3ThreadRunning({ status: 'completed', activityRunStatus: null }), false);
    assert.equal(isT3ThreadRunning({ status: 'idle' }), false);

    assert.equal(isT3Subagent({ lineage: { parentThreadId: null, relationshipToParent: null } }), false);
    assert.equal(isT3Subagent({ lineage: { parentThreadId: 'p', relationshipToParent: 'fork' } }), false);
    assert.equal(isT3Subagent({ lineage: { parentThreadId: 'p', relationshipToParent: 'subagent' } }), true);
    assert.equal(isT3Subagent({ lineage: { parentThreadId: 'p', sideChat: true } }), true);
    assert.equal(isT3Subagent({ lineage: { parentThreadId: 'p', workflowStep: true } }), true);
  });

  test('normalizes approvals, questions, answers, and run status', () => {
    const appr = normalizeT3Approval(
      'tid',
      { id: 'raw-req-id', kind: 'command', responseCapability: { type: 'live' } },
      { requestKind: 'command', prompt: 'rm -rf /tmp/x', reason: 'Dangerous rm', fullAccessOverride: 'provider_check' },
      't3r:abc',
      't3:tid',
    );
    assert.equal(appr.requestId, 't3r:abc');
    assert.equal(appr.type, 'danger');
    assert.equal(appr.metadata.toolName, 'Command');
    assert.match(appr.message, /rm -rf \/tmp\/x/);
    assert.match(appr.message, /Dangerous rm/);

    const q = normalizeT3Question(
      'tid',
      { id: 'raw-q-id', kind: 'user_input', responseCapability: { type: 'live' } },
      {
        questions: [
          {
            id: 'q-1',
            header: 'Plan',
            question: 'Which approach?',
            multiSelect: false,
            options: [
              { label: 'Option A', description: 'desc A', value: 'opt_a' },
              { label: 'Option B', description: 'desc B' },
            ],
          },
          {
            id: 'q-2',
            header: 'Tags',
            question: 'Pick tags',
            multiSelect: true,
            options: [
              { label: 'One', description: '' },
              { label: 'Two', description: '' },
            ],
          },
        ],
      },
      't3r:q1',
      't3:tid',
    );
    const mapped = toT3UserInputAnswers(q, {
      action: 'accept',
      answers: [{ selected: ['Option A'] }, { selected: ['One', 'Custom voice'] }],
    });
    assert.deepEqual(mapped, {
      'q-1': 'opt_a',
      'q-2': ['One', 'Custom voice'],
    });

    assert.deepEqual(
      extractT3RunStatus({
        thread: { status: 'completed', latestRunId: 'r1', lastError: null },
        runs: [{ id: 'r1', status: 'completed' }],
        messages: [
          { role: 'user', runId: 'r1', text: 'hi' },
          { role: 'assistant', runId: 'r1', text: 'all done' },
        ],
      }),
      { state: 'done', busy: false, reply: { text: 'all done' } },
    );

    assert.deepEqual(
      extractT3RunStatus({
        thread: { id: 't-live' }, // real detail projections omit shell status/latestRunId
        runs: [
          { id: 'r1', ordinal: 1, status: 'failed' },
          { id: 'r2', ordinal: 2, status: 'running' },
        ],
        messages: [],
      }),
      { state: 'running', busy: true, reply: { text: '' } },
    );

    assert.deepEqual(
      extractT3RunStatus({
        thread: { status: 'failed', latestRunId: 'r2', lastError: null },
        runs: [{ id: 'r2', status: 'failed' }],
        messages: [],
        turnItems: [{ type: 'error', runId: 'r2', failure: { message: 'Model not available' } }],
      }),
      { state: 'error', busy: false, error: 'Model not available', reply: { text: '' } },
    );
  });
});

describe('T3Client + MultiBackend integration', () => {
  test('mints and revokes scoped session via t3 CLI when no token is provided', async () => {
    const mock = await startMockT3();
    const calls = [];
    const t3 = new T3Client({
      baseUrl: mock.url,
      t3Home: '/tmp/fake-t3',
      t3Cli: '/tmp/fake-t3/bin/t3',
      execFileImpl: async (cmd, args) => {
        calls.push({ cmd, args });
        if (args[2] === 'issue') {
          return {
            stdout: JSON.stringify({
              sessionId: 'sess-123',
              token: mock.token,
              expiresAt: new Date(Date.now() + 3600_000).toISOString(),
            }),
            stderr: '',
          };
        }
        return { stdout: 'Revoked.', stderr: '' };
      },
    });
    try {
      const snap = await t3.snapshot();
      assert.deepEqual(snap, { threads: [], approvals: [], questions: [] });
      await t3.close();
      assert.equal(calls.length, 2);
      assert.equal(calls[0].args[2], 'issue');
      assert.ok(calls[0].args.includes('orchestration:read'));
      assert.ok(calls[0].args.includes('orchestration:operate'));
      assert.deepEqual(calls[1].args.slice(0, 3), ['auth', 'session', 'revoke']);
      assert.ok(calls[1].args.includes('sess-123'));
    } finally {
      await mock.close();
    }
  });

  test('end-to-end: card handles T3 approval, T3 question, T3 done, T3 voice reply, and Alma side-by-side', async () => {
    const mockAlma = await startMockAlma();
    const mockT3 = await startMockT3();
    const t3ThreadId = 'b60b541a-a869-482a-836c-4632b25fb337';
    const longT3ReqApproval = 'runtime-request:provider:claudeAgent:approval:' + 'a'.repeat(280);
    const longT3ReqQuestion = 'runtime-request:provider:claudeAgent:question:' + 'q'.repeat(280);

    mockAlma.data.threads = [{ id: 'alma-t1', title: 'Alma Task', isGenerating: false, parentThreadId: null }];
    mockAlma.data.approvals = [{ requestId: 'alma-a1', threadId: 'alma-t1', source: 'bash', metadata: { command: 'ls' } }];

    mockT3.threads = [
      {
        id: t3ThreadId,
        title: 'Add T3 Code Support',
        status: 'waiting',
        activityRunStatus: 'waiting',
        pendingRuntimeRequest: { id: longT3ReqApproval, kind: 'command', createdAt: '2026-12-02T00:00:00Z' },
        lineage: { parentThreadId: null, relationshipToParent: null, rootThreadId: t3ThreadId },
      },
    ];
    mockT3.details[t3ThreadId] = {
      thread: { id: t3ThreadId, title: 'Add T3 Code Support', status: 'waiting', latestRunId: 'run-1', lastError: null },
      runs: [{ id: 'run-1', status: 'waiting' }],
      runtimeRequests: [
        { id: longT3ReqApproval, kind: 'command', status: 'pending', responseCapability: { type: 'live', providerSessionId: 'ps1' } },
        { id: longT3ReqQuestion, kind: 'user_input', status: 'pending', responseCapability: { type: 'live', providerSessionId: 'ps1' } },
      ],
      turnItems: [
        {
          type: 'approval_request',
          requestId: longT3ReqApproval,
          requestKind: 'command',
          prompt: 'git push --force',
          reason: 'Force push',
          fullAccessOverride: 'provider_check',
        },
        {
          type: 'user_input_request',
          requestId: longT3ReqQuestion,
          questions: [
            {
              id: 'approach',
              header: 'Plan',
              question: 'Which approach?',
              multiSelect: false,
              allowCustomAnswer: true,
              options: [
                { label: 'Direct', description: 'Do it directly', value: 'direct' },
                { label: 'Staged', description: 'Stage it', value: 'staged' },
              ],
            },
          ],
        },
      ],
      messages: [],
    };

    const almaSent = [];
    const almaClient = new AlmaClient({ baseUrl: mockAlma.url });
    const t3Client = new T3Client({ baseUrl: mockT3.url, token: mockT3.token });
    const multi = new MultiBackend({
      backends: [
        {
          name: 'alma',
          label: 'Alma',
          tag: 'Alma',
          client: almaClient,
          sendToThread: async (id, text) => {
            almaSent.push({ id, text });
            return { ok: true, detail: '' };
          },
        },
        { name: 't3', label: 'T3 Code', tag: 'T3', client: t3Client },
      ],
    });
    const devices = new DeviceStore(path.join(dir, 'devices.json'));
    const asr = { transcribe: async () => ({ ok: true, text: '继续下一步' }) };
    const bridge = new Bridge({
      alma: multi,
      asr,
      devices,
      sendToThread: (id, text) => multi.sendToThread(id, text),
      port: 0,
      pollIntervalMs: 50,
    });

    await bridge.start();
    const card = new CardClient(bridge.port);
    try {
      await card.connect();
      card.send({ t: 'hello', v: 2, dev: 'AP-T3TEST', fw: '2.0.0' });
      await card.next('welcome');
      const status = await card.next('status');
      assert.equal(status.alma, true);
      assert.equal(status.running, 1);
      assert.equal(status.pending, 3); // 1 Alma approval + 1 T3 approval + 1 T3 question

      const appr1 = await card.next('approval');
      const appr2 = await card.next('approval');
      const approvals = [appr1, appr2];
      const almaAppr = approvals.find((a) => a.id === 'alma-a1');
      const t3Appr = approvals.find((a) => a.id !== 'alma-a1');
      assert.ok(almaAppr);
      assert.ok(t3Appr);
      assert.ok(Buffer.byteLength(t3Appr.id) < 64, 'T3 wire requestId must fit card limit');
      assert.ok(Buffer.byteLength(t3Appr.thread) < 64, 'T3 wire threadId must fit card limit');
      assert.equal(almaAppr.title, '[Alma] Alma Task');
      assert.equal(t3Appr.title, '[T3] Add T3 Code Support');
      assert.match(t3Appr.detail, /^高风险:.*git push --force/);

      const t3Q = await card.next('question');
      assert.ok(Buffer.byteLength(t3Q.id) < 64);
      assert.equal(t3Q.title, '[T3] Add T3 Code Support');
      assert.deepEqual(t3Q.qs[0].opts, ['Direct', 'Staged']);

      // 1. Approve T3 request -> dispatches runtime-request.respond with decision 'accept'
      card.send({ t: 'approve', id: t3Appr.id, action: 'allow_once' });
      const resAppr = await card.next((m) => m.t === 'result' && m.ref === t3Appr.id);
      assert.equal(resAppr.ok, true);
      assert.equal(mockT3.dispatched[0].type, 'runtime-request.respond');
      assert.equal(mockT3.dispatched[0].threadId, t3ThreadId);
      assert.equal(mockT3.dispatched[0].requestId, longT3ReqApproval);
      assert.equal(mockT3.dispatched[0].decision, 'accept');

      // 2. Answer T3 question -> dispatches runtime-request.respond with answers { approach: 'staged' }
      card.send({ t: 'answer', id: t3Q.id, answers: [{ sel: [1] }] });
      const resQ = await card.next((m) => m.t === 'result' && m.ref === t3Q.id);
      assert.equal(resQ.ok, true);
      assert.equal(mockT3.dispatched[1].type, 'runtime-request.respond');
      assert.equal(mockT3.dispatched[1].requestId, longT3ReqQuestion);
      assert.deepEqual(mockT3.dispatched[1].answers, { approach: 'staged' });

      // 3. Approve Alma request -> routed to Alma HTTP server, not T3
      card.send({ t: 'approve', id: 'alma-a1', action: 'deny' });
      const resAlma = await card.next((m) => m.t === 'result' && m.ref === 'alma-a1');
      assert.equal(resAlma.ok, true);
      assert.equal(mockAlma.posts.length, 1);
      assert.equal(mockAlma.posts[0].body.requestId, 'alma-a1');
      assert.equal(mockAlma.posts[0].body.response.action, 'deny');

      // 4. T3 thread finishes -> card receives `done` with assistant reply
      mockT3.threads[0] = {
        ...mockT3.threads[0],
        status: 'completed',
        activityRunStatus: null,
        pendingRuntimeRequest: null,
      };
      mockT3.details[t3ThreadId] = {
        thread: { id: t3ThreadId, title: 'Add T3 Code Support', status: 'completed', latestRunId: 'run-1', lastError: null },
        runs: [{ id: 'run-1', status: 'completed' }],
        runtimeRequests: [],
        turnItems: [],
        messages: [{ role: 'assistant', runId: 'run-1', text: 'T3 Code integration is ready.' }],
      };
      const done = await card.next('done');
      assert.equal(done.thread, t3Appr.thread);
      assert.equal(done.title, '[T3] Add T3 Code Support');
      assert.equal(done.text, 'T3 Code integration is ready.');
      assert.equal(done.err, false);

      // 5. Voice reply to the finished T3 thread -> dispatches `message.dispatch`
      card.send({ t: 'voice_begin', seq: 42, ctx: 'thread', id: done.thread });
      for (let i = 0; i < 8; i += 1) card.sendAudio(Buffer.alloc(2000));
      card.send({ t: 'voice_end', seq: 42 });
      const asrMsg = await card.next((m) => m.t === 'asr' && m.seq === 42);
      assert.equal(asrMsg.ok, true);
      card.send({ t: 'voice_commit', seq: 42 });
      const resCommit = await card.next((m) => m.t === 'result' && m.ref === '42');
      assert.equal(resCommit.ok, true);
      const sendCmd = mockT3.dispatched.find((c) => c.type === 'message.dispatch');
      assert.ok(sendCmd);
      assert.equal(sendCmd.threadId, t3ThreadId);
      assert.equal(sendCmd.text, '继续下一步');
      assert.equal(almaSent.length, 0);

      // 6. Alma goes offline while T3 stays online -> bridge stays reachable (`status.alma === true`)
      mockAlma.down = true;
      await sleep(120);
      assert.equal(bridge.state.reachable, true);

      // 7. Both go offline -> status.alma flips to false
      mockT3.down = true;
      const offlineStatus = await card.next((m) => m.t === 'status' && m.alma === false);
      assert.equal(offlineStatus.alma, false);
    } finally {
      card.close();
      await bridge.stop();
      await mockAlma.close();
      await mockT3.close();
    }
  });

  test('maps T3 already-resolved RPC error to HTTP 409 (expired reason)', async () => {
    const mockT3 = await startMockT3();
    const tid = 't-expired';
    const rid = 'r-expired';
    mockT3.threads = [
      {
        id: tid,
        title: 'Expired',
        status: 'waiting',
        activityRunStatus: 'waiting',
        pendingRuntimeRequest: { id: rid, kind: 'command', createdAt: '2026-12-02T00:00:00Z' },
        lineage: { parentThreadId: null, relationshipToParent: null, rootThreadId: tid },
      },
    ];
    mockT3.details[tid] = {
      thread: { id: tid, status: 'waiting', latestRunId: null },
      runs: [],
      runtimeRequests: [{ id: rid, kind: 'command', status: 'pending', responseCapability: { type: 'live' } }],
      turnItems: [{ type: 'approval_request', requestId: rid, requestKind: 'command', prompt: 'echo hi' }],
      messages: [],
    };
    const t3 = new T3Client({ baseUrl: mockT3.url, token: mockT3.token });
    try {
      const snap = await t3.snapshot();
      const wireId = snap.approvals[0].requestId;
      mockT3.failNextDispatch = 'Runtime request r-expired is resolved.';
      await assert.rejects(t3.answerApproval(wireId, 'allow_once'), (err) => err instanceof AlmaHttpError && err.status === 409);
    } finally {
      await mockT3.close();
    }
  });
});
