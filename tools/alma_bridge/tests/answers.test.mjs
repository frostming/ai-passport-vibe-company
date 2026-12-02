import assert from 'node:assert/strict';
import { test } from 'node:test';

import { ANSWER_REASONS, AnswerError, mapAnswers } from '../lib/answers.mjs';

const longLabel = '可以，开干 (Recommended) ' + '这是一个非常长的选项标签'.repeat(5);
const item = {
  requestId: 'r1',
  questions: [
    { header: 'A', question: 'single', multiSelect: false, allowCustomAnswer: true, options: [{ label: longLabel }, { label: '不要' }] },
    { header: 'B', question: 'multi', multiSelect: true, options: [{ label: 'x' }, { label: 'y' }, { label: 'z' }] },
    { header: 'C', question: 'no custom', allowCustomAnswer: false, options: [{ label: 'only' }] },
  ],
};
const voice = new Map([[7, '  用语音说的答案 ']]);
const lookup = (seq) => voice.get(seq);

const reason = (fn) => {
  try {
    fn();
  } catch (err) {
    assert.ok(err instanceof AnswerError);
    return err.reason;
  }
  assert.fail('expected AnswerError');
};

test('maps indexes to original untruncated labels', () => {
  const r = mapAnswers(item, [{ sel: [0] }, { sel: [2, 0] }, { sel: [0] }], lookup);
  assert.deepEqual(r, { action: 'accept', answers: [{ selected: [longLabel] }, { selected: ['z', 'x'] }, { selected: ['only'] }] });
});

test('maps a voice seq to the stored ASR text', () => {
  const r = mapAnswers(item, [{ seq: 7 }, { sel: [1] }, { sel: [] }], lookup);
  assert.deepEqual(r.answers, [{ selected: ['用语音说的答案'] }, { selected: ['y'] }, { selected: [] }]);
});

test('multi-select can combine options and a voice answer', () => {
  const r = mapAnswers(item, [{ sel: [1] }, { sel: [0, 1], seq: 7 }], lookup);
  assert.deepEqual(r.answers[1], { selected: ['x', 'y', '用语音说的答案'] });
});

test('questions the card did not show are answered blank', () => {
  const r = mapAnswers(item, [{ sel: [1] }], lookup);
  assert.deepEqual(r.answers, [{ selected: ['不要'] }, { selected: [] }, { selected: [] }]);
});

test('rejects invalid answers with short Chinese reasons', () => {
  assert.equal(reason(() => mapAnswers(item, [{ sel: [5] }], lookup)), ANSWER_REASONS.badOption);
  assert.equal(reason(() => mapAnswers(item, [{ sel: [-1] }], lookup)), ANSWER_REASONS.badOption);
  assert.equal(reason(() => mapAnswers(item, [{ sel: ['0'] }], lookup)), ANSWER_REASONS.badOption);
  assert.equal(reason(() => mapAnswers(item, [{ sel: [0, 1] }], lookup)), ANSWER_REASONS.singleOnly);
  assert.equal(reason(() => mapAnswers(item, [{ seq: 99 }], lookup)), ANSWER_REASONS.noVoice);
  assert.equal(reason(() => mapAnswers(item, [{ sel: [0] }, { sel: [0] }, { seq: 7 }], lookup)), ANSWER_REASONS.noCustom);
  assert.equal(reason(() => mapAnswers(item, [], lookup)), ANSWER_REASONS.badFormat);
  assert.equal(reason(() => mapAnswers(item, [{}, {}, {}, {}], lookup)), ANSWER_REASONS.badFormat);
  assert.equal(reason(() => mapAnswers(item, [{}], lookup)), ANSWER_REASONS.badFormat);
  assert.equal(reason(() => mapAnswers(item, 'x', lookup)), ANSWER_REASONS.badFormat);
});

test('duplicate indexes are collapsed', () => {
  const r = mapAnswers(item, [{ sel: [1, 1] }], lookup);
  assert.deepEqual(r.answers[0], { selected: ['不要'] });
});
