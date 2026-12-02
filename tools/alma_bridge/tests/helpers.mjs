// Shared test helpers: a mocked Alma HTTP server and a TCP card client.

import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';

import { FRAME_JSON, FrameDecoder, encodeAudio, encodeJson } from '../lib/framing.mjs';

export function tempDir(prefix = 'alma-pager-test-') {
  return fs.mkdtempSync(path.join(os.tmpdir(), prefix));
}

/** Mock Alma API. Mutate `.data` to change what the next poll sees. */
export async function startMockAlma() {
  const mock = {
    data: { threads: [], approvals: [], questions: [], runStatus: {} },
    posts: [],
    down: false,
  };
  const server = http.createServer((req, res) => {
    let body = '';
    req.on('data', (d) => (body += d));
    req.on('end', () => {
      const send = (status, obj) => {
        res.writeHead(status, { 'Content-Type': 'application/json' });
        res.end(JSON.stringify(obj));
      };
      if (mock.down) return send(503, { error: 'down' });
      const url = new URL(req.url, 'http://x');
      const p = url.pathname;
      if (req.method === 'GET' && p === '/api/health') return send(200, { status: 'ok', name: 'Test Mac' });
      if (req.method === 'GET' && p === '/api/threads') return send(200, mock.data.threads);
      if (req.method === 'GET' && p === '/api/handoff/tool-approvals') return send(200, mock.data.approvals);
      if (req.method === 'GET' && p === '/api/handoff/user-questions') return send(200, mock.data.questions);
      const rs = p.match(/^\/api\/threads\/([^/]+)\/run-status$/);
      if (req.method === 'GET' && rs) {
        const r = mock.data.runStatus[decodeURIComponent(rs[1])];
        return r ? send(200, r) : send(404, { error: 'not found' });
      }
      if (req.method === 'POST' && (p === '/api/handoff/tool-approvals' || p === '/api/handoff/user-questions')) {
        const json = JSON.parse(body);
        mock.posts.push({ path: p, body: json });
        const list = p.endsWith('tool-approvals') ? mock.data.approvals : mock.data.questions;
        const known = list.some((i) => i.requestId === json.requestId);
        return known ? send(200, { ok: true }) : send(409, { ok: false });
      }
      send(404, { error: 'not found' });
    });
  });
  await new Promise((r) => server.listen(0, '127.0.0.1', r));
  mock.url = `http://127.0.0.1:${server.address().port}`;
  mock.close = () => new Promise((r) => server.close(r));
  return mock;
}

/** TCP client speaking the card side of the protocol. */
export class CardClient {
  constructor(port) {
    this.port = port;
    this.messages = [];
    this.waiters = [];
    this.closed = false;
    this.decoder = new FrameDecoder();
  }

  connect() {
    return new Promise((resolve, reject) => {
      this.sock = net.connect(this.port, '127.0.0.1', resolve);
      this.sock.on('error', (err) => (this.closed ? null : reject(err)));
      this.sock.on('data', (chunk) => {
        for (const f of this.decoder.push(chunk)) {
          if (f.type !== FRAME_JSON) continue;
          this.messages.push(JSON.parse(f.payload.toString('utf8')));
        }
        this.wake();
      });
      this.sock.on('close', () => {
        this.closed = true;
        this.wake();
      });
    });
  }

  wake() {
    for (const w of [...this.waiters]) w();
  }

  send(obj) {
    this.sock.write(encodeJson(obj));
  }

  sendAudio(buf) {
    this.sock.write(encodeAudio(buf));
  }

  raw(buf) {
    this.sock.write(buf);
  }

  /** Wait for (and consume) the first message matching pred. */
  next(pred = () => true, timeoutMs = 3000) {
    const match = typeof pred === 'string' ? (m) => m.t === pred : pred;
    return new Promise((resolve, reject) => {
      const check = () => {
        const i = this.messages.findIndex(match);
        if (i >= 0) {
          done();
          resolve(this.messages.splice(i, 1)[0]);
        }
      };
      const timer = setTimeout(() => {
        done();
        reject(new Error(`timeout waiting for message; have ${JSON.stringify(this.messages)}`));
      }, timeoutMs);
      const done = () => {
        clearTimeout(timer);
        this.waiters = this.waiters.filter((w) => w !== check);
      };
      this.waiters.push(check);
      check();
    });
  }

  waitClosed(timeoutMs = 3000) {
    return new Promise((resolve, reject) => {
      if (this.closed) return resolve();
      const timer = setTimeout(() => reject(new Error('connection not closed')), timeoutMs);
      const check = () => {
        if (this.closed) {
          clearTimeout(timer);
          this.waiters = this.waiters.filter((w) => w !== check);
          resolve();
        }
      };
      this.waiters.push(check);
    });
  }

  close() {
    this.closed = true;
    this.sock?.destroy();
  }
}

export const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
