import { randomUUID } from 'node:crypto';
import { AGY_DEFAULT_EFFORT, AGY_EFFORTS, AGY_MODEL, AUDIT_EFFORT, AUDIT_EFFORTS, AUDIT_MODEL, engineOf }
  from './engines.js';
import { DEFAULT_CROSS_SESSION, normalizeCrossSession } from './cross-session.js';

export { AUDIT_EFFORT, AUDIT_EFFORTS, AUDIT_MODEL, AGY_DEFAULT_EFFORT, AGY_EFFORTS, AGY_MODEL };

export const LEGACY_PROMPT = '阅读 DSH 对话和当前 Spec 文档以及代码，沿着调用链条审计，修正文档并给出建议，不动代码。';
/** Default prompt issued before the blocker-prevention clause existed. */
export const PREVIOUS_DEFAULT_PROMPT =
  '重点审计插件指定窗口内 DSH 围绕用户目标完成和尝试的工作。' +
  '先理解当前目标和必要历史，再核对本期对话、工具结果、代码及文档变化；相关设计或 Spec 存在时按其契约检查。' +
  '沿真实调用链检查输入输出、状态、所有权、错误处理与部署兼容性，优先指出影响目标的缺陷、无效重复和遗漏前置。' +
  '复用可靠证据，建议重复验证须说明原因；区分运行、候选和工作负载。' +
  '空提交或快照缺少材料不等于没有实现或验证，材料不足须明确指出缺什么。' +
  '允许回溯窗口外决定和证据，但区分本期新增、原有内容和来源不明变化，不声称全面审计历史。' +
  '输出本期进展、按影响排序的问题及证据、最小下一步与验证方法；无实质问题直接说明，不扩大目标。' +
  '只提出有据文档修正，不修改产品代码、不构建或实验；目标、范围和验收条件变更仅作建议。';

export const DEFAULT_PROMPT = PREVIOUS_DEFAULT_PROMPT +
  '重点找出下一阶段最可能把目标 block 住的问题：依赖或构建失败、资源与配额、权限/信任/凭据、' +
  '调度与时限、接口或契约不一致、外部服务不可用、验收判据无法满足。' +
  '对每项给出可在阻塞发生前执行的最小动作、验证方式和停止条件；已出现阻塞迹象时，' +
  '直接给出解阻顺序、最小复验和是否值得继续；不要把等待外部资源当作默认答案。';
export const DEFAULT_MODELS = Object.freeze([
  Object.freeze({ id: AUDIT_MODEL, engine: 'codex', label: AUDIT_MODEL,
    efforts: AUDIT_EFFORTS, defaultEffort: AUDIT_EFFORT }),
  Object.freeze({ id: AGY_MODEL, engine: 'agy', label: 'Gemini 4 Neon (High)',
    efforts: AGY_EFFORTS, defaultEffort: AGY_DEFAULT_EFFORT }),
]);

const HOUR = 3600000;
const MAX_RECORDS = 200;
const MAX_RESULT_BYTES = 1024 * 1024;

export class AuditError extends Error {
  constructor(code, message, remedy, transient = false) {
    super(message);
    this.code = code;
    this.remedy = remedy;
    this.transient = transient;
  }
}

export function validateSettings(settings, model) {
  if (!Number.isInteger(settings.intervalHours) || settings.intervalHours < 1 ||
      settings.intervalHours > 5) {
    throw new AuditError('INVALID_INTERVAL', '审计周期必须为 1–5 小时的整数。', '请修改周期设置。');
  }
  if (typeof settings.enabled !== 'boolean') throw new Error('enabled must be boolean');
  if (model !== undefined && !model?.efforts.includes(settings.effort)) {
    throw new AuditError('UNSUPPORTED_SELECTION', '当前模型与思考强度组合不可用。',
      '请选择面板列出的模型和该模型支持的思考强度。');
  }
}

