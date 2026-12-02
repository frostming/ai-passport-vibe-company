// Text sanitizing for the card's small screen and limited font, plus builders
// that turn Alma items into protocol messages that fit one JSON frame.

import { MAX_JSON_LEN } from './framing.mjs';

export const LIMITS = Object.freeze({
  title: 32,
  tool: 32,
  detail: 200,
  question: 160,
  option: 32,
  header: 12,
  done: 160,
  asr: 200,
});
export const MAX_QUESTIONS = 4;
export const MAX_OPTIONS = 6;
export const ELLIPSIS = '\u2026';

const CONTROL_RE = /[\u0000-\u001f\u007f-\u009f]/g;
const NON_BMP_RE = /[\u{10000}-\u{10ffff}]/gu;
const LONE_SURROGATE_RE = /[\ud800-\udfff]/g;
const EMOJI_RE = /\p{Extended_Pictographic}/gu;
// Variation selectors, zero-width joiner/space, keycap combiner, BOM, bidi marks.
const INVISIBLE_RE = /[\ufe00-\ufe0f\u200b-\u200f\u2028-\u202e\u2060-\u2064\u20e3\ufeff]/g;

export function stripMarkdown(input) {
  let s = String(input ?? '');
  s = s.replace(/\r\n?/g, '\n');
  // Fenced code blocks: keep the code, drop the fences and language tag.
  s = s.replace(/^\s*(```|~~~)[^\n]*$/gm, '');
  // Images and links: keep the visible text.
  s = s.replace(/!\[([^\]]*)\]\([^)]*\)/g, '$1');
  s = s.replace(/\[([^\]]+)\]\([^)]*\)/g, '$1');
  s = s.replace(/\[([^\]]+)\]\[[^\]]*\]/g, '$1');
  // Autolinks and HTML tags.
  s = s.replace(/<(https?:\/\/[^>\s]+)>/g, '$1');
  s = s.replace(/<\/?[A-Za-z][A-Za-z0-9-]*(\s[^<>]*)?\/?>/g, ' ');
  // Line-level syntax: headings, quotes, list markers, rules, table separators.
  s = s.replace(/^[ \t]*#{1,6}[ \t]+/gm, '');
  s = s.replace(/^[ \t]*(>[ \t]?)+/gm, '');
  s = s.replace(/^[ \t]*([-*_])([ \t]*\1){2,}[ \t]*$/gm, '');
  s = s.replace(/^[ \t]*\|?[ \t:|-]*-[ \t:|-]*\|?[ \t]*$/gm, '');
  s = s.replace(/^[ \t]*[-*+][ \t]+(\[[ xX]\][ \t]+)?/gm, '');
  s = s.replace(/^[ \t]*(\d+)[.)][ \t]+/gm, '$1. ');
  // Emphasis and inline code.
  s = s.replace(/(\*\*|__)(?=\S)([\s\S]*?\S)\1/g, '$2');
  s = s.replace(/(^|[^\w*])\*(?=\S)([^*\n]*?\S)\*(?!\w)/g, '$1$2');
  s = s.replace(/(^|[^\w])_(?=\S)([^_\n]*?\S)_(?!\w)/g, '$1$2');
  s = s.replace(/~~(?=\S)([\s\S]*?\S)~~/g, '$1');
  s = s.replace(/`+([^`]*)`+/g, '$1');
  // Table pipes become spacing.
  s = s.replace(/[ \t]*\|[ \t]*/g, ' ');
  return s;
}

export function cleanChars(input) {
  return String(input ?? '')
    .replace(NON_BMP_RE, '')
    .replace(LONE_SURROGATE_RE, '')
    .replace(EMOJI_RE, '')
    .replace(INVISIBLE_RE, '')
    .replace(/[\t\n\r\v\f]/g, ' ')
    .replace(CONTROL_RE, '');
}

export function collapseWhitespace(input) {
  return String(input ?? '').replace(/[\s\u3000]+/gu, ' ').trim();
}

/** Truncate by Unicode code points; the ellipsis counts toward the limit. */
export function truncate(input, max) {
  const chars = Array.from(String(input ?? ''));
  if (chars.length <= max) return chars.join('');
  if (max <= 0) return '';
  if (max === 1) return ELLIPSIS;
  return chars.slice(0, max - 1).join('').trimEnd() + ELLIPSIS;
}

export function sanitize(input, max) {
  return truncate(collapseWhitespace(cleanChars(stripMarkdown(input))), max);
}

export function jsonBytes(obj) {
  return Buffer.byteLength(JSON.stringify(obj), 'utf8');
}

function firstString(...values) {
  for (const v of values) {
    if (typeof v === 'string' && v.trim()) return v;
  }
  return '';
}

/** Best-effort tool name for an Alma tool-approval item (schema not fixed). */
export function approvalToolName(item) {
  const md = item?.metadata && typeof item.metadata === 'object' ? item.metadata : {};
  const named = firstString(md.toolName, item?.toolName, item?.tool?.name, item?.tool, md.kind, item?.name);
  if (named) return named;
  if (item?.source === 'bash') return 'Bash';
  return firstString(item?.source, item?.title, 'Tool');
}

/** Best-effort detail text for an Alma tool-approval item. */
export function approvalDetail(item) {
  const md = item?.metadata && typeof item.metadata === 'object' ? item.metadata : {};
  let detail = firstString(md.command, item?.command, item?.message, md.description, item?.description);
  if (!detail) {
    const input = item?.input ?? item?.toolInput ?? item?.args ?? md.input;
    if (input !== undefined) {
      try {
        detail = typeof input === 'string' ? input : JSON.stringify(input);
      } catch {
        detail = '';
      }
    }
  }
  if (!detail) detail = firstString(item?.title);
  const danger = item?.type === 'danger' || md.riskLevel === 'high';
  return danger ? `\u9ad8\u98ce\u9669: ${detail}` : detail;
}

function fitByScale(build) {
  for (const scale of [1, 0.75, 0.5, 0.35, 0.25, 0.15, 0.1, 0]) {
    const msg = build(scale);
    if (jsonBytes(msg) <= MAX_JSON_LEN) return msg;
  }
  throw new Error('message cannot fit in one frame');
}

const scaled = (limit, scale) => Math.max(scale === 0 ? 1 : 4, Math.floor(limit * scale));

export function buildApprovalMessage(item, threadTitle) {
  return fitByScale((scale) => ({
    t: 'approval',
    id: String(item.requestId),
    thread: String(item.threadId ?? ''),
    title: sanitize(firstString(threadTitle, item.title, 'Alma'), LIMITS.title),
    tool: sanitize(approvalToolName(item), LIMITS.tool),
    detail: sanitize(approvalDetail(item), scaled(LIMITS.detail, scale)),
  }));
}

export function buildQuestionMessage(item, threadTitle) {
  const questions = Array.isArray(item.questions) ? item.questions.slice(0, MAX_QUESTIONS) : [];
  return fitByScale((scale) => ({
    t: 'question',
    id: String(item.requestId),
    thread: String(item.threadId ?? ''),
    title: sanitize(firstString(threadTitle, 'Alma'), LIMITS.title),
    qs: questions.map((q) => ({
      h: sanitize(q?.header ?? '', LIMITS.header),
      q: sanitize(q?.question ?? '', scaled(LIMITS.question, scale)),
      multi: q?.multiSelect === true,
      custom: q?.allowCustomAnswer !== false,
      opts: (Array.isArray(q?.options) ? q.options : [])
        .slice(0, MAX_OPTIONS)
        .map((o) => sanitize(typeof o === 'string' ? o : o?.label ?? '', scaled(LIMITS.option, Math.max(scale, 0.35)))),
    })),
  }));
}

export function buildDoneMessage({ threadId, title, text, err }) {
  return fitByScale((scale) => ({
    t: 'done',
    thread: String(threadId),
    title: sanitize(firstString(title, 'Alma'), LIMITS.title),
    text: sanitize(text ?? '', scaled(LIMITS.done, scale)),
    err: err === true,
  }));
}

export function buildAsrMessage(seq, result) {
  if (result.ok) return { t: 'asr', seq, ok: true, text: sanitize(result.text, LIMITS.asr) };
  return { t: 'asr', seq, ok: false, err: sanitize(result.err, LIMITS.detail) };
}

/** Show at most the first few characters of a secret in logs. */
export function redact(secret) {
  const s = String(secret ?? '');
  if (!s) return '(none)';
  return `${s.slice(0, 4)}\u2026(${s.length})`;
}
