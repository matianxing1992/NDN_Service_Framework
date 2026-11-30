import { access, readFile, stat } from 'node:fs/promises';
import { constants } from 'node:fs';
import { homedir } from 'node:os';
import { delimiter, join, isAbsolute } from 'node:path';
import { AuditError } from './audit-manager.js';
import { execute } from './codex-runner.js';
import { AGY_DEFAULT_EFFORT, AGY_EFFORTS } from './engines.js';

// The Antigravity CLI exposes the same reasoning levels in the audit UI. Its
// model list already encodes a level in most slugs (`...-high`), so the model's
// default effort is derived from the slug and the user may still override it.
const LIST_LIMIT = 512 * 1024;
const SLUG = /^[a-z][a-z0-9]*(?:[.-][a-z0-9]+)*$/;
const LEVEL = /-(none|minimal|low|medium|high|xhigh|max|ultra)$/;

// Static fallback for a host whose CLI is installed but not signed in. The
// live `agy models` answer replaces it whenever the CLI can read the account.
export const AGY_FALLBACK_MODELS = Object.freeze([
  'gemini-4-neon-low', 'gemini-4-neon-medium', 'gemini-4-neon-high', 'gemini-4-neon-xhigh',
  'gemini-4-argon-low', 'gemini-4-argon-medium', 'gemini-4-argon-high',
  'gemini-4-carbon-low', 'gemini-4-carbon-medium', 'gemini-4-carbon-high',
  'gemini-4-hydrogen-low', 'gemini-4-hydrogen-medium', 'gemini-4-hydrogen-high',
  'gemini-4-hydrogen-xhigh',
  'gemini-3.8-flash-low', 'gemini-3.8-flash-medium', 'gemini-3.8-flash-high',
  'gemini-3.7-flash-low', 'gemini-3.7-flash-high',
  'gemini-3.6-flash-low', 'gemini-3.6-flash-medium', 'gemini-3.6-flash-high',
  'gemini-3.5-flash', 'gemini-3.5-flash-lite',
  'gemini-3.1-pro-low', 'gemini-3.1-pro-high', 'gemini-3.1-flash-lite', 'gemini-3-pro-preview',
  'claude-opus-5-5-low', 'claude-opus-5-5-max',
  'claude-sonnet-5-5-low', 'claude-sonnet-5-5-medium', 'claude-sonnet-5-5-max',
].map(Object.freeze));

const words = slug => slug.split(/[.-]/).filter(Boolean);
const LEVEL_LABEL = { low: 'Low', medium: 'Medium', high: 'High', xhigh: 'XHigh', max: 'Max' };
const title = word => (/^\d/.test(word) ? word :
  LEVEL_LABEL[word] ?? word[0].toUpperCase() + word.slice(1));

/** `gemini-4-neon-high` -> `Gemini 4 Neon (High)`, `claude-opus-5-5-max` -> `Claude Opus 5.5 (Max)`. */
export function labelForAgySlug(slug) {
  if (typeof slug !== 'string' || !SLUG.test(slug)) return slug;
  const parts = words(slug);
  const level = parts.length > 1 && AGY_EFFORTS.includes(parts.at(-1)) ? parts.pop() : null;
  const merged = [];
  for (const part of parts) {
    const last = merged.at(-1);
    if (last !== undefined && /^\d+$/.test(part) && /^\d+$/.test(last)) merged[merged.length - 1] = `${last}.${part}`;
    else merged.push(part);
  }
  const name = merged.map(title).join(' ');
  return level === null ? name : `${name} (${title(level)})`;
}

/** The effort a level-suffixed slug implies, or the CLI default. */
export function effortForAgySlug(slug) {
  const match = typeof slug === 'string' ? LEVEL.exec(slug) : null;
  return match && AGY_EFFORTS.includes(match[1]) ? match[1] : AGY_DEFAULT_EFFORT;
}

const entry = slug => Object.freeze({ id: slug, engine: 'agy',
  label: labelForAgySlug(slug), efforts: AGY_EFFORTS, defaultEffort: effortForAgySlug(slug) });