// The host supplies durable storage and DSH/Codex adapters. No agent callback awaits an audit.
export class AuditManager {
  constructor({ load, save, snapshot, captureBaseline, run, deliver, active,
    models = DEFAULT_MODELS, now = Date.now, notify = () => {} }) {
    Object.assign(this, { load, save, snapshot, captureBaseline, run, deliver, active, models, now, notify });
    this.state = { version: 1, sessions: {}, records: [] };
    this.running = new Map();
    this.configurationRequests = new Map();
    this.writes = Promise.resolve();
    this.disposed = false;
  }

  async open() {
    const stored = await this.load();
    if (stored) {
      if (stored.version !== 1 || !stored.sessions || !Array.isArray(stored.records)) {
        throw new AuditError('INVALID_HISTORY', '审计存储格式不兼容。', '保留原文件并检查插件版本。');
      }
      this.state = stored;
    }
    for (const settings of Object.values(this.state.sessions)) {
      if (settings.prompt === LEGACY_PROMPT || settings.prompt === PREVIOUS_DEFAULT_PROMPT)
        settings.prompt = DEFAULT_PROMPT;
      const legacyModelMissing = typeof settings.model !== 'string' || !settings.model;
      settings.model = legacyModelMissing ? AUDIT_MODEL : settings.model;
      const option = this.models.find(model => model.id === settings.model);
      if ((legacyModelMissing && !option?.efforts.includes(settings.effort)) ||
          typeof settings.effort !== 'string' || !settings.effort) {
        settings.effort = option?.defaultEffort ?? AUDIT_EFFORT;
      }
    }
    for (const record of this.state.records) {
      if (record.status === 'running') {
        record.status = 'interrupted';
        record.finishedAt = this.now();
        record.error = { code: 'HOST_RESTARTED', message: '上次审计被 Host 退出中断。',
          remedy: '可手动重新审计；原记录已保留。' };
      }
    }
    await this.persist();
  }

  persist() {
    const value = structuredClone(this.state);
    const write = this.writes.catch(() => {}).then(() => this.save(value));
    this.writes = write;
    return write;
  }

  settings(sessionId) {
    const model = this.models.find(option => option.id === AUDIT_MODEL) ?? this.models[0];
    const stored = this.state.sessions[sessionId];
    if (stored) return { ...stored, crossSession: normalizeCrossSession(stored.crossSession) };
    return { enabled: false, intervalHours: 3,
      nextDue: null, reservationAt: null, model: model.id,
      effort: model.efforts.includes(AUDIT_EFFORT) ? AUDIT_EFFORT : model.defaultEffort,
      prompt: DEFAULT_PROMPT, crossSession: { ...DEFAULT_CROSS_SESSION } };
  }

  publicSettings(sessionId) {
    const { auditPeriod, ...settings } = this.settings(sessionId);
    return { ...settings, auditWindow: auditPeriod ? { enabledAt: auditPeriod.startedAt,
      lastCoveredAt: auditPeriod.checkpoint?.basis.capturedAt ?? null,
      fromSeqExclusive: (auditPeriod.checkpoint ?? auditPeriod.baseline).basis.seq } : null };
  }

