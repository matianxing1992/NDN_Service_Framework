// Engine-neutral defaults shared by the audit manager, both runners and the
// model catalog. This module stays a leaf: it imports nothing from the plugin.

export const ENGINE_LABELS = Object.freeze({ dsh: 'DSH', codex: 'Codex', agy: 'Antigravity' });

/** Codex is the default engine; its audit default is gpt-6.2-sol at high effort. */
export const AUDIT_MODEL = 'gpt-6.2-sol';
export const AUDIT_EFFORT = 'high';
export const AUDIT_EFFORTS = Object.freeze(['medium', 'high', 'xhigh', 'ultra']);

/** Antigravity's audit default is Gemini 4 Neon at high effort. */
export const AGY_MODEL = 'gemini-4-neon-high';
export const AGY_DEFAULT_EFFORT = 'high';
export const AGY_EFFORTS = Object.freeze(['low', 'medium', 'high', 'xhigh', 'max']);

const ID = /^[a-z][a-z0-9]*(?:[.-][a-z0-9]+)*$/i;

/** The engine a model slug belongs to; unknown slugs keep the historical Codex path. */
export function engineOf(models, model) {
  const found = models?.find(option => option.id === model);
  return found?.engine ?? (model?.startsWith('dsh/') ? 'dsh' : 'codex');
}

export function isModelId(model) {
  return typeof model === 'string' && ID.test(model);
}
