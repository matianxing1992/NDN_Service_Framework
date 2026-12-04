import test from 'node:test';
import assert from 'node:assert/strict';
import { mkdtemp, writeFile, mkdir, readFile, rm, symlink } from 'node:fs/promises';
import { join } from 'node:path';
import { execute } from '../lib/codex-runner.js';
import { createSnapshot, digest, checkSnapshotCurrent, describeBasis, describeConversationInput } from '../lib/snapshot.js';

test('snapshot includes dirty tracked, untracked and ignored active Spec without credentials or escaping links', async () => {
  const root = await mkdtemp('/tmp/dsh-audit-source-test-');
  let snapshot;
  try {
    const git = args => execute('git', ['-C', root, ...args]);
    await git(['init', '-q']);
    await writeFile(join(root, 'source.cpp'), 'old source');
    await writeFile(join(root, 'deleted.cpp'), 'retired source');
    await writeFile(join(root, 'staged.cpp'), 'old staged source');
    await writeFile(join(root, '.gitignore'), 'specs/\n');
    await git(['add', 'source.cpp', 'deleted.cpp', 'staged.cpp', '.gitignore']);
    await git(['-c', 'user.name=Audit Test', '-c', 'user.email=audit@example.invalid',
      '-c', 'commit.gpgsign=false', 'commit', '-qm', 'fixture']);
    const baseline = await createSnapshot({ cwd: root, seq: 41, baselineOnly: true });
    assert.equal(baseline.path, undefined, 'activation capture retains hashes without copying a scratch tree');
    await writeFile(join(root, 'source.cpp'), 'intermediate staged source');
    await writeFile(join(root, 'staged.cpp'), 'staged-only change');
    await git(['add', 'source.cpp', 'staged.cpp']);
    await writeFile(join(root, 'source.cpp'), 'uncommitted source');
    await rm(join(root, 'deleted.cpp'));
    await writeFile(join(root, 'new.cpp'), 'untracked source');
    await mkdir(join(root, 'specs/224'), { recursive: true });
    await writeFile(join(root, 'specs/224/spec.md'), 'actual ignored active Spec');
    await mkdir(join(root, '.specify'));
    await writeFile(join(root, '.specify/feature.json'), JSON.stringify({ feature_directory: 'specs/224' }));
    await writeFile(join(root, '.env'), 'must not copy');
    await mkdir(join(root, 'credentials'));
    await writeFile(join(root, 'credentials/auth.json'), 'must not copy');
    await symlink('/etc/hosts', join(root, 'outside.txt'));
    snapshot = await createSnapshot({ cwd: root, conversation: [
      JSON.stringify({ seq: 41, time: Date.now(), type: 'user/message', data: 'historical task' }),
      JSON.stringify({ seq: 42, time: Date.now(), type: 'tool/result', data: 'current work' }),
    ].join('\n'), seq: 42, period: { id: 'enabled', baseline }, trigger: 'scheduled',
      prompt: 'audit only', signal: new AbortController().signal });
    assert.equal(await readFile(join(snapshot.path, 'source.cpp'), 'utf8'), 'uncommitted source');
    assert.equal(await readFile(join(snapshot.path, 'new.cpp'), 'utf8'), 'untracked source');
    assert.equal(await readFile(join(snapshot.path, 'specs/224/spec.md'), 'utf8'), 'actual ignored active Spec');
    assert.equal(snapshot.hashes['source.cpp'], digest('uncommitted source'));
    assert.equal(snapshot.hashes['.env'], undefined);
    assert.equal(snapshot.hashes['credentials/auth.json'], undefined);
    assert.equal(snapshot.hashes['outside.txt'], undefined);
    assert.equal(snapshot.basis.seq, 42);
    assert.equal(snapshot.basis.sourceMode, 'working-tree');
    assert.equal(snapshot.basis.scope.kind, 'since-enable');
    const focused = await readFile(join(snapshot.path, '__audit_input__/focus-0000.jsonl'), 'utf8');
    assert.ok(focused.includes('current work') && !focused.includes('historical task'));
    const changes = JSON.parse(await readFile(join(snapshot.path, '__audit_input__/source-changes.json'), 'utf8'));
    assert.equal(changes.changes.find(change => change.path === 'deleted.cpp').kind, 'deleted');
    assert.match(snapshot.prompt, /快照.*未提供的历史证据不等于/);
    assert.equal(await readFile(join(snapshot.path, 'staged.cpp'), 'utf8'), 'staged-only change');
    assert.equal(snapshot.hashes['deleted.cpp'], undefined);
    assert.deepEqual(snapshot.basis.workingTreeChanges.find(r => r.path === 'source.cpp'),
      { path: 'source.cpp', index: 'M', worktree: 'M' });
    assert.equal(snapshot.basis.workingTreeChanges.find(r => r.path === 'deleted.cpp').worktree, 'D');
    assert.match(snapshot.prompt, /HEAD=.*仅为基线/);
    assert.match(snapshot.prompt, /不能因为 HEAD 未变而忽略未提交修改/);
    assert.equal((await checkSnapshotCurrent(snapshot)).stale, false);
    await writeFile(join(root, 'source.cpp'), 'DSH work continued');
    const check = await checkSnapshotCurrent(snapshot);
    assert.equal(check.stale, true);
    assert.deepEqual(check.changedFiles, ['source.cpp']);
    await writeFile(join(root, 'added-consumer.cpp'), 'new code after audit began');
    assert.equal((await checkSnapshotCurrent(snapshot)).changedCount, 2);
    const next = await createSnapshot({ cwd: root, conversation: '', seq: 43, prompt: 'audit' });
    try {
      assert.equal(next.basis.head, snapshot.basis.head);
      assert.equal(await readFile(join(next.path, 'source.cpp'), 'utf8'), 'DSH work continued');
      assert.notEqual(next.basis.manifestHash, snapshot.basis.manifestHash);
    } finally { await next.dispose(); }
  } finally {
    await snapshot?.dispose();
    await rm(root, { recursive: true, force: true });
  }
});

