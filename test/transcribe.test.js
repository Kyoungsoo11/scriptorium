'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const { EventEmitter } = require('node:events');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

// Stub sherpa-onnx-node before loading speech/transcriber so tests run fast without ONNX model files.
const sherpaPath = require.resolve('sherpa-onnx-node');
const origSherpaCache = require.cache[sherpaPath];
require.cache[sherpaPath] = {
  id: sherpaPath,
  filename: sherpaPath,
  loaded: true,
  exports: {
    Vad: class {
      acceptWaveform() {}
      flush() {}
      isDetected() {
        return false;
      }
      isEmpty() {
        return true;
      }
      front() {
        return null;
      }
      pop() {}
    },
  },
};

const { resolveEnv } = require('../src/env');
const { Store, UsageError } = require('../src/store');
const native = require('../src/native');
const speech = require('../src/speech');
const { TranscriptionRun } = require('../src/transcriber');
const { cmdTranscribe } = require('../src/commands/transcribe');
const { deleteNote } = require('../src/commands/notes');

test.after(() => {
  if (origSherpaCache) require.cache[sherpaPath] = origSherpaCache;
  else delete require.cache[sherpaPath];
});

const CLI = path.join(__dirname, '..', 'bin', 'scriptorium.js');
const tmp = prefix => fs.mkdtempSync(path.join(os.tmpdir(), prefix));

function listenerSnapshot() {
  return {
    SIGINT: process.listenerCount('SIGINT'),
    SIGTERM: process.listenerCount('SIGTERM'),
    SIGBREAK: process.listenerCount('SIGBREAK'),
  };
}

function makeFakeEnv(root) {
  const dataDir = path.join(root, 'data');
  const modelsDir = path.join(root, 'models');
  const nativeDir = path.join(root, 'native');
  fs.mkdirSync(dataDir, { recursive: true });
  fs.mkdirSync(modelsDir, { recursive: true });
  fs.mkdirSync(nativeDir, { recursive: true });
  fs.writeFileSync(path.join(nativeDir, 'scriptorium-core.exe'), 'fake');
  fs.writeFileSync(path.join(modelsDir, require('../src/env').MODEL_FILES.asr), 'fake');
  fs.writeFileSync(path.join(modelsDir, 'silero_vad.onnx'), 'fake');
  return resolveEnv({ 'data-dir': dataDir, 'models-dir': modelsDir, native: nativeDir });
}

test('TranscriptionRun.finish closes Recognizer and frees this.audio before calling diarize', async () => {
  const origDiarize = speech.diarize;
  const events = [];
  const fakeProc = new EventEmitter();
  fakeProc.exitCode = null;
  fakeProc.signalCode = null;

  const run = new TranscriptionRun({
    env: {},
    store: null,
    note: { title: 'meeting', type: 'file' },
    options: { diarize: true, speakers: 2 },
    log: () => {},
  });
  run.detector = { flush: () => [] };
  run.packer = { take: () => null };
  run.segments = [{ start: 0, end: 1500, text: '안녕하세요' }];
  run.audio = [new Float32Array(8000).fill(0.1), new Float32Array(8000).fill(0.2)];
  run.fedSamples = 16000;
  run.recognizer = {
    proc: fakeProc,
    close() {
      events.push(['recognizer.close', run.audio.length]);
      setTimeout(() => {
        fakeProc.exitCode = 0;
        fakeProc.emit('close', 0);
      }, 15);
    },
  };

  speech.diarize = (_env, audio) => {
    events.push(['diarize', run.audio.length, audio.length]);
    return [{ start: 0, end: 1500, speaker: 'SPEAKER_00' }];
  };

  try {
    const result = await run.finish();
    assert.deepEqual(events, [
      ['recognizer.close', 2],
      ['diarize', 0, 16000],
    ]);
    assert.deepEqual(run.audio, []);
    assert.deepEqual(result.speakers, ['SPEAKER_00']);
  } finally {
    speech.diarize = origDiarize;
  }

  // Also verify fail() releases audio chunks
  run.audio = [new Float32Array(100)];
  await run.fail(new Error('boom'));
  assert.deepEqual(run.audio, []);
});