  async configure(sessionId, patch) {
    if (this.disposed) throw new Error('Audit manager disposed');
    if (!sessionId) throw new Error('sessionId required');
    const previous = this.settings(sessionId);
    const value = { ...previous, ...patch };
    value.crossSession = normalizeCrossSession(value.crossSession);
    const selectionChanged = Object.hasOwn(patch, 'model') || Object.hasOwn(patch, 'effort');
    const model = this.models.find(option => option.id === value.model);
    if (Object.hasOwn(patch, 'model') && !Object.hasOwn(patch, 'effort') &&
        model && !model.efforts.includes(value.effort)) value.effort = model.defaultEffort;
    validateSettings(value, selectionChanged ? model ?? null : undefined);
    const token = Symbol();
    this.configurationRequests.set(sessionId, token);
    const selectionOnly = selectionChanged && Object.keys(patch).every(key => key === 'model' || key === 'effort');
    if (!selectionOnly && value.enabled && (!previous.enabled || !previous.auditPeriod)) {
      try {
        value.auditPeriod = await this.newPeriod(sessionId);
        delete value.warning;
      } catch (error) {
        // Keep the schedule enabled; the first run will report the workspace or
        // baseline failure as an audit error instead of rejecting the switch.
        value.auditPeriod = null;
        value.warning = { code: error.code ?? 'BASELINE_UNAVAILABLE',
          message: error.message ?? String(error) };
      }
    }
    if (this.disposed) throw new Error('Audit manager disposed');
    if (this.configurationRequests.get(sessionId) !== token) throw new AuditError(
      'CONFIGURATION_SUPERSEDED', '设置已被后续操作替代。', '以面板当前显示的设置为准。');
    if (!selectionOnly) value.nextDue = value.enabled ? this.now() + value.intervalHours * HOUR : null;
    value.reservationAt = this.settings(sessionId).reservationAt ?? null;
    value.dismissedAuditId = this.settings(sessionId).dismissedAuditId ?? null;
    this.state.sessions[sessionId] = value;
    await this.persist();
    return structuredClone(this.publicSettings(sessionId));
  }

  async newPeriod(sessionId) {
    if (!this.captureBaseline) throw new AuditError('BASELINE_UNAVAILABLE',
      '无法捕获开启时的消息游标和工作区基线。', '检查会话及工作区访问权限后重新开启。');
    const baseline = await this.captureBaseline(sessionId);
    return { id: randomUUID(), startedAt: baseline.basis.capturedAt, baseline, checkpoint: null };
  }

  async tick() {
    if (this.disposed) return;
    // Automatic starts must wait for the single audit slot instead of surfacing
    // AUDIT_CAPACITY. Consume missed periodic slots now (they never queue) and
    // retry the next deadline after the running audit drains.
    if (this.running.size) {
      let changed = false;
      for (const settings of Object.values(this.state.sessions)) {
        if (settings.enabled && settings.nextDue <= this.now()) {
          settings.nextDue = this.now() + settings.intervalHours * HOUR;
          changed = true;
        }
      }
      if (changed) await this.persist();
      return;
    }
    if (!this.running.size) {
      const due = Object.entries(this.state.sessions)
        .filter(([, settings]) => Number.isFinite(settings.reservationAt) && settings.reservationAt <= this.now())
        .sort(([, a], [, b]) => a.reservationAt - b.reservationAt)[0];
      if (due) {
        this.start(due[0], 'reservation').catch(error => this.safeNotify(error));
        return;
      }
    }
    for (const [sessionId, settings] of Object.entries(this.state.sessions)) {
      if (!settings.enabled || settings.nextDue > this.now() || !this.active(sessionId)) continue;
      // Advance the deadline once: missed intervals never become a backlog.
      settings.nextDue = this.now() + settings.intervalHours * HOUR;
      await this.persist();
      this.start(sessionId, 'scheduled').catch(error => this.safeNotify(error));
    }
  }

  async reserveNext(sessionId) {
    if (this.disposed) throw new Error('Audit manager disposed');
    const settings = this.settings(sessionId);
    if (settings.enabled) throw new AuditError('SCHEDULE_ENABLED',
      '自动审计已开启。', '暂停自动审计后可预约一次审计。');
    this.state.sessions[sessionId] = { ...settings,
      reservationAt: settings.reservationAt ?? this.now() + settings.intervalHours * HOUR };
    await this.persist();
  }

  async cancelReservation(sessionId) {
    if (this.disposed) throw new Error('Audit manager disposed');
    const settings = this.state.sessions[sessionId];
    if (settings?.reservationAt == null) return;
    settings.reservationAt = null;
    await this.persist();
  }

