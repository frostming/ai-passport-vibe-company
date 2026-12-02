import assert from 'node:assert/strict';
import { test } from 'node:test';

import {
  ELLIPSIS,
  LIMITS,
  buildApprovalMessage,
  buildDoneMessage,
  buildQuestionMessage,
  jsonBytes,
  redact,
  sanitize,
  truncate,
} from '../lib/sanitize.mjs';

const cps = (s) => Array.from(s).length;

test('truncates CJK by code points with an ellipsis inside the limit', () => {
  const s = '一二三四五六七八九十';
  assert.equal(truncate(s, 10), s);
  assert.equal(truncate(s, 5), `一二三四${ELLIPSIS}`);
  assert.equal(cps(truncate(s, 5)), 5);
  assert.equal(truncate('abc', 1), ELLIPSIS);
});

test('removes emoji, non-BMP characters, and control characters', () => {
  assert.equal(sanitize('装好了 ✅ 🎉 done\u0007 ❤️ 👨‍👩‍👧 ok 𠀀', 100), '装好了 done ok');
  assert.equal(sanitize('a\u200bb\ufeffc', 100), 'abc');
});

test('strips Markdown syntax but keeps the text', () => {
  const md = [
    '# 标题',
    '',
    '**加粗** and *斜体* and `code` and ~~删除~~',
    '- 列表一',
    '1. 第一',
    '> 引用',
    '[链接](https://example.com) ![图](x.png)',
    '| a | b |',
    '|---|---|',
    '```js',
    'let x = 1;',
    '```',
    '---',
    'snake_case_name stays',
  ].join('\n');
  assert.equal(
    sanitize(md, 500),
    '标题 加粗 and 斜体 and code and 删除 列表一 1. 第一 引用 链接 图 a b let x = 1; snake_case_name stays',
  );
});

test('collapses whitespace including full-width spaces and newlines', () => {
  assert.equal(sanitize('  a\n\n\tb\u3000\u3000c  ', 50), 'a b c');
});

test('approval message: best-effort fields from a bash request', () => {
  const item = {
    requestId: 'tool-approval-1',
    source: 'bash',
    title: 'Allow Bash Command?',
    message: 'rm -rf build\nThis command may modify files.',
    type: 'danger',
    threadId: 't1',
    metadata: { command: 'rm -rf build', riskLevel: 'high' },
  };
  const m = buildApprovalMessage(item, '整理项目');
  assert.deepEqual(m, { t: 'approval', id: 'tool-approval-1', thread: 't1', title: '整理项目', tool: 'Bash', detail: '高风险: rm -rf build' });
});

test('approval message: unknown shape falls back gracefully', () => {
  const m = buildApprovalMessage({ requestId: 'x', threadId: 't', toolName: 'Write', input: { file_path: '/a' } }, '');
  assert.equal(m.tool, 'Write');
  assert.equal(m.detail, '{"file_path":"/a"}');
  assert.equal(m.title, 'Alma');
});

test('question message: limits counts and lengths, keeps custom flag', () => {
  const q = (n) => ({
    header: `很长的问题标题第${n}个超过十二`,
    question: '问'.repeat(300),
    multiSelect: n === 1,
    allowCustomAnswer: n !== 2,
    options: Array.from({ length: 9 }, (_, i) => ({ label: `选项${i} ${'长'.repeat(40)}`, description: 'd' })),
  });
  const item = { requestId: 'r', threadId: 't', questions: [q(0), q(1), q(2), q(3), q(4), q(5)] };
  const m = buildQuestionMessage(item, '线程');
  assert.equal(m.qs.length, 4);
  assert.ok(jsonBytes(m) <= 4096, `size ${jsonBytes(m)}`);
  for (const [i, qq] of m.qs.entries()) {
    assert.equal(qq.opts.length, 6);
    assert.ok(cps(qq.h) <= LIMITS.header);
    assert.ok(cps(qq.q) <= LIMITS.question);
    for (const o of qq.opts) assert.ok(cps(o) <= LIMITS.option);
    assert.equal(qq.multi, i === 1);
    assert.equal(qq.custom, i !== 2);
  }
  assert.ok(m.qs[0].opts[0].startsWith('选项0'));
});

test('question message within limits is not shortened', () => {
  const item = {
    requestId: 'user-question-1',
    threadId: 'mx',
    questions: [{ header: '方案', question: '用哪个方案？', multiSelect: false, allowCustomAnswer: true, options: [{ label: '可以，开干 (Recommended)' }, { label: '再想想' }] }],
  };
  assert.deepEqual(buildQuestionMessage(item, 'T'), {
    t: 'question',
    id: 'user-question-1',
    thread: 'mx',
    title: 'T',
    qs: [{ h: '方案', q: '用哪个方案？', multi: false, custom: true, opts: ['可以，开干 (Recommended)', '再想想'] }],
  });
});

test('done message trims markdown reply to 160 code points', () => {
  const m = buildDoneMessage({ threadId: 't', title: 'x'.repeat(50), text: '**结果**：' + '好'.repeat(400), err: false });
  assert.equal(cps(m.title), 32);
  assert.equal(cps(m.text), 160);
  assert.ok(m.text.startsWith('结果：'));
  assert.equal(m.err, false);
});

test('redact never shows a whole token', () => {
  assert.equal(redact('0123456789abcdef0123456789abcdef'), `0123${ELLIPSIS}(32)`);
  assert.equal(redact(''), '(none)');
});
