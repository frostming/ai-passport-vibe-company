// Client and adapter for the local T3 Code server.
//
// Reads thread shells and pending runtime requests (tool approvals and user
// questions) over HTTP, and dispatches responses / new messages over the T3
// Code WebSocket RPC (`/ws?orchestrationProtocol=2&wsTicket=...`).
//
// Authentication: either a caller-supplied bearer token (`token` / T3_TOKEN)
// or an ephemeral scoped session minted via `t3 auth session issue` and
// revoked on `close()`.

import crypto from 'node:crypto';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { execFile } from 'node:child_process';

import { AlmaHttpError } from './alma_client.mjs';

export const DEFAULT_T3_HOME = path.join(os.homedir(), '.t3');
export const DEFAULT_T3_CLI = path.join(DEFAULT_T3_HOME, 'bin', 't3');
const ORCHESTRATION_PROTOCOL = '2';

const RUNNING_STATUSES = new Set(['preparing', 'queued', 'starting', 'running', 'waiting']);
const APPROVAL_KINDS = new Set(['command', 'file-read', 'file-change', 'permission', 'mcp-elicitation']);
const QUESTION_KINDS = new Set(['user_input']);

const REQUEST_KIND_LABELS = Object.freeze({
  command: 'Command',
  'file-read': 'Read File',
  'file-change': 'Edit File',
  permission: 'Permission',
  'mcp-elicitation': 'MCP',
});

/**
 * Short, deterministic, card-safe ASCII id (≤ 30 bytes) for T3 ids that can
 * exceed the card protocol's 63-byte id limit (T3 runtimeRequestIds are
 * typically ~320 bytes).
 */
export function shortId(prefix, rawId) {
  const s = String(rawId ?? '');
  if (!s) return '';
  const hash = crypto.createHash('sha256').update(s).digest('base64url').slice(0, 18);
  return `${prefix}:${hash}`;
}

export function resolveT3Cli(override, { t3Home = DEFAULT_T3_HOME } = {}) {
  if (override) return override;
  const candidate = path.join(t3Home, 'bin', 't3');
  if (fs.existsSync(candidate)) return candidate;
  return 't3';
}

export function readT3RuntimeState(t3Home = DEFAULT_T3_HOME) {
  const file = path.join(t3Home, 'userdata', 'server-runtime.json');
  try {
    const raw = fs.readFileSync(file, 'utf8');
    const data = JSON.parse(raw);
    if (data && typeof data.origin === 'string' && data.origin) return data;
  } catch {
    // Missing or unreadable runtime file; caller handles fallback.
  }
  return null;
}

export function isT3Subagent(thread) {
  const lin = thread?.lineage;
  if (!lin) return false;
  return lin.relationshipToParent === 'subagent' || lin.sideChat === true || lin.workflowStep === true;
}

export function isT3ThreadRunning(thread) {
  if (!thread) return false;
  if (thread.activityRunStatus && RUNNING_STATUSES.has(thread.activityRunStatus)) return true;
  if (thread.status && RUNNING_STATUSES.has(thread.status)) return true;
  return false;
}

/**
 * Convert a T3 pending approval (runtimeRequest + optional approval_request
 * turnItem) into the canonical item shape expected by the bridge's sanitize
 * helpers (`buildApprovalMessage`).
 */
export function normalizeT3Approval(threadId, request, turnItem, wireId, wireThreadId) {
  const kind = turnItem?.requestKind ?? request.kind ?? 'permission';
  const toolName = turnItem?.appName || REQUEST_KIND_LABELS[kind] || kind;
  const parts = [];
  if (turnItem?.prompt) parts.push(turnItem.prompt);
  if (turnItem?.reason && turnItem.reason !== turnItem.prompt) parts.push(turnItem.reason);
  if (!parts.length && turnItem?.pushHooks?.hooks?.length) {
    parts.push(turnItem.pushHooks.hooks.map((h) => h.command || h.name).filter(Boolean).join('; '));
  }
  const detail = parts.join(' — ') || toolName;
  const danger = Boolean(turnItem?.fullAccessOverride);
  return {
    requestId: wireId,
    threadId: wireThreadId,
    source: 't3',
    type: danger ? 'danger' : undefined,
    title: toolName,
    message: detail,
    metadata: {
      toolName,
      description: detail,
      riskLevel: danger ? 'high' : undefined,
    },
    _t3: {
      threadId,
      requestId: request.id,
      kind,
      responseCapability: request.responseCapability?.type ?? 'live',
      options: Array.isArray(turnItem?.options) ? turnItem.options : [],
    },
  };
}