  async skipNext(sessionId) {
    const settings = this.state.sessions[sessionId];
    if (!settings?.enabled || !Number.isFinite(settings.nextDue)) {
      throw new AuditError('SCHEDULE_DISABLED', '定时审计尚未开启。', '开启后才能跳过下一次。');
    }
    const skippedDue = settings.nextDue;
    settings.nextDue = Math.max(this.now(), skippedDue) + settings.intervalHours * HOUR;
    settings.lastSkip = { at: this.now(), skippedDue, nextDue: settings.nextDue };
    await this.persist();
    return structuredClone(this.publicSettings(sessionId));
  }

  safeNotify(value) {
    try { this.notify(value); } catch { /* UI failure cannot interrupt DSH. */ }
  }

  // `promptOverride` is this audit's prompt only. It is never written into the session settings, so
  // typing a one-off instruction cannot silently become the standing configuration.
  start(sessionId, trigger = 'manual', blockedGoal = null, promptOverride = null) {
    if (this.disposed) return Promise.reject(new Error('Audit manager disposed'));
    if (this.running.has(sessionId)) return this.running.get(sessionId).promise;
    if (this.running.size) return Promise.reject(new AuditError('AUDIT_CAPACITY',
      '另一个会话的审计仍在运行。', '完成后重试；定时审计不会累积队列。'));
    const controller = new AbortController();
    const job = { controller, promise: null };
    // Reserve ownership before any asynchronous work starts.
    this.running.set(sessionId, job);
    // Every admitted audit consumes the current periodic slot. Joining an
    // existing job above must neither launch work nor postpone its deadline.
    const settings = this.state.sessions[sessionId];
    if (settings?.enabled) settings.nextDue = this.now() + settings.intervalHours * HOUR;
    job.promise = this.execute(sessionId, trigger, controller.signal, blockedGoal, promptOverride)
      .finally(() => this.running.delete(sessionId));
    return job.promise;
  }

