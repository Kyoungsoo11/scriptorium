'use strict';
// `clean [recordings|run|all]`: deletes idle files in recordings\ and run\, never touching active work or notes.

const fs = require('node:fs');
const path = require('node:path');
const { UsageError } = require('../store');
const { trayAppRunning } = require('../tray');
const { printJson, alive } = require('./common');

const TARGETS = ['recordings', 'run'];

function key(file) {
  let full = path.resolve(file);
  try { full = fs.realpathSync.native(full); } catch {}
  return full.toLowerCase();
}

function isOpen(file) {
  if (process.platform !== 'win32') return false;
  try { fs.closeSync(fs.openSync(file, fs.constants.O_RDONLY | 0x10000000)); return false; } catch (e) { return e.code !== 'ENOENT'; }
}

function filesIn(dir) {
  try { return fs.readdirSync(dir, { withFileTypes: true }).filter(e => e.isFile()).map(e => e.name); }
  catch (e) { if (e.code === 'ENOENT') return []; throw e; }
}

const readJson = file => { try { return JSON.parse(fs.readFileSync(file, 'utf8')); } catch { return undefined; } };
const stateInUse = file => fs.existsSync(file) && (s => !s || !Number.isInteger(s.pid) || alive(s.pid))(readJson(file));

function filesInWork(env) {
  const jobs = path.join(env.runDir, 'jobs'), used = new Set();
  const states = [
    ...filesIn(env.runDir).filter(f => /^(recording|transcribe)-.*\.json$/i.test(f)).map(f => path.join(env.runDir, f)),
    ...filesIn(jobs).filter(f => /\.json$/i.test(f)).map(f => path.join(jobs, f)),
  ];
  for (const s of states.map(readJson)) {
    if (!s || !alive(s.pid)) continue;
    for (const f of [s.audioPath, s.textPath, s.file, ...(Array.isArray(s.files) ? s.files : [])]) if (typeof f === 'string' && f) used.add(key(f));
  }
  return used;
}

function planRun(env) {
  const dir = env.runDir, jobs = path.join(dir, 'jobs'), plan = [];
  const add = (file, inUse) => plan.push({ file, inUse });
  for (const f of filesIn(dir)) {
    const file = path.join(dir, f);
    let m;
    if (/\.log$/i.test(f)) add(file, () => isOpen(file));
    else if ((m = /^((?:recording|transcribe)-.*)\.(json|stop|pause)$/i.exec(f))) add(file, () => stateInUse(path.join(dir, `${m[1]}.json`)));
    else if (/^finished-.*\.json$/i.test(f)) add(file, () => trayAppRunning(env));
    else if (/^app\.json$/i.test(f)) { if (!stateInUse(file)) add(file, () => stateInUse(file)); }
    else if (/\.tmp$/i.test(f)) add(file, () => { const st = fs.statSync(file, { throwIfNoEntry: false }); return Boolean(st) && Date.now() - st.mtimeMs < 60_000; });
  }
  for (const f of filesIn(jobs)) {
    const m = /^([0-9a-f]{12})\.(json|out|log)$/i.exec(f);
    if (!m) continue;
    const part = ext => path.join(jobs, `${m[1]}.${ext}`);
    add(path.join(jobs, f), () => stateInUse(part('json')) || isOpen(part('out')) || isOpen(part('log')));
  }
  return plan;
}

function carryOut(dir, plan, dryRun) {
  const out = { path: dir, count: 0, bytes: 0, files: [], inUse: [], failed: [] }, free = [];
  for (const { file, inUse } of plan) (inUse() ? out.inUse.push(path.relative(dir, file)) : free.push(file));
  for (const file of free) {
    const name = path.relative(dir, file), bytes = fs.statSync(file, { throwIfNoEntry: false })?.size ?? 0;
    if (!dryRun) try { fs.rmSync(file, { force: true }); } catch (e) { out.failed.push({ file: name, error: e.message }); continue; }
    out.count++; out.bytes += bytes; out.files.push(name);
  }
  return out;
}

function clean(env, targets = TARGETS, { dryRun = false } = {}) {
  const out = { dryRun };
  if (targets.includes('recordings')) {
    const used = filesInWork(env);
    const plan = filesIn(env.recordingsDir).filter(f => /\.wav$/i.test(f)).map(f => { const file = path.join(env.recordingsDir, f); return { file, inUse: () => used.has(key(file)) || isOpen(file) }; });
    out.recordings = carryOut(env.recordingsDir, plan, dryRun);
  }
  if (targets.includes('run')) out.run = carryOut(env.runDir, planRun(env), dryRun);
  return out;
}

function cmdClean(env, opts, positionals) {
  const [target] = positionals;
  if (positionals.length > 1 || (target !== undefined && ![...TARGETS, 'all'].includes(target))) throw new UsageError('clean [recordings|run|all] [--dry-run]');
  const targets = target === undefined || target === 'all' ? TARGETS : [target];
  const result = clean(env, targets, { dryRun: target === undefined || Boolean(opts['dry-run']) });
  printJson(result);
  if (targets.some(t => result[t].failed.length)) process.exitCode = 1;
}

module.exports = { clean, cmdClean, isOpen };
