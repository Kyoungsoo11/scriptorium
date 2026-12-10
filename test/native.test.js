'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const childProcess = require('node:child_process');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

const { resolveEnv } = require('../src/env');
const { Capture, Recognizer, decodeFile } = require('../src/native');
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

test('Recognizer handles stdin EPIPE without crashing and rejects transcribe() after exit', async () => {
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
      const r = new Recognizer({ coreExe: 'fake', asrModel: 'm.gguf' }, {});
      await r.start();
      // Large payload increases likelihood of EPIPE during write, and first chunk triggers child exit
      const samples = new Float32Array(16000 * 10);
      await assert.rejects(() => r.transcribe(samples));
      // Wait for process close event to settle, then calling transcribe() again must reject immediately
      await new Promise(r0 => setTimeout(r0, 50));
      await assert.rejects(() => r.transcribe(new Float32Array(1600)), /simulated crash|speech recognizer exited|EPIPE/);
      // Also calling transcribe() after explicit close() must reject immediately
      const r2 = new Recognizer({ coreExe: 'fake', asrModel: 'm.gguf' }, {});
      await r2.start();
      r2.close();
      await assert.rejects(() => r2.transcribe(new Float32Array(1600)), /speech recognizer exited/);
      await new Promise(res => r2.proc.once('close', res));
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
  run.error = new Error('recognizer crashed');
  await assert.rejects(() => run.feed(new Float32Array(1600)), /recognizer crashed/);
  assert.equal(pushCalls, 0);

  // 2. Failing in-flight job while waiting at MAX_IN_FLIGHT aborts feed() immediately
  run.error = null;
  let rejectJob;
  run.recognizer = {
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

  // apps JSON includes per-output-device session info (`devices: [{ id, playing }]`)
  const devsRes = childProcess.spawnSync(core, ['devices'], { encoding: 'utf8', windowsHide: true });
  assert.equal(devsRes.status, 0, devsRes.stderr);
  const devices = JSON.parse(devsRes.stdout);
  const appsRes = childProcess.spawnSync(core, ['apps'], { encoding: 'utf8', windowsHide: true });
  assert.equal(appsRes.status, 0, appsRes.stderr);
  const apps = JSON.parse(appsRes.stdout);
  assert.ok(Array.isArray(apps));
  for (const app of apps) {
    assert.ok(Array.isArray(app.devices), 'each app must expose output devices');
    for (const d of app.devices) {
      assert.equal(typeof d.id, 'string');
      assert.equal(typeof d.playing, 'boolean');
    }
  }

  // --output-device validation & real playback device loopback
  const badCombo = childProcess.spawnSync(core, ['capture', '--no-system', '--output-device', 'default'], {
    encoding: 'utf8',
    windowsHide: true,
  });
  assert.equal(badCombo.status, 1);
  assert.match(badCombo.stderr, /cannot be used together/);

  const missingOut = childProcess.spawnSync(core, ['capture', '--mic', 'none', '--output-device', '{0.0.0.00000000}.{00000000-0000-0000-0000-000000000000}'], {
    encoding: 'utf8',
    windowsHide: true,
  });
  assert.equal(missingOut.status, 1);
  assert.match(missingOut.stderr, /output device not found/);

  const inputDev = devices.find(d => d.input);
  if (inputDev) {
    const wrongFlow = childProcess.spawnSync(core, ['capture', '--mic', 'none', '--output-device', inputDev.id], {
      encoding: 'utf8',
      windowsHide: true,
    });
    assert.equal(wrongFlow.status, 1);
    assert.match(wrongFlow.stderr, /not a playback device/);
  }

  const outputDev = devices.find(d => d.output && !d.default) || devices.find(d => d.output);
  if (outputDev) {
    const cap = childProcess.spawn(core, ['capture', '--mic', 'none', '--output-device', outputDev.id], { windowsHide: true });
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
    const started = stderr
      .split(/\r?\n/)
      .filter(Boolean)
      .map(l => JSON.parse(l))
      .find(m => m.event === 'started');
    assert.equal(started.system, outputDev.name);
  }
});

test('Recognizer forwards transcribe args (--model, --style) and reads ready backend', async () => {
  const childScript = `
    process.stderr.write(JSON.stringify({ event: 'ready', backend: 'cpu', arch: 'cohere_v2', variant: 'cohere-transcribe-2.0-nano', system: 'CPU' }) + '\\n');
  `;
  await withFakeCoreSpawn(childScript, async () => {
    const r = new Recognizer({ coreExe: 'fake', asrModel: 'm.gguf' }, { language: 'ko', style: 'clean', threads: 4, useGpu: false });
    assert.equal(r.args[0], 'transcribe');
    assert.ok(r.args.includes('--model') && r.args.includes('m.gguf'));
    assert.ok(r.args.includes('--style') && r.args.includes('clean'));
    assert.ok(r.args.includes('--no-gpu'));
    const ready = await r.start();
    assert.equal(ready.arch, 'cohere_v2');
    assert.equal(r.backend, 'cpu');
    r.close();
  });
});

test('scriptorium-core.exe transcribe handles bad models cleanly and loads Transcribe 2 Nano via mmap when present', async t => {
  const env = resolveEnv();
  const core = env.coreExe;
  if (!fs.existsSync(core)) {
    t.skip('scriptorium-core.exe not built');
    return;
  }
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-model-guard-'));
  try {
    const bad = path.join(dir, 'corrupt.gguf');
    fs.writeFileSync(bad, 'not a valid gguf model');
    const rBad = childProcess.spawnSync(core, ['transcribe', '--model', bad, '--no-gpu'], { encoding: 'utf8', windowsHide: true });
    assert.equal(rBad.status, 1);
    const errObj = JSON.parse(rBad.stderr.trim());
    assert.match(errObj.error, /cannot load model/);

    if (fs.existsSync(env.asrModel)) {
      const r = new Recognizer(env, { language: 'ko', threads: 2, useGpu: false });
      const ready = await r.start();
      assert.equal(ready.arch, 'cohere_v2');
      assert.equal(ready.variant, 'cohere-transcribe-2.0-nano');
      assert.equal(ready.backend, 'cpu');
      const empty = await r.transcribe(new Float32Array(0));
      assert.deepEqual(empty.segments, []);
      r.close();
      await new Promise(res => r.proc.once('close', res));
    }
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('Capture builds expected core args for outputDevice and app', () => {
  const c1 = new Capture({ coreExe: 'core' }, { mic: 'default', system: true, outputDevice: '{dev-1}' });
  assert.deepEqual(c1.args, ['capture', '--mic', 'default', '--output-device', '{dev-1}']);
  const c2 = new Capture({ coreExe: 'core' }, { mic: 'none', system: true, outputDevice: '{dev-1}', app: 'chrome.exe' });
  assert.deepEqual(c2.args, ['capture', '--mic', 'none', '--output-device', '{dev-1}', '--app', 'chrome.exe']);
  const c3 = new Capture({ coreExe: 'core' }, { mic: 'default', system: false });
  assert.deepEqual(c3.args, ['capture', '--mic', 'default', '--no-system']);
});

test('decodeFile cancels immediately on pre-aborted or mid-decode AbortSignal', async () => {
  const pre = new AbortController();
  pre.abort(new Error('already aborted'));
  await assert.rejects(() => decodeFile({ coreExe: 'unused' }, 'f.wav', { signal: pre.signal }), /already aborted/);

  const script = `
    process.stderr.write(JSON.stringify({ duration: 10, sourceRate: 16000, channels: 1 }) + '\\n');
    const chunk = Buffer.from(new Float32Array(1600).buffer);
    const t = setInterval(() => process.stdout.write(chunk), 20);
    process.on('SIGTERM', () => { clearInterval(t); process.exit(0); });
  `;
  const ac = new AbortController();
  let chunks = 0;
  await withFakeCoreSpawn(script, async () => {
    await assert.rejects(
      () =>
        decodeFile({ coreExe: 'fake' }, 'f.wav', {
          signal: ac.signal,
          onChunk: () => {
            chunks++;
            if (chunks === 2) ac.abort(new Error('interrupted'));
          },
        }),
      /interrupted/,
    );
  });
  assert.equal(chunks, 2);
});

test('scriptorium-core.exe resampler matches expected output count, quality, alias rejection, and speed', t => {
  const core = resolveEnv().coreExe;
  if (process.platform !== 'win32' || !fs.existsSync(core)) {
    t.skip('Windows native binary not built');
    return;
  }
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-resampler-'));
  const writeSineWav = (file, sr, ch, seconds, freq) => {
    const frames = sr * seconds;
    const dataBytes = frames * ch * 2;
    const buf = Buffer.alloc(44 + dataBytes);
    buf.write('RIFF', 0);
    buf.writeUInt32LE(36 + dataBytes, 4);
    buf.write('WAVE', 8);
    buf.write('fmt ', 12);
    buf.writeUInt32LE(16, 16);
    buf.writeUInt16LE(1, 20);
    buf.writeUInt16LE(ch, 22);
    buf.writeUInt32LE(sr, 24);
    buf.writeUInt32LE(sr * ch * 2, 28);
    buf.writeUInt16LE(ch * 2, 32);
    buf.writeUInt16LE(16, 34);
    buf.write('data', 36);
    buf.writeUInt32LE(dataBytes, 40);
    for (let i = 0; i < frames; i++) {
      const v = Math.round(0.5 * 32767 * Math.sin((2 * Math.PI * freq * i) / sr));
      for (let c = 0; c < ch; c++) buf.writeInt16LE(v, 44 + (i * ch + c) * 2);
    }
    fs.writeFileSync(file, buf);
  };
  const decodeAndMeasure = (sr, ch, sec, freq) => {
    const f = path.join(dir, `in-${sr}-${ch}-${freq}.wav`);
    writeSineWav(f, sr, ch, sec, freq);
    const t0 = Date.now();
    const r = childProcess.spawnSync(core, ['decode', f], { maxBuffer: 64 * 1024 * 1024, windowsHide: true });
    const ms = Date.now() - t0;
    assert.equal(r.status, 0, r.stderr.toString('utf8'));
    const meta = JSON.parse(r.stderr.toString('utf8').trim());
    assert.equal(meta.sourceRate, sr);
    assert.equal(meta.channels, ch);
    const samples = new Float32Array(r.stdout.buffer, r.stdout.byteOffset, r.stdout.byteLength / 4);
    let sumSq = 0;
    const margin = 1600;
    for (let i = margin; i < samples.length - margin; i++) sumSq += samples[i] * samples[i];
    const rms = Math.sqrt(sumSq / (samples.length - margin * 2));
    return { samples, rms, ms };
  };
  try {
    // 1. 48 kHz stereo -> 16 kHz mono (exact integer step=3, 30 s benchmark + passband 1 kHz)
    const r48 = decodeAndMeasure(48000, 2, 30, 1000);
    assert.equal(r48.samples.length, 30 * 16000 + 8);
    assert.ok(Math.abs(r48.rms - 0.5 / Math.SQRT2) < 0.002, `48k RMS ${r48.rms}`);
    assert.ok(r48.ms < 5000, `30 s 48kHz decode+resample took ${r48.ms} ms`);

    // 2. 44.1 kHz stereo -> 16 kHz mono (fractional step=2.75625 via LUT interpolation)
    const r44 = decodeAndMeasure(44100, 2, 10, 1000);
    assert.equal(r44.samples.length, 10 * 16000 + 9);
    assert.ok(Math.abs(r44.rms - 0.5 / Math.SQRT2) < 0.002, `44.1k RMS ${r44.rms}`);

    // 3. 16 kHz mono passthrough (step=1.0, exact sample count)
    const r16 = decodeAndMeasure(16000, 1, 2, 1000);
    assert.equal(r16.samples.length, 2 * 16000);
    assert.ok(Math.abs(r16.rms - 0.5 / Math.SQRT2) < 0.001, `16k RMS ${r16.rms}`);

    // 4. 44.1 kHz 12 kHz stopband -> strongly attenuated below 16 kHz Nyquist (8 kHz)
    const alias = decodeAndMeasure(44100, 1, 3, 12000);
    assert.ok(alias.rms < 0.002, `expected 12 kHz attenuation, got RMS ${alias.rms}`);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
