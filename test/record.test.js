'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawnSync } = require('node:child_process');

const { resolveEnv } = require('../src/env');
const { Store } = require('../src/store');
const { WavWriter } = require('../src/audio');
const { Capture, Recognizer } = require('../src/native');
const { TranscriptionRun } = require('../src/transcriber');
const { cmdRecord, detachArgs } = require('../src/commands/record');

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
  fs.writeFileSync(path.join(nativeDir, 'scriptorium-core.exe'), 'not-an-exe');
  fs.writeFileSync(path.join(modelsDir, require('../src/env').MODEL_FILES.asr), '');
  fs.writeFileSync(path.join(modelsDir, 'silero_vad.onnx'), '');
  return resolveEnv({ 'data-dir': dataDir, 'models-dir': modelsDir, native: nativeDir });
}

test('detachArgs strips --detach/--stream forms without corrupting option values', () => {
  assert.deepEqual(
    detachArgs(['--detach', '--detach=true', '--detach=1', '--no-detach', '--stream', '--stream=yes', '--no-stream', '--title', '강의']),
    ['--title', '강의'],
  );
  assert.deepEqual(detachArgs(['--title', '--detach', '--detach=true']), ['--title', '--detach']);
  assert.deepEqual(detachArgs(['--style', '--stream', '--stream=true', '--no-detach']), ['--style', '--stream']);
  assert.deepEqual(detachArgs(['--output-device', '--detach', '--detach=true']), ['--output-device', '--detach']);
  assert.deepEqual(detachArgs(['--title=--detach', '--detach=true']), ['--title=--detach']);
  assert.deepEqual(detachArgs(['--detach=true', '--', '--detach', '--stream']), ['--', '--detach', '--stream']);
});

test('record --detach=true does not recursively fork itself', () => {
  const root = tmp('scriptorium-no-fork-');
  const outDir = path.join(root, 'out');
  const logFile = path.join(root, 'detach.log');
  const env = makeFakeEnv(root);
  fs.mkdirSync(outDir, { recursive: true });
  try {
    const r = spawnSync(
      process.execPath,
      [
        CLI,
        'record',
        '--detach=true',
        '--stream=true',
        '--title',
        '--detach',
        '--data-dir',
        env.dataDir,
        '--models-dir',
        env.modelsDir,
        '--native',
        env.nativeDir,
        '--output-dir',
        outDir,
        '--log-file',
        logFile,
      ],
      { encoding: 'utf8', env: { ...process.env, SCRIPTORIUM_NO_GUI: '1' }, timeout: 15000 },
    );
    // Child runs once in foreground, fails to spawn dummy coreExe, writes one failure log, and exits without looping
    assert.equal(r.status, 1, r.stderr);
    assert.match(r.stderr, /The background recorder did not start/);
    assert.ok(fs.existsSync(logFile));
    const logLines = fs.readFileSync(logFile, 'utf8').split(/\r?\n/).filter(l => l.startsWith('scriptorium: '));
    assert.equal(logLines.length, 1, `expected single child failure, got:\n${fs.readFileSync(logFile, 'utf8')}`);
    assert.equal(fs.existsSync(path.join(outDir, '--detach.txt')), false, 'empty placeholder cleaned up on child fail');
  } finally {
    fs.rmSync(root, { recursive: true, force: true });
  }
});

function withFakeVad(fn) {
  const sherpa = require('sherpa-onnx-node');
  const origVad = sherpa.Vad;
  sherpa.Vad = class FakeVad {
    acceptWaveform() {}
    isEmpty() { return true; }
    isDetected() { return false; }
    flush() {}
  };
  return Promise.resolve()
    .then(fn)
    .finally(() => {
      sherpa.Vad = origVad;
    });
}

test('cmdRecord marks note failed (not recording) when run.start() fails', async () => {
  const root = tmp('scriptorium-rec-start-fail-');
  const outDir = path.join(root, 'out');
  const env = makeFakeEnv(root);
  const origRecStart = Recognizer.prototype.start;
  const origRecClose = Recognizer.prototype.close;
  const origAddComponent = Store.prototype.addComponent;
  const before = listenerSnapshot();
  try {
    await withFakeVad(async () => {
      Recognizer.prototype.start = async () => ({ system: 'CPU' });
      Recognizer.prototype.close = () => {};
      Store.prototype.addComponent = () => {
        throw new Error('component insert failed');
      };
      await assert.rejects(
        () => cmdRecord(env, { title: 'start-fail', 'output-dir': outDir, quiet: true }, []),
        /component insert failed/,
      );
      const store = new Store(env.dbPath);
      const notes = store.listNotes();
      store.close();
      assert.equal(notes.length, 1);
      assert.equal(notes[0].status, 'failed');
      assert.equal(fs.existsSync(path.join(outDir, 'start-fail.txt')), false);
      assert.deepEqual(listenerSnapshot(), before);
    });
  } finally {
    Recognizer.prototype.start = origRecStart;
    Recognizer.prototype.close = origRecClose;
    Store.prototype.addComponent = origAddComponent;
    fs.rmSync(root, { recursive: true, force: true });
  }
});

