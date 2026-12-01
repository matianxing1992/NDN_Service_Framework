import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import vm from 'node:vm';

function panelHarness(data) {
  let Panel;
  let plugin;
  const states = [];
  let cursor = 0;
  let rerender = () => {};
  const h = (type, props, ...children) => ({ type, props: props ?? {}, children });
  const React = {
    createElement: h, Fragment: 'fragment', useEffect() {},
    useCallback: fn => fn, useRef: initial => ({ current: initial }),
    useState(initial) {
      const slot = cursor++;
      if (!(slot in states)) states[slot] = typeof initial === 'function' ? initial() : initial;
      const set = value => {
        states[slot] = typeof value === 'function' ? value(states[slot]) : value;
        rerender();
      };
      return [states[slot], set];
    },
  };
  const require = name => name === 'react' ? React : name === 'react-dom'
    ? { createPortal: (child, container) => ({ type: '__portal__', portalTo: container,
      props: {}, children: [child] }) }
    : { MarkdownText: 'markdown' };
  return { data, states, React, require, setPanel(value) { Panel = value; },
    getPanel() { return Panel; }, setPlugin(value) { plugin = value; },
    getPlugin() { return plugin; }, setRerender(fn) { rerender = fn; },
    resetCursor() { cursor = 0; } };
}

const record = (conversation, index = 0) => ({
  id: `AUD-${index}`, sessionId: 's', trigger: 'manual', model: 'm', modelLabel: 'm',
  effort: 'high', status: 'completed', delivery: 'delivered', replies: [], attempts: 1,
  startedAt: 1, finishedAt: 2, report: 'report', basis: {
    sourceMode: 'working-tree', capturedAt: 1, workingTreeChanges: [], scope: {
      kind: 'lookback', startAt: 1, endAt: 2, focusedEvents: conversation?.focus?.events ?? 0,
      sourceChangeCount: 0, coverage: '' },
    conversation },
});

test('audit panel shows focused omission state consistently', async () => {
  const data = { settings: { enabled: false, intervalHours: 3, prompt: 'p', model: 'm',
    effort: 'high' }, efforts: ['high'], models: [{ id: 'm' }], records: [
    record({ totalEvents: 10, focus: { events: 10, keptEvents: 10, omittedEvents: 0,
      oversizedEvents: 0, bytes: 10, fromSeq: 1, toSeq: 10 }, background: {
      keptEvents: 10, omittedEvents: 0, oversizedEvents: 0, bytes: 10, fromSeq: 1, toSeq: 10 } }),
    record({ totalEvents: 10, focus: { events: 10, keptEvents: 8, omittedEvents: 2,
      oversizedEvents: 0, bytes: 10, fromSeq: 1, toSeq: 10 }, background: {
      keptEvents: 10, omittedEvents: 0, oversizedEvents: 0, bytes: 10, fromSeq: 1, toSeq: 10 } }, 1),
    record(undefined, 2),
  ], total: 3, running: false, guard: null };
  const harness = panelHarness(data);
  const { React, require } = harness;
  vm.runInNewContext(await readFile(new URL('../lib/client.js', import.meta.url), 'utf8'), {
    window: { __ModuleLoader__: { load: m => { harness.setPlugin(m.factory(require)); } } },
    document: { body: {} }, Date, Set, Map, Object, Number, String, Math,
  });
  const plugin = harness.getPlugin();
  plugin.apply({ slots: { inject(name, factory) {
    if (name === 'conversation.composer.dock') [...factory()];
  }, register(options, component) { harness.setPanel(component); } },
  connection: { rpc: { async call() { return { ok: true, value: data }; } } }, sessions: {} });
  harness.states[0] = 's';
  harness.states[1] = data;
  harness.setRerender(() => {});
  const props = { sessionId: 's', rpc: async () => data };
  harness.setRerender(() => {});
  harness.resetCursor();
  const nodes = tree => !tree || typeof tree !== 'object' ? []
    : Array.isArray(tree) ? tree.flatMap(nodes) : [tree, ...nodes(tree.children)];
  const text = JSON.stringify(nodes(harness.getPanel()(props)));
  assert.match(text, /AUD-0/);
  assert.match(text, /AUD-1/);
  assert.match(text, /AUD-2/);
  assert.match(text, /本期 focused 消息未省略/);
  assert.match(text, /本期 focused 消息仍超限，省略较旧 2 条/);
  assert.match(text, /本快照未包含输入统计/);
});
