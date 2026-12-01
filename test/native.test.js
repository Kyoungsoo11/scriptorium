'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const childProcess = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

const { resolveEnv } = require('../src/env');
const { Whisper } = require('../src/native');
const { TranscriptionRun } = require('../src/transcriber');

function withFakeCoreSpawn(script, fn) {
  const origSpawn = childProcess.spawn;
  childProcess.spawn = (_exe, _args, opts) => origSpawn(process.execPath, ['-e', script], opts);
  return Promise.resolve()
    .then(fn)
    .finally(() => {
      childProcess.spawn = origSpawn;
    });
}

test('Whisper handles stdin EPIPE without crashing and rejects transcribe() after exit', async () => {
  const unhandled = [];
  const onUncaught = e => unhandled.push(e);
  process.on('uncaughtException', onUncaught);

  // Child prints ready, immediately exits on first byte so large stdin writes hit EPIPE or closed process
  const childScript = `
    process.stderr.write(JSON.stringify({ event: 'ready', system: 'CPU' }) + '\\n');
    process.stdin.once('data', () => {
      process.stderr.write(JSON.stringify({ error: 'simulated crash' }) + '\\n');
      process.exit(1);
    });
  `;
  try {
    await withFakeCoreSpawn(childScript, async () => {
      const w = new Whisper({ coreExe: 'fake', whisperModel: 'm.bin' }, {});
      await w.start();
      // Large payload increases likelihood of EPIPE during write, and first chunk triggers child exit
      const samples = new Float32Array(16000 * 10);
      await assert.rejects(() => w.transcribe(samples));
      // Wait for process close event to settle, then calling transcribe() again must reject immediately
      await new Promise(r => setTimeout(r, 50));
      await assert.rejects(() => w.transcribe(new Float32Array(1600)), /simulated crash|speech recognizer exited|EPIPE/);
      // Also calling transcribe() after explicit close() must reject immediately
      const w2 = new Whisper({ coreExe: 'fake', whisperModel: 'm.bin' }, {});
      await w2.start();
      w2.close();
      await assert.rejects(() => w2.transcribe(new Float32Array(1600)), /speech recognizer exited/);
      await new Promise(r => w2.proc.once('close', r));
    });
    assert.deepEqual(unhandled, []);
  } finally {
    process.off('uncaughtException', onUncaught);
  }
});

test('TranscriptionRun.feed() aborts immediately when this.error is already set or in-flight fails', async () => {
  let pushCalls = 0;
  const run = new TranscriptionRun({
    env: {},
    store: null,
    note: { title: 't', type: 'file' },
    options: {},
    log: () => {},
  });
  run.detector = {
    speaking: false,
    push() {
      pushCalls++;
      return [{ start: 0, samples: new Float32Array(1600) }];
    },
  };
  run.packer = {
    speechSeconds: 0,
    add(region) {
      return [{ audio: region.samples, pieces: [{ chunkStart: 0, origStart: 0, length: region.samples.length }] }];
    },
  };

  // 1. Pre-existing error stops feed() before VAD push() runs
  run.error = new Error('whisper crashed');
  await assert.rejects(() => run.feed(new Float32Array(1600)), /whisper crashed/);
  assert.equal(pushCalls, 0);

  // 2. Failing in-flight job while waiting at MAX_IN_FLIGHT aborts feed() immediately
  run.error = null;
  let rejectJob;
  run.whisper = {
    transcribe() {
      return new Promise((_resolve, reject) => {
        if (!rejectJob) rejectJob = reject;
      });
    },
    close() {},
  };
  await run.feed(new Float32Array(1600)); // 1st in-flight
  const second = run.feed(new Float32Array(1600)); // 2nd in-flight -> hits MAX_IN_FLIGHT (2) and waits
  rejectJob(new Error('in-flight failure'));
  await assert.rejects(() => second, /in-flight failure/);
});

test('scriptorium-core.exe handles decode errors and process-loopback capture cleanly', async t => {
  const core = resolveEnv().coreExe;
  if (process.platform !== 'win32' || !fs.existsSync(core)) {
    t.skip('Windows native binary not built');
    return;
  }

  // Corrupt/non-media decode returns clean exit 1 with JSON error (no crash)
  const tmpFile = path.join(os.tmpdir(), `scriptorium-bad-${process.pid}.m4a`);
  fs.writeFileSync(tmpFile, 'not valid audio');
  try {
    const dec = childProcess.spawnSync(core, ['decode', tmpFile], { encoding: 'utf8', windowsHide: true });
    assert.equal(dec.status, 1);
    const errObj = JSON.parse(dec.stderr.trim());
    assert.ok(errObj.error);
  } finally {
    fs.rmSync(tmpFile, { force: true });
  }

  // Process loopback capture exercises heap-allocated COM Activation, unique_ptr<Resampler>, and shared_ptr stop flag
  const dummy = childProcess.spawn(process.execPath, ['-e', 'setTimeout(()=>{}, 5000)'], { windowsHide: true });
  try {
    const cap = childProcess.spawn(core, ['capture', '--mic', 'none', '--app', String(dummy.pid)], { windowsHide: true });
    let stderr = '';
    let stoppedSent = false;
    cap.stderr.setEncoding('utf8').on('data', chunk => {
      stderr += chunk;
      if (!stoppedSent && stderr.includes('"event":"started"')) {
        stoppedSent = true;
        cap.stdin.end('stop\n');
      }
    });
    const code = await new Promise(resolve => cap.on('close', resolve));
    assert.equal(code, 0, stderr);
    assert.match(stderr, /"event":"started"/);
    assert.match(stderr, /"event":"stopped"/);
  } finally {
    dummy.kill();
  }
});