test('TranscriptionRun skips RAM audio buffering when loadAudio is provided and defers FTS5 sync until final save', async () => {
  const origDiarize = speech.diarize;
  const dir = tmp('scriptorium-opt-run-');
  const store = new Store(path.join(dir, 'db.sqlite'));
  const events = [];
  try {
    const note = store.createNote({ title: 'lecture', type: 'file' });
    const tr = store.addComponent({ noteId: note.id, type: 'transcript', title: 'Transcript', contentText: '[]' });
    const run = new TranscriptionRun({
      env: {},
      store,
      note: { title: 'lecture', type: 'file' },
      options: { diarize: true, speakers: 2 },
      log: () => {},
      loadAudio: async () => {
        events.push('loadAudio');
        return new Float32Array(16000).fill(0.1);
      },
    });
    run.note = note;
    run.transcript = tr;
    run.detector = { push: () => [], flush: () => [] };
    run.packer = { add: () => [], take: () => null };
    run.recognizer = { proc: { exitCode: 0 }, close: () => events.push('recognizer.close') };

    // Feed audio: must NOT accumulate in run.audio when loadAudio is set
    await run.feed(new Float32Array(8000).fill(0.2));
    assert.equal(run.audio.length, 0);

    // Intermediate save skips FTS5 search index sync; final save syncs it
    run.segments = [{ start: 0, end: 2000, text: '인공지능 최적화' }];
    run.save(false);
    assert.equal(store.listNotes({ search: '인공지능' }).length, 0);

    speech.diarize = (_env, audio) => {
      events.push(['diarize', audio.length]);
      return [{ start: 0, end: 2000, speaker: 'SPEAKER_00' }];
    };
    await run.finish();
    assert.deepEqual(events, ['recognizer.close', 'loadAudio', ['diarize', 16000]]);
    assert.equal(store.listNotes({ search: '인공지능' }).length, 1);

    // Without loadAudio (--no-audio --diarize), feed buffers Int16Array and fail() still syncs FTS5
    const note2 = store.createNote({ title: 'noaudio', type: 'recording' });
    const tr2 = store.addComponent({ noteId: note2.id, type: 'transcript', title: 'Transcript', contentText: '[]' });
    const run2 = new TranscriptionRun({ env: {}, store, note: { title: 'noaudio', type: 'recording' }, options: { diarize: true, speakers: 2 }, log: () => {} });
    run2.note = note2; run2.transcript = tr2;
    run2.detector = { push: () => [], flush: () => [] };
    run2.packer = { add: () => [], take: () => null };
    await run2.feed(new Float32Array([0.5, -0.5]));
    assert.equal(run2.audio.length, 1);
    assert.ok(run2.audio[0] instanceof Int16Array);
    run2.segments = [{ start: 0, end: 1000, text: '비정상 종료 복구' }];
    run2.save(false);
    assert.equal(store.listNotes({ search: '비정상' }).length, 0);
    await run2.fail(new Error('stopped'));
    assert.equal(store.listNotes({ search: '비정상' }).length, 1);

    // Simulate ungraceful crash after syncSearch: false: reopening Store backfills stale empty FTS row
    const { toAltEntries } = require('../src/format');
    const note3 = store.createNote({ title: 'crashed', type: 'recording' });
    const tr3 = store.addComponent({ noteId: note3.id, type: 'transcript', title: 'Transcript', contentText: '[]' });
    store.updateComponent(tr3.id, { contentText: JSON.stringify(toAltEntries([{ start: 0, end: 1000, text: '크래시 재색인' }])), syncSearch: false });
    assert.equal(store.listNotes({ search: '재색인' }).length, 0);
    store.close();
    const reopened = new Store(path.join(dir, 'db.sqlite'));
    try {
      assert.equal(reopened.listNotes({ search: '재색인' }).length, 1);
    } finally {
      reopened.close();
    }
  } finally {
    speech.diarize = origDiarize;
    try { store.close(); } catch {}
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('TranscriptionRun.attachFile sets Transcript for text components and Recording for recording components', () => {
  const dir = tmp('scriptorium-attach-');
  const store = new Store(path.join(dir, 'db.sqlite'));
  try {
    const run = new TranscriptionRun({ env: {}, store, note: { title: 't', type: 'file' }, options: {}, log: () => {} });
    run.note = store.createNote({ title: 't', type: 'file' });
    const textComp = run.attachFile('text', path.join(dir, 't.txt'), { format: 'timed' });
    const recComp = run.attachFile('recording', path.join(dir, 't.wav'), { format: 'wav' });
    const customComp = run.attachFile('text', path.join(dir, 'c.txt'), { format: 'timed' }, 'Custom');
    assert.equal(textComp.title, 'Transcript');
    assert.equal(recComp.title, 'Recording');
    assert.equal(customComp.title, 'Custom');
  } finally {
    store.close();
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('TranscriptionRun.writeText writes atomically, falls back on EPERM rename, and warns once on persistent error', () => {
  const dir = tmp('scriptorium-writetext-');
  const txt = path.join(dir, 'out.txt');
  const logs = [];
  const run = new TranscriptionRun({
    env: {},
    store: null,
    note: { title: 't', type: 'file' },
    options: {},
    log: m => logs.push(m),
    textPath: txt,
  });
  run.segments = [{ start: 0, end: 1000, text: '첫 문장' }];
  run.writeText();
  assert.equal(fs.readFileSync(txt, 'utf8'), '(00:00)\n첫 문장\n');
  assert.deepEqual(fs.readdirSync(dir), ['out.txt']);
  assert.deepEqual(logs, []);

  // Simulate Windows locked file on renameSync (EPERM) while direct write succeeds
  const origRenameSync = fs.renameSync;
  const origWriteFileSync = fs.writeFileSync;
  try {
    fs.renameSync = () => {
      throw Object.assign(new Error('EPERM: operation not permitted'), { code: 'EPERM' });
    };
    run.segments = [{ start: 0, end: 2000, text: '갱신됨' }];
    run.writeText();
    assert.equal(fs.readFileSync(txt, 'utf8'), '(00:00)\n갱신됨\n');
    assert.deepEqual(fs.readdirSync(dir), ['out.txt']);
    assert.deepEqual(logs, []);

    // When direct fallback write also fails, log warning only once until a write succeeds
    fs.writeFileSync = (target, content) => {
      if (target === txt) throw Object.assign(new Error('EBUSY: resource busy'), { code: 'EBUSY' });
      return origWriteFileSync(target, content);
    };
    run.writeText();
    run.writeText();
    assert.equal(logs.length, 1);
    assert.match(logs[0], /warning: could not write/);
    assert.deepEqual(fs.readdirSync(dir), ['out.txt']);
  } finally {
    fs.renameSync = origRenameSync;
    fs.writeFileSync = origWriteFileSync;
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('deleteNote and CLI notes delete refuse deleting a note that is currently recording', () => {
  const root = tmp('scriptorium-del-guard-');
  const env = resolveEnv({ 'data-dir': root });
  fs.mkdirSync(env.runDir, { recursive: true });
  const store = new Store(env.dbPath);
  const note = store.createNote({ title: 'live', type: 'recording', status: 'recording' });
  store.close();

  const stateFile = path.join(env.runDir, `recording-${note.id}.json`);
  try {
    fs.writeFileSync(stateFile, JSON.stringify({ kind: 'recording', pid: process.pid, noteId: note.id }));
    assert.throws(() => deleteNote(env, note.id), err => err instanceof UsageError && /currently recording/.test(err.message));

    const r = spawnSync(process.execPath, [CLI, 'notes', 'delete', note.id, '--data-dir', root], { encoding: 'utf8' });
    assert.equal(r.status, 2);
    assert.match(r.stderr, /currently recording/);

    // Once recording stops (or pid is dead), deletion succeeds
    fs.writeFileSync(stateFile, JSON.stringify({ kind: 'recording', pid: 2 ** 31 - 2, noteId: note.id }));
    const deleted = deleteNote(env, note.id);
    assert.equal(deleted.deleted, note.id);
  } finally {
    fs.rmSync(root, { recursive: true, force: true });
  }
});

test('cmdTranscribe handles SIGINT cleanly: saves partial transcript, marks note failed, cleans state, exits 130', async () => {
  const root = tmp('scriptorium-transcribe-sigint-');
  const outDir = path.join(root, 'out');
  const env = makeFakeEnv(root);
  const audio1 = path.join(root, 'lec1.wav');
  const audio2 = path.join(root, 'lec2.wav');
  fs.writeFileSync(audio1, 'dummy');
  fs.writeFileSync(audio2, 'dummy');

  const origRecStart = native.Recognizer.prototype.start;
  const origRecTranscribe = native.Recognizer.prototype.transcribe;
  const origRecClose = native.Recognizer.prototype.close;
  const origDecodeFile = native.decodeFile;
  const beforeListeners = listenerSnapshot();

  try {
    native.Recognizer.prototype.start = async () => ({ system: 'CPU' });
    native.Recognizer.prototype.transcribe = async () => ({ lang: 'ko', segments: [] });
    native.Recognizer.prototype.close = function () {
      this.closed = true;
    };

    // Case 1: Interrupted mid-file after 1 partial segment exists
    native.decodeFile = (_env, _file, { signal, onInfo }) =>
      new Promise((resolve, reject) => {
        onInfo?.({ duration: 60, sourceRate: 16000, channels: 1 });
        signal.addEventListener('abort', () => reject(signal.reason), { once: true });
        setTimeout(() => process.emit('SIGINT'), 20);
      });

    // Inject one transcribed segment as soon as the run starts (via submit/segments)
    const origFeed = TranscriptionRun.prototype.feed;
    const origStart = TranscriptionRun.prototype.start;
    TranscriptionRun.prototype.start = async function () {
      await origStart.call(this);
      this.segments.push({ start: 1000, end: 3000, text: '부분 전사 내용' });
    };

    try {
      await assert.rejects(
        () => cmdTranscribe(env, { 'output-dir': outDir, quiet: true }, [audio1]),
        err => err.exitCode === 130 && /interrupted/.test(err.message),
      );
    } finally {
      TranscriptionRun.prototype.start = origStart;
      TranscriptionRun.prototype.feed = origFeed;
    }

    assert.deepEqual(listenerSnapshot(), beforeListeners);
    const txt1 = path.join(outDir, 'lec1.txt');
    assert.equal(fs.readFileSync(txt1, 'utf8'), '(00:01)\n부분 전사 내용\n');
    const store1 = new Store(env.dbPath);
    const notes1 = store1.listNotes();
    const comps1 = store1.getComponents(notes1[0].id);
    store1.close();
    assert.equal(notes1[0].status, 'failed');
    assert.equal(comps1.find(c => c.component_type === 'text').title, 'Transcript');
    assert.match(comps1.find(c => c.component_type === 'transcript').content_text, /부분 전사 내용/);
    assert.equal(fs.existsSync(path.join(env.runDir, `transcribe-${process.pid}.json`)), false);
    const notices1 = fs.readdirSync(env.runDir).filter(f => f.startsWith('finished-transcribe-'));
    assert.equal(notices1.length, 1);
    assert.equal(JSON.parse(fs.readFileSync(path.join(env.runDir, notices1[0]), 'utf8')).ok, false);

    // Case 2: Interrupted with 0 segments removes empty .txt placeholder
    native.decodeFile = (_env, _file, { signal }) =>
      new Promise((_resolve, reject) => {
        signal.addEventListener('abort', () => reject(signal.reason), { once: true });
        setTimeout(() => process.emit('SIGINT'), 20);
      });
    await assert.rejects(
      () => cmdTranscribe(env, { 'output-dir': outDir, quiet: true }, [audio2]),
      err => err.exitCode === 130 && /interrupted/.test(err.message),
    );
    assert.deepEqual(listenerSnapshot(), beforeListeners);
    assert.equal(fs.existsSync(path.join(outDir, 'lec2.txt')), false);
  } finally {
    native.Recognizer.prototype.start = origRecStart;
    native.Recognizer.prototype.transcribe = origRecTranscribe;
    native.Recognizer.prototype.close = origRecClose;
    native.decodeFile = origDecodeFile;
    fs.rmSync(root, { recursive: true, force: true });
  }
});
