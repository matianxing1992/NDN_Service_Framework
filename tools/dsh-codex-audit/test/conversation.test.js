import test from 'node:test';
import assert from 'node:assert/strict';
import { boundConversation, serializeConversation, conversationParts } from '../lib/conversation.js';

test('complete transcript retains direct user payload and tool calls without repeated streams', () => {
  const events = [
    { seq: 1, time: 1, type: 'user/message', data: { id: 'u', content: 'question' } },
    { seq: 2, time: 2, type: 'assistant/message', data: { message: { id: 'a', content: 'answer' },
      stream: ['redundant-stream'] } },
    { seq: 3, time: 3, type: 'tool/call', data: { name: 'bash', arguments: 'literal command' } },
  ];
  const text = serializeConversation(events);
  assert.ok(text.includes('question') && text.includes('answer') && text.includes('literal command'));
  assert.ok(!text.includes('redundant-stream'));
  assert.equal(conversationParts(text, 100).join('\n'), text);
});

test('a byte budget keeps the newest events and reports the omission instead of failing', () => {
  const line = seq => JSON.stringify({ seq, time: seq, type: 'tool/result', data: 'x'.repeat(40) });
  const text = [1, 2, 3, 4, 5].map(line).join('\n');
  const bound = boundConversation(text, 200);
  assert.equal(bound.truncated, true);
  assert.equal(bound.droppedLines, 3);
  assert.equal(bound.keptLines, 2);
  assert.equal(bound.fromSeq, 4);
  assert.equal(bound.toSeq, 5);
  assert.ok(Buffer.byteLength(bound.text) <= 200);
  assert.match(bound.text, /"seq":5/);
});

test('an oversized event stops the retained tail and is counted as omitted', () => {
  const huge = JSON.stringify({ seq: 1, time: 1, type: 'tool/result', data: 'y'.repeat(5000) });
  const small = JSON.stringify({ seq: 2, time: 2, type: 'tool/result', data: 'ok' });
  const bound = boundConversation([huge, small].join('\n'), 1024 * 1024, 1000);
  assert.equal(bound.keptLines, 1);
  assert.equal(bound.oversized, 1);
  assert.equal(bound.droppedLines, 1);
  assert.equal(bound.fromSeq, 2);
  const newestHuge = boundConversation([small, huge].join('\n'), 1024 * 1024, 1000);
  assert.equal(newestHuge.keptLines, 0);
  assert.equal(newestHuge.droppedLines, 2);
});

test('a transcript within budget is retained whole and marks no omission', () => {
  const text = [1, 2, 3].map(seq => JSON.stringify({ seq, time: seq, type: 'turn/start', data: {} })).join('\n');
  const bound = boundConversation(text, 1024 * 1024);
  assert.equal(bound.text, text);
  assert.equal(bound.truncated, false);
  assert.equal(bound.droppedLines, 0);
  assert.equal(boundConversation('', 1024).keptLines, 0);
});
