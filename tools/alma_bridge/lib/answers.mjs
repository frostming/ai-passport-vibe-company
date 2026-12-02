// Map a device "answer" message onto the Alma user-question response body.

export class AnswerError extends Error {
  constructor(reason) {
    super(reason);
    this.name = 'AnswerError';
    this.reason = reason; // short Chinese text shown on the card
  }
}

const R = Object.freeze({
  badFormat: '\u7b54\u6848\u683c\u5f0f\u9519\u8bef',
  badOption: '\u9009\u9879\u65e0\u6548',
  singleOnly: '\u6b64\u9898\u53ea\u80fd\u5355\u9009',
  noVoice: '\u8bed\u97f3\u7b54\u6848\u5df2\u5931\u6548',
  noCustom: '\u6b64\u9898\u4e0d\u652f\u6301\u81ea\u5b9a\u4e49\u56de\u7b54',
});
export const ANSWER_REASONS = R;

/**
 * @param item    original Alma question item (untruncated labels)
 * @param answers device answers: [{sel:[i,...]} | {seq:n} | {sel, seq}]
 * @param lookupVoice (seq:number) => string | undefined
 * @returns {{action:'accept', answers:[{selected:string[]}]}}
 */
export function mapAnswers(item, answers, lookupVoice) {
  const questions = Array.isArray(item?.questions) ? item.questions : [];
  if (!Array.isArray(answers) || answers.length === 0 || answers.length > questions.length) {
    throw new AnswerError(R.badFormat);
  }
  const out = questions.map((q, qi) => {
    const a = answers[qi];
    // Questions the card never showed (beyond the first four) stay blank.
    if (a === undefined) return { selected: [] };
    if (!a || typeof a !== 'object') throw new AnswerError(R.badFormat);
    const options = Array.isArray(q?.options) ? q.options : [];
    const selected = [];
    if (a.sel !== undefined) {
      if (!Array.isArray(a.sel)) throw new AnswerError(R.badFormat);
      const unique = [...new Set(a.sel)];
      for (const idx of unique) {
        if (!Number.isInteger(idx) || idx < 0 || idx >= options.length) throw new AnswerError(R.badOption);
        const opt = options[idx];
        selected.push(typeof opt === 'string' ? opt : String(opt?.label ?? ''));
      }
    }
    if (a.seq !== undefined) {
      if (q?.allowCustomAnswer === false) throw new AnswerError(R.noCustom);
      if (!Number.isInteger(a.seq) || a.seq < 0) throw new AnswerError(R.badFormat);
      const text = lookupVoice(a.seq);
      if (typeof text !== 'string' || !text.trim()) throw new AnswerError(R.noVoice);
      selected.push(text.trim());
    }
    if (a.sel === undefined && a.seq === undefined) throw new AnswerError(R.badFormat);
    if (q?.multiSelect !== true && selected.length > 1) throw new AnswerError(R.singleOnly);
    return { selected };
  });
  return { action: 'accept', answers: out };
}
