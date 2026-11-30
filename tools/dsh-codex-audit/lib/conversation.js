// Retain complete model-facing messages, tool invocations and task/compaction
// boundaries. Streaming frames duplicate settled messages and are not transcripts.
export function serializeConversation(events) {
  const lines = [];
  for (const event of events) {
    let data;
    if (['user/message', 'system/message', 'developer/message', 'assistant/message',
      'tool/result'].includes(event.type)) {
      data = event.data?.message ?? event.data;
    } else if (['tool/call', 'goal/change', 'todo/write', 'compaction/prune',
      'turn/start', 'turn/end'].includes(event.type)) data = event.data;
    else continue;
    lines.push(JSON.stringify({ seq: event.seq, time: event.time, type: event.type, data }));
  }
  return lines.join('\n');
}

// A long-lived session outgrows any fixed input cap, so a transcript is bounded by
// byte budgets that keep the newest events and report exactly what was left out.
// The focus budget covers the audit's primary window; the background budget covers
// older history the auditor may consult on demand. Limits stay constants: they are
// derived from the audit's read cost, not from a per-session preference.
export const CONVERSATION_LIMITS = Object.freeze({
  focusBytes: 8 * 1024 * 1024,
  backgroundBytes: 16 * 1024 * 1024,
  lineBytes: 16 * 1024 * 1024,
});

function seqOf(line) {
  try {
    const seq = JSON.parse(line).seq;
    return Number.isSafeInteger(seq) ? seq : null;
  } catch { return null; }
}

/**
 * Keep the newest JSONL events that fit a byte budget and describe the omission.
 * The retained block is one contiguous tail; events that do not fit, including a
 * single event larger than `maxLineBytes`, are dropped and counted. The result
 * never exceeds `maxBytes`, and callers must report the omission instead of
 * presenting the retained tail as the complete conversation.
 * @param text - JSONL transcript, oldest first.
 * @param maxBytes - byte budget for the retained transcript.
 * @param maxLineBytes - largest single event that may be retained.
 * @returns retained text plus counts and the seq range actually retained.
 */
export function boundConversation(text, maxBytes, maxLineBytes = CONVERSATION_LIMITS.lineBytes) {
  const lines = text ? text.split('\n').filter(Boolean) : [];
  const kept = [];
  let bytes = 0;
  let dropped = 0;
  let oversized = 0;
  for (let index = lines.length - 1; index >= 0; index -= 1) {
    const line = lines[index];
    const size = Buffer.byteLength(line);
    const added = size + (kept.length ? 1 : 0);
    if (size > maxLineBytes || bytes + added > maxBytes) {
      dropped += index + 1;
      if (size > maxLineBytes) oversized += 1;
      break;
    }
    kept.push(line);
    bytes += added;
  }
  kept.reverse();
  return { text: kept.join('\n'), bytes, keptLines: kept.length, droppedLines: dropped,
    oversized, truncated: dropped > 0,
    fromSeq: seqOf(kept[0] ?? ''), toSeq: seqOf(kept.at(-1) ?? '') };
}

export function conversationParts(text, maxBytes = 256 * 1024) {
  const parts = [];
  let lines = [];
  let bytes = 0;
  for (const line of text.split('\n')) {
    const size = Buffer.byteLength(line) + 1;
    if (lines.length && bytes + size > maxBytes) {
      parts.push(lines.join('\n')); lines = []; bytes = 0;
    }
    lines.push(line); bytes += size;
  }
  if (lines.length) parts.push(lines.join('\n'));
  return parts;
}
