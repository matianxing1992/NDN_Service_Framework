import test from 'node:test';
import assert from 'node:assert/strict';
import { mkdir, mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { delimiter, join } from 'node:path';
import {
  AGY_FALLBACK_MODELS, effortForAgySlug, labelForAgySlug, parseAgyModels, parseAgyResult,
  readAgyModels, resolveAgy, runAgy,
} from '../lib/antigravity-runner.js';

const fixtureBinary = async (root, body) => {
  const binary = join(root, 'agy-fixture.cjs');
  await writeFile(binary, `#!${process.execPath}\n${body}\n`, { mode: 0o700 });
  return binary;
};

test('an Antigravity slug keeps its level in the label and in the default effort', () => {
  assert.equal(labelForAgySlug('gemini-4-neon-high'), 'Gemini 4 Neon (High)');
  assert.equal(labelForAgySlug('gemini-4-neon-xhigh'), 'Gemini 4 Neon (XHigh)');
  assert.equal(labelForAgySlug('gemini-3.8-flash-low'), 'Gemini 3.8 Flash (Low)');
  assert.equal(labelForAgySlug('claude-opus-5-5-max'), 'Claude Opus 5.5 (Max)');
  assert.equal(labelForAgySlug('gemini-3.5-flash'), 'Gemini 3.5 Flash');
  assert.equal(effortForAgySlug('gemini-4-neon-high'), 'high');
  assert.equal(effortForAgySlug('gemini-4-neon-xhigh'), 'xhigh');
  assert.equal(effortForAgySlug('gemini-3.5-flash'), 'high');
});

test('the bundled fallback catalog is labelled and includes the documented default model', () => {
  assert.ok(AGY_FALLBACK_MODELS.includes('gemini-4-neon-high'));
  assert.ok(AGY_FALLBACK_MODELS.every(slug => labelForAgySlug(slug) !== slug));
});

test('agy models text is parsed without inventing entries', () => {
  const models = parseAgyModels([
    'Available models:',
    '  gemini-4-neon-high     Gemini 4 Neon (High)',
    '  gemini-4-argon-low     Gemini 4 Argon (Low)',
    '\u001b[32mgemini-4-neon-high\u001b[0m duplicate row',
    'not-a-model-name',
    'codex:gpt-6.2-sol',
  ].join('\n'));
  assert.deepEqual(models.map(model => model.id), ['gemini-4-neon-high', 'gemini-4-argon-low']);
  assert.equal(models[0].engine, 'agy');
  assert.equal(models[0].label, 'Gemini 4 Neon (High)');
  assert.deepEqual(models[0].efforts, ['low', 'medium', 'high', 'xhigh', 'max']);
});

test('a signed-out CLI yields no live list instead of a fabricated one', async () => {
  const root = await mkdtemp(join(tmpdir(), 'dsh-agy-models-'));
  try {
    const binary = await fixtureBinary(root, "console.error('Please sign in'); process.exit(1);");
    assert.equal(await readAgyModels({ binary, timeoutMs: 5000 }), null);
    const empty = await fixtureBinary(root, "console.log('Fetching available models...');");
    assert.equal(await readAgyModels({ binary: empty, timeoutMs: 5000 }), null);
  } finally { await rm(root, { recursive: true, force: true }); }
});

test('the print-mode envelope maps authentication failure to an actionable error', () => {
  const envelope = JSON.stringify({ conversation_id: '', status: 'ERROR', response: '',
    error: 'Authentication required. Please visit the URL to log in:' });
  assert.throws(() => parseAgyResult(envelope), error =>
    error.code === 'AGY_AUTH' && /agy/.test(error.remedy));
  assert.throws(() => parseAgyResult('not json'), error => error.code === 'AGY_EXECUTION');
});

test('the print-mode envelope returns the schema-constrained report', () => {
  const result = parseAgyResult(JSON.stringify({ conversation_id: 'conv-1', status: 'SUCCESS',
    response: JSON.stringify({ report: '审计报告', documentChanges: [] }),
    usage: { output_tokens: 7 } }));
  assert.equal(result.report, '审计报告');
  assert.deepEqual(result.documentChanges, []);
  assert.equal(result.threadId, 'conv-1');
  assert.equal(result.usage.output_tokens, 7);
  assert.throws(() => parseAgyResult(JSON.stringify({ status: 'SUCCESS', response: '{"report":1}' })),
    error => error.code === 'AGY_REPORT_INVALID');
});

test('the Antigravity runner passes the chosen model, effort and schema file', async () => {
  const root = await mkdtemp(join(tmpdir(), 'dsh-agy-run-'));
  try {
    const binary = await fixtureBinary(root, `
const args = process.argv.slice(2);
const response = JSON.stringify({ report: JSON.stringify(args), documentChanges: [] });
console.log(JSON.stringify({ conversation_id: 'conv-9', status: 'SUCCESS', response }));
`);
    const result = await runAgy({ record: {}, settings: {
      agyPath: binary, model: 'gemini-4-neon-high', effort: 'xhigh', timeoutMs: 5000 },
    snapshot: { path: root, schemaPath: join(root, 'schema.json'), prompt: 'fixture prompt' },
    signal: new AbortController().signal });
    const args = JSON.parse(result.report);
    assert.equal(args[args.indexOf('--model') + 1], 'gemini-4-neon-high');
    assert.equal(args[args.indexOf('--effort') + 1], 'xhigh');
    assert.equal(args[args.indexOf('--json-schema') + 1], join(root, 'schema.json'));
    assert.equal(args[args.indexOf('--output-format') + 1], 'json');
    assert.equal(args[args.indexOf('--print') + 1], 'fixture prompt');
    assert.ok(args.includes('--sandbox'));
    assert.equal(result.threadId, 'conv-9');
  } finally { await rm(root, { recursive: true, force: true }); }
});

test('a structured error on stdout is classified for the audit record', async () => {
  const root = await mkdtemp(join(tmpdir(), 'dsh-agy-fail-'));
  try {
    const binary = await fixtureBinary(root, `
console.log(JSON.stringify({ conversation_id: '', status: 'ERROR', response: '',
  error: 'model gemini-4-neon-high not found' }));
process.exitCode = 1;
`);
    await assert.rejects(runAgy({ record: {}, settings: { agyPath: binary,
      model: 'gemini-4-neon-high', effort: 'high', timeoutMs: 5000 },
    snapshot: { path: root, schemaPath: join(root, 's.json'), prompt: 'p' },
    signal: new AbortController().signal }), error => error.code === 'AGY_MODEL');
  } finally { await rm(root, { recursive: true, force: true }); }
});

test('resolveAgy prefers PATH, then the CLI installer location, and rejects relative paths', async () => {
  const root = await mkdtemp(join(tmpdir(), 'dsh-agy-resolve-'));
  const previous = process.env.PATH;
  try {
    await mkdir(join(root, 'bin'));
    const executable = join(root, 'bin', process.platform === 'win32' ? 'agy.exe' : 'agy');
    await writeFile(executable, '', { mode: 0o700 });
    process.env.PATH = [root, join(root, 'bin')].join(delimiter);
    assert.equal(await resolveAgy(), executable);
    await assert.rejects(resolveAgy('agy'), { code: 'AGY_NOT_FOUND' });
  } finally {
    if (previous === undefined) delete process.env.PATH;
    else process.env.PATH = previous;
    await rm(root, { recursive: true, force: true });
  }
});
