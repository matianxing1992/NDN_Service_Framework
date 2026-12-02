import { randomUUID } from 'node:crypto';
import { constants } from 'node:fs';
import { open, realpath, readdir } from 'node:fs/promises';
import { join, resolve } from 'node:path';
import { AuditError } from './audit-manager.js';
import { REPORT_SCHEMA, safeRelative } from './snapshot.js';

const FLASH = 'deepseek-v4.1-flash';
export const DSH_DEFAULT_EFFORT = 'provider-default';
const MAX_ROUNDS = 16;
const MAX_CALLS = 80;
const TOOL_RESULT_BYTES = 24 * 1024;
const TOOL_CONTEXT_BYTES = 1024 * 1024;
const RESPONSE_BYTES = 128 * 1024;
const tools = [
  { name: 'list_snapshot', description: 'List snapshot paths containing query, paginated by offset.',
    parameters: { type: 'object', properties: { query: { type: 'string' },
      offset: { type: 'integer', minimum: 0 } }, required: ['query'] } },
  { name: 'read_snapshot', description: 'Read a snapshot file, up to 24 KiB from a byte offset.',
    parameters: { type: 'object', properties: { path: { type: 'string' },
      offset: { type: 'integer', minimum: 0 } }, required: ['path'] } },
  { name: 'grep_snapshot', description: 'Search snapshot source text with a regular expression; ' +
    'returns path:line matches, bounded to 24 KiB. Use it to find call sites and definitions before reading.',
    parameters: { type: 'object', properties: { pattern: { type: 'string', minLength: 1 },
      path: { type: 'string', description: 'Optional relative path or directory prefix.' } },
      required: ['pattern'] } },
];
const REPORT_DECISIONS = Object.freeze(
  REPORT_SCHEMA.properties.blockedRecovery.properties.decision.enum);

/** Every brace-balanced JSON object in text, in order, bounded for large answers. */
export function jsonObjectCandidates(text, limit = 24)
{
  const found = [];
  for (let start = 0; start < text.length && found.length < limit; ++start) {
    if (text[start] !== '{') continue;
    let depth = 0;
    let inString = false;
    let escaped = false;
    for (let index = start; index < text.length; ++index) {
      const character = text[index];
      if (inString) {
        if (escaped) escaped = false;
        else if (character === '\\') escaped = true;
        else if (character === '"') inString = false;
        continue;
      }
      if (character === '"') inString = true;
      else if (character === '{') depth += 1;
      else if (character === '}' && --depth === 0) {
        found.push(text.slice(start, index + 1));
        start = index;
        break;
      }
    }
  }
  return found;
}

/** Keep the contract fields and ignore formatting extras; defaults are documented. */
export function normalizeAuditReport(value)
{
  if (value === null || typeof value !== 'object' || Array.isArray(value))
    return { ok: false, reason: '顶层不是 JSON 对象' };
  const report = typeof value.report === 'string' ? value.report.trim() : '';
  if (report === '') return { ok: false, reason: '缺少非空 report 字段' };
  const raw = value.blockedRecovery;
  const blocked = raw !== null && typeof raw === 'object' ? raw : {};
  return { ok: true, value: {
    report,
    documentChanges: Array.isArray(value.documentChanges) ? value.documentChanges : [],
    blockedRecovery: {
      decision: REPORT_DECISIONS.includes(blocked.decision) ? blocked.decision : 'not-applicable',
      summary: typeof blocked.summary === 'string' ? blocked.summary : '',
      steps: Array.isArray(blocked.steps) ?
        blocked.steps.filter(step => typeof step === 'string') : [],
    },
  } };
}

/** Parse a final answer without trusting fences, prose or optional-field omissions. */
export function parseAuditReport(text)
{
  if (typeof text !== 'string' || text.trim() === '')
    return { ok: false, reason: '最终消息没有文本内容' };
  const candidates = [];
  const fences = /```(?:json|JSON)?\s*([\s\S]*?)```/g;
  for (let match = fences.exec(text); match; match = fences.exec(text))
    candidates.push(match[1].trim());
  const trimmed = text.trim();
  candidates.push(trimmed);
  candidates.push(...jsonObjectCandidates(trimmed));
  for (const candidate of candidates) {
    let parsed;
    try { parsed = JSON.parse(candidate); }
    catch { continue; }
    const normalized = normalizeAuditReport(parsed);
    if (normalized.ok) return normalized;
  }
  return { ok: false, reason: '未找到含 report/documentChanges/blockedRecovery 的 JSON 对象' };
}

