import test from 'node:test';
import assert from 'node:assert/strict';

import {
  DEFAULT_CROSS_SESSION,
  describeCrossSessions,
  normalizeCrossSession,
  selectCrossSessions,
  serializeCrossSessions,
} from '../lib/cross-session.js';

const NOW = 1_800_000_000_000;
const HOUR = 3600000;

function record(id, createdAt, overrides = {}) {
  return { header: { id, cwd: '/project', createdAt, ...overrides }, live: false, persisted: true };
}

function events(count, prefix = 'e') {
  return Array.from({ length: count }, (_, index) => ({
    seq: index + 1, time: NOW - (count - index) * 1000, type: 'user/message',
    data: { id: `${prefix}-${index}`, content: { text: `${prefix} message ${index}` } },
  }));
}

test('defaults merge and out-of-range values clamp instead of disabling evidence', () => {
  assert.deepEqual(normalizeCrossSession(undefined), { ...DEFAULT_CROSS_SESSION });
  assert.deepEqual(normalizeCrossSession({ enabled: false }), { ...DEFAULT_CROSS_SESSION, enabled: false });
  const clamped = normalizeCrossSession({ windowHours: 999, maxSessions: 0, maxBytes: 1 });
  assert.equal(clamped.windowHours, 168);
  assert.equal(clamped.maxSessions, 1);
  assert.equal(clamped.maxBytes, 64 * 1024);
});

test('selection keeps same-workspace recent sessions, newest first, and drops subagents', () => {
  const records = [
    record('other-a', NOW - HOUR, { cwd: '/elsewhere' }),
    record('newest', NOW - 2 * HOUR),
    record('child', NOW - 3 * HOUR, { origin: 'subagent', delegationDepth: 1 }),
    record('deep-child', NOW - 3 * HOUR, { delegationDepth: 2 }),
    record('older', NOW - 20 * HOUR),
    record('stale', NOW - 30 * HOUR),
    record('primary', NOW - HOUR),
  ];
  const selected = selectCrossSessions(records, { cwd: '/project', excludeId: 'primary',
    now: NOW, windowHours: 24, maxSessions: 5 });
  assert.deepEqual(selected.map(header => header.id), ['newest', 'older']);
  assert.deepEqual(selectCrossSessions(records, { cwd: '/project', excludeId: 'primary',
    now: NOW, windowHours: 24, maxSessions: 1 }).map(header => header.id), ['newest']);
});

test('serialization labels each session and records what was kept', () => {
  const result = serializeCrossSessions([
    { id: 's-1', createdAt: NOW - HOUR, events: events(2, 'a') },
    { id: 's-2', createdAt: NOW - 2 * HOUR, events: events(1, 'b') },
  ], { maxBytes: 1024 * 1024 });
  const lines = result.text.split('\n');
  assert.equal(JSON.parse(lines[0]).type, 'cross-session/header');
  assert.equal(JSON.parse(lines[0]).session, 's-1');
  assert.match(result.text, /a message 0/);
  assert.match(result.text, /b message 0/);
  assert.equal(result.included.length, 2);
  assert.equal(result.included[0].includedEvents, 2);
  assert.equal(result.included.every(entry => entry.truncated === false), true);
});

test('a small budget keeps the newest events and marks the session truncated', () => {
  const session = { id: 's-1', createdAt: NOW, events: events(40, 'long') };
  const result = serializeCrossSessions([session], { maxBytes: 600 });
  assert.equal(result.included[0].truncated, true);
  assert.ok(result.included[0].includedEvents < 40);
  assert.match(result.text, /long message 39/);
  assert.doesNotMatch(result.text, /long message 0/);
  assert.equal(JSON.parse(result.text.split('\n')[0]).truncated, true);
});

test('the total budget is respected across sessions', () => {
  const sessions = Array.from({ length: 4 }, (_, index) => ({
    id: `s-${index}`, createdAt: NOW - index, events: events(30, `p${index}`),
  }));
  const budget = 2000;
  const result = serializeCrossSessions(sessions, { maxBytes: budget });
  assert.ok(Buffer.byteLength(result.text) <= budget);
  assert.ok(result.included.length > 0);
});

test('provenance text states the background-only status and truncation', () => {
  const text = describeCrossSessions([
    { id: 's-1', createdAt: NOW, totalEvents: 10, includedEvents: 10, truncated: false },
    { id: 's-2', createdAt: NOW, totalEvents: 10, includedEvents: 4, truncated: true },
  ]);
  assert.match(text, /s-1（10 条）/);
  assert.match(text, /s-2（仅保留最近 4\/10 条）/);
  assert.match(text, /不属于本期的 focused 窗口/);
  assert.equal(describeCrossSessions([]), '');
});

test('a read failure is reported instead of silently dropping the session', () => {
  const text = describeCrossSessions([{ id: 's-9', error: 'persistence unavailable' }]);
  assert.match(text, /s-9（读取失败：persistence unavailable）/);
});