test('legacy history does not invent an uncommitted-file count', () => {
  assert.match(describeBasis({ head: 'old' }), /旧记录未保存工作区改动清单/);
});

test('focused transcript descriptors use the recorded focus budget', () => {
  const kept = describeConversationInput({ totalEvents: 20, totalBytes: 2048,
    focus: { events: 5, keptEvents: 5, omittedEvents: 0, oversizedEvents: 0,
      bytes: 1024, fromSeq: 10, toSeq: 14 } }, 'focused');
  assert.match(kept, /本期 focused 窗口 5 条/);
  assert.doesNotMatch(kept, /旧记录未保存输入统计/);
  const omitted = describeConversationInput({ totalEvents: 20, totalBytes: 2048,
    focus: { events: 5, keptEvents: 3, omittedEvents: 2, oversizedEvents: 1,
      bytes: 512, fromSeq: 10, toSeq: 14 } }, 'focused');
  assert.match(omitted, /省略较旧的 2 条/);
  assert.match(omitted, /含 1 条单条超限/);
  assert.match(omitted, /省略部分内容未知/);
});

test('a transcript beyond the background budget still snapshots and states what was omitted', async () => {
  const root = await mkdtemp('/tmp/dsh-audit-overflow-');
  let snapshot;
  try {
    const git = args => execute('git', ['-C', root, ...args]);
    await git(['init', '-q']);
    await writeFile(join(root, 'source.cpp'), 'source');
    await git(['add', 'source.cpp']);
    await git(['-c', 'user.name=Audit Test', '-c', 'user.email=audit@example.invalid',
      '-c', 'commit.gpgsign=false', 'commit', '-qm', 'fixture']);
    const now = Date.now();
    const events = [];
    for (let seq = 1; seq <= 3000; seq += 1) {
      events.push(JSON.stringify({ seq, time: now - 2 * 3600000, type: 'tool/result',
        data: 'z'.repeat(8192) }));
    }
    for (let seq = 3001; seq <= 3010; seq += 1) {
      events.push(JSON.stringify({ seq, time: now - 60000, type: 'tool/result', data: 'recent' }));
    }
    snapshot = await createSnapshot({ cwd: root, conversation: events.join('\n'), seq: 3010,
      prompt: 'audit only', trigger: 'manual', intervalHours: 1 });
    const conversation = snapshot.basis.conversation;
    assert.equal(conversation.totalEvents, 3010);
    assert.ok(conversation.background.omittedEvents > 0);
    assert.equal(conversation.background.omittedEvents + conversation.background.keptEvents, 3010);
    assert.ok(conversation.background.bytes <= 16 * 1024 * 1024);
    assert.equal(conversation.focus.events, 10);
    assert.equal(conversation.focus.omittedEvents, 0);
    assert.match(snapshot.prompt, /历史背景纳入/);
    assert.match(snapshot.prompt, /本期 focused 窗口 10 条/);
    assert.match(snapshot.prompt, /省略部分内容未知/);
    assert.match(snapshot.prompt, /本期 focused 窗口 10 条，纳入/);
    assert.match(snapshot.prompt, /本期 focused 窗口 10 条，纳入.*；未省略/);
    assert.match(snapshot.prompt, /seq 3001–3010|seq 3001-3010/);
    assert.doesNotMatch(snapshot.prompt, /旧记录未保存输入统计/);
    const focusText = await readFile(join(snapshot.path, '__audit_input__/focus.txt'), 'utf8');
    assert.match(focusText, /本期 focused 窗口 10 条，纳入/);
    assert.doesNotMatch(focusText, /旧记录未保存输入统计/);
    const conversationText = await readFile(join(snapshot.path, '__audit_input__/conversation.txt'), 'utf8');
    assert.match(conversationText, /被省略的旧事件不在快照内/);
    const first = await readFile(join(snapshot.path, '__audit_input__/conversation-0000.jsonl'), 'utf8');
    assert.ok(JSON.parse(first.split('\n')[0]).seq > 1,
      'the oldest retained chunk starts after the omitted events');
    const focus = await readFile(join(snapshot.path, '__audit_input__/focus-0000.jsonl'), 'utf8');
    assert.match(focus, /recent/);
    const focusText = await readFile(join(snapshot.path, '__audit_input__/focus.txt'), 'utf8');
    assert.match(focusText, /本期 focused 窗口 10 条/);
    assert.doesNotMatch(focusText, /旧记录未保存输入统计/);
  } finally {
    await snapshot?.dispose();
    await rm(root, { recursive: true, force: true });
  }
});

