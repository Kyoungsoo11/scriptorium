'use strict';
// Running work, as files in <data>/run that the tray app (native/scriptorium-app.cpp) watches:
//
//   recording-<id>.json            a live recording (also read by `status` and `stop`).
//                                  phase "recording", then "finishing" once it was told to stop.
//   recording-<id>.stop            asks that recording to stop (written by `stop` and the tray app)
//   recording-<id>.pause           while it exists the recording is paused (`pause`/`resume`, tray app)
//   transcribe-<pid>.json          a file transcription in progress, with progress in seconds
//                                  and every file it will read (`clean` leaves those alone)
//   finished-<kind>-<id>.json      one piece of work that ended (ok or not); the tray app shows a
//                                  notice and deletes it. Notices older than a week are pruned.
//
// Files are written whole (temporary file + rename) so a reader never sees half of one.

const fs = require('node:fs');
const path = require('node:path');

const NOTICE_TTL_MS = 7 * 24 * 3600 * 1000;
const RETRY_CODES = new Set(['EPERM', 'EBUSY', 'EACCES']);
const pendingAsyncWrites = new Map();

function sleepSync(ms) {
  Atomics.wait(new Int32Array(new SharedArrayBuffer(4)), 0, 0, ms);
}

function sleepAsync(ms) {
  return new Promise(resolve => setTimeout(resolve, ms));
}

/**
 * Writes JSON through a temporary file and a rename. On Windows the rename fails (EPERM, EBUSY,
 * EACCES) while another process has the target open, which the tray app does every second to
 * read it, so it is retried for up to about a second before giving up.
 */
function writeJsonAtomic(file, data) {
  fs.mkdirSync(path.dirname(file), { recursive: true });
  const tmp = `${file}.${process.pid}.tmp`;
  fs.writeFileSync(tmp, JSON.stringify(data));
  for (let attempt = 0; ; attempt++) {
    try {
      fs.renameSync(tmp, file);
      return;
    } catch (e) {
      if (!RETRY_CODES.has(e.code) || attempt >= 20) {
        fs.rmSync(tmp, { force: true });
        throw e;
      }
      sleepSync(50);
    }
  }
}

async function writeJsonAtomicOnce(file, data) {
  await fs.promises.mkdir(path.dirname(file), { recursive: true });
  const tmp = `${file}.${process.pid}.tmp`;
  await fs.promises.writeFile(tmp, JSON.stringify(data));
  for (let attempt = 0; ; attempt++) {
    try {
      await fs.promises.rename(tmp, file);
      return;
    } catch (e) {
      if (!RETRY_CODES.has(e.code) || attempt >= 20) {
        await fs.promises.rm(tmp, { force: true }).catch(() => {});
        throw e;
      }
      await sleepAsync(50);
    }
  }
}

/**
 * Non-blocking, per-file serialized variant of writeJsonAtomic for live loops so Windows rename
 * retries yield to the event loop instead of blocking with Atomics.wait.
 */
function writeJsonAtomicAsync(file, data) {
  const key = path.resolve(file);
  const prev = pendingAsyncWrites.get(key) || Promise.resolve();
  const next = prev.catch(() => {}).then(() => writeJsonAtomicOnce(file, data));
  pendingAsyncWrites.set(key, next);
  const cleanup = () => {
    if (pendingAsyncWrites.get(key) === next) pendingAsyncWrites.delete(key);
  };
  next.then(cleanup, cleanup);
  return next;
}

/** Waits for any queued writeJsonAtomicAsync writes targeting `file` to settle. */
function flushJsonAtomic(file) {
  return (pendingAsyncWrites.get(path.resolve(file)) || Promise.resolve()).catch(() => {});
}

function pruneOldNotices(runDir) {
  const now = Date.now();
  for (const f of fs.readdirSync(runDir)) {
    if (!f.startsWith('finished-') || !f.endsWith('.json')) continue;
    const file = path.join(runDir, f);
    try {
      if (now - fs.statSync(file).mtimeMs > NOTICE_TTL_MS) fs.rmSync(file, { force: true });
    } catch {
      // another process took it
    }
  }
}

/** Records that a recording or transcription ended. Never throws: the work itself is done. */
function writeFinished(env, { kind, id, title, ok, noteId = null, error = null, audioPath = null, textPath = null }) {
  try {
    const safeId = String(id).replace(/[^\w.-]/g, '_');
    writeJsonAtomic(path.join(env.runDir, `finished-${kind}-${safeId}.json`), {
      kind,
      id: String(id),
      title,
      ok,
      noteId,
      ...(error ? { error: String(error).slice(0, 500) } : {}),
      ...(audioPath ? { audioPath } : {}),
      ...(textPath ? { textPath } : {}),
      endedAt: new Date().toISOString(),
    });
    // with no tray app running nothing consumes them
    pruneOldNotices(env.runDir);
  } catch {
    // a notice is nice to have; never let it fail the run
  }
}

/** The state file of one file transcription; one per process, updated as it goes. */
class TranscribeState {
  constructor(env, { count, files = [] }) {
    this.file = path.join(env.runDir, `transcribe-${process.pid}.json`);
    this.state = { kind: 'transcribe', pid: process.pid, count, files, index: 0, startedAt: new Date().toISOString() };
  }

  update(fields) {
    Object.assign(this.state, fields);
    try {
      writeJsonAtomic(this.file, this.state);
    } catch {
      // progress display only
    }
  }

  close() {
    fs.rmSync(this.file, { force: true });
  }
}

module.exports = { writeJsonAtomic, writeJsonAtomicAsync, flushJsonAtomic, writeFinished, TranscribeState };