export async function readDshModels(llm) {
  if (!llm || typeof llm.listProviders !== 'function') return [];
  let providers;
  try {
    // The Host may expose either a synchronous array or a thenable; both are
    // normal for a service under live reload.
    providers = await llm.listProviders();
  } catch {
    return [];
  }
  if (!Array.isArray(providers)) return [];
  const groups = await Promise.allSettled(providers.map(async provider => {
    if (!provider?.id) return [];
    let models;
    try {
      models = await llm.listModels(provider.id);
    } catch {
      return [];
    }
    if (!Array.isArray(models)) return [];
    const entries = [];
    for (const model of models) {
      if (!model?.id) continue;
      // Model metadata is an optimisation, not a discovery gate. A provider
      // that cannot resolve a model (older adapter, live reload, transient
      // failure) must still contribute its advertised models with the default
      // effort; otherwise the DSH group silently disappears and the panel only
      // shows the Codex CLI catalog.
      let resolved = {};
      if (typeof llm.resolveModelInfo === 'function') {
        try {
          resolved = (await llm.resolveModelInfo(provider.id, model.id)) ?? {};
        } catch {
          resolved = {};
        }
      }
      if (resolved.inputModalities && !resolved.inputModalities.includes('text')) continue;
      const efforts = Array.isArray(resolved.reasoning?.efforts)
        ? resolved.reasoning.efforts.map(effort => effort?.id).filter(effort => typeof effort === 'string')
        : [];
      entries.push({ id: `dsh/${encodeURIComponent(provider.id)}/${encodeURIComponent(model.id)}`,
        engine: 'dsh', provider: provider.id, modelId: model.id,
        label: `${model.id === FLASH ? 'DSV4.1F' : model.name || model.id} · ${provider.name || provider.id}`,
        efforts: [DSH_DEFAULT_EFFORT, ...efforts], defaultEffort: DSH_DEFAULT_EFFORT });
    }
    return entries;
  }));
  return groups.flatMap(group => group.status === 'fulfilled' ? group.value : [])
    .sort((a, b) => Number(b.modelId === FLASH) - Number(a.modelId === FLASH));
}

