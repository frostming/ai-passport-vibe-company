import assert from 'node:assert/strict';
import { test } from 'node:test';

import { AlmaState, interpretRunStatus } from '../lib/state.mjs';

const thread = (id, isGenerating, extra = {}) => ({ id, title: `T-${id}`, isGenerating, parentThreadId: null, ...extra });
const q = (id) => ({ requestId: id, threadId: 't1', questions: [] });
const a = (id) => ({ requestId: id, threadId: 't1', source: 'bash' });

test('first snapshot is a baseline: items are added, nothing finishes', () => {
  const s = new AlmaState();
  const d = s.update({ threads: [thread('t1', false), thread('t2', true)], approvals: [a('a1')], questions: [q('q1')] });
  assert.deepEqual(d.added.map((x) => [x.kind, x.item.requestId]), [['approval', 'a1'], ['question', 'q1']]);
  assert.deepEqual(d.finished, []);
  assert.equal(d.statusChanged, true);
  assert.deepEqual(s.status(), { t: 'status', running: 1, pending: 2, alma: true });
});

test('reports new and gone items', () => {
  const s = new AlmaState();
  s.update({ threads: [], approvals: [a('a1')], questions: [q('q1')] });
  const d = s.update({ threads: [], approvals: [a('a2')], questions: [q('q1')] });
  assert.deepEqual(d.added.map((x) => x.item.requestId), ['a2']);
  assert.deepEqual(d.gone, ['a1']);
  assert.equal(d.statusChanged, false); // pending count unchanged
});

test('isGenerating true -> false is a finished turn', () => {
  const s = new AlmaState();
  s.update({ threads: [thread('t1', true), thread('t2', false)] });
  let d = s.update({ threads: [thread('t1', true), thread('t2', true)] });
  assert.deepEqual(d.finished, []);
  assert.equal(d.statusChanged, true);
  d = s.update({ threads: [thread('t1', false), thread('t2', true)] });
  assert.deepEqual(d.finished, ['t1']);
  d = s.update({ threads: [thread('t1', false), thread('t2', false)] });
  assert.deepEqual(d.finished, ['t2']);
  d = s.update({ threads: [thread('t1', false), thread('t2', false)] });
  assert.deepEqual(d.finished, []);
  assert.equal(d.statusChanged, false);
});

test('subagent threads are ignored unless enabled', () => {
  const sub = (g) => thread('s1', g, { parentThreadId: 'p' });
  const s = new AlmaState();
  s.update({ threads: [sub(true)] });
  assert.equal(s.runningCount, 0);
  assert.deepEqual(s.update({ threads: [sub(false)] }).finished, []);
  const all = new AlmaState({ includeSubagents: true });
  all.update({ threads: [sub(true)] });
  assert.deepEqual(all.update({ threads: [sub(false)] }).finished, ['s1']);
});

test('unreachable keeps items and flips the alma flag once', () => {
  const s = new AlmaState();
  s.update({ threads: [], approvals: [a('a1')] });
  assert.equal(s.markUnreachable().statusChanged, true);
  assert.equal(s.markUnreachable().statusChanged, false);
  assert.deepEqual(s.status(), { t: 'status', running: 0, pending: 1, alma: false });
  const d = s.update({ threads: [], approvals: [a('a1')] });
  assert.equal(d.statusChanged, true);
  assert.deepEqual(d.added, []);
});

test('malformed entries are skipped', () => {
  const s = new AlmaState();
  const d = s.update({ threads: [null, { title: 'x' }], approvals: [{}, null, { requestId: '' }], questions: [42] });
  assert.deepEqual(d.added, []);
  assert.equal(s.threads.size, 0);
});

test('interprets run-status for done/error/stopped', () => {
  assert.deepEqual(interpretRunStatus({ state: 'done', busy: false, reply: { text: 'hi' } }), { busy: false, err: false, text: 'hi', state: 'done' });
  assert.deepEqual(interpretRunStatus({ state: 'error', error: 'API Error: 403', reply: { text: 'old' } }), { busy: false, err: true, text: 'API Error: 403', state: 'error' });
  assert.equal(interpretRunStatus({ state: 'error' }).text, '出错了');
  assert.equal(interpretRunStatus({ state: 'stopped' }).text, '已停止');
  assert.equal(interpretRunStatus({ state: 'running', busy: true }).busy, true);
});