/**
 * Convert a T3 pending user_input (runtimeRequest + user_input_request
 * turnItem) into the canonical item shape expected by `buildQuestionMessage`
 * and `mapAnswers`.
 */
export function normalizeT3Question(threadId, request, turnItem, wireId, wireThreadId) {
  const questions = (Array.isArray(turnItem?.questions) ? turnItem.questions : []).map((q) => ({
    id: String(q.id ?? ''),
    header: String(q.header ?? ''),
    question: String(q.question ?? ''),
    multiSelect: q.multiSelect === true,
    allowCustomAnswer: q.allowCustomAnswer !== false,
    required: q.required,
    options: (Array.isArray(q.options) ? q.options : []).map((o) => ({
      label: String(o.label ?? ''),
      description: String(o.description ?? ''),
      value: o.value,
    })),
  }));
  return {
    requestId: wireId,
    threadId: wireThreadId,
    source: 't3',
    questions,
    _t3: {
      threadId,
      requestId: request.id,
      responseCapability: request.responseCapability?.type ?? 'live',
      dismissible: turnItem?.responseMode === 'message' || request.responseCapability?.type === 'message',
    },
  };
}

/**
 * Convert the canonical `mapAnswers` output (`{action:'accept', answers:[{selected:string[]}]}`)
 * into T3 Code's `ProviderUserInputAnswers` (`Record<questionId, string | string[]>`).
 * Uses `option.value ?? option.label` when a selected label matches an option.
 */
export function toT3UserInputAnswers(item, mappedResponse) {
  const questions = Array.isArray(item?.questions) ? item.questions : [];
  const entries = Array.isArray(mappedResponse?.answers) ? mappedResponse.answers : [];
  const out = {};
  for (let i = 0; i < questions.length; i += 1) {
    const q = questions[i];
    if (!q?.id) continue;
    const selected = Array.isArray(entries[i]?.selected) ? entries[i].selected : [];
    const options = Array.isArray(q.options) ? q.options : [];
    const mapped = selected.map((val) => {
      const opt = options.find((o) => o && o.label === val);
      return opt?.value !== undefined ? opt.value : val;
    });
    if (q.multiSelect === true) {
      if (mapped.length > 0 || q.required !== false) out[q.id] = mapped;
    } else if (mapped.length > 0) {
      out[q.id] = mapped[0];
    }
  }
  return out;
}

/** Pick the latest reply/error summary from a T3 thread detail projection. */
export function extractT3RunStatus(projection) {
  const thread = projection?.thread;
  if (!thread) return { state: 'done', busy: false, reply: { text: '' } };
  const runs = Array.isArray(projection?.runs) ? projection.runs : [];
  // In detail projections, `thread` is OrchestrationV2AppThread (no status/latestRunId);
  // live state comes from `runs` (ordered by ordinal). Keep fallbacks to shell fields
  // for callers/tests that pass them.
  let latestRun = null;
  if (thread.latestRunId) latestRun = runs.find((r) => r && r.id === thread.latestRunId) ?? null;
  if (!latestRun && runs.length) {
    latestRun = runs.reduce((best, r) => {
      if (!r) return best;
      if (!best) return r;
      if (typeof r.ordinal === 'number' && typeof best.ordinal === 'number') return r.ordinal >= best.ordinal ? r : best;
      return r;
    }, null);
  }
  const anyActiveRun = runs.some((r) => r?.status && RUNNING_STATUSES.has(r.status));
  const runStatus = latestRun?.status ?? thread.status ?? '';
  const busy = anyActiveRun || isT3ThreadRunning(thread);

  // Find last assistant message (preferring messages belonging to latestRun).
  const messages = Array.isArray(projection?.messages) ? projection.messages : [];
  let lastAssistant = null;
  if (latestRun) {
    for (let i = messages.length - 1; i >= 0; i -= 1) {
      if (messages[i]?.role === 'assistant' && messages[i]?.runId === latestRun.id && messages[i]?.text) {
        lastAssistant = messages[i];
        break;
      }
    }
  }
  if (!lastAssistant) {
    for (let i = messages.length - 1; i >= 0; i -= 1) {
      if (messages[i]?.role === 'assistant' && messages[i]?.text) {
        lastAssistant = messages[i];
        break;
      }
    }
  }
  let replyText = typeof lastAssistant?.text === 'string' ? lastAssistant.text : '';
  if (!replyText && thread.latestVisibleMessage?.role === 'assistant') {
    replyText = String(thread.latestVisibleMessage.text ?? '');
  }

  // Find latest error text if failed.
  let errorText = typeof thread.lastError === 'string' && thread.lastError ? thread.lastError : '';
  if (!errorText && (runStatus === 'failed' || thread.status === 'failed')) {
    const items = Array.isArray(projection?.turnItems) ? projection.turnItems : [];
    for (let i = items.length - 1; i >= 0; i -= 1) {
      const it = items[i];
      if (it?.type === 'error' && (!latestRun || it.runId === latestRun.id) && it.failure?.message) {
        errorText = it.failure.message;
        break;
      }
    }
  }

  let state = 'done';
  if (busy) state = 'running';
  else if (runStatus === 'failed' || thread.status === 'failed' || errorText) state = 'error';
  else if (runStatus === 'interrupted' || runStatus === 'cancelled') state = 'stopped';

  return {
    state,
    busy,
    ...(errorText ? { error: errorText } : {}),
    reply: { text: replyText },
  };
}