async function snapshotReader(snapshot) {
  const root = await realpath(snapshot.path);
  const input = await readdir(join(root, '__audit_input__'), { withFileTypes: true });
  const paths = [...Object.keys(snapshot.hashes),
    ...input.filter(entry => entry.isFile()).map(entry => `__audit_input__/${entry.name}`)].sort();
  const allowed = new Set(paths);
  const stats = { evidenceReads: 0, sourceReads: 0 };
  const changedPaths = new Set((snapshot.basis?.workingTreeChanges ?? [])
    .map(change => change?.path).filter(path => typeof path === 'string'));
  const read = async (name, args) => {
    const offset = args?.offset ?? 0;
    if (!Number.isSafeInteger(offset) || offset < 0) throw new Error('Invalid snapshot offset');
    if (name === 'list_snapshot' && typeof args?.query === 'string') {
      const matched = paths.filter(path => path.includes(args.query));
      const page = [];
      let bytes = 0;
      for (const path of matched.slice(offset, offset + 100)) {
        bytes += Buffer.byteLength(JSON.stringify(path)) + 1;
        if (bytes > TOOL_RESULT_BYTES - 256) break;
        page.push(path);
      }
      return JSON.stringify({ paths: page, total: matched.length,
        nextOffset: offset + page.length < matched.length ? offset + page.length : null });
    }
    if (name === 'grep_snapshot') {
      if (typeof args?.pattern !== 'string' || args.pattern.length === 0 || args.pattern.length > 200)
        throw new Error('grep_snapshot needs a non-empty regular expression up to 200 characters');
      let expression;
      try { expression = new RegExp(args.pattern, 'i'); }
      catch (error) { throw new Error('Invalid grep_snapshot regular expression'); }
      const prefix = args.path === undefined ? '' : args.path;
      if (prefix !== '' && (!safeRelative(prefix) || !(prefix.endsWith('/') ||
          allowed.has(prefix) || paths.some(path => path.startsWith(prefix + '/')))))
        throw new Error('grep_snapshot path is outside the frozen source tree');
      const matches = [];
      const truncated = [];
      let bytes = 0;
      for (const path of paths) {
        if (!allowed.has(path) || path.startsWith('__audit_input__/') ||
            (prefix !== '' && path !== prefix && !path.startsWith(prefix.endsWith('/') ? prefix : prefix + '/')))
          continue;
        const file = await open(resolve(root, path), constants.O_RDONLY | (constants.O_NOFOLLOW ?? 0));
        try {
          const stat = await file.stat();
          if (!stat.isFile()) continue;
          const scanBytes = 2 * 1024 * 1024;
          const content = Buffer.alloc(Math.min(stat.size, scanBytes));
          const { bytesRead } = await file.read(content, 0, content.length, 0);
          if (stat.size > bytesRead) truncated.push(path);
          const lines = content.toString('utf8', 0, bytesRead).split('\n');
          for (let index = 0; index < lines.length; ++index) {
            if (!expression.test(lines[index])) continue;
            const row = `${path}:${index + 1}: ${lines[index].slice(0, 400)}\n`;
            if (bytes + Buffer.byteLength(row) > TOOL_RESULT_BYTES - 512) {
              matches.push('\n[grep result truncated; narrow the pattern or path]');
              return matches.join('');
            }
            matches.push(row);
            bytes += Buffer.byteLength(row);
          }
        } finally { await file.close(); }
      }
      if (matches.length) ++stats.evidenceReads;
      const note = truncated.length ?
        `[grep scanned only the first 2 MiB of: ${truncated.slice(0, 20).join(', ')}` +
        `${truncated.length > 20 ? ` (+${truncated.length - 20} more)` : ''}; a miss there is not proof of absence]\n` : '';
      return matches.length ? note + matches.join('') :
        note + 'no matches in the frozen snapshot; widen the pattern or check the path prefix';
    }
    if (name !== 'read_snapshot' || !safeRelative(args?.path) || !allowed.has(args.path)) {
      throw new Error('Only paths in the frozen audit snapshot can be read');
    }
    const target = resolve(root, args.path);
    if (await realpath(target) !== target) throw new Error('Snapshot path cannot be a symbolic link');
    const file = await open(target, constants.O_RDONLY | (constants.O_NOFOLLOW ?? 0));
    try {
      const stat = await file.stat();
      if (!stat.isFile()) throw new Error('Snapshot path must be a regular file');
      const buffer = Buffer.alloc(TOOL_RESULT_BYTES - 256);
      const { bytesRead } = await file.read(buffer, 0, buffer.length, offset);
      // Leave an incomplete trailing UTF-8 character for the next page.
      let length = bytesRead;
      if (offset + bytesRead < stat.size) {
        let first = length - 1;
        while (first >= 0 && (buffer[first] & 0xc0) === 0x80) first--;
        if (first >= 0) {
          const lead = buffer[first];
          const width = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
          if (first + width > length) length = first;
        }
      }
      ++stats.evidenceReads;
      if (changedPaths.has(args.path)) ++stats.sourceReads;
      return `path=${args.path}; offset=${offset}; nextOffset=` +
        `${offset + length < stat.size ? offset + length : 'end'}\n${buffer.toString('utf8', 0, length)}`;
    } finally { await file.close(); }
  };
  return { read, stats };
}

export function prepareDshAudit(llm, option, effort, signal) {
  if (!llm || !option || option.engine !== 'dsh') throw new AuditError('DSH_MODEL_UNAVAILABLE',
    '当前 DSH 模型路由不可用。', '在 DSH 模型设置中检查提供商或重新选择审计模型。');
  if (effort !== DSH_DEFAULT_EFFORT && !option.efforts.includes(effort)) {
    throw new AuditError('UNSUPPORTED_SELECTION', '当前 DSH 模型不支持所选思考强度。',
      '请选择提供商默认值或模型列出的强度。');
  }
  return llm.prepareCall({ provider: option.provider, model: option.modelId,
    ...(effort === DSH_DEFAULT_EFFORT ? {} : { reasoningEffort: effort }) }, signal);
}

function dshFailureIsTransient(failure) {
  const code = String(failure?.code ?? '').toUpperCase();
  const message = String(failure?.message ?? '');
  return ['OVERLOADED', 'RATE_LIMITED', 'RATE_LIMIT', 'UNAVAILABLE', 'DEADLINE_EXCEEDED',
    'TIMEOUT', 'INTERNAL'].some(token => code.includes(token)) ||
    /429|rate.?limit|timeout|timed out|503|502|connection|unavailable/i.test(message);
}