test('cmdRecord marks note failed and removes signal listeners when capture.start() fails', async () => {
  const root = tmp('scriptorium-cap-start-fail-');
  const outDir = path.join(root, 'out');
  const env = makeFakeEnv(root);
  const origRecStart = Recognizer.prototype.start;
  const origRecClose = Recognizer.prototype.close;
  const origCaptureStart = Capture.prototype.start;
  const origCaptureStop = Capture.prototype.stop;
  const before = listenerSnapshot();
  try {
    await withFakeVad(async () => {
      Recognizer.prototype.start = async () => ({ system: 'CPU' });
      Recognizer.prototype.close = () => {};
      Capture.prototype.start = async () => {
        throw new Error('microphone unavailable');
      };
      Capture.prototype.stop = async () => {};
      await assert.rejects(
        () => cmdRecord(env, { title: 'cap-fail', 'output-dir': outDir, quiet: true }, []),
        /microphone unavailable/,
      );
      const store = new Store(env.dbPath);
      const notes = store.listNotes();
      store.close();
      assert.equal(notes.length, 1);
      assert.equal(notes[0].status, 'failed');
      assert.equal(fs.existsSync(path.join(outDir, 'cap-fail.wav')), false);
      assert.equal(fs.existsSync(path.join(outDir, 'cap-fail.txt')), false);
      assert.deepEqual(listenerSnapshot(), before);
    });
  } finally {
    Recognizer.prototype.start = origRecStart;
    Recognizer.prototype.close = origRecClose;
    Capture.prototype.start = origCaptureStart;
    Capture.prototype.stop = origCaptureStop;
    fs.rmSync(root, { recursive: true, force: true });
  }
});

test('cmdRecord handles async run.feed() rejection and wav.write() throw in capture data handler', async () => {
  const root = tmp('scriptorium-data-err-');
  const outDir = path.join(root, 'out');
  const env = makeFakeEnv(root);
  const origRecStart = Recognizer.prototype.start;
  const origRecClose = Recognizer.prototype.close;
  const origCaptureStart = Capture.prototype.start;
  const origCaptureStop = Capture.prototype.stop;
  const origFeed = TranscriptionRun.prototype.feed;
  const origWrite = WavWriter.prototype.write;
  const before = listenerSnapshot();
  const unhandled = [];
  const onUnhandled = e => unhandled.push(e);
  process.on('unhandledRejection', onUnhandled);
  try {
    await withFakeVad(async () => {
      Recognizer.prototype.start = async () => ({ system: 'CPU' });
      Recognizer.prototype.close = () => {};
      Capture.prototype.stop = async () => {};

      // Case 1: async run.feed() rejects
      Capture.prototype.start = async function () {
        setImmediate(() => this.emit('data', new Float32Array(1600)));
        return { microphoneMuted: false };
      };
      TranscriptionRun.prototype.feed = async () => {
        throw new Error('recognizer pipe broke');
      };
      await assert.rejects(
        () => cmdRecord(env, { title: 'feed-fail', 'output-dir': outDir, quiet: true }, []),
        /recognizer pipe broke/,
      );

      // Case 2: synchronous wav.write() throws
      TranscriptionRun.prototype.feed = origFeed;
      WavWriter.prototype.write = () => {
        throw new Error('disk full');
      };
      await assert.rejects(
        () => cmdRecord(env, { title: 'wav-fail', 'output-dir': outDir, quiet: true }, []),
        /disk full/,
      );

      // Allow microtasks to settle and verify no unhandled rejections occurred
      await new Promise(r => setImmediate(r));
      assert.deepEqual(unhandled, []);
      assert.deepEqual(listenerSnapshot(), before);

      const store = new Store(env.dbPath);
      const notes = store.listNotes();
      store.close();
      assert.equal(notes.length, 2);
      assert.ok(notes.every(n => n.status === 'failed'));
    });
  } finally {
    process.off('unhandledRejection', onUnhandled);
    Recognizer.prototype.start = origRecStart;
    Recognizer.prototype.close = origRecClose;
    Capture.prototype.start = origCaptureStart;
    Capture.prototype.stop = origCaptureStop;
    TranscriptionRun.prototype.feed = origFeed;
    WavWriter.prototype.write = origWrite;
    fs.rmSync(root, { recursive: true, force: true });
  }
});
