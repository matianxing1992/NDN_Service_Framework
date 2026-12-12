import assert from 'node:assert/strict';
import { spawnSync } from 'node:child_process';
import { mkdtempSync, readdirSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import test from 'node:test';
import { fileURLToPath } from 'node:url';

const bridge = fileURLToPath(new URL('./server.mjs', import.meta.url));

test('headless delegation sends the exact task through EOF and propagates failures', (t) => {
  const workspace = mkdtempSync(join(tmpdir(), 'delegate-test-'));
  t.after(() => rmSync(workspace, { recursive: true, force: true }));
  const worker = join(workspace, 'fake-dsh');
  writeFileSync(worker, `#!/usr/bin/env node
const fs = require('node:fs');
const args = process.argv.slice(2);
if (args[args.length - 1] !== '-') process.exit(2);
const patch = fs.readFileSync(args[args.indexOf('--patch') + 1], 'utf8');
if (!patch.includes('id: credentials') || !patch.includes('disabled: false') ||
    !patch.includes('provider: open-design') || !patch.includes('model: deepseek-v4.1-flash'))
  process.exit(3);
const task = fs.readFileSync(0, 'utf8');
if (task === 'missing') console.error('MISSING_CREDENTIAL');
else if (task !== 'empty') process.stdout.write(task);
`, { mode: 0o700 });
  const run = (task) => {
    const payload = { jsonrpc: '2.0', id: 1, method: 'tools/call',
      params: { name: 'delegate_work', arguments: { workspace, task } } };
    const result = spawnSync(process.execPath, [bridge], {
      input: JSON.stringify(payload) + '\n', encoding: 'utf8', timeout: 10000,
      env: { HOME: workspace, PATH: process.env.PATH, TMPDIR: workspace, DSH_BIN: worker },
    });
    assert.equal(result.status, 0, result.stderr);
    assert.deepEqual(readdirSync(workspace).sort(), ['.codex', 'fake-dsh']);
    assert.deepEqual(readdirSync(join(workspace, '.codex/dsh-delegate')), []);
    return JSON.parse(JSON.parse(result.stdout).result.content[0].text);
  };
  const task = 'two lines\n第二行';
  const ok = run(task);
  assert.equal(ok.status, 'completed');
  assert.equal(ok.stdoutTail, task);
  for (const [prompt, reason] of [['missing', 'PROVIDER_CREDENTIAL_MISSING'],
                                  ['empty', 'EMPTY_WORKER_RESPONSE']]) {
    const result = run(prompt);
    assert.equal(result.status, 'failed');
    assert.equal(result.reason, reason);
  }
});
