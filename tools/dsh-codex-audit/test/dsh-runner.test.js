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

test('DSH report parsing accepts fenced or prose-wrapped JSON and fills optional fields', async () => {
  const { parseAuditReport } = await import('../lib/dsh-runner.js');
  const fenced = parseAuditReport('审计结论如下：\n```json\n{"report":"ok","blockedRecovery":null}\n```\n以上。');
  assert.equal(fenced.ok, true);
  assert.equal(fenced.value.report, 'ok');
  assert.deepEqual(fenced.value.documentChanges, []);
  assert.equal(fenced.value.blockedRecovery.decision, 'not-applicable');
  const inline = parseAuditReport('{"report":"x","documentChanges":[],"extra":"ignored"}');
  assert.equal(inline.ok, true);
  assert.equal(parseAuditReport('只有文字，没有对象').ok, false);
  assert.equal(parseAuditReport('').ok, false);
});

test('DSH audit retries once with a JSON-only instruction before failing', async t => {
  const path = await mkdtemp(join(tmpdir(), 'dsh-audit-retry-'));
  t.after(() => rm(path, { recursive: true, force: true }));
  await mkdir(join(path, '__audit_input__'));
  const snapshot = { path, hashes: { 'a.cpp': 'h' }, prompt: 'audit', basis: { workingTreeChanges: [] } };
  const option = { engine: 'dsh', provider: 'p', modelId: flash, efforts: [DSH_DEFAULT_EFFORT] };
  let rounds = 0;
  const llm = { async prepareCall(config) { return { config, async *stream(request) {
    rounds += 1;
    if (rounds === 1) {
      yield block({ type: 'text', text: '我先说结论：这段代码看起来没问题。' });
      yield finish('stop');
      return;
    }
    assert.ok(request.messages.some(message => message.role === 'user' &&
      JSON.stringify(message.content).includes('报告未被接受')));
    yield block({ type: 'text', text: JSON.stringify({ report: 'second attempt', documentChanges: [],
      blockedRecovery: { decision: 'not-applicable', summary: '', steps: [] } }) });
    yield finish('stop');
  } }; } };
  const result = await runDshAudit(llm, option, { record: { sessionId: 's' }, snapshot,
    settings: { effort: DSH_DEFAULT_EFFORT } });
  assert.equal(rounds, 2);
  assert.equal(result.report, 'second attempt');
});

test('DSH audit reports the parse reason when no retry can recover', async t => {
  const path = await mkdtemp(join(tmpdir(), 'dsh-audit-invalid-'));
  t.after(() => rm(path, { recursive: true, force: true }));
  await mkdir(join(path, '__audit_input__'));
  const snapshot = { path, hashes: {}, prompt: 'audit', basis: { workingTreeChanges: [] } };
  const llm = { async prepareCall(config) { return { config, async *stream() {
    yield block({ type: 'text', text: '纯文本回答，没有 JSON。' });
    yield finish('stop');
  } }; } };
  await assert.rejects(runDshAudit(llm, { engine: 'dsh', provider: 'p', modelId: flash,
    efforts: [DSH_DEFAULT_EFFORT] }, { record: { sessionId: 's' }, snapshot,
    settings: { effort: DSH_DEFAULT_EFFORT } }), error => {
    assert.equal(error.code, 'DSH_INVALID_REPORT');
    assert.match(error.detail, /最终消息没有文本内容|未找到/);
    return true;
  });
});