function runExecFile(cmd, args, opts = {}) {
  return new Promise((resolve, reject) => {
    execFile(cmd, args, { timeout: 15_000, maxBuffer: 1024 * 1024, ...opts }, (err, stdout, stderr) => {
      if (err) {
        err.stdout = stdout;
        err.stderr = stderr;
        reject(err);
      } else {
        resolve({ stdout, stderr });
      }
    });
  });
}

export class T3Client {
  /**
   * @param opts.baseUrl         explicit http(s) origin; if omitted, resolved from
   *                             `~/.t3/userdata/server-runtime.json`
   * @param opts.token           explicit bearer token; if omitted, minted via
   *                             `t3 auth session issue` and revoked on close()
   * @param opts.t3Home          T3 Code data directory (default `~/.t3`)
   * @param opts.t3Cli           path to `t3` CLI (default `~/.t3/bin/t3`, then `t3`)
   * @param opts.timeoutMs       HTTP/WS request timeout
   * @param opts.fetchImpl       test hook
   * @param opts.webSocketImpl   test hook (defaults to globalThis.WebSocket)
   * @param opts.execFileImpl    test hook for `t3 auth session issue/revoke`
   * @param opts.readRuntimeImpl test hook for reading `server-runtime.json`
   */
  constructor({
    baseUrl,
    token,
    t3Home = DEFAULT_T3_HOME,
    t3Cli,
    timeoutMs = 5000,
    fetchImpl = globalThis.fetch,
    webSocketImpl = globalThis.WebSocket,
    execFileImpl = runExecFile,
    readRuntimeImpl,
    log = () => {},
  } = {}) {
    this.explicitBaseUrl = baseUrl ? baseUrl.replace(/\/+$/, '') : null;
    this.baseUrl = this.explicitBaseUrl;
    this.explicitToken = token || null;
    this.token = this.explicitToken;
    this.issuedSessionId = null;
    this.issuedExpiresAt = 0;
    this.t3Home = t3Home;
    this.t3Cli = resolveT3Cli(t3Cli, { t3Home });
    this.timeoutMs = timeoutMs;
    this.fetch = fetchImpl;
    this.WebSocket = webSocketImpl;
    this.execFile = execFileImpl;
    this.readRuntime = readRuntimeImpl ?? (() => readT3RuntimeState(this.t3Home));
    this.log = log;

    // Short wire id <-> raw T3 id maps.
    this.wireToRawThread = new Map();
    this.rawToWireThread = new Map();
    this.wireToRequest = new Map(); // wireId -> { threadId, requestId, kind, item }
    this.rawToWireRequest = new Map();
  }

  wireThreadId(rawThreadId) {
    let w = this.rawToWireThread.get(rawThreadId);
    if (!w) {
      // UUIDs (36 bytes) already fit comfortably under the 63-byte card limit;
      // hash anything longer (or containing characters we shouldn't echo).
      w = rawThreadId.length <= 50 && /^[\x21-\x7e]+$/.test(rawThreadId) && !rawThreadId.includes('"')
        ? `t3:${rawThreadId}`
        : shortId('t3t', rawThreadId);
      this.rawToWireThread.set(rawThreadId, w);
      this.wireToRawThread.set(w, rawThreadId);
    }
    return w;
  }

