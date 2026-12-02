// Pure diff engine: feed it successive Alma snapshots and it reports what the
// card needs to hear about. No I/O here so it can be unit-tested directly.

export class AlmaState {
  constructor({ includeSubagents = false } = {}) {
    this.includeSubagents = includeSubagents;
    this.initialized = false;
    this.reachable = false;
    this.threads = new Map(); // id -> {title, generating}
    this.approvals = new Map(); // requestId -> item
    this.questions = new Map(); // requestId -> item
  }

  isTracked(thread) {
    return this.includeSubagents || !thread.parentThreadId;
  }

  get runningCount() {
    let n = 0;
    for (const t of this.threads.values()) if (t.generating) n += 1;
    return n;
  }

  get pendingCount() {
    return this.approvals.size + this.questions.size;
  }

  status() {
    return { t: 'status', running: this.runningCount, pending: this.pendingCount, alma: this.reachable };
  }

  threadTitle(id) {
    return this.threads.get(id)?.title ?? '';
  }

  /** Alma could not be reached: keep the last known items, report the flag. */
  markUnreachable() {
    const changed = this.reachable;
    this.reachable = false;
    return { statusChanged: changed, added: [], gone: [], finished: [] };
  }

  /**
   * Apply a full snapshot. Returns:
   *   added:    [{kind:'approval'|'question', item}]
   *   gone:     [requestId]
   *   finished: [threadId] whose isGenerating went true -> false
   *   statusChanged: boolean
   */
  update({ threads, approvals, questions }) {
    const before = JSON.stringify(this.status());
    const added = [];
    const gone = [];
    const finished = [];

    const nextThreads = new Map();
    for (const t of threads ?? []) {
      if (!t || typeof t.id !== 'string' || !this.isTracked(t)) continue;
      const generating = t.isGenerating === true;
      nextThreads.set(t.id, { title: typeof t.title === 'string' ? t.title : '', generating });
      const prev = this.threads.get(t.id);
      if (this.initialized && prev?.generating && !generating) finished.push(t.id);
    }
    this.threads = nextThreads;

    const diffItems = (map, items, kind) => {
      const next = new Map();
      for (const item of items ?? []) {
        if (!item || typeof item.requestId !== 'string' || !item.requestId) continue;
        next.set(item.requestId, item);
        if (!map.has(item.requestId)) added.push({ kind, item });
      }
      for (const id of map.keys()) if (!next.has(id)) gone.push(id);
      return next;
    };
    this.approvals = diffItems(this.approvals, approvals, 'approval');
    this.questions = diffItems(this.questions, questions, 'question');

    this.initialized = true;
    this.reachable = true;
    const statusChanged = JSON.stringify(this.status()) !== before;
    return { added, gone, finished, statusChanged };
  }

  /** Pending items in a stable order for the post-welcome replay. */
  pendingItems() {
    return [
      ...[...this.approvals.values()].map((item) => ({ kind: 'approval', item })),
      ...[...this.questions.values()].map((item) => ({ kind: 'question', item })),
    ];
  }
}

/** Decide whether a run-status reply means the turn ended with an error. */
export function interpretRunStatus(rs) {
  const state = typeof rs?.state === 'string' ? rs.state : '';
  const errorText = typeof rs?.error === 'string' ? rs.error : '';
  const reply = typeof rs?.reply?.text === 'string' ? rs.reply.text : '';
  const err = state === 'error' || state === 'failed' || Boolean(errorText);
  let text = err ? errorText || reply : reply;
  if (!text && state === 'stopped') text = '\u5df2\u505c\u6b62';
  if (!text && err) text = '\u51fa\u9519\u4e86';
  return { busy: rs?.busy === true, err, text, state };
}
