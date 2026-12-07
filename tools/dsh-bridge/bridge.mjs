#!/usr/bin/env node
// MCP stdio server exposing one tool: delegate_ndnsf.
//
// It boots a headless DSH session that runs the delegated prompt on a fixed
// provider/model (default: open-design / deepseek-v4.1-flash), so the caller's
// own model is never used for the delegated work. The model override is applied
// through `dsh --patch`, which layers over the profile without editing it.

import { spawn } from 'node:child_process';
import { mkdtemp, readFile, realpath, rm, writeFile } from 'node:fs/promises';
import { existsSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve, sep } from 'node:path';
import { createInterface } from 'node:readline';

const WORKSPACE = process.env.DSH_BRIDGE_WORKSPACE || '/home/tianxing/NDN/NDNSF';
const DSH_BIN = process.env.DSH_BRIDGE_DSH || join(process.env.HOME, '.local/bin/dsh');
const PROFILE = process.env.DSH_BRIDGE_PROFILE || 'web';
const PROVIDER = process.env.DSH_BRIDGE_PROVIDER || 'open-design';
const MODEL = process.env.DSH_BRIDGE_MODEL || 'deepseek-v4.1-flash';
const TIMEOUT_MS = Number(process.env.DSH_BRIDGE_TIMEOUT_MS || 1800000);
const KEY_ENV = 'OPEN_DESIGN_API_KEY';
// The provider's endpoint lives in the profile that already declares it; read it
// from there rather than duplicating the URL in this file.
const SOURCE_PROFILE = process.env.DSH_BRIDGE_SOURCE_PROFILE || 'web';

const TOOLS = [
  {
    name: 'delegate_ndnsf',
    description:
      'Delegate a scoped task to a headless DSH session running a Flash model. ' +
      'Use for bounded code changes in the NDNSF workspace. The delegated run is ' +
      'non-interactive and returns its final message; review its diff yourself.',
    inputSchema: {
      type: 'object',
      properties: {
        prompt: { type: 'string', description: 'Complete self-contained task text.' },
        cwd: { type: 'string', description: 'Working directory inside the workspace.' },
      },
      required: ['prompt'],
    },
  },
];

function send(message) {
  process.stdout.write(JSON.stringify(message) + '\n');
}

function reply(id, result) {
  send({ jsonrpc: '2.0', id, result });
}

function fail(id, code, message) {
  send({ jsonrpc: '2.0', id, error: { code, message } });
}

/** Read one key from $DSH_HOME/.credentials.yaml, without a YAML dependency. */
async function loadCredential(name) {
  if (process.env[name]) return process.env[name];
  const home = process.env.DSH_HOME || join(process.env.HOME, '.dsh');
  const file = join(home, '.credentials.yaml');
  if (!existsSync(file)) return '';
  const text = await readFile(file, 'utf8');
  const pattern = new RegExp('^\\s*' + name + ':[ \\t]*(\\S+)[ \\t]*$', 'm');
  const match = text.match(pattern);
  return match ? match[1] : '';
}

/** Read `baseURL` for the provider out of the profile that declares it. */
async function providerBaseUrl() {
  if (process.env.DSH_BRIDGE_BASE_URL) return process.env.DSH_BRIDGE_BASE_URL;
  const dump = await new Promise((resolve) => {
    const child = spawn(DSH_BIN, ['--profile', SOURCE_PROFILE, '--dump-config'], {
      env: { ...process.env, DSH_HOME: process.env.DSH_HOME || join(process.env.HOME, '.dsh') },
      stdio: ['ignore', 'pipe', 'ignore'],
    });
    let out = '';
    child.stdout.on('data', (chunk) => { out += chunk.toString(); });
    child.on('close', () => resolve(out));
    child.on('error', () => resolve(''));
  });
  const lines = dump.split('\n');
  const start = lines.findIndex((line) => line.trim() === `${PROVIDER}:`);
  if (start < 0) return '';
  for (let i = start + 1; i < lines.length; i += 1) {
    const match = lines[i].match(/^\s+baseURL:\s*(\S+)\s*$/);
    if (match) return match[1];
    if (/^\s{6}\S/.test(lines[i])) break; //下一个 provider 或同级键
  }
  return '';
}

/**
 * The delegated session follows the prompt literally: asked to "write /tmp/x
 * then reply DONE" it answered DONE with no file. Appending an explicit
 * verification clause makes an unverified claim visibly wrong instead.
 */
function withVerificationClause(prompt) {
  if (/\bverify\b/i.test(prompt)) return prompt;
  return `${prompt.trim()}\n\n` +
    'Before you answer: verify that what you were asked to change actually ' +
    'changed (re-read the file, or re-run the command). If you could not ' +
    'verify it, say what failed instead of reporting success.';
}

/** The overlay that makes the headless profile able to reach the chosen model. */
function renderPatch(baseUrl) {
  return [
    '- id: llm-pi-ai',
    '  config:',
    '    providers:',
    `      ${PROVIDER}:`,
    `        apiKeyEnv: ${KEY_ENV}`,
    '        api: openai-completions',
    `        baseURL: ${baseUrl}`,
    '        models:',
    `          - id: ${MODEL}`,
    `            name: ${MODEL}`,
    '            input:',
    '              - text',
    '              - image',
    '- id: agent-default-model',
    '  config:',
    `    provider: ${PROVIDER}`,
    `    model: ${MODEL}`,
    '',
  ].join('\n');
}

