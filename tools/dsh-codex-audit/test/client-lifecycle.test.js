import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import vm from 'node:vm';

// The dock/panel component is mounted with effects actually executing. React runs
// every effect callback after render; a ReferenceError inside one throws during the
// commit phase, React unmounts the tree, and the composer's audit button silently
// disappears. The other client tests render components but stub useEffect out, so
// they cannot catch that class of regression (0.2.0 shipped with exactly this bug).
test('mounting the composer dock with live effects keeps the audit button renderable', async () => {
  let Dock;
  const states = [];
  let cursor = 0;
  const h = (type, props, ...children) => ({ type, props: props ?? {}, children });
  const cleanups = [];
  const React = {
    createElement: h,
    Fragment: 'fragment',
    useCallback: fn => fn,
    useRef: initial => ({ current: initial }),
    useState(initial) {
      const slot = cursor++;
      if (!(slot in states)) states[slot] = typeof initial === 'function' ? initial() : initial;
      return [states[slot], value => { states[slot] = typeof value === 'function' ? value(states[slot]) : value; }];
    },
    // Execute like React: after the render function returns.
    useEffect(fn) { cleanups.push(fn); },
  };
  const document = {
    body: {},
    hidden: false,
    addEventListener() {},
    removeEventListener() {},
    querySelector() { return null; },
    querySelectorAll() { return []; },
  };
  const require = name => name === 'react' ? React
    : name === 'react-dom' ? { createPortal: child => child }
    : { MarkdownText: 'markdown' };

  let plugin;
  vm.runInNewContext(await readFile(new URL('../lib/client.js', import.meta.url), 'utf8'), {
    window: { __ModuleLoader__: { load: m => { plugin = m.factory(require); } } },
    document, Date, Set, Map, Object, Number, String, Math, Array,
    setTimeout: () => 0, clearTimeout: () => {}, AbortController,
  });

  const view = {
    settings: { enabled: false, intervalHours: 3, nextDue: null, model: 'gpt-6.2-sol',
      effort: 'high', prompt: '' },
    models: [{ id: 'gpt-6.2-sol', engine: 'codex', label: 'gpt-6.2-sol',
      efforts: ['high'], defaultEffort: 'high' }],
    efforts: ['high'], engines: null, guard: null, records: [], total: 0, offset: 0, running: false,
  };
  const slots = {
    inject(name, factory) {
      if (name === 'conversation.composer.dock') for (const _ of factory()) { /* registered */ }
    },
    register(_options, component) {
      if (component && component.name !== 'ConversationCard') Dock = component;
    },
  };
  plugin.apply({
    slots,
    connection: { rpc: { async call() { return { ok: true, value: view }; } } },
    sessions: {},
  });
  assert.equal(typeof Dock, 'function', 'the composer dock registered');

  const rendered = Dock({ sessionId: 's', rpc: async () => view });
  // Effects run after render. If any throws, this call throws and the button is gone
  // in the browser; in this harness the same throw fails the test.
  for (const effect of cleanups) {
    const cleanup = effect();
    if (typeof cleanup === 'function') cleanup();
  }
  const nodes = tree => !tree || typeof tree !== 'object' ? []
    : Array.isArray(tree) ? tree.flatMap(nodes) : [tree, ...nodes(childrenOf(tree))];
  const childrenOf = node => node.children.flatMap(child => Array.isArray(child) ? child : [child]);
  const buttons = nodes(rendered).filter(node => node.type === 'button');
  const dock = buttons.find(node => node.props.className === 'ca-dock');
  assert.ok(dock, 'the composer dock button is still part of the tree');
  assert.ok(dock.children.some(child => child === 'AI 审计'), 'the dock exposes its label');
});

test('every state setter the panel effects call is a real hook', async () => {
  const source = await readFile(new URL('../lib/client.js', import.meta.url), 'utf8');
  const declared = new Set([
    ...[...source.matchAll(/const \[[^\]]+,\s*(set[A-Z][A-Za-z0-9]*)\]\s*=\s*React\.useState/g)]
      .map(match => match[1]),
    ...[...source.matchAll(/const (set[A-Z][A-Za-z0-9]*)\s*=/g)].map(match => match[1]),
  ]);
  const GLOBALS = new Set(['setTimeout', 'setInterval', 'setImmediate']);
  const called = new Set([...source.matchAll(/\b(set[A-Z][A-Za-z0-9]*)\(/g)].map(match => match[1]));
  const undeclared = [...called].filter(name => !GLOBALS.has(name) && !declared.has(name));
  assert.deepEqual(undeclared, [], `state setters called but never declared: ${undeclared.join(', ')}`);
});
