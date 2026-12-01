import { createHash } from 'node:crypto';
import { mkdtemp, mkdir, readFile, writeFile, rm, lstat, realpath } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join, dirname, relative, isAbsolute, extname, sep } from 'node:path';
import { execute } from './codex-runner.js';
import { AuditError } from './audit-manager.js';
import { boundConversation, CONVERSATION_LIMITS, conversationParts } from './conversation.js';
import { describeCrossSessions } from './cross-session.js';
import { auditScope, describeScope } from './audit-scope.js';

const MAX_BYTES = 256 * 1024 * 1024;
const MAX_FILES = 15000;
const SOURCE_EXTENSIONS = new Set(['.cpp', '.hpp', '.h', '.c', '.cc', '.cxx', '.py', '.js',
  '.ts', '.tsx', '.jsx', '.md', '.txt', '.json', '.yaml', '.yml', '.toml', '.sh', '.cmake']);
const EXCLUDED = /(^|\/)(\.git|\.codex|\.aws|node_modules|\.venv|build[^/]*|credentials?|secrets?)(\/|$)|(^|\/)(\.env[^/]*|auth\.json|[^/]*\.(pem|key|p12|pfx))$/i;
export const digest = value => createHash('sha256').update(value).digest('hex');

function runGit(cwd, args, signal) {
  return execute('git', ['-C', cwd, ...args], { signal, timeoutMs: 15000,
    processName: 'Git', env: { ...process.env, LC_ALL: 'C' } });
}

export async function resolveAuditWorkspace(cwd, signal) {
  if (typeof cwd !== 'string' || !isAbsolute(cwd)) throw new AuditError('WORKSPACE_NOT_FOUND',
    'DSH 会话未提供有效的本机工作目录。', '在 DSH Host 上打开项目的本机 Git 工作区。');
  cwd = await realpath(cwd).catch(() => { throw new AuditError('WORKSPACE_NOT_FOUND',
    `DSH Host 无法访问工作目录：${cwd}`, '检查会话路径是否在 DSH Host 上可读。'); });
  const git = async (...args) => {
    try {
      return (await runGit(cwd, args, signal)).stdout.replace(/\r?\n$/, '');
    } catch (error) {
      if (signal?.aborted) throw error;
      if (error.code === 'ENOENT' || error.code === 'EACCES' || error.code === 'EPERM') {
        throw new AuditError('GIT_UNAVAILABLE', 'DSH Host 无法启动 Git。',
          '安装 Git 并将其加入启动 DSH Host 的 PATH。');
      }
      throw error;
    }
  };
  let root;
  try { root = await git('rev-parse', '--show-toplevel'); }
  catch (error) {
    if (error.code !== 'GIT_EXECUTION' || !/not a git repository|must be run in a work tree/i.test(error.message)) {
      throw error;
    }
    throw new AuditError('WORKSPACE_NOT_GIT', `DSH 会话目录不属于 Git 工作树：${cwd}`,
      '在 DSH 中打开待审计的 Git checkout。');
  }
  cwd = await realpath(root);
  let head;
  try { head = await git('rev-parse', '--verify', 'HEAD'); }
  catch (error) {
    if (error.code !== 'GIT_EXECUTION' || !/needed a single revision/i.test(error.message)) throw error;
    throw new AuditError('WORKSPACE_NO_COMMIT', 'Git 工作区没有可解析的 HEAD。',
      '检出或创建第一个提交后再审计。');
  }
  return { cwd, head };
}

export async function createAuditScratch(workspace) {
  const directory = tmpdir();
  try {
    if (!isAbsolute(directory)) throw new Error('临时目录须为绝对路径');
    const target = await realpath(directory);
    const fromWorkspace = relative(workspace, target);
    if (!fromWorkspace || !isAbsolute(fromWorkspace) &&
        fromWorkspace !== '..' && !fromWorkspace.startsWith(`..${sep}`)) {
      throw new Error('临时目录须位于当前 Git 工作树之外');
    }
    return await mkdtemp(join(target, 'dsh-codex-audit-'));
  } catch (error) {
    throw new AuditError('SCRATCH_UNAVAILABLE', `DSH 无法在临时目录 ${directory} 创建审计快照（${error.code ?? error.message}）。`,
      '为 DSH Host 设置存在、可写且有足够空间的临时目录，再重启该服务。');
  }
}

