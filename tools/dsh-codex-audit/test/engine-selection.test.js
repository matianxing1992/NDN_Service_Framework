import test from 'node:test';
import assert from 'node:assert/strict';
import { Context } from '@deepseek-ai/cordis';
import { mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { loadAuditCatalog } from '../lib/model-catalog.js';
import { engineOf } from '../lib/engines.js';
import CodexAudit from '../lib/index.js';

const agyFixture = async (root, body) => {
  const binary = join(root, 'agy-fixture.cjs');
  await writeFile(binary, `#!${process.execPath}\n${body}\n`, { mode: 0o700 });
  return binary;
};

const codexCache = async root => {
  await writeFile(join(root, 'models_cache.json'), JSON.stringify({ models: [
    { slug: 'gpt-6.2-sol', visibility: 'list', default_reasoning_level: 'high',
      supported_reasoning_levels: [{ effort: 'medium' }, { effort: 'high' }, { effort: 'xhigh' }] },
  ] }));
};

test('a signed-out Antigravity CLI keeps its bundled list and is marked as such', async () => {
  const root = await mkdtemp(join(tmpdir(), 'dsh-catalog-fallback-'));
  try {
    await codexCache(root);
    const agyPath = await agyFixture(root, "console.error('Please sign in'); process.exit(1);");
    const catalog = await loadAuditCatalog({ codexHome: root, agyPath, includeAgy: true });
    assert.ok(catalog.models.some(model => model.id === 'gpt-6.2-sol' && model.engine === 'codex'));
    assert.ok(catalog.models.some(model => model.id === 'gemini-4-neon-high' && model.engine === 'agy'));
    assert.equal(catalog.agy.available, true);
    assert.equal(catalog.agy.source, 'fallback');
    assert.match(catalog.agy.reason, /agy/);
  } finally { await rm(root, { recursive: true, force: true }); }
});

test('a signed-in CLI list replaces the bundled Antigravity catalog', async () => {
  const root = await mkdtemp(join(tmpdir(), 'dsh-catalog-live-'));
  try {
    await codexCache(root);
    const agyPath = await agyFixture(root, `
console.log('gemini-4-neon-high  Gemini 4 Neon (High)');
console.log('gemini-4-argon-low   Gemini 4 Argon (Low)');
`);
    const catalog = await loadAuditCatalog({ codexHome: root, agyPath });
    assert.equal(catalog.agy.source, 'live');
    const agy = catalog.models.filter(model => model.engine === 'agy').map(model => model.id);
    assert.deepEqual(agy, ['gemini-4-neon-high', 'gemini-4-argon-low']);
    assert.ok(!agy.includes('gemini-4-hydrogen-low'));
  } finally { await rm(root, { recursive: true, force: true }); }
});

test('a missing Antigravity CLI leaves only the Codex catalog selectable', async () => {
  const root = await mkdtemp(join(tmpdir(), 'dsh-catalog-missing-'));
  try {
    await codexCache(root);
    const catalog = await loadAuditCatalog({ codexHome: root,
      agyPath: join(root, 'missing-agy') });
    assert.equal(catalog.agy.available, false);
    assert.ok(catalog.models.every(model => model.engine === 'codex'));
  } finally { await rm(root, { recursive: true, force: true }); }
});

test('an unknown slug keeps the historical Codex engine', () => {
  const models = [{ id: 'gemini-4-neon-high', engine: 'agy' }];
  assert.equal(engineOf(models, 'gemini-4-neon-high'), 'agy');
  assert.equal(engineOf(models, 'gpt-6.1-sol'), 'codex');
  assert.equal(engineOf(undefined, 'anything'), 'codex');
});

async function hostFixture(catalog) {
  const ctx = new Context();
  const created = { ctx };
  let durable;
  ctx.provide('logger', { error() {} });
  ctx.provide('agents', { get: id => id === 's' ? { status: 'idle' } : undefined });
  ctx.provide('sessionQuery', { observeSession: async () => ({ events: [],
    [Symbol.dispose]() {} }) });
  ctx.provide('storageDomain', { open: async () => ({ table: () => ({
    get: () => durable, put: async (key, value) => { durable = structuredClone(value); },
  }), close() {} }) });
  const host = new CodexAudit(ctx, { catalog: async () => catalog });
  await host.ready;
  assert.equal(host.bootError, undefined);
  created.host = host;
  return { host, ctx, durable: () => durable };
}

const CATALOG = {
  models: [
    { id: 'gpt-6.2-sol', engine: 'codex', label: 'gpt-6.2-sol',
      efforts: ['medium', 'high', 'xhigh', 'ultra'], defaultEffort: 'high' },
    { id: 'gemini-4-neon-high', engine: 'agy', label: 'Gemini 4 Neon (High)',
      efforts: ['low', 'medium', 'high', 'xhigh', 'max'], defaultEffort: 'high' },
  ],
  agy: { available: true, source: 'fallback', reason: '测试清单', binary: null },
};

test('the panel receives both engines and keeps each model to its own efforts', async () => {
  const { host, ctx, durable } = await hostFixture(CATALOG);
  try {
    const view = await host.view({ sessionId: 's' });
    assert.deepEqual(view.models.map(model => model.engine), ['codex', 'agy']);
    assert.equal(view.engines.source, 'fallback');
    assert.equal(view.settings.model, 'gpt-6.2-sol');
    assert.equal(view.settings.effort, 'high');
    const switched = await host.control({ sessionId: 's', action: 'configure',
      model: 'gemini-4-neon-high' });
    assert.equal(switched.settings.model, 'gemini-4-neon-high');
    assert.equal(switched.settings.effort, 'high');
    assert.deepEqual(switched.efforts, ['low', 'medium', 'high', 'xhigh', 'max']);
    await assert.rejects(host.control({ sessionId: 's', action: 'configure', effort: 'ultra' }),
      { code: 'UNSUPPORTED_SELECTION' });
    const chosen = await host.control({ sessionId: 's', action: 'configure', effort: 'max' });
    assert.equal(chosen.settings.effort, 'max');
    assert.equal(durable().sessions.s.model, 'gemini-4-neon-high');
    assert.equal(durable().sessions.s.effort, 'max');
  } finally {
    await ctx.fiber.dispose();
  }
});
