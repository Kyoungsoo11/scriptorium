'use strict';
// `record`, `stop`, `pause`, `resume`, `status`: live recording & file-based control protocol.

const fs = require('node:fs');
const path = require('node:path');
const { spawn } = require('node:child_process');

const { UsageError } = require('../store');
const { parseDuration, stripFlags } = require('../args');
const { WavWriter, readWavMonoFloat, rms } = require('../audio');
const { Capture } = require('../native');
const { TranscriptionRun } = require('../transcriber');
const { fromAltEntries } = require('../format');
const { writeJsonAtomicAsync, flushJsonAtomic, writeFinished } = require('../activity');
const { outputDir, recordingPaths, checkNames, takenNames, defaultTitle } = require('../output');
const {
  GLOBAL_VALUES, RECORD_VALUES, makeLog, printJson, openStore, withStore, alive,
  stateFiles, runningRecordings, busyFiles, transcriptionOptions, requireModels, deliver, streamer,
} = require('./common');

const CLI = path.join(__dirname, '..', '..', 'bin', 'scriptorium.js');
const detachArgs = (argv = []) => stripFlags(argv, ['detach', 'stream'], [...GLOBAL_VALUES, ...RECORD_VALUES]);
const sleep = ms => new Promise(r => setTimeout(r, ms));
const MUTED_WARN = 'The microphone is muted in Windows, so it records silence. Unmute it (mic mute key, or Settings > System > Sound > Input).';
const SILENT_WARN = 'The microphone has sent pure digital silence for 10 s: it is muted (mute key or switch) or blocked. Nothing it hears is being recorded.';
const appExitedWarn = exe => `${exe} was closed, so its sound is no longer recorded (silence from it until the recording stops). Start a new recording after reopening it.`;

function recordedSeconds(s, now = Date.now()) {
  const paused = (s.pausedMs || 0) + (s.paused && s.pausedAt ? now - Date.parse(s.pausedAt) : 0);
  return Math.max(0, Math.round((now - Date.parse(s.startedAt) - paused) / 1000));
}

function recordingTarget(env, opts, startedAt) {
  const dir = outputDir(opts), running = busyFiles(env);
  const make = title => {
    const paths = recordingPaths({ dir, title, audioOut: opts['audio-out'], audio: opts.audio !== false });
    if (opts.text === false) paths.txt = null;
    return { title, paths };
  };
  if (opts.title || opts['audio-out']) {
    const target = make(opts.title || path.parse(opts['audio-out']).name);
    checkNames(target.paths, running, { overwrite: opts.overwrite });
    return target;
  }
  const base = defaultTitle(startedAt);
  for (let n = 1; ; n++) {
    const target = make(n === 1 ? base : `${base} (${n})`);
    if (!takenNames(target.paths, running).length) return target;
  }
}

function pickRecordings(running, { id, all } = {}, verb) {
  if (id) {
    const found = running.filter(s => s.noteId === id || String(s.pid) === id);
    if (!found.length) throw new UsageError(`No running recording ${id}`);
    return found;
  }
  if (!running.length) throw new UsageError('No recording is running');
  if (!all && running.length > 1) throw new UsageError(`${running.length} recordings are running; pass --id <noteId> or --all to ${verb}`);
  return running;
}

async function setPaused(env, { id, all } = {}, pause) {
  const targets = pickRecordings(runningRecordings(env), { id, all }, pause ? 'pause' : 'resume');
  for (const t of targets) { const f = t.file.replace(/\.json$/, '.pause'); pause ? fs.writeFileSync(f, '') : fs.rmSync(f, { force: true }); }
  const deadline = Date.now() + 3000;
  let states = targets;
  while (Date.now() < deadline) {
    states = targets.map(t => stateFiles(env).find(s => s.file === t.file) ?? t);
    if (states.every(s => Boolean(s.paused) === pause || !alive(s.pid))) break;
    await sleep(150);
  }
  const out = states.map(s => ({ noteId: s.noteId, title: s.title, paused: Boolean(s.paused), recordedSeconds: recordedSeconds(s) }));
  return out.length === 1 ? out[0] : out;
}