  rawThreadId(wireId) {
    return this.wireToRawThread.get(wireId) ?? (wireId.startsWith('t3:') ? wireId.slice(3) : wireId);
  }

  wireRequestId(rawRequestId) {
    let w = this.rawToWireRequest.get(rawRequestId);
    if (!w) {
      w = shortId('t3r', rawRequestId);
      this.rawToWireRequest.set(rawRequestId, w);
    }
    return w;
  }

  resolveOrigin() {
    if (this.explicitBaseUrl) {
      this.baseUrl = this.explicitBaseUrl;
      return this.baseUrl;
    }
    const rt = this.readRuntime();
    if (rt?.origin) {
      this.baseUrl = rt.origin.replace(/\/+$/, '');
      return this.baseUrl;
    }
    throw new Error('T3 Code server-runtime.json not found (is T3 Code running?)');
  }

  async ensureToken({ forceRefresh = false } = {}) {
    if (this.explicitToken) return this.explicitToken;
    const now = Date.now();
    if (!forceRefresh && this.token && this.issuedExpiresAt - now > 5 * 60_000) return this.token;
    const args = [
      'auth',
      'session',
      'issue',
      '--base-dir',
      this.t3Home,
      '--scope',
      'orchestration:read',
      '--scope',
      'orchestration:operate',
      '--ttl',
      '24h',
      '--label',
      'alma-pager-bridge',
      '--json',
    ];
    const { stdout } = await this.execFile(this.t3Cli, args);
    const parsed = JSON.parse(stdout);
    if (!parsed?.token) throw new Error('t3 auth session issue returned no token');
    const prevSessionId = this.issuedSessionId;
    this.token = parsed.token;
    this.issuedSessionId = parsed.sessionId ?? null;
    this.issuedExpiresAt = parsed.expiresAt ? Date.parse(parsed.expiresAt) : now + 23 * 3600_000;
    if (prevSessionId && prevSessionId !== this.issuedSessionId) {
      this.revokeSession(prevSessionId).catch(() => {});
    }
    return this.token;
  }

  async revokeSession(sessionId) {
    if (!sessionId) return;
    await this.execFile(this.t3Cli, ['auth', 'session', 'revoke', '--base-dir', this.t3Home, sessionId]);
  }

  async close() {
    const id = this.issuedSessionId;
    this.issuedSessionId = null;
    if (!this.explicitToken) this.token = null;
    if (id) {
      try {
        await this.revokeSession(id);
      } catch {
        // Best-effort cleanup on shutdown.
      }
    }
  }

  async request(method, reqPath, { body, headers = {}, retryAuth = true } = {}) {
    const origin = this.resolveOrigin();
    const token = await this.ensureToken();
    const res = await this.fetch(origin + reqPath, {
      method,
      headers: {
        Authorization: `Bearer ${token}`,
        'x-t3-orchestration-protocol': ORCHESTRATION_PROTOCOL,
        ...(body === undefined ? {} : { 'Content-Type': 'application/json' }),
        ...headers,
      },
      body: body === undefined ? undefined : JSON.stringify(body),
      signal: AbortSignal.timeout(this.timeoutMs),
    });
    if (res.status === 401 && retryAuth && !this.explicitToken) {
      this.token = null;
      await this.ensureToken({ forceRefresh: true });
      return this.request(method, reqPath, { body, headers, retryAuth: false });
    }
    const text = await res.text();
    let json;
    try {
      json = text ? JSON.parse(text) : null;
    } catch {
      json = text;
    }
    if (!res.ok) throw new AlmaHttpError(res.status, json);
    return json;
  }

