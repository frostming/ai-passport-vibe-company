// Multi-source aggregator for the pager bridge. Combines one or more backends
// (currently Alma and T3 Code) behind the single client interface that Bridge
// expects, routing answers, run-status queries, and voice thread sends back to
// the backend that owns each id.

import { AlmaHttpError } from './alma_client.mjs';

export class MultiBackend {
  /**
   * @param opts.backends  Array of backend descriptors:
   *   {
   *     name: 'alma' | 't3',
   *     client: { snapshot?(), listThreads?(), toolApprovals?(), userQuestions?(),
   *               runStatus(id), answerApproval(id, action), answerQuestion(id, body),
   *               health?(), sendMessage?(id, text), close?() },
   *     sendToThread?: async (threadId, text) => { ok, detail },
   *   }
   * @param opts.log       logger ({ info, warn, debug })
   */
  constructor({ backends, log = { info() {}, warn() {}, debug() {} } }) {
    this.backends = backends;
    this.log = log;
    this.reachable = new Map(backends.map((b) => [b.name, null])); // null = unseen
    this.lastSnap = new Map(); // name -> { threads, approvals, questions }
    this.threadOwner = new Map(); // threadId -> backend
    this.requestOwner = new Map(); // requestId -> backend
    this.showTag = backends.length > 1;
  }

  async close() {
    await Promise.all(this.backends.map((b) => b.client.close?.().catch(() => {})));
  }

  async health() {
    for (const b of this.backends) {
      if (typeof b.client.health !== 'function') continue;
      try {
        const h = await b.client.health();
        if (h?.name) return h;
      } catch {
        // try next backend
      }
    }
    throw new Error('no backend reachable for health');
  }

  async pollOne(b) {
    if (typeof b.client.snapshot === 'function') return b.client.snapshot();
    const [threads, approvals, questions] = await Promise.all([
      b.client.listThreads(),
      b.client.toolApprovals(),
      b.client.userQuestions(),
    ]);
    return { threads, approvals, questions };
  }

  /**
   * Poll every configured backend in parallel. Succeeds as long as at least
   * one backend is reachable; offline backends keep their last known pending
   * items while their running threads are not counted as active. Throws only
   * when *every* backend is unreachable.
   */
  async snapshot() {
    const results = await Promise.all(
      this.backends.map(async (b) => {
        try {
          const snap = await this.pollOne(b);
          if (this.reachable.get(b.name) !== true) this.log.info(`${b.label ?? b.name} is reachable`);
          this.reachable.set(b.name, true);
          this.lastSnap.set(b.name, snap);
          return { b, ok: true, snap };
        } catch (err) {
          if (this.reachable.get(b.name) !== false) this.log.warn(`${b.label ?? b.name} unreachable: ${err.message}`);
          this.reachable.set(b.name, false);
          return { b, ok: false, err };
        }
      }),
    );

    const anyOk = results.some((r) => r.ok);
    if (!anyOk) {
      const msg = results.map((r) => `${r.b.label ?? r.b.name}: ${r.err?.message ?? 'unreachable'}`).join('; ');
      throw new Error(msg || 'all backends unreachable');
    }

    const threads = [];
    const approvals = [];
    const questions = [];

    for (const r of results) {
      const snap = r.ok ? r.snap : this.lastSnap.get(r.b.name);
      if (!snap) continue;
      const prefix = this.showTag && r.b.tag ? `[${r.b.tag}] ` : '';

      for (const t of snap.threads ?? []) {
        if (!t || typeof t.id !== 'string') continue;
        this.threadOwner.set(t.id, r.b);
        const title = typeof t.title === 'string' && t.title ? t.title : (r.b.label ?? r.b.name);
        threads.push({
          ...t,
          // If this backend is currently unreachable, keep the thread entry
          // without flipping isGenerating true -> false spuriously.
          title: prefix && !title.startsWith(prefix) ? `${prefix}${title}` : title,
        });
      }
      for (const a of snap.approvals ?? []) {
        if (!a || typeof a.requestId !== 'string') continue;
        this.requestOwner.set(a.requestId, r.b);
        approvals.push(a);
      }
      for (const q of snap.questions ?? []) {
        if (!q || typeof q.requestId !== 'string') continue;
        this.requestOwner.set(q.requestId, r.b);
        questions.push(q);
      }
    }

    return { threads, approvals, questions };
  }

  ownerForRequest(id) {
    const owner = this.requestOwner.get(id);
    if (owner) return owner;
    if (this.backends.length === 1) return this.backends[0];
    return null;
  }

  ownerForThread(id) {
    const owner = this.threadOwner.get(id);
    if (owner) return owner;
    if (this.backends.length === 1) return this.backends[0];
    return null;
  }

  async runStatus(threadId) {
    const owner = this.ownerForThread(threadId);
    if (!owner) throw new AlmaHttpError(404, 'unknown thread');
    return owner.client.runStatus(threadId);
  }

  async answerApproval(requestId, action) {
    const owner = this.ownerForRequest(requestId);
    if (!owner) throw new AlmaHttpError(409, 'unknown request');
    return owner.client.answerApproval(requestId, action);
  }

  async answerQuestion(requestId, response) {
    const owner = this.ownerForRequest(requestId);
    if (!owner) throw new AlmaHttpError(409, 'unknown request');
    return owner.client.answerQuestion(requestId, response);
  }

  async sendToThread(threadId, text) {
    const owner = this.ownerForThread(threadId);
    if (!owner) return { ok: false, detail: `unknown thread ${threadId}` };
    if (typeof owner.sendToThread === 'function') return owner.sendToThread(threadId, text);
    if (typeof owner.client.sendMessage === 'function') return owner.client.sendMessage(threadId, text);
    return { ok: false, detail: `backend ${owner.name} does not support sending messages` };
  }
}