export function describeBasis(basis) {
  if (basis.sourceMode !== 'working-tree') {
    return `历史审计依据 HEAD=${basis.head}；旧记录未保存工作区改动清单，不能据此判断是否包含未提交改动。`;
  }
  const selection = basis.selection;
  const limits = selection && (selection.cappedFiles > 0 || selection.skippedLargeCount > 0 ||
    selection.omittedBySize > 0) ?
    `快照受容量约束：候选 ${selection.candidateFiles} 个文件，实际纳入 ${selection.includedFiles} 个` +
    `（超出文件数上限 ${selection.cappedFiles} 个，跳过 ${selection.skippedLargeCount} 个超大文件` +
    `，字节上限省略 ${selection.omittedBySize} 个）；未纳入的文件在本轮只能标为未验证。` : '';
  return `审计依据：${new Date(basis.capturedAt).toISOString()} 的最新工作区快照；` +
    `HEAD=${basis.head} 仅为基线，另含 ${basis.workingTreeChanges.length} 项暂存、未暂存或未跟踪路径变化。` +
    '审计以快照文件实际内容为准，包含删除；不是仅审计该 commit。' +
    (basis.featureError ? `活动 Spec 指针无法读取（${basis.featureError.code}: ` +
      `${basis.featureError.message}），本轮未纳入活动 Spec 文件。` : '') +
    (basis.capture && (basis.capture.changedCount > 0 || basis.capture.statusChanged ||
      basis.capture.headChanged || basis.capture.admissionChanged > 0) ?
      `快照捕获期间工作区仍在变化（${basis.capture.changedCount} 个文件正文变化` +
      `${basis.capture.statusChanged ? '、改动清单变化' : ''}${basis.capture.headChanged ? '、HEAD 变化' : ''}` +
      `${basis.capture.admissionChanged > 0 ? `、复核时 ${basis.capture.admissionChanged} 处差异` : ''}）；` +
      '报告只对快照内容有效，不得据此声称当前工作区未变化。' : '') + limits;
}

export async function checkSnapshotCurrent(snapshot) {
  const changedFiles = [];
  let changedCount = 0;
  for (const [name, expected] of Object.entries(snapshot.hashes)) {
    let current;
    try { current = digest(await readFile(join(snapshot.originalCwd, name))); }
    catch (error) { if (error.code !== 'ENOENT') throw error; }
    if (current !== expected) {
      changedCount++;
      if (changedFiles.length < 100) changedFiles.push(name);
    }
  }
  const list = async args => (await runGit(snapshot.originalCwd, args)).stdout.split('\0').filter(Boolean);
  const names = await list(['ls-files', '-z', '--cached', '--others', '--exclude-standard']);
  if (snapshot.basis.feature) names.push(...await list(['ls-files', '-z', '--others',
    '--ignored', '--exclude-standard', '--', snapshot.basis.feature]));
  for (const name of new Set(names)) {
    if (snapshot.hashes[name] || !safeRelative(name) || EXCLUDED.test(name) ||
        !(SOURCE_EXTENSIONS.has(extname(name)) || name === 'wscript' || name.endsWith('/wscript'))) continue;
    const stat = await lstat(join(snapshot.originalCwd, name)).catch(error => {
      if (error.code === 'ENOENT') return null;
      throw error;
    });
    if (!stat?.isFile() || stat.isSymbolicLink()) continue;
    changedCount++;
    if (changedFiles.length < 100) changedFiles.push(name);
  }
  const currentHead = (await runGit(snapshot.originalCwd, ['rev-parse', 'HEAD'])).stdout.trim();
  return { checkedAt: Date.now(), currentHead, changedCount, changedFiles,
    stale: changedCount > 0 || currentHead !== snapshot.basis.head };
}

export function safeRelative(path) {
  return typeof path === 'string' && path.length > 0 && !isAbsolute(path) &&
    !path.includes('\\') && !path.split('/').some(p => p === '..' || p === '' || p === '.');
}

