// Cross-session evidence: other sessions from the same workspace, bounded and labelled.
// Scope stays an evidence boundary: this module only selects and serializes, it never
// decides the audit window or claims coverage of the sessions it reads.
import { serializeConversation } from './conversation.js';

const HOUR = 3600000;

/** Defaults chosen so the feature is useful without flooding the audit prompt. */
export const DEFAULT_CROSS_SESSION = Object.freeze({
  enabled: true,
  windowHours: 24,
  maxSessions: 5,
  maxBytes: 4 * 1024 * 1024,
});

/** Accepted ranges for the configurable fields; out-of-range values are clamped. */
export const CROSS_SESSION_LIMITS = Object.freeze({
  windowHours: Object.freeze([1, 168]),
  maxSessions: Object.freeze([1, 20]),
  maxBytes: Object.freeze([64 * 1024, 16 * 1024 * 1024]),
});

function clampInteger(value, fallback, [min, max]) {
  return Number.isSafeInteger(value) ? Math.min(max, Math.max(min, value)) : fallback;
}

/**
 * Resolve one stored cross-session config into complete settings.
 * @param value - raw stored value; missing or malformed fields fall back to defaults.
 * @returns normalized `{enabled, windowHours, maxSessions, maxBytes}`.
 */
export function normalizeCrossSession(value) {
  const raw = value !== null && typeof value === 'object' ? value : {};
  return {
    enabled: raw.enabled !== false,
    windowHours: clampInteger(raw.windowHours, DEFAULT_CROSS_SESSION.windowHours,
      CROSS_SESSION_LIMITS.windowHours),
    maxSessions: clampInteger(raw.maxSessions, DEFAULT_CROSS_SESSION.maxSessions,
      CROSS_SESSION_LIMITS.maxSessions),
    maxBytes: clampInteger(raw.maxBytes, DEFAULT_CROSS_SESSION.maxBytes,
      CROSS_SESSION_LIMITS.maxBytes),
  };
}

/**
 * Select other sessions from the same workspace that fall inside the time window.
 * The corpus is newest-first, so the result keeps that order and slices the cap.
 * Subagent children are skipped: their work belongs to the parent session.
 * @param records - `sessionQuery.listSessions()` records.
 * @param options - workspace directory, excluded (primary) id, clock and limits.
 * @returns selected session headers, newest first.
 */
export function selectCrossSessions(records, { cwd, excludeId, now = Date.now(),
  windowHours, maxSessions }) {
  const cutoff = now - windowHours * HOUR;
  const selected = [];
  for (const record of records) {
    const header = record?.header;
    if (!header || typeof header.id !== 'string' || header.id === excludeId) continue;
    if (header.cwd !== cwd) continue;
    if (header.origin === 'subagent' || (header.delegationDepth ?? 0) > 0) continue;
    if (!Number.isFinite(header.createdAt) || header.createdAt < cutoff) continue;
    selected.push(header);
    if (selected.length >= maxSessions) break;
  }
  return selected;
}

/**
 * Serialize selected sessions as labelled JSONL blocks with byte budgets.
 * Each session keeps its newest events when it does not fit, so the closing state
 * survives truncation; the header line records how many events were dropped.
 * @param sessions - `[{id, createdAt, events}]` in newest-first order.
 * @param options - total byte budget for the whole cross-session section.
 * @returns `{text, included}` where `included` is the manifest recorded in the basis.
 */
export function serializeCrossSessions(sessions, { maxBytes }) {
  const included = [];
  const blocks = [];
  const HEADER_RESERVE = 512;
  let used = 0;
  for (const [position, session] of sessions.entries()) {
    const remaining = maxBytes - used;
    const reserve = Math.min(HEADER_RESERVE, Math.floor(remaining / 2));
    if (remaining <= reserve) break;
    const remainingSessions = sessions.length - position;
    const perSession = Math.min(remaining - reserve,
      Math.floor(remaining / remainingSessions));
    const lines = serializeConversation(session.events ?? []).split('\n').filter(Boolean);
    const kept = [];
    let bytes = 0;
    for (let index = lines.length - 1; index >= 0; index -= 1) {
      const size = Buffer.byteLength(lines[index]) + 1;
      if (bytes + size > perSession) break;
      kept.push(lines[index]);
      bytes += size;
    }
    kept.reverse();
    const header = JSON.stringify({ type: 'cross-session/header', session: session.id,
      createdAt: session.createdAt, totalEvents: lines.length, includedEvents: kept.length,
      truncated: kept.length < lines.length });
    const headerBytes = Buffer.byteLength(header) + 1;
    if (used + headerBytes + bytes > maxBytes) break;
    blocks.push(header, ...kept);
    used += headerBytes + bytes;
    included.push({ id: session.id, createdAt: session.createdAt, totalEvents: lines.length,
      includedEvents: kept.length, bytes: headerBytes + bytes,
      truncated: kept.length < lines.length });
  }
  return { text: blocks.join('\n'), included };
}

/**
 * Human-readable provenance line for the snapshot prompt and audit scope.
 * @param included - manifest returned by {@link serializeCrossSessions}.
 * @returns one sentence stating the source, order and truncation of cross-session evidence.
 */
export function describeCrossSessions(included) {
  if (!included?.length) return '';
  const sessions = included.map(entry => {
    if (entry.error) return `${entry.id}（读取失败：${entry.error}）`;
    const state = entry.truncated ?
      `仅保留最近 ${entry.includedEvents}/${entry.totalEvents} 条` : `${entry.totalEvents} 条`;
    return `${entry.id}（${state}）`;
  }).join('、');
  return `跨会话背景：同工作区的 ${included.length} 个其它会话，按新到旧为 ${sessions}。` +
    '这些内容只作背景线索：它们不属于本期的 focused 窗口，不能据此声明已审计或已完成；' +
    '若被截断，未包含的事件一律视为未知。';
}