async function stopRecordings(env, { id, all } = {}, timeoutMs = 600_000) {
  const targets = pickRecordings(runningRecordings(env), { id, all }, 'stop');
  for (const t of targets) fs.writeFileSync(t.file.replace(/\.json$/, '.stop'), '');
  if (!timeoutMs) return { stopping: targets.map(t => t.noteId ?? t.pid) };
  const deadline = Date.now() + timeoutMs, busy = t => fs.existsSync(t.file) && alive(t.pid);
  while (Date.now() < deadline && targets.some(busy)) await sleep(300);
  const pending = targets.filter(busy);
  const done = withStore(env, store =>
    targets.filter(t => !pending.includes(t)).map(t => {
      if (!t.noteId) return { pid: t.pid, saved: false, textPath: t.textPath ?? null };
      const note = store.getNote(t.noteId), tr = store.getTranscript(t.noteId);
      return { noteId: note.id, title: note.title, status: note.status, segmentCount: tr ? fromAltEntries(JSON.parse(tr.content_text || '[]')).length : 0, audioPath: t.audioPath, textPath: t.textPath ?? null };
    }),
  );
  return { done, pending: pending.map(p => p.noteId ?? p.pid) };
}

function recordingStatus(env) {
  const recordings = runningRecordings(env).map(({ file, ...s }) => ({ ...s, elapsedSeconds: Math.round((Date.now() - Date.parse(s.startedAt)) / 1000), recordedSeconds: recordedSeconds(s) }));
  return { recording: recordings.length > 0, recordings };
}

async function cmdStop(env, opts) {
  const timeout = opts.wait === false ? 0 : (opts.timeout ? parseDuration(opts.timeout) : 600) * 1000;
  const r = await stopRecordings(env, opts, timeout);
  if (r.stopping) return printJson(r);
  if (r.pending.length) throw new Error(`Still finalizing after ${timeout / 1000} s: ${r.pending.join(', ')}`);
  printJson(r.done.length === 1 ? r.done[0] : r.done);
}

function checkSources(opts) {
  if (opts.mic === 'none' && opts.system === false) throw new UsageError('Nothing to record: --mic none with --no-system');
  for (const [k, a, b] of [
    ['output-device', 'picks an output device for system audio', 'needs an output device id (from "scriptorium devices") or "default"'],
    ['app', 'records one program instead of all system audio', 'needs a program name (e.g. chrome.exe) or a process id'],
  ]) {
    if (opts[k] === undefined) continue;
    if (opts.system === false) throw new UsageError(`--${k} ${a}; it cannot go with --no-system`);
    if (!/\S/.test(String(opts[k]))) throw new UsageError(`--${k} ${b}`);
  }
}

const audioWarnings = a => [
  ...(a.microphoneMuted ? [MUTED_WARN] : a.microphoneSilent ? [SILENT_WARN] : []),
  ...(a.appExited ? [appExitedWarn(a.app?.exe ?? 'The program')] : []),
];

async function cmdRecordDetached(env, opts, argv) {
  const options = transcriptionOptions(opts);
  if (opts.duration) parseDuration(opts.duration);
  checkSources(opts);
  recordingTarget(env, opts, new Date());
  requireModels(env, options);
  fs.mkdirSync(env.runDir, { recursive: true });
  const logFile = opts['log-file'] ? path.resolve(opts['log-file']) : path.join(env.runDir, `record-${Date.now()}.log`);
  const fd = fs.openSync(logFile, 'a');
  const child = spawn(process.execPath, [CLI, 'record', ...detachArgs(argv)], { detached: true, stdio: ['ignore', fd, fd], windowsHide: true });
  child.unref(); fs.closeSync(fd);
  for (const deadline = Date.now() + 90_000; Date.now() < deadline; ) {
    await sleep(300);
    const state = stateFiles(env).find(s => s.pid === child.pid);
    if (state) {
      const { file, ...info } = state;
      return printJson({ detached: true, ...info, log: logFile, stop: 'scriptorium stop' + (info.noteId ? ` --id ${info.noteId}` : '') });
    }
    if (!alive(child.pid)) break;
  }
  let reason = '';
  try { const last = fs.readFileSync(logFile, 'utf8').split(/\r?\n/).filter(l => l.startsWith('scriptorium: ')).pop(); if (last) reason = `: ${last.slice(13)}`; } catch {}
  throw new Error(`The background recorder did not start${reason} (log: ${logFile})`);
}

