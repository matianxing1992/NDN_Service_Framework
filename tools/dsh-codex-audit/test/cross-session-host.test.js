import test from 'node:test';
import assert from 'node:assert/strict';
import { mkdtemp, writeFile, readFile, rm } from 'node:fs/promises';
import { join } from 'node:path';
import { Context } from '@deepseek-ai/cordis';
import CodexAudit from '../lib/index.js';
import { execute } from '../lib/codex-runner.js';

// Same-workspace history is background evidence: it reaches the snapshot, never the
// focused window, and it must disappear when the setting is off.
test('another session in the same workspace reaches the snapshot as labelled background', async () => {
  const root = await mkdtemp('/tmp/dsh-audit-cross-session-');
  const ctx = new Context();
  let host;
  let durable;
  const now = Date.now();
  const logs = {
    primary: [{ seq: 1, time: now, type: 'user/message', data: { id: 'p1', content: 'current task' } }],
    other: [{ seq: 1, time: now - 1000, type: 'user/message',
      data: { id: 'o1', content: 'earlier conversation about the design' } }],
  };
  try {
    await execute('git', ['-C', root, 'init', '-q']);
    await writeFile(join(root, 'source.cpp'), 'content');
    await execute('git', ['-C', root, 'add', 'source.cpp']);
    await execute('git', ['-C', root, '-c', 'user.name=Test', '-c', 'user.email=t@example.invalid',
      '-c', 'commit.gpgsign=false', 'commit', '-qm', 'fixture']);
    ctx.provide('logger', { error() {}, warn() {} });
    ctx.provide('agents', { get: id => id === 'primary' ? { status: 'idle' } : undefined });
    ctx.provide('sessionQuery', {
      observeSession: async id => ({ header: { id, cwd: root, createdAt: now },
        cursor: logs[id].length, events: logs[id].slice(), [Symbol.dispose]() {} }),
      listSessions: async () => [
        { header: { id: 'primary', cwd: root, createdAt: now }, live: true, persisted: true },
        { header: { id: 'other', cwd: root, createdAt: now - 1000 }, live: false, persisted: true },
        { header: { id: 'elsewhere', cwd: '/other', createdAt: now }, live: false, persisted: true },
        { header: { id: 'child', cwd: root, createdAt: now, origin: 'subagent' }, live: false, persisted: true },
      ],
    });
    ctx.provide('storageDomain', { open: async () => ({ table: () => ({
      get: () => durable, put: async (key, value) => { durable = structuredClone(value); },
    }), close() {} }) });
    host = new CodexAudit(ctx);
    await host.ready;
    host.manager.models = [{ id: 'gpt-6.2-sol', efforts: ['medium', 'high'], defaultEffort: 'high' }];
    await host.manager.configure('primary', { enabled: true, model: 'gpt-6.2-sol', effort: 'high',
      intervalHours: 3 });
    // The snapshot directory is disposed when the audit settles, so read it in-run.
    let snapshot;
    let files;
    host.manager.run = async request => {
      snapshot = request.snapshot;
      files = {
        cross: await readFile(join(snapshot.path, '__audit_input__/cross-session-0000.jsonl'), 'utf8'),
        index: await readFile(join(snapshot.path, '__audit_input__/cross-session.txt'), 'utf8'),
        focus: await readFile(join(snapshot.path, '__audit_input__/focus-0000.jsonl'), 'utf8'),
      };
      return { report: 'cross-session fixture' };
    };
    host.manager.deliver = async () => ({ messageId: 'fixture' });
    const record = await host.manager.start('primary');
    assert.equal(record.status, 'completed');
    assert.deepEqual(snapshot.basis.crossSessions.map(entry => entry.id), ['other']);
    assert.match(files.cross, /earlier conversation about the design/);
    assert.doesNotMatch(files.cross, /current task/);
    assert.match(files.index, /other/);
    assert.match(files.focus, /current task/);
    assert.doesNotMatch(files.focus, /earlier conversation about the design/);
    assert.match(snapshot.prompt, /跨会话背景/);
  } finally {
    await ctx.fiber.dispose();
    await rm(root, { recursive: true, force: true });
  }
});

test('turning the setting off keeps other sessions out of the snapshot', async () => {
  const root = await mkdtemp('/tmp/dsh-audit-cross-session-off-');
  const ctx = new Context();
  let host;
  let durable;
  let listed = 0;
  const now = Date.now();
  try {
    await execute('git', ['-C', root, 'init', '-q']);
    await writeFile(join(root, 'source.cpp'), 'content');
    await execute('git', ['-C', root, 'add', 'source.cpp']);
    await execute('git', ['-C', root, '-c', 'user.name=Test', '-c', 'user.email=t@example.invalid',
      '-c', 'commit.gpgsign=false', 'commit', '-qm', 'fixture']);
    ctx.provide('logger', { error() {}, warn() {} });
    ctx.provide('agents', { get: id => id === 'primary' ? { status: 'idle' } : undefined });
    ctx.provide('sessionQuery', {
      observeSession: async id => ({ header: { id, cwd: root, createdAt: now },
        cursor: 1, events: [{ seq: 1, time: now, type: 'user/message',
          data: { id: 'p1', content: 'current task' } }], [Symbol.dispose]() {} }),
      listSessions: async () => { listed += 1; return []; },
    });
    ctx.provide('storageDomain', { open: async () => ({ table: () => ({
      get: () => durable, put: async (key, value) => { durable = structuredClone(value); },
    }), close() {} }) });
    host = new CodexAudit(ctx);
    await host.ready;
    host.manager.models = [{ id: 'gpt-6.2-sol', efforts: ['medium', 'high'], defaultEffort: 'high' }];
    await host.manager.configure('primary', { enabled: true, model: 'gpt-6.2-sol', effort: 'high',
      intervalHours: 3, crossSession: { enabled: false } });
    let snapshot;
    host.manager.run = async request => { snapshot = request.snapshot; return { report: 'off' }; };
    host.manager.deliver = async () => ({ messageId: 'fixture' });
    const record = await host.manager.start('primary');
    assert.equal(record.status, 'completed');
    assert.deepEqual(snapshot.basis.crossSessions, []);
    assert.equal(listed, 0);
  } finally {
    await ctx.fiber.dispose();
    await rm(root, { recursive: true, force: true });
  }
});