function describeBudgeted(bound) {
  return { keptEvents: bound.keptLines, omittedEvents: bound.droppedLines,
    oversizedEvents: bound.oversized, bytes: bound.bytes, fromSeq: bound.fromSeq,
    toSeq: bound.toSeq };
}

/**
 * One provenance sentence per transcript section. The audit prompt and focus.txt use it
 * so the model never treats a byte-bounded transcript as a complete conversation.
 * @param conversation - `basis.conversation` recorded by {@link createSnapshot}.
 * @param section - which transcript the sentence must describe.
 */
export function describeConversationInput(conversation, section) {
  // basis.conversation stores the focused section under `focus`, while callers
  // name it `focused`; keep both names readable without renaming the stored
  // shape used by the client.
  const part = conversation?.[section === 'focused' ? 'focus' : section];
  const heading = section === 'focused' ? '本期 focused 消息' : '可回溯的历史背景';
  if (!part) return `${heading}：本快照未包含输入统计（生成器过旧或记录缺失）；` +
    '不能据此判断窗口内没有内容，也不能把缺失当作已省略。';
  const seq = Number.isSafeInteger(part.fromSeq) && Number.isSafeInteger(part.toSeq) ?
    `，seq ${part.fromSeq}–${part.toSeq}` : '';
  const kept = `${part.keptEvents} 条、${(part.bytes / 1048576).toFixed(1)} MiB${seq}`;
  const total = `会话共 ${conversation.totalEvents} 条记录、` +
    `${(conversation.totalBytes / 1048576).toFixed(1)} MiB；`;
  if (section === 'focused') {
    const omitted = part.omittedEvents ?
      `；超出输入上限省略较旧的 ${part.omittedEvents} 条` +
      (part.oversizedEvents ? `（含 ${part.oversizedEvents} 条单条超限）` : '') : '；未省略';
    return `${total}本期 focused 窗口 ${part.events} 条，纳入 ${kept}${omitted}。` +
      '省略部分内容未知，不能假定其不存在、未执行或已完成。';
  }
  const omitted = part.omittedEvents ?
    `；按输入上限省略较旧的 ${part.omittedEvents} 条` +
    (part.oversizedEvents ? `（含 ${part.oversizedEvents} 条超限）` : '') : '；未省略';
  return `${total}历史背景纳入 ${kept}${omitted}。` +
    '省略部分内容未知，不能假定其不存在、未执行或已完成。';
}

export const REPORT_SCHEMA = {
  type: 'object', additionalProperties: false,
  properties: {
    report: { type: 'string' },
    blockedRecovery: { type: 'object', additionalProperties: false,
      properties: {
        decision: { type: 'string', enum: ['actionable', 'needs-user', 'external-wait', 'not-applicable'] },
        summary: { type: 'string' }, steps: { type: 'array', items: { type: 'string' } },
      }, required: ['decision', 'summary', 'steps'] },
    documentChanges: { type: 'array', items: { type: 'object', additionalProperties: false,
      properties: { path: { type: 'string' }, baseHash: { type: 'string' },
        content: { type: 'string' }, reason: { type: 'string' },
        changesContract: { type: 'boolean' } },
      required: ['path', 'baseHash', 'content', 'reason', 'changesContract'] } },
  }, required: ['report', 'documentChanges', 'blockedRecovery'],
};

