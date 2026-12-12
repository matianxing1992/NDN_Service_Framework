#!/usr/bin/env node
/**
 * Codex -> DSH delegation bridge (stdio MCP).
 *
 * Codex keeps planning, cross-file integration, builds, tests and the final
 * commit. This server hands one bounded, file-scoped mechanical task to a
 * headless DSH worker that runs with `--permission-mode workspace-write` and
 * `--approval-policy never`. It never commits, resets or pushes, and it never
 * receives an API key: the route patch pins the `open-design` provider and lets
 * DSH resolve its own stored credentials.
 *
 * Tools:
 *   delegate_work   run one scoped task and return a bounded report
 *   delegate_status report the resolved configuration without running DSH
 */
import { spawn } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync, existsSync, mkdirSync, statSync } from 'node:fs';
import { tmpdir, homedir } from 'node:os';
import path from 'node:path';

const ALLOWED_MODELS = new Set(['deepseek-v4.1-flash', 'deepseek-v4.1-flash-eco']);
const DEFAULT_MODEL = 'deepseek-v4.1-flash';
const TASK_LIMIT = 16000;
const DEFAULT_TIMEOUT_MS = 900000;
const MAX_TIMEOUT_MS = 1800000;
const STDOUT_TAIL = 16000;
const STDERR_TAIL = 2400;
const STATE_DIR = path.join(homedir(), '.codex', 'dsh-delegate');
const LOCK_PATH = path.join(STATE_DIR, 'worker.lock');
const TEMPLATE_PATCH = path.join(path.dirname(new URL(import.meta.url).pathname), 'route-patch.yml.in');

function log(...args) {
  process.stderr.write('[codex-dsh-delegate] ' + args.join(' ') + '\n');
}

function resolveDsh() {
  return process.env.DSH_BIN || 'dsh';
}

/** Build the route patch that declares the open-design route and pins the model.
 *
 * The headless profile ships with the `deepseek-official` route, so the patch
 * must both declare `open-design` and select it; credentials stay with DSH
 * (`OPEN_DESIGN_API_KEY` or its credential store), never with this bridge.
 */
function routePatch(model) {
  if (!existsSync(TEMPLATE_PATCH)) {
    throw new Error('ROUTE_TEMPLATE_MISSING:' + TEMPLATE_PATCH);
  }
  return readFileSync(TEMPLATE_PATCH, 'utf8').replaceAll('__MODEL__', model);
}

function tail(text, limit) {
  if (!text) return '';
  return text.length <= limit ? text : text.slice(text.length - limit);
}

/** Drop obvious secret-bearing lines before anything reaches the Codex log. */
function scrub(text) {
  return text.split('\n').filter((line) => {
    const lower = line.toLowerCase();
    return !['authorization', 'bearer', 'api key', 'api_key', 'secret', 'password', 'token=']
      .some((needle) => lower.includes(needle));
  }).join('\n');
}

function acquireLock() {
  mkdirSync(STATE_DIR, { recursive: true, mode: 0o700 });
  try {
    writeFileSync(LOCK_PATH, JSON.stringify({ pid: process.pid, at: Date.now() }), { flag: 'wx' });
    return true;
  } catch (error) {
    if (error.code !== 'EEXIST') throw error;
    const age = Date.now() - statSync(LOCK_PATH).mtimeMs;
    if (age > MAX_TIMEOUT_MS + 60000) {
      rmSync(LOCK_PATH, { force: true });
      writeFileSync(LOCK_PATH, JSON.stringify({ pid: process.pid, at: Date.now() }), { flag: 'wx' });
      return true;
    }
    return false;
  }
}

function releaseLock() {
  try { rmSync(LOCK_PATH, { force: true }); } catch { /* best effort */ }
}

function runDsh({ workspace, task, model, timeoutMs }) {
  const dir = mkdtempSync(path.join(tmpdir(), 'codex-dsh-'));
  const patchPath = path.join(dir, 'route.yml');
  writeFileSync(patchPath, routePatch(model), { mode: 0o600 });
  const started = Date.now();
  return new Promise((resolve) => {
    const child = spawn(resolveDsh(), [
      '--profile', 'headless',
      '--patch', patchPath,
      '--permission-mode', 'workspace-write',
      '--approval-policy', 'never',
      '-',
    ], { cwd: workspace, env: { ...process.env, DSH_DELEGATE_WORKER: 'codex' }, detached: true });
    let out = '';
    let err = '';
    let killed = false;
    const timer = setTimeout(() => {
      killed = true;
      try { process.kill(-child.pid, 'SIGTERM'); } catch { /* already gone */ }
      setTimeout(() => { try { process.kill(-child.pid, 'SIGKILL'); } catch { /* already gone */ } }, 3000);
    }, timeoutMs);
    child.stdout.on('data', (chunk) => { out += chunk.toString(); if (out.length > 4 * STDOUT_TAIL) out = out.slice(-2 * STDOUT_TAIL); });
    child.stderr.on('data', (chunk) => { err += chunk.toString(); if (err.length > 8 * STDERR_TAIL) err = err.slice(-4 * STDERR_TAIL); });
    child.on('error', (error) => {
      clearTimeout(timer);
      rmSync(dir, { recursive: true, force: true });
      resolve({ status: 'failed', reason: 'SPAWN_FAILED:' + error.message });
    });
    child.on('close', (code, signal) => {
      clearTimeout(timer);
      rmSync(dir, { recursive: true, force: true });
      // DSH reports a missing provider credential on stderr and still exits 0;
      // surface that as a failed run instead of an empty success.
      const missingCredential = /MISSING_CREDENTIAL|no credential for provider route/.test(err);
      resolve({
        status: missingCredential ? 'failed'
          : killed ? 'timeout' : code === 0 ? 'completed' : 'failed',
        ...(missingCredential ? { reason: 'PROVIDER_CREDENTIAL_MISSING' } : {}),
        exitCode: code,
        signal,
        durationSeconds: Math.round((Date.now() - started) / 100) / 10,
        stdoutTail: scrub(out),
        stderrTail: scrub(tail(err, STDERR_TAIL)),
      });
    });
  });
}

