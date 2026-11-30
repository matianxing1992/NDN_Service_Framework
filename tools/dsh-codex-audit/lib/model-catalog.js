import { readAuditModels } from './codex-runner.js';
import { fallbackAgyModels, readAgyModels, resolveAgy } from './antigravity-runner.js';

/**
 * Both engines' selectable models. Codex comes from its local model cache; the
 * Antigravity CLI's own list is authoritative when the host is signed in, and a
 * bundled list keeps the selector usable (and visibly marked) when it is not.
 */
export async function loadAuditCatalog({ codexHome, agyPath, signal, includeAgy = true } = {}) {
  const models = [...await readAuditModels(codexHome)];
  const agy = { available: false, source: 'missing', reason: null, binary: null };
  if (includeAgy) {
    try {
      const binary = await resolveAgy(agyPath);
      agy.available = true;
      agy.binary = binary;
      const live = await readAgyModels({ binary, signal });
      if (live !== null) {
        models.push(...live);
        agy.source = 'live';
      } else {
        models.push(...fallbackAgyModels());
        agy.source = 'fallback';
        agy.reason = 'Antigravity CLI 未登录；当前显示内置模型清单。' +
          '在 DSH Host 终端运行 agy 完成登录后可读取账户可用清单。';
      }
    } catch (error) {
      agy.reason = error?.message ?? '未找到 Antigravity CLI。';
    }
  }
  const seen = new Set();
  const unique = [];
  for (const model of models) {
    if (seen.has(model.id)) continue;
    seen.add(model.id);
    unique.push(model);
  }
  return { models: unique, agy };
}