// Capture the working tree, not HEAD alone. Ignored active Spec documents are included explicitly.
export async function createSnapshot({ cwd, conversation = '', seq, prompt, signal,
  baselineOnly = false, period = null, trigger = 'manual', intervalHours = 3,
  crossSession = null }) {
  const totalConversationBytes = Buffer.byteLength(conversation);
  const workspace = await resolveAuditWorkspace(cwd, signal);
  cwd = workspace.cwd;
  const git = async args => (await runGit(cwd, args, signal)).stdout;
  const head = workspace.head;
  const names = (await git(['ls-files', '-z', '--cached', '--others', '--exclude-standard']))
    .split('\0').filter(Boolean);
  let feature = null;
  let featureError = null;
  try {
    const parsedFeature = JSON.parse(await readFile(join(cwd, '.specify/feature.json'), 'utf8'));
    feature = parsedFeature?.feature_directory;
    if (!safeRelative(feature)) throw new Error('Invalid active feature path');
  } catch (error) {
    if (error.code !== 'ENOENT') {
      // A malformed optional feature pointer must not block an audit of the
      // working tree; record the omission and continue without it.
      feature = null;
      featureError = { code: error.code ?? 'INVALID_FEATURE_POINTER', message: error.message };
    }
  }
  if (feature) {
    try {
      // Git can enumerate ignored files in the selected feature without traversing other caches.
      const ignored = await git(['ls-files', '-z', '--others', '--ignored', '--exclude-standard', '--', feature]);
      names.push(...ignored.split('\0').filter(Boolean));
      names.push('.specify/feature.json');
    } catch (error) {
      featureError = { code: error.code ?? 'FEATURE_ENUMERATION_FAILED', message: error.message };
    }
  }
  const candidates = [...new Set(names)].filter(path => safeRelative(path) && !EXCLUDED.test(path) &&
    (SOURCE_EXTENSIONS.has(extname(path)) || path.endsWith('/wscript') || path === 'wscript'));
  const statusRows = (await git(['status', '--porcelain=v1', '-z',
    '--untracked-files=all', '--no-renames'])).split('\0').filter(Boolean)
    .map(row => ({ path: row.slice(3), index: row[0], worktree: row[1] }));
  const changedPaths = new Set(statusRows.map(row => row.path));
  // Changed files and the active Spec are the audit's first-class evidence, so
  // they must survive any size cap instead of failing the whole audit.
  const selected = candidates.sort((left, right) => {
    const changed = Number(changedPaths.has(right)) - Number(changedPaths.has(left));
    if (changed) return changed;
    const featured = Number(Boolean(feature) && right.startsWith(feature + '/')) -
      Number(Boolean(feature) && left.startsWith(feature + '/'));
    return featured || left.localeCompare(right);
  }).slice(0, MAX_FILES);
  const selectedNames = new Set(selected);
  const workingTreeStatus = async () => statusRows.filter(row => selectedNames.has(row.path));
  const workingTreeChanges = await workingTreeStatus();
  const path = baselineOnly ? null : await createAuditScratch(cwd);
  const hashes = {};
  const skippedLargeFiles = [];
  let omittedBySize = 0;
  let bytes = 0;
  try {
    for (const name of selected.sort()) {
      signal?.throwIfAborted();
      const original = join(cwd, name);
      let stat;
      try { stat = await lstat(original); } catch (error) { if (error.code === 'ENOENT') continue; throw error; }
      if (!stat.isFile() || stat.isSymbolicLink()) continue;
      const resolved = await realpath(original);
      if (relative(cwd, resolved).startsWith('..')) throw new Error(`Source escapes workspace: ${name}`);
      if (stat.size > 8 * 1024 * 1024) {
        skippedLargeFiles.push(name);
        continue;
      }
      if (bytes + stat.size > MAX_BYTES) {
        omittedBySize = selected.length - Object.keys(hashes).length - skippedLargeFiles.length;
        break;
      }
      bytes += stat.size;
      const content = await readFile(original);
      hashes[name] = digest(content);
      if (!baselineOnly) {
        await mkdir(dirname(join(path, name)), { recursive: true });
        await writeFile(join(path, name), content, { mode: 0o600 });
      }
    }
    // A read-only audit snapshot remains valid for the bytes it captured even if
    // the workspace keeps moving. Record the race instead of failing the audit:
    // automatic audits run precisely while DSH may still be editing files.
    const capturedChanged = [];
    for (const [name, hash] of Object.entries(hashes)) {
      if (digest(await readFile(join(cwd, name))) !== hash) capturedChanged.push(name);
    }
    const headChanged = (await git(['rev-parse', 'HEAD'])).trim() !== head;
    const statusChanged = JSON.stringify(await workingTreeStatus()) !== JSON.stringify(workingTreeChanges);
    const basis = { cwd, head, seq, feature, featureError, sourceMode: 'working-tree',
      capturedAt: Date.now(), workingTreeChanges, files: Object.keys(hashes).length,
      bytes, manifestHash: digest(JSON.stringify(hashes)),
      capture: { headChanged, statusChanged, changedPaths: capturedChanged.slice(0, 100),
        changedCount: capturedChanged.length },
      selection: { candidateFiles: candidates.length, includedFiles: Object.keys(hashes).length,
        cappedFiles: Math.max(0, candidates.length - selected.length),
        skippedLargeFiles: skippedLargeFiles.slice(0, 100),
        skippedLargeCount: skippedLargeFiles.length,
        omittedBySize }, 
      crossSessions: crossSession?.included ?? [],
      crossSessionBytes: crossSession ? Buffer.byteLength(crossSession.text) : 0 };
    const admission = await checkSnapshotCurrent({ originalCwd: cwd, hashes, basis });
    basis.capture.admissionChanged = admission.changedCount;
    basis.capture.admissionChangedPaths = admission.changedFiles.slice(0, 100);
    if (baselineOnly) return { basis: { cwd, head, seq, capturedAt: basis.capturedAt,
      manifestHash: basis.manifestHash, workingTreeChanges, capture: basis.capture }, hashes };
    const events = conversation.split('\n').filter(Boolean).flatMap(line => {
      try { return [JSON.parse(line)]; } catch { return []; }
    });
    const window = auditScope({ period, trigger, events, basis, hashes, intervalHours });
    basis.scope = window.scope;
    const focus = boundConversation(window.selected.map(event => JSON.stringify(event)).join('\n'),
      CONVERSATION_LIMITS.focusBytes, CONVERSATION_LIMITS.lineBytes);
    const history = boundConversation(conversation,
      CONVERSATION_LIMITS.backgroundBytes, CONVERSATION_LIMITS.lineBytes);
    basis.conversation = { totalEvents: events.length, totalBytes: totalConversationBytes,
      focus: { events: window.selected.length, ...describeBudgeted(focus) },
      background: describeBudgeted(history) };
    if (focus.omittedEvents) {
      basis.scope.coverage += `本期 focused 消息仍超出输入上限，已保留最近 ${focus.keptLines} 条、` +
        `省略较旧 ${focus.omittedEvents} 条。`;
    }
    const inputPath = join(path, '__audit_input__');
    if (hashes.__audit_input__) throw new Error('Reserved snapshot path collision');
    await mkdir(inputPath);
    await writeFile(join(inputPath, 'scope.json'), JSON.stringify(window.scope), { mode: 0o600 });
    await writeFile(join(inputPath, 'source-changes.json'), JSON.stringify({
      comparable: window.changes !== null, changes: window.changes }), { mode: 0o600 });
    const focusIndex = [];
    for (const [i, part] of conversationParts(focus.text).entries()) {
      const file = `focus-${String(i).padStart(4, '0')}.jsonl`;
      await writeFile(join(inputPath, file), part, { mode: 0o600 });
      focusIndex.push({ file, bytes: Buffer.byteLength(part), sha256: digest(part) });
    }
    await writeFile(join(inputPath, 'focus.txt'), describeScope(window.scope) + '\n' +
      describeConversationInput(basis.conversation, 'focused') + '\n' +
      JSON.stringify(focusIndex, null, 2), { mode: 0o600 });
    const index = [];
    for (const [i, part] of conversationParts(history.text).entries()) {
      const file = `conversation-${String(i).padStart(4, '0')}.jsonl`;
      await writeFile(join(inputPath, file), part, { mode: 0o600 });
      const lines = part.split('\n');
      const parseSeq = line => { try { return JSON.parse(line).seq ?? null; } catch { return null; } };
      index.push({ file, fromSeq: parseSeq(lines[0]), toSeq: parseSeq(lines.at(-1)),
        bytes: Buffer.byteLength(part), sha256: digest(part) });
    }
    basis.conversationParts = index.length;
    const crossIndex = [];
    if (crossSession?.text) {
      for (const [i, part] of conversationParts(crossSession.text).entries()) {
        const file = `cross-session-${String(i).padStart(4, '0')}.jsonl`;
        await writeFile(join(inputPath, file), part, { mode: 0o600 });
        crossIndex.push({ file, bytes: Buffer.byteLength(part), sha256: digest(part) });
      }
      await writeFile(join(inputPath, 'cross-session.txt'),
        describeCrossSessions(crossSession.included) + '\n' + JSON.stringify(crossIndex, null, 2) + '\n',
        { mode: 0o600 });
    }
    await writeFile(join(inputPath, 'conversation.txt'),
      describeConversationInput(basis.conversation, 'background') +
      '快照内可回溯的历史按时间顺序保存在下列 JSONL 文件中；被省略的旧事件不在快照内，' +
      '其内容未知，不能据此判断其不存在、未执行或已完成。' +
      '先读 focus.txt 的本期工作，再按需回溯此处的历史背景；窗口外不声明全面覆盖。\n' +
      JSON.stringify(index, null, 2), { mode: 0o600 });
    await writeFile(join(inputPath, 'manifest.json'), JSON.stringify({ basis, hashes }), { mode: 0o600 });
    const schemaPath = join(inputPath, 'report-schema.json');
    await writeFile(schemaPath, JSON.stringify(REPORT_SCHEMA), { mode: 0o600 });
    return { path, schemaPath, basis, hashes, originalCwd: cwd,
      auditPrompt: prompt,
      prompt: `${prompt}\n\n只读审计快照，禁止构建、实验、提交及修改源码。\n` +
        describeBasis(basis) + '\n' +
        describeScope(window.scope) + '\n' +
        describeConversationInput(basis.conversation, 'focused') + '\n' +
        describeConversationInput(basis.conversation, 'background') + '\n' +
        '先读 __audit_input__/focus.txt、scope.json、source-changes.json；' +
        '可回溯历史索引在 conversation.txt，仅按需回溯；其未保留的事件内容未知。' +
        '旧文件正文未保存时不要臆测差异行。' +
        (crossSession?.text ? describeCrossSessions(crossSession.included) +
          '跨会话背景见 __audit_input__/cross-session.txt 与其 JSONL；' : '') +
        '快照仅含选定源码类型与活动 Spec，未提供的历史证据不等于从未执行或不存在。\n' +
        '必须审计快照中的当前源码、未提交改动及当前 Spec，并沿调用链检查；' +
        '对话中的旧 commit、旧审计结论和旧代码只能作为历史线索，不能替代当前文件。' +
        '不能因为 HEAD 未变而忽略未提交修改，也不要建议先提交再审计。\n' +
        'blockedRecovery 用于解阻判断：对现有目标和项目约定内能自行解决、能合理决定的问题，' +
        '审计应直接作出选择并给出可执行步骤，填 actionable。公开资源下载、数据库选型及配置、' +
        '兼容依赖安装、替代资源和实现路线选择均可自行决定；优先复用现有路径，说明获取方式和验证办法，' +
        '不得仅因需要下载或需要选择数据库就停下问用户。只有缺少无法从已授权来源取得的私有凭据、' +
        '付费授权或仅用户掌握的必要信息才填 needs-user；外部条件确实不可获得且无可行替代才填 external-wait。' +
        '普通审计填 not-applicable。审计负责判断和方案，DSH 负责实际下载、安装、修复与验证；' +
        '遵守现有权限和明确资源上限，不得将修复计划当成已经解决或验证通过。\n' +
        `对话见 __audit_input__/conversation.txt；版本及文件 SHA256 见 __audit_input__/manifest.json。\n` +
        `当前 Spec：${feature ?? '未选择；按当前用户目标及已有设计审计，不强制要求 Spec'}。\n` +
        '报告须区分确认缺陷、条件风险和未验证事项，并给出调用链及文件位置。\n' +
        '文档修正以 documentChanges 返回完整替换内容及原始 baseHash，不直接写入。\n' +
        '仅修正有证据的事实及措辞；目标、依赖、验收标准的变更必须 changesContract=true，留作建议。',
      // Cleanup failure must not replace the audit result or its error.
      dispose: () => rm(path, { recursive: true, force: true }).catch(() => {}),
    };
  } catch (error) {
    if (path) await rm(path, { recursive: true, force: true });
    if (error.code === 'ENOSPC' || error.code === 'EDQUOT') throw new AuditError('SCRATCH_UNAVAILABLE',
      `审计快照的临时目录空间或配额不足：${tmpdir()}`,
      '释放该目录的空间，或为 DSH Host 设置另一个可写的临时目录。');
    throw error;
  }
}