async function cmdRecord(env, opts, argv) {
  if (opts.detach) return cmdRecordDetached(env, opts, argv);
  const log = makeLog(opts), options = transcriptionOptions(opts, env), duration = opts.duration ? parseDuration(opts.duration) : null;
  checkSources(opts);
  const startedAt = new Date(), { title, paths } = recordingTarget(env, opts, startedAt);
  requireModels(env, options);
  for (const p of [paths.wav, paths.txt].filter(Boolean)) fs.mkdirSync(path.dirname(p), { recursive: true });
  if (paths.txt) fs.writeFileSync(paths.txt, '');
  const store = opts.save === false ? null : openStore(env);
  try {
    const stream = streamer(opts);
    const capture = new Capture(env, {
      mic: opts.mic || 'default', system: opts.system !== false,
      outputDevice: opts['output-device'] !== undefined ? String(opts['output-device']).trim() : null,
      app: opts.app !== undefined ? String(opts.app).trim() : null,
    });
    const run = new TranscriptionRun({
      env, store, note: { title, type: 'recording' }, options, log, onEvent: stream || undefined, textPath: paths.txt,
      loadAudio: paths.wav ? () => readWavMonoFloat(paths.wav) : null,
    });
    let id, statePath, stopFile, pauseFile, wav = null;
    const dropWav = () => { try { wav?.close(); } catch {} if (wav) fs.rmSync(wav.file, { force: true }); };
    try {
      await run.start();
      fs.mkdirSync(env.runDir, { recursive: true });
      id = run.note?.id ?? `nosave-${process.pid}`;
      [statePath, stopFile, pauseFile] = ['.json', '.stop', '.pause'].map(e => path.join(env.runDir, `recording-${id}${e}`));
      fs.rmSync(pauseFile, { force: true });
      wav = paths.wav ? new WavWriter(paths.wav) : null;
      if (paths.txt) run.attachFile('text', paths.txt, { format: 'timed' });
    } catch (err) { dropWav(); throw await run.fail(err); }

    let stopReason = null, resolveStop, paused = false, pausedAt = null, pausedMs = 0, lastText = '', dataError = null;
    let level = { sum: 0, n: 0 }, stateReady = false, phase = 'recording', statePending = null, stateWriting = false;
    let stateWritePromise = Promise.resolve();
    const stopped = new Promise(r => (resolveStop = r));
    const stop = reason => { if (!stopReason) { stopReason = reason; resolveStop(); } };
    const audioState = { microphoneMuted: null, microphoneSilent: false, outputDevice: null, app: null, appExited: false };
    const failData = (lbl, err) => { if (!dataError) { dataError = err; log(`${lbl}: ${err.message}`); } stop('error'); };
    const finished = (ok, extra) => writeFinished(env, { kind: 'recording', id, title, ok, noteId: run.note?.id ?? null, ...extra });

    const writeState = () => {
      if (!stateReady) return stateWritePromise;
      const warnings = audioWarnings(audioState);
      statePending = {
        kind: 'recording', phase, pid: process.pid, noteId: run.note?.id ?? null, title, startedAt: startedAt.toISOString(),
        paused, pausedAt: pausedAt ? new Date(pausedAt).toISOString() : null, pausedMs,
        audioPath: wav?.file ?? null, textPath: paths.txt, lastText, duration, audio: audioState, ...(warnings.length && { warnings }),
      };
      if (!stateWriting) {
        stateWriting = true;
        stateWritePromise = (async () => {
          try {
            while (statePending) { const next = statePending; statePending = null; try { await writeJsonAtomicAsync(statePath, next); } catch (e) { log(`warning: could not update ${statePath}: ${e.message}`); } }
          } finally { stateWriting = false; }
        })();
      }
      return stateWritePromise;
    };

    capture.on('data', samples => {
      if (paused || dataError) return;
      if (wav) try { wav.write(samples); } catch (err) { return failData('wav write error', err); }
      try { Promise.resolve(run.feed(samples)).catch(err => failData('transcription error', err)); } catch (err) { return failData('transcription error', err); }
      level.sum += rms(samples); level.n++;
    });
    capture.on('warning', m => log(`warning: ${m}`));
    capture.on('started', msg => {
      Object.assign(audioState, { microphoneMuted: msg.microphoneMuted ?? null, outputDevice: msg.system ?? null, app: msg.app ?? null });
      if (msg.app) log(`recording only the sound of ${msg.app.name} (${msg.app.exe}, pid ${msg.app.pid})`);
      else if (msg.system) log(`recording computer audio from ${msg.system}`);
      for (const w of audioWarnings(audioState)) log(`warning: ${w}`);
    });
    capture.on('audio-state', msg => {
      if (msg.event === 'mute') { audioState.microphoneMuted = msg.muted; log(`${msg.source} ${msg.muted ? 'muted' : 'unmuted'}`); }
      else if (msg.event === 'app-exited') { audioState.appExited = true; log(`warning: ${appExitedWarn(msg.exe)}`); }
      else if (msg.event === 'silent') { audioState.microphoneSilent = msg.silent; log(msg.silent ? `warning: ${SILENT_WARN}` : 'microphone signal is back'); }
      writeState();
    });
    capture.on('error', e => { log(`capture error: ${e.message}`); stop('error'); });

    const signals = ['SIGINT', 'SIGTERM', 'SIGBREAK'], onSignal = () => stop('signal');
    signals.forEach(s => process.on(s, onSignal));
    let ticks = 0;
    const timer = setInterval(() => {
      ticks++;
      if (fs.existsSync(stopFile)) stop('stop');
      const wantPause = fs.existsSync(pauseFile);
      if (wantPause !== paused && phase === 'recording') {
        paused = wantPause;
        if (wantPause) pausedAt = Date.now(); else { pausedMs += Date.now() - pausedAt; pausedAt = null; }
        log(wantPause ? 'paused' : 'resumed'); writeState();
      }
      if (duration && run.fedSeconds >= duration) stop('duration');
      if (ticks % 4 === 0) { const text = run.segments.at(-1)?.text.trim().slice(0, 300) || ''; if (text !== lastText) { lastText = text; writeState(); } }
      if (ticks % 40 === 0) { const avg = level.n ? level.sum / level.n : 0; level = { sum: 0, n: 0 }; log(`recording ${Math.round(run.fedSeconds)} s${paused ? ' (paused)' : ''}, ${run.segments.length} segments, level ${avg.toFixed(3)}`); }
    }, 250);

    try {
      try { await capture.start(); } catch (err) { dropWav(); finished(false, { error: err.message }); throw await run.fail(err); }
      stateReady = true; writeState();
      log(`recording "${title}" (${options.threads ?? 'default'} threads)${duration ? ` for ${duration} s` : ''}; stop with "scriptorium stop" or Ctrl+C`);
      await stopped;
      log(`stopping (${stopReason})`); phase = 'finishing'; writeState();
    } finally { clearInterval(timer); signals.forEach(s => process.off(s, onSignal)); await capture.stop(); stateReady = false; }

    try {
      let audio = null;
      try { audio = wav?.close() ?? null; } catch (err) { dataError ||= err; }
      if (dataError) throw dataError;
      if (audio) run.attachFile('recording', audio.path, { seconds: audio.seconds, sampleRate: 16000, format: 'wav', ...(audioState.app && { app: { exe: audioState.app.exe, name: audioState.app.name } }) });
      log('finishing the transcript');
      const result = await run.finish();
      Object.assign(result, {
        audioPath: audio?.path ?? null, textPath: paths.txt, startedAt: startedAt.toISOString(),
        pausedSeconds: Math.round((pausedMs + (pausedAt ? Date.now() - pausedAt : 0)) / 1000), stopReason,
        ...(audioState.app && { app: { exe: audioState.app.exe, name: audioState.app.name, exited: audioState.appExited } }),
      });
      deliver(result, opts, { stream, title });
      finished(stopReason !== 'error', { audioPath: result.audioPath, textPath: result.textPath, ...(stopReason === 'error' && { error: 'audio capture failed; what was recorded until then is saved' }) });
      if (stopReason === 'error') process.exitCode = 1;
    } catch (err) { finished(false, { error: err.message }); throw await run.fail(err); }
    finally { await stateWritePromise; await flushJsonAtomic(statePath); for (const f of [statePath, stopFile, pauseFile]) fs.rmSync(f, { force: true }); }
  } finally { store?.close(); }
}

module.exports = { checkSources, detachArgs, cmdRecord, cmdStop, recordingStatus, setPaused, stopRecordings, recordedSeconds };