  async execute(sessionId, trigger, signal, blockedGoal, promptOverride = null) {
    // Upgrade old enabled settings lazily: never invent the historical enable cursor.
    const current = this.state.sessions[sessionId];
    if (current?.enabled && !current.auditPeriod) current.auditPeriod = await this.newPeriod(sessionId);
    const settings = structuredClone(this.settings(sessionId));
    const reservationAt = trigger === 'reservation' ? settings.reservationAt : null;
    if (trigger === 'reservation' && !Number.isFinite(reservationAt)) return;
    const record = { id: `AUD-${randomUUID()}`, sessionId, trigger,
      ...(reservationAt === null ? {} : { reservationAt }),
      blockedGoal: blockedGoal ? structuredClone(blockedGoal) : null,
      model: settings.model, effort: settings.effort, effectiveModel: null,
      engine: engineOf(this.models, settings.model),
      modelLabel: this.models.find(option => option.id === settings.model)?.label ?? settings.model,
      effectiveEffort: null,
      // A per-audit override is recorded on the record, which is exactly the scope it has; the
      // session settings keep whatever the operator configured.
      prompt: typeof promptOverride === 'string' && promptOverride.trim()
        ? promptOverride.trim() : settings.prompt,
      promptSource: typeof promptOverride === 'string' && promptOverride.trim() ? 'run' : 'settings',
      startedAt: this.now(),
      status: 'running', delivery: 'not-ready', replies: [], attempts: 0 };
    // Freeze the admitted period; toggling off/on while Codex runs cannot change it.
    const period = settings.enabled ? settings.auditPeriod : null;
    // Bound retained history, never evict running or undelivered completed work.
    while (this.state.records.length >= MAX_RECORDS) {
      const index = this.state.records.findIndex(r => r.status !== 'running' &&
        r.delivery !== 'pending' && r.delivery !== 'sending');
      if (index < 0) throw new Error('Audit history capacity reached');
      this.state.records.splice(index, 1);
    }
    // Clear the deadline in the same save that creates the running record.
    // After a restart the recorded attempt is interrupted, not launched again.
    if (reservationAt !== null) this.state.sessions[sessionId].reservationAt = null;
    this.state.records.push(record);
    let snapshot;
    try {
      await this.persist();
      signal.throwIfAborted();
      let snapshotAttempt = 0;
      while (true) {
        try {
          snapshot = await this.snapshot(sessionId, signal, record, period, settings);
          break;
        } catch (error) {
          // An automatic audit often starts while the agent is still editing the
          // workspace. Re-capture a few times before surfacing a changed-snapshot
          // error; the user asked for an audit, not a transient race report.
          if (error.code !== 'SNAPSHOT_CHANGED' || snapshotAttempt >= 2 || signal.aborted)
            throw error;
          ++snapshotAttempt;
          await new Promise(resolve => setTimeout(resolve, 1000 * snapshotAttempt));
          signal.throwIfAborted();
        }
      }
      record.basis = snapshot.basis;
      record.dispatchedPrompt = snapshot.prompt;
      await this.persist();
      const result = await this.run({ record, settings, snapshot, signal,
        onAttempt: () => this.persist() });
      signal.throwIfAborted();
      if (!result.report?.trim()) throw new AuditError('EMPTY_REPORT',
        'Codex 没有返回完整审计报告。', '查看执行错误后重试。');
      if (Buffer.byteLength(JSON.stringify(result)) > MAX_RESULT_BYTES) {
        throw new AuditError('REPORT_CAPACITY', '审计报告及文档补丁超过 1 MiB 存储上限。',
          '请缩小文档修正范围；插件不会静默截断报告。');
      }
      record.report = result.report;
      const recovery = result.blockedRecovery;
      record.blockedRecovery = recovery &&
        ['actionable', 'needs-user', 'external-wait', 'not-applicable'].includes(recovery.decision) &&
        typeof recovery.summary === 'string' && Array.isArray(recovery.steps) &&
        recovery.steps.every(step => typeof step === 'string' && step.trim()) &&
        (recovery.decision !== 'actionable' || recovery.steps.length > 0 && recovery.summary.trim()) ?
        recovery : { decision: 'needs-user', summary: '审计未提供有效的结构化解阻方案，请人工核查。', steps: [] };
      record.documentChanges = result.documentChanges ?? [];
      record.effectiveModel = result.effectiveModel ?? null;
      record.effectiveEffort = result.effectiveEffort ?? null;
      record.modelObservation = result.modelObservation ?? null;
      record.codexThreadId = result.threadId ?? null;
      record.usage = result.usage ?? null;
      record.cachePrefixDigest = result.cachePrefixDigest ?? null;
      record.cacheKey = result.cacheKey ?? null;
      if (Array.isArray(result.usage?.calls) && result.usage.calls.length) {
        const sum = result.usage.calls.reduce((total, call) => ({
          inputTokens: total.inputTokens + (call.inputTokens ?? 0),
          cacheReadTokens: total.cacheReadTokens + (call.cacheReadTokens ?? 0),
          outputTokens: total.outputTokens + (call.outputTokens ?? 0),
        }), { inputTokens: 0, cacheReadTokens: 0, outputTokens: 0 });
        const promptTokens = sum.inputTokens + sum.cacheReadTokens;
        record.cacheMetrics = { ...sum, promptTokens,
          hitRate: promptTokens > 0 ? sum.cacheReadTokens / promptTokens : 0 };
      }
      record.sourceCheck = result.sourceCheck ?? null;
      record.documentError = result.documentError ?? null;
      record.status = 'completed';
      record.finishedAt = this.now();
      record.delivery = 'pending';
      const live = this.state.sessions[sessionId];
      if (trigger !== 'goal-blocked' && live?.enabled &&
          period?.id === live.auditPeriod?.id &&
          ['since-enable', 'since-audit'].includes(snapshot.basis.scope?.kind)) {
        live.auditPeriod.checkpoint = { basis: { cwd: snapshot.basis.cwd,
          capturedAt: snapshot.basis.capturedAt, seq: snapshot.basis.seq,
          head: snapshot.basis.head, manifestHash: snapshot.basis.manifestHash,
          workingTreeChanges: snapshot.basis.workingTreeChanges }, hashes: snapshot.hashes };
      }
      await this.persist();
      await this.deliverRecord(record);
    } catch (error) {
      if (record.status !== 'completed') {
        record.status = signal.aborted ? 'cancelled' : 'failed';
        record.finishedAt = this.now();
      }
      record.error = { code: error.code ?? 'AUDIT_FAILED', message: error.message,
        remedy: error.remedy ?? '检查执行记录后重试。' };
      if (['CODEX_AUTH', 'CODEX_QUOTA', 'CODEX_MODEL', 'CODEX_SELECTION_MISMATCH',
        'CODEX_NOT_FOUND', 'CODEX_CLI_UNSUPPORTED', 'CODEX_PROVIDER_CONFIG',
        'CODEX_PROVIDER_ENV_MISSING', 'DSH_MODEL_UNAVAILABLE', 'MISSING_CREDENTIAL',
        'UNAUTHENTICATED', 'PERMISSION_DENIED', 'RESOURCE_EXHAUSTED', 'QUOTA_EXCEEDED',
        'MODEL_NOT_FOUND', 'INVALID_CONFIG'].includes(error.code)) {
        const current = this.state.sessions[sessionId];
        if (current) { current.enabled = false; current.nextDue = null; }
      }
      await this.persist();
      this.safeNotify(record);
    } finally {
      await snapshot?.dispose?.();
    }
    return structuredClone(record);
  }