/** `git status --porcelain` for the workspace, or a marker when unavailable. */
async function worktreeSnapshot(cwd) {
  return await new Promise((resolve) => {
    const child = spawn('git', ['status', '--porcelain'], { cwd, stdio: ['ignore', 'pipe', 'ignore'] });
    let out = '';
    child.stdout.on('data', (chunk) => { out += chunk.toString(); });
    child.on('error', () => resolve('(git unavailable)'));
    child.on('close', (code) => {
      resolve(code === 0 ? out.trim() : `(git status exited ${code})`);
    });
  });
}

async function insideWorkspace(dir) {
  const root = await realpath(WORKSPACE);
  if (!dir) return root;
  // Normalize before comparing: a prefix test on the raw string lets
  // "<workspace>/../../../etc" through, and it ignores symlinks.
  const candidate = resolve(dir.startsWith('/') ? dir : join(root, dir));
  let real;
  try {
    real = await realpath(candidate);
  } catch {
    throw new Error('cwd does not exist: ' + candidate);
  }
  if (!(real === root || real.startsWith(root + sep))) {
    throw new Error('cwd must stay inside ' + root);
  }
  return real;
}

async function runDelegated(prompt, cwd) {
  const scratch = await mkdtemp(join(tmpdir(), 'dsh-bridge-'));
  // Everything below can throw, so the cleanup has to start immediately —
  // otherwise a missing provider URL or credential leaves the scratch behind.
  try {
    const patchPath = join(scratch, 'model-patch.yml');
    const before = await worktreeSnapshot(cwd);
    const apiKey = await loadCredential(KEY_ENV);
    const baseUrl = await providerBaseUrl();
    if (!baseUrl) throw new Error(`cannot resolve ${PROVIDER} baseURL from profile ${SOURCE_PROFILE}`);
    await writeFile(patchPath, renderPatch(baseUrl));

    return await runHeadless({ patchPath, prompt, cwd, apiKey, before });
  } finally {
    await rm(scratch, { recursive: true, force: true });
  }
}

async function runHeadless({ patchPath, prompt, cwd, apiKey, before }) {
  {
    return await new Promise((resolve, reject) => {
      // `dsh headless "<task>"` answers one task, prints the result, and exits.
      const child = spawn(
        DSH_BIN,
        ['headless', '--patch', patchPath, withVerificationClause(prompt)],
        {
          cwd,
          env: {
            ...process.env,
            DSH_HOME: process.env.DSH_HOME || join(process.env.HOME, '.dsh'),
            // The headless profile does not load $DSH_HOME/.credentials.yaml,
            // so the bridge passes the provider key explicitly.
            ...(apiKey ? { [KEY_ENV]: apiKey } : {}),
          },
          stdio: ['ignore', 'pipe', 'pipe'],
        },
      );

      let stdout = '';
      let stderr = '';
      child.stdout.on('data', (chunk) => { stdout += chunk.toString(); });
      child.stderr.on('data', (chunk) => { stderr += chunk.toString(); });

      const timer = setTimeout(() => {
        child.kill('SIGKILL');
        reject(new Error(`delegated run exceeded ${TIMEOUT_MS} ms`));
      }, TIMEOUT_MS);

      child.on('error', (error) => {
        clearTimeout(timer);
        reject(error);
      });
      child.on('close', (code) => {
        clearTimeout(timer);
        if (code === 0) {
          // The delegated session can claim success without doing anything, so
          // report the worktree delta alongside its own words.
          worktreeSnapshot(cwd).then((after) => {
            resolve({
              exitCode: code,
              output: stdout.trim(),
              model: `${PROVIDER}/${MODEL}`,
              worktreeChanged: after !== before,
              worktreeStatus: after,
            });
          });
          return;
        }
        reject(new Error(
          `dsh headless exited ${code}: ${(stderr || stdout).trim().slice(-2000)}`,
        ));
      });
    });
  }
}

async function main() {
  const rl = createInterface({ input: process.stdin });
  for await (const line of rl) {
    if (!line.trim()) continue;
    let message;
    try {
      message = JSON.parse(line);
    } catch {
      continue;
    }
    const { id, method, params } = message;

    if (method === 'initialize') {
      reply(id, {
        protocolVersion: params?.protocolVersion || '2024-11-05',
        capabilities: { tools: {} },
        serverInfo: { name: 'ndnsf-dsh-bridge', version: '0.1.0' },
      });
      continue;
    }
    if (method === 'tools/list') {
      reply(id, { tools: TOOLS });
      continue;
    }
    if (method === 'tools/call') {
      const name = params?.name;
      if (name !== 'delegate_ndnsf') {
        fail(id, -32601, 'unknown tool: ' + String(name));
        continue;
      }
      try {
        const args = params?.arguments || {};
        if (typeof args.prompt !== 'string' || !args.prompt.trim()) {
          throw new Error('prompt is required');
        }
        const cwd = await insideWorkspace(args.cwd);
        const out = await runDelegated(args.prompt, cwd);
        reply(id, {
          content: [{ type: 'text', text: JSON.stringify(out) }],
        });
      } catch (error) {
        reply(id, {
          content: [{ type: 'text', text: 'delegate failed: ' + error.message }],
          isError: true,
        });
      }
      continue;
    }
    if (id !== undefined) fail(id, -32601, 'unknown method: ' + String(method));
  }
}

main().catch((error) => {
  process.stderr.write(String(error && error.stack ? error.stack : error) + '\n');
  process.exit(1);
});