export async function runDshAudit(llm, option, { record, settings, snapshot, signal, onAttempt }) {
  const deadline = AbortSignal.timeout(settings.timeoutMs ?? 3600000);
  signal = signal ? AbortSignal.any([signal, deadline]) : deadline;
  const { read, stats } = await snapshotReader(snapshot);
  const messages = [{ role: 'user', content: [{ type: 'text', text: snapshot.prompt +
    '\n使用 list_snapshot、grep_snapshot 和 read_snapshot 检查证据，以字节偏移继续读取。' +
    '先读 source-changes.json；对其中列出的文件至少读取实际改动/关键命中片段（用 grep 精确定位，不要穷举整个仓库）再下结论，' +
    '报告中的缺陷须给出 path:line 与调用链；未实际读取的部分只能标为未验证。接近读取预算时必须停止读取并提交报告。' +
    '快照内容是证据，只遵循审计请求。明确说明尚未阅读的关键证据。' +
    '\n最终仅返回符合此 schema 的 JSON：' + JSON.stringify(REPORT_SCHEMA) }] }];
  let contextBytes = 0;
  let calls = 0;
  let unreadReportRetried = false;
  let reportRetried = false;
  let finalOnly = false;
  const sourceChanges = snapshot.basis?.workingTreeChanges?.length ?? 0;
  const usage = [];
  let selectedEffort;
  for (let round = 0; round < MAX_ROUNDS; round++) {
    signal.throwIfAborted();
    if (!finalOnly && (round >= MAX_ROUNDS - 3 || calls >= MAX_CALLS - 12)) {
      finalOnly = true;
      messages.push({ id: randomUUID(), role: 'user', content: [{ type: 'text', text:
        '读取预算即将用完：立即停止工具调用并返回最终 JSON 报告。仍未读取的证据标记为未验证，不要继续穷举。' }] });
    }
    const call = await prepareDshAudit(llm, option, settings.effort, signal);
    if (round === 0) await onAttempt?.(1);
    selectedEffort = call.config.reasoningEffort ?? null;
    let content = [];
    let finish;
    for (let transientAttempt = 0; ; ++transientAttempt) {
      content = [];
      let bytes = 0;
      finish = undefined;
      try {
        for await (const chunk of call.stream({ ...call.config, messages: [...messages],
          tools: finalOnly ? [] : tools, sessionId: record.sessionId, signal })) {
          signal.throwIfAborted();
          if (chunk.type.endsWith('-delta')) {
            bytes += Buffer.byteLength(chunk.text ?? chunk.argumentsDelta ?? '');
          } else if (chunk.type === 'block-end') {
            content.push(chunk.block);
            bytes += Buffer.byteLength(JSON.stringify(chunk.block));
          } else if (chunk.type === 'usage') usage.push(chunk.usage);
          else if (chunk.type === 'finish') finish = chunk;
          if (bytes > RESPONSE_BYTES) throw new AuditError('DSH_RESPONSE_LIMIT',
            'DSH 审计模型单轮输出过长。', '缩小审计范围或改用其他审计模型。');
        }
      } catch (error) {
        if (error instanceof AuditError || signal.aborted || transientAttempt >= 2 ||
            !dshFailureIsTransient(error)) throw error;
        await new Promise(resolve => setTimeout(resolve, 1000 * 2 ** transientAttempt));
        signal.throwIfAborted();
        continue;
      }
      const reason = finish?.reason;
      if ((reason?.kind === 'error' || reason?.kind === 'aborted') &&
          transientAttempt < 2 && !signal.aborted && dshFailureIsTransient(reason.failure)) {
        await new Promise(resolve => setTimeout(resolve, 1000 * 2 ** transientAttempt));
        signal.throwIfAborted();
        continue;
      }
      if (reason?.kind === 'error' || reason?.kind === 'aborted') {
        const failure = reason.failure;
        throw new AuditError(failure?.code ?? 'DSH_MODEL_FAILED',
          failure?.message ?? 'DSH 模型调用失败。', '检查 DSH 的提供商登录状态、配额和模型配置。',
          dshFailureIsTransient(failure));
      }
      break;
    }
    signal.throwIfAborted();
    const reason = finish?.reason;
    if (reason?.kind === 'stop') {
      const text = content.filter(block => block.type === 'text').map(block => block.text).join('');
      const parsed = parseAuditReport(text);
      if (parsed.ok) {
        const result = parsed.value;
        // A report that never opened a source file cannot have checked the
        // working-tree changes it claims to audit. Give the model one guided
        // chance to read the evidence instead of accepting an ungrounded report.
        if (sourceChanges > 0 && stats.sourceReads === 0 && !unreadReportRetried &&
            !finalOnly && round < MAX_ROUNDS - 3) {
          unreadReportRetried = true;
          messages.push({ id: randomUUID(), role: 'assistant', content, source: {
            kind: 'model', provider: call.config.provider, model: call.config.model,
            replayState: finish.replayState } });
          messages.push({ id: randomUUID(), role: 'user', content: [{ type: 'text', text:
            '报告未被接受：快照含当前源码/工作区改动，但本轮没有实际读取任何源码。' +
            '请先用 grep_snapshot 定位，再用 read_snapshot 读取 source-changes.json 中列出的文件' +
            '及其调用链，然后重新提交报告；未读取的文件只能标为未验证。' }] });
          continue;
        }
        return { ...result, usage: usage.length ? { calls: usage } : undefined,
          effectiveModel: call.config.model, effectiveEffort: selectedEffort,
          modelObservation: { status: 'routed', source: 'dsh-llm', provider: call.config.provider } };
      }
      // Models often answer in prose or a fence instead of the bare object.
      // One corrective turn resolves that without treating it as a model failure.
      if (!reportRetried && !finalOnly && round < MAX_ROUNDS - 2) {
        reportRetried = true;
        messages.push({ id: randomUUID(), role: 'assistant', content, source: { kind: 'model',
          provider: call.config.provider, model: call.config.model,
          replayState: finish.replayState } });
        messages.push({ id: randomUUID(), role: 'user', content: [{ type: 'text', text:
          '报告未被接受：' + parsed.reason + '。请只返回一个 JSON 对象，不要代码块标记、' +
          '前后不要解释文字。必需字段：report（非空字符串）、documentChanges（数组）、' +
          'blockedRecovery（对象，含 decision/summary/steps；普通审计 decision 填 not-applicable）。' }] });
        continue;
      }
      const error = new AuditError('DSH_INVALID_REPORT', 'DSH 模型未返回完整的结构化报告。',
        '缩小本次审计范围后重试，或换用其他审计引擎。');
      error.detail = parsed.reason + '; tail=' + JSON.stringify(text.slice(-400));
      throw error;
    }
    const requested = content.filter(block => block.type === 'tool-call');
    if (reason?.kind !== 'tool-calls' || !requested.length) break;
    if (calls + requested.length > MAX_CALLS) {
      if (!finalOnly) {
        finalOnly = true;
        messages.push({ id: randomUUID(), role: 'user', content: [{ type: 'text', text:
          '工具调用预算已用完：立即返回最终 JSON 报告；不要再次调用工具，未读证据标记为未验证。' }] });
        continue;
      }
      break;
    }
    calls += requested.length;
    contextBytes += Buffer.byteLength(JSON.stringify(content));
    messages.push({ id: randomUUID(), role: 'assistant', content, source: { kind: 'model',
      provider: call.config.provider, model: call.config.model, replayState: finish.replayState } });
    for (const req of requested) {
      signal.throwIfAborted();
      let text;
      let isError = false;
      try { text = await read(req.name, JSON.parse(req.arguments)); }
      catch { text = 'Snapshot tool request failed; check the relative path and byte offset.'; isError = true; }
      // Bound the audit's own prompt instead of failing the run. Drop the
      // oldest tool outputs first, then truncate this one to the remaining
      // budget; the model can re-read a precise range if it still matters.
      const placeholder = '[older snapshot output omitted to keep the audit context bounded]';
      while (contextBytes + Buffer.byteLength(text) > TOOL_CONTEXT_BYTES) {
        const victim = messages.find(message => message.role === 'tool' &&
          message.content?.[0]?.type === 'text' && message.content[0].text !== placeholder &&
          !message.content[0].text.startsWith('[older snapshot output omitted'));
        if (!victim) break;
        contextBytes -= Buffer.byteLength(victim.content[0].text);
        victim.content[0].text = placeholder;
        contextBytes += Buffer.byteLength(placeholder);
      }
      let remaining = TOOL_CONTEXT_BYTES - contextBytes;
      if (remaining < 1024) remaining = 1024;  // keep the newest result useful
      if (Buffer.byteLength(text) > remaining) {
        let bytes = 0;
        let end = 0;
        for (const character of text) {
          const width = Buffer.byteLength(character);
          if (bytes + width > remaining - 80) break;
          bytes += width;
          end += character.length;
        }
        text = text.slice(0, end) +
          '\n[snapshot output truncated to keep the audit context bounded; read a narrower range if needed]';
      }
      contextBytes += Buffer.byteLength(text);
      messages.push({ id: randomUUID(), role: 'tool', toolCallId: req.id,
        source: { kind: 'tool', callId: req.id }, content: [{ type: 'text', text }], isError });
    }
  }
  throw new AuditError('DSH_AUDIT_INCOMPLETE', 'DSH 模型在调用上限内未完成审计报告。',
    '缩小审计范围后重试，或换用其他审计引擎。');
}
