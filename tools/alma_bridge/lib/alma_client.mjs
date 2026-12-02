// Thin client for the local Alma desktop HTTP API (no auth on localhost).

import { spawn } from 'node:child_process';
import fs from 'node:fs';

export const DEFAULT_ALMA_URL = 'http://localhost:23001';
const BUNDLED_BUN = '/Applications/Alma.app/Contents/Resources/alma-server/resources/bun/bun';
const BUNDLED_CLI = '/Applications/Alma.app/Contents/Resources/alma-server/resources/cli/alma';

export class AlmaHttpError extends Error {
  constructor(status, body) {
    super(`Alma HTTP ${status}`);
    this.name = 'AlmaHttpError';
    this.status = status;
    this.body = body;
  }
}

export class AlmaClient {
  constructor({ baseUrl = DEFAULT_ALMA_URL, timeoutMs = 5000, fetchImpl = globalThis.fetch } = {}) {
    this.baseUrl = baseUrl.replace(/\/+$/, '');
    this.timeoutMs = timeoutMs;
    this.fetch = fetchImpl;
  }

  async request(method, path, body) {
    const res = await this.fetch(this.baseUrl + path, {
      method,
      headers: body === undefined ? undefined : { 'Content-Type': 'application/json' },
      body: body === undefined ? undefined : JSON.stringify(body),
      signal: AbortSignal.timeout(this.timeoutMs),
    });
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

  health() {
    return this.request('GET', '/api/health');
  }

  async listThreads() {
    const data = await this.request('GET', '/api/threads');
    if (Array.isArray(data)) return data;
    if (Array.isArray(data?.threads)) return data.threads;
    throw new Error('unexpected /api/threads shape');
  }

  async userQuestions() {
    const data = await this.request('GET', '/api/handoff/user-questions');
    return Array.isArray(data) ? data : [];
  }

  async toolApprovals() {
    const data = await this.request('GET', '/api/handoff/tool-approvals');
    return Array.isArray(data) ? data : [];
  }

  /** run-status with the last assistant reply: {state, busy, error?, reply?{text}}. */
  runStatus(threadId) {
    return this.request('GET', `/api/threads/${encodeURIComponent(threadId)}/run-status?reply=1`);
  }

  answerQuestion(requestId, response) {
    return this.request('POST', '/api/handoff/user-questions', { requestId, response });
  }

  answerApproval(requestId, action) {
    return this.request('POST', '/api/handoff/tool-approvals', { requestId, response: { action } });
  }

  whisperModels() {
    return this.request('GET', '/api/whisper/models');
  }
}

/** Resolve the argv prefix used to run the Alma CLI. */
export function resolveAlmaCli(override) {
  if (override) return [override];
  if (fs.existsSync(BUNDLED_BUN) && fs.existsSync(BUNDLED_CLI)) return [BUNDLED_BUN, BUNDLED_CLI];
  return ['alma'];
}

/**
 * Send text as a new user message with `alma thread send <id> --file -`.
 * The prompt goes through stdin so text that looks like a flag is never parsed
 * as one. ALMA_THREAD_ID is removed so the message is not attributed to a
 * calling thread.
 */
export function createThreadSender({ cliArgv, almaUrl, timeoutMs = 150_000, spawnImpl = spawn } = {}) {
  return (threadId, text) =>
    new Promise((resolve) => {
      const env = { ...process.env, ALMA_API_URL: almaUrl };
      delete env.ALMA_THREAD_ID;
      const [cmd, ...pre] = cliArgv;
      let child;
      try {
        child = spawnImpl(cmd, [...pre, 'thread', 'send', threadId, '--file', '-'], {
          env,
          stdio: ['pipe', 'pipe', 'pipe'],
        });
      } catch (err) {
        resolve({ ok: false, detail: String(err?.message ?? err) });
        return;
      }
      let out = '';
      const timer = setTimeout(() => child.kill('SIGTERM'), timeoutMs);
      child.stdout.on('data', (d) => (out += d));
      child.stderr.on('data', (d) => (out += d));
      child.on('error', (err) => {
        clearTimeout(timer);
        resolve({ ok: false, detail: String(err?.message ?? err) });
      });
      child.on('close', (code) => {
        clearTimeout(timer);
        resolve({ ok: code === 0, detail: out.trim().slice(0, 300) });
      });
      child.stdin.on('error', () => {});
      child.stdin.end(text);
    });
}