  async deliverRecord(record) {
    if (record.delivery !== 'pending') return;
    record.deliveryAttempts = (record.deliveryAttempts ?? 0) + 1;
    // A previous save may have failed after computation. Never publish a report
    // unless this exact completed/pending state has reached durable storage.
    await this.persist();
    // Stable id must be deduplicated by the DSH adapter against inbox/history.
    const receipt = await this.deliver(record);
    if (receipt?.held) {
      record.delivery = 'held';
      record.error = { code: 'RECOVERY_SUPERSEDED', message: receipt.reason,
        remedy: '报告已保留；不会向已暂停、更换或修订的目标自动发起工作。' };
      await this.persist();
      return;
    }
    if (!receipt?.messageId) throw new Error('Missing DSH delivery receipt');
    record.delivery = 'delivered';
    record.deliveredAt = this.now();
    record.messageId = receipt.messageId;
    delete record.error;
    await this.persist();
  }

  async retryDelivery(id, { automatic = false } = {}) {
    const record = this.state.records.find(r => r.id === id);
    if (!record || record.status !== 'completed') throw new Error('Completed audit required');
    if (automatic && (record.deliveryAttempts ?? 0) >= 5) return;
    if (!automatic) record.deliveryAttempts = 0;
    try { await this.deliverRecord(record); }
    catch (error) {
      record.error = { code: 'DELIVERY_FAILED', message: error.message,
        remedy: '报告已保存；自动投递最多五次，可检查会话后手动重试。' };
      await this.persist();
      throw error;
    }
  }

  async acknowledge({ auditId, sessionId, messageId, text, at, seq, turn, step }) {
    const record = this.state.records.find(r => r.id === auditId && r.sessionId === sessionId);
    if (!record || record.delivery !== 'delivered' || !messageId || !text?.includes(auditId)) return false;
    if (record.replies.some(r => r.messageId === messageId)) return false;
    record.replies.push({ messageId, text, at,
      ...(Number.isSafeInteger(seq) ? { seq } : {}),
      ...(Number.isSafeInteger(turn) ? { turn } : {}),
      ...(Number.isSafeInteger(step) ? { step } : {}) });
    await this.persist();
    return true;
  }

  cancel(sessionId) {
    this.running.get(sessionId)?.controller.abort(new Error('用户取消审计'));
  }

  async close() {
    this.disposed = true;
    this.configurationRequests.clear();
    for (const job of this.running.values()) job.controller.abort(new Error('Host 正在退出'));
    await Promise.allSettled([...this.running.values()].map(job => job.promise));
    await this.writes;
  }
}