const TOOLS = [
  {
    name: 'delegate_work',
    description: 'Hand one bounded, file-scoped mechanical task to headless DSH (open-design deepseek-v4.1-flash). Codex keeps planning, integration, builds, tests and the commit.',
    inputSchema: {
      type: 'object',
      properties: {
        workspace: { type: 'string', description: 'Absolute path to the isolated checkout the worker may write.' },
        task: { type: 'string', description: 'Self-contained handoff: goal, allowed files, baselines, constraints, acceptance, report format.' },
        model: { type: 'string', enum: [...ALLOWED_MODELS] },
        timeout_ms: { type: 'integer', minimum: 60000, maximum: MAX_TIMEOUT_MS },
      },
      required: ['workspace', 'task'],
    },
  },
  {
    name: 'delegate_status',
    description: 'Report the resolved worker configuration (no DSH run).',
    inputSchema: { type: 'object', properties: {} },
  },
];

async function callTool(name, args = {}) {
  if (name === 'delegate_status') {
    return {
      dsh: resolveDsh(),
      profile: 'headless',
      provider: 'open-design',
      model: DEFAULT_MODEL,
      allowedModels: [...ALLOWED_MODELS],
      routeTemplate: TEMPLATE_PATCH,
      taskLimit: TASK_LIMIT,
      defaultTimeoutMs: DEFAULT_TIMEOUT_MS,
      lock: LOCK_PATH,
      busy: existsSync(LOCK_PATH),
    };
  }
  if (name !== 'delegate_work') throw new Error('UNKNOWN_TOOL:' + name);

  const workspace = String(args.workspace || '');
  const task = String(args.task || '');
  const model = String(args.model || DEFAULT_MODEL);
  const timeoutMs = Number(args.timeout_ms || DEFAULT_TIMEOUT_MS);
  if (!path.isAbsolute(workspace) || !existsSync(workspace)) throw new Error('WORKSPACE_INVALID');
  if (!task.trim()) throw new Error('TASK_EMPTY');
  if (task.length > TASK_LIMIT) throw new Error('TASK_TOO_LONG:' + task.length);
  if (!ALLOWED_MODELS.has(model)) throw new Error('MODEL_NOT_ALLOWED:' + model);
  if (!(timeoutMs >= 60000 && timeoutMs <= MAX_TIMEOUT_MS)) throw new Error('TIMEOUT_OUT_OF_RANGE');

  // Fail fast with the remedy instead of spawning a run that cannot answer.
  if (!process.env.OPEN_DESIGN_API_KEY) {
    return {
      status: 'failed',
      reason: 'OPEN_DESIGN_API_KEY_MISSING',
      remedy: 'Export OPEN_DESIGN_API_KEY for headless runs, or store an open-design credential DSH can resolve. The web profile does not share env credentials with the headless profile.',
    };
  }
  if (!acquireLock()) return { status: 'busy', reason: 'ANOTHER_DELEGATE_RUNNING' };
  try {
    return await runDsh({ workspace, task, model, timeoutMs });
  } finally {
    releaseLock();
  }
}

// ---- minimal stdio MCP framing -------------------------------------------
let buffer = '';
process.stdin.setEncoding('utf8');
process.stdin.on('data', async (chunk) => {
  buffer += chunk;
  let index;
  while ((index = buffer.indexOf('\n')) >= 0) {
    const line = buffer.slice(0, index).trim();
    buffer = buffer.slice(index + 1);
    if (!line) continue;
    let message;
    try { message = JSON.parse(line); } catch { continue; }
    const reply = async (payload) => process.stdout.write(JSON.stringify({ jsonrpc: '2.0', id: message.id, ...payload }) + '\n');
    try {
      if (message.method === 'initialize') {
        await reply({ result: { protocolVersion: message.params?.protocolVersion || '2024-11-05', capabilities: { tools: {} }, serverInfo: { name: 'codex-dsh-delegate', version: '1.0.0' } } });
      } else if (message.method === 'tools/list') {
        await reply({ result: { tools: TOOLS } });
      } else if (message.method === 'tools/call') {
        const result = await callTool(message.params?.name, message.params?.arguments || {});
        await reply({ result: { content: [{ type: 'text', text: JSON.stringify(result, null, 2) }] } });
      } else if (message.method === 'notifications/initialized') {
        // no response
      } else if (message.id !== undefined) {
        await reply({ error: { code: -32601, message: 'METHOD_NOT_FOUND:' + message.method } });
      }
    } catch (error) {
      await reply({ error: { code: -32000, message: String(error.message || error) } });
    }
  }
});

if (process.argv.includes('--print-config')) {
  log(JSON.stringify(routePatch(DEFAULT_MODEL)));
  process.exit(0);
}
log('ready (stdio MCP). tools: delegate_work, delegate_status');