  async dispatchCommand(command) {
    const { ticket } = await this.request('POST', '/api/auth/websocket-ticket/rpc');
    if (!ticket) throw new Error('no wsTicket returned by T3 Code');
    const origin = this.resolveOrigin();
    const wsOrigin = origin.replace(/^http:/i, 'ws:').replace(/^https:/i, 'wss:');
    const url = `${wsOrigin}/ws?orchestrationProtocol=${ORCHESTRATION_PROTOCOL}&wsTicket=${encodeURIComponent(ticket)}`;
    const reqId = crypto.randomUUID();
    const WS = this.WebSocket;
    if (!WS) throw new Error('WebSocket implementation unavailable');

    return new Promise((resolve, reject) => {
      let settled = false;
      const ws = new WS(url);
      const done = (fn, val) => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        try {
          ws.close();
        } catch {
          // ignore
        }
        fn(val);
      };
      const timer = setTimeout(() => done(reject, new Error('T3 Code WebSocket RPC timeout')), this.timeoutMs);
      ws.addEventListener('open', () => {
        ws.send(
          JSON.stringify({
            _tag: 'Request',
            id: reqId,
            tag: 'orchestration.dispatchCommand',
            payload: command,
            headers: [],
          }),
        );
      });
      ws.addEventListener('message', (ev) => {
        let msg;
        try {
          msg = JSON.parse(typeof ev.data === 'string' ? ev.data : Buffer.from(ev.data).toString('utf8'));
        } catch {
          return;
        }
        if (msg?._tag === 'Exit' && String(msg.requestId) === reqId) {
          if (msg.exit?._tag === 'Success') return done(resolve, msg.exit.value);
          const detail = extractRpcError(msg.exit?.cause);
          const status = /not found|is resolved|is cancelled|is expired|already been answered/i.test(detail) ? 409 : 400;
          return done(reject, new AlmaHttpError(status, detail));
        }
        if (msg?._tag === 'Defect') {
          return done(reject, new AlmaHttpError(500, String(msg.defect ?? 'T3 RPC defect')));
        }
      });
      ws.addEventListener('error', () => done(reject, new Error('T3 Code WebSocket error')));
      ws.addEventListener('close', () => done(reject, new Error('T3 Code WebSocket closed before response')));
    });
  }

  async health() {
    // Check server reachability using the unauthenticated /api/auth/session endpoint.
    const origin = this.resolveOrigin();
    const res = await this.fetch(origin + '/api/auth/session', { signal: AbortSignal.timeout(this.timeoutMs) });
    if (!res.ok) throw new AlmaHttpError(res.status, null);
    return { status: 'ok', name: os.hostname().replace(/\.local$/, '') };
  }

  /**
   * Fetch a complete T3 snapshot in the canonical shape consumed by AlmaState:
   * `{ threads, approvals, questions }`. Only threads with a
   * `pendingRuntimeRequest` trigger a detail fetch.
   */
  async snapshot() {
    const shell = await this.request('GET', '/api/orchestration/shell');
    const rawThreads = Array.isArray(shell?.threads) ? shell.threads : [];

    const threads = [];
    const pendingThreads = [];
    for (const t of rawThreads) {
      if (!t || typeof t.id !== 'string') continue;
      const wireTid = this.wireThreadId(t.id);
      threads.push({
        id: wireTid,
        title: typeof t.title === 'string' && t.title ? t.title : 'T3 Code',
        isGenerating: isT3ThreadRunning(t),
        parentThreadId: isT3Subagent(t) ? (t.lineage?.parentThreadId ?? 'subagent') : null,
        source: 't3',
      });
      if (t.pendingRuntimeRequest && t.pendingRuntimeRequest.userOnly !== true) {
        pendingThreads.push(t);
      }
    }

    const approvals = [];
    const questions = [];
    const activeWireReqIds = new Set();

    await Promise.all(
      pendingThreads.map(async (t) => {
        let detail;
        try {
          detail = await this.request('GET', `/api/orchestration/threads/${encodeURIComponent(t.id)}`);
        } catch (err) {
          this.log(`T3 thread ${t.id} detail fetch failed: ${err.message}`);
          return;
        }
        const proj = detail?.projection;
        if (!proj) return;
        const reqs = Array.isArray(proj.runtimeRequests) ? proj.runtimeRequests : [];
        const items = Array.isArray(proj.turnItems) ? proj.turnItems : [];
        const wireTid = this.wireThreadId(t.id);

        for (const req of reqs) {
          if (!req || req.status !== 'pending') continue;
          if (req.responseCapability?.type === 'not_resumable') continue;
          const wireRid = this.wireRequestId(req.id);
          if (QUESTION_KINDS.has(req.kind)) {
            const turnItem = findLast(items, (it) => it?.type === 'user_input_request' && it.requestId === req.id);
            if (!turnItem) continue;
            const norm = normalizeT3Question(t.id, req, turnItem, wireRid, wireTid);
            questions.push(norm);
            activeWireReqIds.add(wireRid);
            this.wireToRequest.set(wireRid, { threadId: t.id, requestId: req.id, kind: 'question', item: norm });
          } else if (APPROVAL_KINDS.has(req.kind)) {
            const turnItem = findLast(items, (it) => it?.type === 'approval_request' && it.requestId === req.id);
            const norm = normalizeT3Approval(t.id, req, turnItem, wireRid, wireTid);
            approvals.push(norm);
            activeWireReqIds.add(wireRid);
            this.wireToRequest.set(wireRid, { threadId: t.id, requestId: req.id, kind: 'approval', item: norm });
          }
        }
      }),
    );

    // Keep wireToRequest bounded to active items (stale entries are dropped once gone).
    for (const id of [...this.wireToRequest.keys()]) {
      if (!activeWireReqIds.has(id)) this.wireToRequest.delete(id);
    }

    return { threads, approvals, questions };
  }

  async runStatus(wireThreadId) {
    const rawId = this.rawThreadId(wireThreadId);
    const detail = await this.request('GET', `/api/orchestration/threads/${encodeURIComponent(rawId)}`);
    return extractT3RunStatus(detail?.projection);
  }

  async answerApproval(wireRequestId, action) {
    const entry = this.wireToRequest.get(wireRequestId);
    if (!entry) throw new AlmaHttpError(409, 'unknown request');
    const decision = action === 'allow_once' ? 'accept' : 'decline';
    return this.dispatchCommand({
      type: 'runtime-request.respond',
      commandId: `pager:${crypto.randomUUID()}`,
      threadId: entry.threadId,
      requestId: entry.requestId,
      decision,
    });
  }

  async answerQuestion(wireRequestId, response) {
    const entry = this.wireToRequest.get(wireRequestId);
    if (!entry) throw new AlmaHttpError(409, 'unknown request');
    if (response?.action === 'decline') {
      if (entry.item?._t3?.dismissible) {
        return this.dispatchCommand({
          type: 'thread.user-input.dismiss',
          commandId: `pager:${crypto.randomUUID()}`,
          threadId: entry.threadId,
          requestId: entry.requestId,
        });
      }
      return this.dispatchCommand({
        type: 'runtime-request.respond',
        commandId: `pager:${crypto.randomUUID()}`,
        threadId: entry.threadId,
        requestId: entry.requestId,
        decision: 'cancel',
      });
    }
    const answers = toT3UserInputAnswers(entry.item, response);
    return this.dispatchCommand({
      type: 'runtime-request.respond',
      commandId: `pager:${crypto.randomUUID()}`,
      threadId: entry.threadId,
      requestId: entry.requestId,
      answers,
    });
  }

  async sendMessage(wireThreadId, text) {
    const rawId = this.rawThreadId(wireThreadId);
    const id = `pager:${crypto.randomUUID()}`;
    try {
      await this.dispatchCommand({
        type: 'message.dispatch',
        commandId: id,
        threadId: rawId,
        messageId: `message:${id}`,
        text,
        attachments: [],
        createdBy: 'user',
        creationSource: 'web',
        dispatchMode: { type: 'queue_after_active' },
      });
      return { ok: true, detail: '' };
    } catch (err) {
      return { ok: false, detail: String(err?.body ?? err?.message ?? err) };
    }
  }
}

function findLast(arr, pred) {
  for (let i = arr.length - 1; i >= 0; i -= 1) {
    if (pred(arr[i])) return arr[i];
  }
  return undefined;
}

function extractRpcError(cause) {
  if (!cause) return 'T3 RPC failed';
  if (typeof cause === 'string') return cause;
  if (Array.isArray(cause)) {
    for (const entry of cause) {
      const s = extractRpcError(entry?.error ?? entry?.defect ?? entry);
      if (s && s !== 'T3 RPC failed') return s;
    }
  }
  if (typeof cause === 'object') {
    if (typeof cause.cause === 'string') return cause.cause;
    if (typeof cause.message === 'string') return cause.message;
    if (typeof cause.reason === 'string') return cause.reason;
    if (cause.error) return extractRpcError(cause.error);
  }
  return 'T3 RPC failed';
}