/** Parse `agy models` text: one model per line, optional display columns. */
export function parseAgyModels(stdout) {
  const found = new Map();
  for (const rawLine of String(stdout ?? '').split('\n')) {
    const line = rawLine.replace(/\u001b\[[0-9;]*m/g, '').trim();
    if (!line) continue;
    for (const token of line.split(/\s+/)) {
      const slug = token.replace(/[,;:]+$/, '');
      if (!SLUG.test(slug) || !/^(gemini|claude|gpt)-[0-9]/.test(slug)) continue;
      found.set(slug, entry(slug));
      break;
    }
  }
  return [...found.values()];
}

export function fallbackAgyModels() {
  return AGY_FALLBACK_MODELS.map(entry);
}

/** Live `agy models` answer, or null when the CLI is missing or signed out. */
export async function readAgyModels({ binary, signal, timeoutMs = 30000 } = {}) {
  let output;
  try {
    output = await execute(binary, ['models'], { signal, timeoutMs, processName: 'Antigravity' });
  } catch {
    return null;
  }
  if (Buffer.byteLength(output.stdout) > LIST_LIMIT) return null;
  const models = parseAgyModels(output.stdout);
  return models.length ? models : null;
}

async function isExecutable(file) {
  try {
    if (!(await stat(file)).isFile()) return false;
    await access(file, constants.X_OK);
    return true;
  } catch { return false; }
}

/** Configured path, PATH, then the CLI installer's default location. */
export async function resolveAgy(configured) {
  if (configured) {
    if (!isAbsolute(configured)) throw new AuditError('AGY_NOT_FOUND',
      'Antigravity 路径必须是绝对路径。', '配置 DSH Host 上的绝对可执行文件路径。');
    if (await isExecutable(configured)) return configured;
    throw new AuditError('AGY_NOT_FOUND', `Antigravity 无法执行：${configured}`,
      '在 GUI 配置 DSH Host 上 agy 可执行文件的绝对路径。');
  }
  for (const dir of (process.env.PATH ?? '').split(delimiter)) {
    if (!isAbsolute(dir)) continue;
    const candidate = join(dir, process.platform === 'win32' ? 'agy.exe' : 'agy');
    if (await isExecutable(candidate)) return candidate;
  }
  const installed = join(homedir(), '.gemini', 'bin', process.platform === 'win32' ? 'agy.exe' : 'agy');
  if (await isExecutable(installed)) return installed;
  throw new AuditError('AGY_NOT_FOUND', 'DSH Host 上未找到 Antigravity CLI。',
    '安装 Antigravity CLI（agy），或在面板设置其绝对路径。');
}

export async function checkAgy(configured, { signal, cwd, models = true } = {}) {
  const binary = await resolveAgy(configured);
  let help;
  try {
    help = (await execute(binary, ['--help'], { signal, cwd, timeoutMs: 15000,
      processName: 'Antigravity' })).stdout;
  } catch (error) {
    if (signal?.aborted) throw error;
    throw new AuditError('AGY_CLI_UNSUPPORTED',
      `DSH Host 无法运行 Antigravity CLI 帮助：${binary}`,
      '确认宿主操作系统和架构匹配，并配置可运行的 agy。');
  }
  const missing = ['--print', '--model', '--effort', '--json-schema', '--output-format']
    .filter(flag => !help.includes(flag));
  if (missing.length) throw new AuditError('AGY_CLI_UNSUPPORTED',
    `Antigravity CLI 缺少审计所需选项：${missing.join('、')}`,
    '升级 DSH Host 上的 Antigravity CLI，或在面板指定支持这些选项的可执行文件。');
  const listed = models ? await readAgyModels({ binary, signal }) : null;
  return { binary, models: listed, authenticated: listed !== null };
}

export function classifyAgyFailure(message) {
  if (/authentication (required|failed)|please sign in|not logged in|unauthorized/i.test(message)) {
    return new AuditError('AGY_AUTH', 'Antigravity CLI 尚未登录。',
      '在 DSH Host 的终端运行一次 agy，按提示完成 Google 登录后重试。');
  }
  if (/quota|credit|entitlement|payment/i.test(message)) {
    return new AuditError('AGY_QUOTA', 'Antigravity 账户额度不足。',
      '检查账户使用额度；修复后可重新开启定时审计。');
  }
  if (/model .*(not found|not available|unsupported)|effort .*(not|invalid)/i.test(message)) {
    return new AuditError('AGY_MODEL', '指定模型或思考等级不可用。',
      '检查账户权限是否支持所选模型和思考强度。');
  }
  const transient = /429|rate.?limit|timeout|timed out|503|502|connection|unavailable/i.test(message);
  return new AuditError(transient ? 'AGY_TRANSIENT' : 'AGY_EXECUTION',
    message.slice(0, 2000), transient ? '稍后有限重试；检查服务状态。' : '检查 Antigravity 配置及执行记录。',
    transient);
}

/** Read the print-mode JSON envelope; a successful run carries the report in `response`. */
export function parseAgyResult(stdout) {
  let envelope;
  try { envelope = JSON.parse(String(stdout ?? '').trim()); }
  catch { throw classifyAgyFailure('Antigravity 输出不是 JSON。'); }
  if (envelope === null || typeof envelope !== 'object') throw classifyAgyFailure('Antigravity 输出无效。');
  const status = String(envelope.status ?? '').toUpperCase();
  const message = typeof envelope.error === 'string' && envelope.error.trim()
    ? envelope.error.trim() : '';
  if (message || status === 'ERROR' || status === 'FAILED') throw classifyAgyFailure(message || status);
  let result;
  try { result = JSON.parse(String(envelope.response ?? '').trim()); }
  catch { throw new AuditError('AGY_REPORT_INVALID', 'Antigravity 报告不是 JSON。',
    '确认所选模型支持结构化输出，并检查执行记录。'); }
  if (typeof result?.report !== 'string' || !Array.isArray(result.documentChanges)) {
    throw new AuditError('AGY_REPORT_INVALID', 'Antigravity 报告缺少必需字段。',
      '确认所选模型支持结构化输出，并检查执行记录。');
  }
  return { ...result, threadId: envelope.conversation_id || undefined, usage: envelope.usage };
}

export function agyArgs({ settings, snapshot }) {
  return ['--print', snapshot.prompt, '--model', settings.model, '--effort', settings.effort,
    '--json-schema', snapshot.schemaPath, '--output-format', 'json', '--sandbox',
    '--disable-slash-commands'];
}

export async function runAgy({ record, settings, snapshot, signal, onAttempt = async () => {} }) {
  const binary = await resolveAgy(settings.agyPath);
  const args = agyArgs({ settings, snapshot });
  for (let attempt = 1; attempt <= 3; attempt++) {
    signal.throwIfAborted();
    record.attempts = attempt;
    await onAttempt();
    try {
      const output = await execute(binary, args, { cwd: snapshot.path, signal,
        timeoutMs: settings.timeoutMs ?? 3600000, processName: 'Antigravity',
        classify: classifyAgyFailure });
      return parseAgyResult(output.stdout);
    } catch (error) {
      // A non-zero exit still carries the structured envelope on stdout; its
      // own message is more precise than the generic process failure.
      if (typeof error?.stdout === 'string' && error.stdout.trim().startsWith('{')) {
        try { parseAgyResult(error.stdout); }
        catch (parsed) { if (parsed?.code) error = parsed; }
      }
      if (!error.transient || attempt === 3 || signal.aborted) throw error;
      await new Promise((resolve, reject) => {
        const abort = () => { clearTimeout(timer); reject(signal.reason); };
        const timer = setTimeout(() => { signal.removeEventListener('abort', abort); resolve(); },
          attempt * 5000);
        signal.addEventListener('abort', abort, { once: true });
        if (signal.aborted) abort();
      });
    }
  }
}