test('a missing focused section is reported as missing, not as an old record', () => {
  const text = describeConversationInput({ totalEvents: 1, totalBytes: 1,
    background: { keptEvents: 1, omittedEvents: 0, oversizedEvents: 0, bytes: 1,
      fromSeq: 1, toSeq: 1 } }, 'focused');
  assert.match(text, /本快照未包含输入统计/);
  assert.doesNotMatch(text, /旧记录未保存输入统计/);
});

test('a legacy focused-key basis falls back to the missing-statistics message', () => {
  const text = describeConversationInput({ totalEvents: 1, totalBytes: 1,
    focused: { keptEvents: 1, omittedEvents: 0, oversizedEvents: 0, bytes: 1,
      fromSeq: 1, toSeq: 1 } }, 'focused');
  assert.match(text, /本快照未包含输入统计/);
  assert.doesNotMatch(text, /旧记录未保存输入统计/);
});

test('a malformed feature pointer does not block the snapshot', async () => {
  const root = await mkdtemp('/tmp/dsh-audit-feature-');
  try {
    const git = args => execute('git', ['-C', root, ...args]);
    await git(['init', '-q']);
    await writeFile(join(root, 'source.cpp'), 'source');
    await mkdir(join(root, '.specify'));
    await writeFile(join(root, '.specify/feature.json'), '{not json');
    await git(['add', 'source.cpp']);
    await git(['-c', 'user.name=Audit Test', '-c', 'user.email=audit@example.invalid',
      '-c', 'commit.gpgsign=false', 'commit', '-qm', 'fixture']);
    const snapshot = await createSnapshot({ cwd: root, conversation: '', seq: 1,
      prompt: 'audit', trigger: 'manual', intervalHours: 1 });
    try {
      assert.equal(snapshot.basis.feature, null);
      assert.ok(snapshot.basis.featureError);
      assert.match(snapshot.prompt, /活动 Spec 指针无法读取/);
    } finally { await snapshot.dispose(); }
  } finally { await rm(root, { recursive: true, force: true }); }
});
