'use strict';
// Run-folder state/notice files in <data>/run watched by Scriptorium.exe and CLI commands.

const fs = require('node:fs');
const path = require('node:path');

const NOTICE_TTL_MS = 7 * 24 * 3600 * 1000;
const RETRY_CODES = new Set(['EPERM', 'EBUSY', 'EACCES']);
const pendingAsync = new Map();
const sleepBuf = new Int32Array(new SharedArrayBuffer(4));

function alive(pid) {
  try { process.kill(pid, 0); return true; } catch (e) { return e.code === 'EPERM'; }
}

function writeJsonAtomic(file, data) {
  fs.mkdirSync(path.dirname(file), { recursive: true });
  const tmp = `${file}.${process.pid}.tmp`;
  fs.writeFileSync(tmp, JSON.stringify(data));
  for (let i = 0; ; i++) {
    try { return fs.renameSync(tmp, file); }
    catch (e) {
      if (!RETRY_CODES.has(e.code) || i >= 20) { fs.rmSync(tmp, { force: true }); throw e; }
      Atomics.wait(sleepBuf, 0, 0, 50);
    }
  }
}

async function writeJsonOnce(file, data) {
  await fs.promises.mkdir(path.dirname(file), { recursive: true });
  const tmp = `${file}.${process.pid}.tmp`;
  await fs.promises.writeFile(tmp, JSON.stringify(data));
  for (let i = 0; ; i++) {
    try { return await fs.promises.rename(tmp, file); }
    catch (e) {
      if (!RETRY_CODES.has(e.code) || i >= 20) { await fs.promises.rm(tmp, { force: true }).catch(() => {}); throw e; }
      await new Promise(r => setTimeout(r, 50));
    }
  }
}

function writeJsonAtomicAsync(file, data) {
  const key = path.resolve(file);
  const next = (pendingAsync.get(key) || Promise.resolve()).catch(() => {}).then(() => writeJsonOnce(file, data));
  pendingAsync.set(key, next);
  const done = () => pendingAsync.get(key) === next && pendingAsync.delete(key);
  next.then(done, done);
  return next;
}

const flushJsonAtomic = file => (pendingAsync.get(path.resolve(file)) || Promise.resolve()).catch(() => {});

function writeFinished(env, { kind, id, title, ok, noteId = null, error = null, audioPath = null, textPath = null }) {
  try {
    const safeId = String(id).replace(/[^\w.-]/g, '_');
    writeJsonAtomic(path.join(env.runDir, `finished-${kind}-${safeId}.json`), {
      kind, id: String(id), title, ok, noteId, endedAt: new Date().toISOString(),
      ...(error && { error: String(error).slice(0, 500) }), ...(audioPath && { audioPath }), ...(textPath && { textPath }),
    });
    const now = Date.now();
    for (const f of fs.readdirSync(env.runDir)) {
      if (!f.startsWith('finished-') || !f.endsWith('.json')) continue;
      const p = path.join(env.runDir, f);
      try { if (now - fs.statSync(p).mtimeMs > NOTICE_TTL_MS) fs.rmSync(p, { force: true }); } catch {}
    }
  } catch {}
}

class TranscribeState {
  constructor(env, { count, files = [] }) {
    this.file = path.join(env.runDir, `transcribe-${process.pid}.json`);
    this.state = { kind: 'transcribe', pid: process.pid, count, files, index: 0, startedAt: new Date().toISOString() };
  }
  update(fields) { Object.assign(this.state, fields); try { writeJsonAtomic(this.file, this.state); } catch {} }
  close() { fs.rmSync(this.file, { force: true }); }
}

module.exports = { alive, RETRY_CODES, writeJsonAtomic, writeJsonAtomicAsync, flushJsonAtomic, writeFinished, TranscribeState };
