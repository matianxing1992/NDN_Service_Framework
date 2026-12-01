import assert from 'node:assert/strict';
import { mkdtemp, mkdir, rm, symlink, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import test from 'node:test';
import { DSH_DEFAULT_EFFORT, readDshModels, runDshAudit } from '../lib/dsh-runner.js';

const flash = 'deepseek-v4.1-flash';
const finish = (kind, failure) => ({ type: 'finish', reason: { kind, failure } });
const block = block => ({ type: 'block-end', block });

test('DSH catalog keeps route identities, prioritizes DSV4.1F and uses declared effort choices', async () => {
  const llm = {
    listProviders: () => [{ id: 'local' }, { id: 'signed-in' }, { id: 'unavailable' }],
    listModels: async provider => {
      if (provider === 'unavailable') throw new Error('provider offline');
      return [{ id: 'other', name: 'Other' }, { id: flash, name: 'Flash' }];
    },
    resolveModelInfo: async (provider, model) => model === flash ? {} :
      { reasoning: { efforts: [{ id: 'high' }] } },
  };
  const models = await readDshModels(llm);
  assert.deepEqual(models.map(model => model.id), [
    `dsh/local/${flash}`, `dsh/signed-in/${flash}`, 'dsh/local/other', 'dsh/signed-in/other',
  ]);
  assert.equal(models[0].label, 'DSV4.1F · local');
  assert.deepEqual(models[0].efforts, [DSH_DEFAULT_EFFORT]);
  assert.deepEqual(models[2].efforts, [DSH_DEFAULT_EFFORT, 'high']);
});

test('DSH audit routes through the host with read-only tools and produces a report', async t => {
  const path = await mkdtemp(join(tmpdir(), 'dsh-audit-native-'));
  t.after(() => rm(path, { recursive: true, force: true }));
  await mkdir(join(path, '__audit_input__'));
  await writeFile(join(path, '__audit_input__', 'focus.txt'), 'current witness evidence');
  await symlink(join(path, '__audit_input__', 'focus.txt'), join(path, 'alias.js'));
  const snapshot = { path, hashes: { 'alias.js': 'fixture' }, prompt: 'audit this snapshot' };
  const option = { engine: 'dsh', provider: 'signed-in', modelId: flash, efforts: [DSH_DEFAULT_EFFORT] };
  const report = { report: 'Evidence reviewed', documentChanges: [],
    blockedRecovery: { decision: 'not-applicable', summary: '', steps: [] } };
  let rounds = 0;
  let attempts = 0;
  const llm = { async prepareCall(config, signal) {
    assert.deepEqual(config, { provider: 'signed-in', model: flash });
    return { config, async *stream(request) {
      assert.equal(request.signal, signal);
      assert.deepEqual(request.tools.map(tool => tool.name), ['list_snapshot', 'read_snapshot', 'grep_snapshot']);
      if (++rounds === 1) {
        for (const [id, path] of [['one', '__audit_input__/focus.txt'], ['two', '../outside'],
          ['three', 'alias.js'], ['four', 'unlisted.js']]) {
          yield block({ type: 'tool-call', name: 'read_snapshot', id, arguments: JSON.stringify({ path }) });
        }
        yield finish('tool-calls');
      } else {
        const results = request.messages.filter(message => message.role === 'tool');
        assert.deepEqual(results.map(message => message.isError), [false, true, true, true]);
        assert.match(results[0].content[0].text, /current witness evidence/);
        yield block({ type: 'text', text: JSON.stringify(report) });
        yield finish('stop');
      }
    } };
  } };
  const result = await runDshAudit(llm, option, { record: { sessionId: 's' }, snapshot,
    settings: { effort: DSH_DEFAULT_EFFORT }, onAttempt: () => attempts++ });
  assert.equal(rounds, 2);
  assert.equal(attempts, 1);
  assert.equal(result.report, report.report);
  assert.equal(result.effectiveModel, flash);
  assert.equal(result.effectiveEffort, null);
  assert.equal(result.modelObservation.provider, 'signed-in');
});

test('DSH audit surfaces a missing provider credential without fallback', async t => {
  const path = await mkdtemp(join(tmpdir(), 'dsh-audit-auth-'));
  t.after(() => rm(path, { recursive: true, force: true }));
  await mkdir(join(path, '__audit_input__'));
  const llm = { async prepareCall(config) { return { config, async *stream() {
    yield finish('error', { code: 'MISSING_CREDENTIAL', message: 'Sign in first' });
  } }; } };
  await assert.rejects(runDshAudit(llm, { engine: 'dsh', provider: 'fixture', modelId: flash }, {
    record: { sessionId: 's' }, snapshot: { path, hashes: {}, prompt: 'audit' },
    settings: { effort: DSH_DEFAULT_EFFORT },
  }), { code: 'MISSING_CREDENTIAL' });
});

test('DSH catalog keeps advertised models when metadata resolution fails', async () => {
  const llm = {
    listProviders: async () => [{ id: 'open-design', name: 'Open Design' }],
    listModels: async () => [{ id: flash }, { id: 'glm-5.3-flashx', name: 'GLM' }],
    resolveModelInfo: async () => { throw new Error('metadata temporarily unavailable'); },
  };
  const models = await readDshModels(llm);
  assert.deepEqual(models.map(model => model.id), [
    `dsh/open-design/${flash}`, 'dsh/open-design/glm-5.3-flashx',
  ]);
  assert.deepEqual(models[0].efforts, [DSH_DEFAULT_EFFORT]);
  assert.equal(models[0].defaultEffort, DSH_DEFAULT_EFFORT);
  assert.equal(models[0].label, 'DSV4.1F · Open Design');
});

test('DSH catalog tolerates an adapter without metadata helpers', async () => {
  const llm = {
    listProviders: () => Promise.resolve([{ id: 'late-provider' }]),
    listModels: () => Promise.resolve([{ id: 'other', name: 'Other' }]),
  };
  const models = await readDshModels(llm);
  assert.equal(models.length, 1);
  assert.equal(models[0].id, 'dsh/late-provider/other');
  assert.deepEqual(models[0].efforts, [DSH_DEFAULT_EFFORT]);
});

test('DSH audit can grep source and must read code before reporting', async t => {
  const path = await mkdtemp(join(tmpdir(), 'dsh-audit-grep-'));
  t.after(() => rm(path, { recursive: true, force: true }));
  await mkdir(join(path, '__audit_input__'));
  await writeFile(join(path, 'source.cpp'), 'int main() { return targetBug; }\n');
  const snapshot = { path, hashes: { 'source.cpp': 'fixture' }, prompt: 'audit code' };
  const report = { report: 'Evidence reviewed', documentChanges: [],
    blockedRecovery: { decision: 'not-applicable', summary: '', steps: [] } };
  let round = 0;
  const llm = { async prepareCall(config, signal) {
    return { config, async *stream(request) {
      assert.deepEqual(request.tools.map(tool => tool.name),
        ['list_snapshot', 'read_snapshot', 'grep_snapshot']);
      if (++round === 1) {
        yield block({ type: 'tool-call', name: 'grep_snapshot', id: 'g', arguments: JSON.stringify({ pattern: 'targetBug' }) });
        yield finish('tool-calls');
      } else {
        const result = request.messages.find(message => message.role === 'tool');
        assert.match(result.content[0].text, /source\.cpp:1:.*targetBug/);
        yield block({ type: 'text', text: JSON.stringify(report) });
        yield finish('stop');
      }
    } };
  } };
  const result = await runDshAudit(llm, { engine: 'dsh', provider: 'p', modelId: flash }, {
    record: { sessionId: 's' }, snapshot, settings: { effort: DSH_DEFAULT_EFFORT },
  });
  assert.equal(result.report, report.report);
});

test('DSH audit rejects a report that never read changed source', async t => {
  const path = await mkdtemp(join(tmpdir(), 'dsh-audit-gate-'));
  t.after(() => rm(path, { recursive: true, force: true }));
  await mkdir(join(path, '__audit_input__'));
  await writeFile(join(path, 'source.cpp'), 'int main() { return 0; }\n');
  const snapshot = { path, hashes: { 'source.cpp': 'fixture' }, prompt: 'audit code',
    basis: { workingTreeChanges: [{ path: 'source.cpp', index: ' ', worktree: 'M' }] } };
  const report = { report: 'Evidence reviewed', documentChanges: [],
    blockedRecovery: { decision: 'not-applicable', summary: '', steps: [] } };
  let round = 0;
  const llm = { async prepareCall(config) {
    return { config, async *stream(request) {
      ++round;
      if (round === 1) {
        yield block({ type: 'text', text: JSON.stringify(report) });
        yield finish('stop');
      } else if (round === 2) {
        const rejection = request.messages.findLast(message => message.role === 'user');
        assert.match(rejection.content[0].text, /报告未被接受/);
        yield block({ type: 'tool-call', name: 'read_snapshot', id: 'r',
          arguments: JSON.stringify({ path: 'source.cpp' }) });
        yield finish('tool-calls');
      } else {
        const tool = request.messages.findLast(message => message.role === 'tool');
        assert.match(tool.content[0].text, /int main/);
        yield block({ type: 'text', text: JSON.stringify(report) });
        yield finish('stop');
      }
    } };
  } };
  const result = await runDshAudit(llm, { engine: 'dsh', provider: 'p', modelId: flash }, {
    record: { sessionId: 's' }, snapshot, settings: { effort: DSH_DEFAULT_EFFORT },
  });
  assert.equal(round, 3);
  assert.equal(result.report, report.report);
});

test('DSH audit keeps a stable cache prefix across audits', async t => {
  const path = await mkdtemp(join(tmpdir(), 'dsh-audit-prefix-'));
  t.after(() => rm(path, { recursive: true, force: true }));
  await mkdir(join(path, '__audit_input__'));
  const report = { report: 'Evidence reviewed', documentChanges: [],
    blockedRecovery: { decision: 'not-applicable', summary: '', steps: [] } };
  let firstPrefix;
  let secondPrefix;
  const run = async () => {
    let seen;
    const llm = { async prepareCall(config) {
      return { config, async *stream(request) {
        seen = request.messages.slice(0, 3).map(message => message.content[0].text);
        yield block({ type: 'text', text: JSON.stringify(report) });
        yield finish('stop');
      } };
    } };
    const result = await runDshAudit(llm, { engine: 'dsh', provider: 'p', modelId: flash }, {
      record: { sessionId: 's' },
      snapshot: { path, hashes: {}, prompt: '固定审计指令\n\n动态快照描述',
        auditPrompt: '固定审计指令' },
      settings: { effort: DSH_DEFAULT_EFFORT },
    });
    return { seen, digest: result.cachePrefixDigest };
  };
  const first = await run();
  const second = await run();
  firstPrefix = first.seen;
  secondPrefix = second.seen;
  assert.match(firstPrefix[0], /你是只读审计器/);
  assert.equal(firstPrefix[1], '固定审计指令');
  assert.match(firstPrefix[2], /动态快照描述/);
  assert.deepEqual(secondPrefix, firstPrefix);
  assert.equal(second.digest, first.digest);
});

test('DSH audit repairs a malformed report instead of failing the run', async t => {
  const path = await mkdtemp(join(tmpdir(), 'dsh-audit-repair-'));
  t.after(() => rm(path, { recursive: true, force: true }));
  await mkdir(join(path, '__audit_input__'));
  const report = { report: 'Recovered report', documentChanges: [],
    blockedRecovery: { decision: 'not-applicable', summary: '', steps: [] } };
  let round = 0;
  const llm = { async prepareCall(config) {
    return { config, async *stream(request) {
      ++round;
      if (round === 1) {
        yield block({ type: 'text', text: 'not json' });
        yield finish('stop');
      } else {
        const last = request.messages.findLast(message => message.role === 'user');
        assert.match(last.content[0].text, /上一条不是有效的 JSON/);
        yield block({ type: 'text', text: JSON.stringify(report) });
        yield finish('stop');
      }
    } };
  } };
  const result = await runDshAudit(llm, { engine: 'dsh', provider: 'p', modelId: flash }, {
    record: { sessionId: 's' }, snapshot: { path, hashes: {}, prompt: 'audit' },
    settings: { effort: DSH_DEFAULT_EFFORT },
  });
  assert.equal(result.report, report.report);
  assert.equal(result.reportRepairs, 1);
});

test('DSH audit keeps raw output when structured repair also fails', async t => {
  const path = await mkdtemp(join(tmpdir(), 'dsh-audit-raw-'));
  t.after(() => rm(path, { recursive: true, force: true }));
  await mkdir(join(path, '__audit_input__'));
  let round = 0;
  const llm = { async prepareCall(config) {
    return { config, async *stream() {
      ++round;
      yield block({ type: 'text', text: 'analysis without json' });
      yield finish('stop');
    } };
  } };
  const result = await runDshAudit(llm, { engine: 'dsh', provider: 'p', modelId: flash }, {
    record: { sessionId: 's' }, snapshot: { path, hashes: {}, prompt: 'audit' },
    settings: { effort: DSH_DEFAULT_EFFORT },
  });
  assert.equal(round, 3);
  assert.match(result.report, /模型未返回结构化 JSON/);
  assert.match(result.report, /analysis without json/);
  assert.equal(result.blockedRecovery.decision, 'needs-user');
  assert.equal(result.reportRepairs, 2);
});

test('DSH audit fills default report fields and ignores extra keys', async t => {
  const path = await mkdtemp(join(tmpdir(), 'dsh-audit-defaults-'));
  t.after(() => rm(path, { recursive: true, force: true }));
  await mkdir(join(path, '__audit_input__'));
  const llm = { async prepareCall(config) {
    return { config, async *stream() {
      yield block({ type: 'text', text: JSON.stringify({ report: 'only report',
        extra: 'ignored' }) });
      yield finish('stop');
    } };
  } };
  const result = await runDshAudit(llm, { engine: 'dsh', provider: 'p', modelId: flash }, {
    record: { sessionId: 's' }, snapshot: { path, hashes: {}, prompt: 'audit' },
    settings: { effort: DSH_DEFAULT_EFFORT },
  });
  assert.equal(result.report, 'only report');
  assert.deepEqual(result.documentChanges, []);
  assert.equal(result.blockedRecovery.decision, 'not-applicable');
  assert.equal(result.reportRepairs, 0);
});

test('DSH audit accepts a report with trailing commas', async t => {
  const path = await mkdtemp(join(tmpdir(), 'dsh-audit-comma-'));
  t.after(() => rm(path, { recursive: true, force: true }));
  await mkdir(join(path, '__audit_input__'));
  const llm = { async prepareCall(config) {
    return { config, async *stream() {
      yield block({ type: 'text', text:
        '{"report":"comma tolerated","documentChanges":[],"blockedRecovery":{"decision":"not-applicable","summary":"","steps":[],},}' });
      yield finish('stop');
    } };
  } };
  const result = await runDshAudit(llm, { engine: 'dsh', provider: 'p', modelId: flash }, {
    record: { sessionId: 's' }, snapshot: { path, hashes: {}, prompt: 'audit' },
    settings: { effort: DSH_DEFAULT_EFFORT },
  });
  assert.equal(result.report, 'comma tolerated');
  assert.equal(result.reportRepairs, 0);
});
