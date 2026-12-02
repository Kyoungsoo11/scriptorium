'use strict';
// `transcribe <file>...`: each file becomes a note and a "(mm:ss)" transcript
// Documents\Scriptorium\<title>.txt, written as it goes.

const fs = require('node:fs');
const path = require('node:path');

const { UsageError } = require('../store');
const native = require('../native');
const { TranscriptionRun } = require('../transcriber');
const { writeFinished, TranscribeState } = require('../activity');
const { outputDir, textPathFor, checkNames } = require('../output');
const { makeLog, openStore, transcriptionOptions, requireModels, deliver, streamer, busyFiles } = require('./common');

/** Each file's title and transcript path, all checked before the first one starts. */
function transcribeTargets(env, opts, files) {
  const dir = outputDir(opts);
  const running = busyFiles(env);
  const targets = files.map(file => {
    const abs = path.resolve(file);
    if (!fs.existsSync(abs)) throw new UsageError(`No such file: ${file}`);
    // a 0-byte file (e.g. a recording that never synced) would only fail later with an opaque decoder error
    if (fs.statSync(abs).isFile() && fs.statSync(abs).size === 0) throw new UsageError(`Empty file (0 bytes): ${file}`);
    const title = opts.title || path.parse(abs).name;
    return { abs, title, txt: opts.text === false ? null : textPathFor(dir, title) };
  });
  const seen = new Set();
  for (const t of targets) {
    if (!t.txt) continue;
    const key = t.txt.toLowerCase();
    if (seen.has(key)) throw new UsageError(`Two files would both be saved as ${path.basename(t.txt)}; transcribe them separately with --title`);
    seen.add(key);
    checkNames({ base: t.txt.replace(/\.txt$/i, ''), wav: null, txt: t.txt }, running, { overwrite: opts.overwrite });
  }
  return targets;
}

async function cmdTranscribe(env, opts, files) {
  if (files.length === 0) throw new UsageError('transcribe needs at least one file');
  if (opts.out && files.length > 1) throw new UsageError('--out takes one input file; run once per file');
  if (opts.title && files.length > 1) throw new UsageError('--title takes one input file; run once per file');
  const log = makeLog(opts);
  const options = transcriptionOptions(opts, env);
  const targets = transcribeTargets(env, opts, files);
  requireModels(env, options);
  const store = opts.save === false ? null : openStore(env);
  const stream = streamer(opts);
  const results = [];
  // Shown by the tray app while this runs.
  const activity = new TranscribeState(env, { count: files.length, files: targets.map(t => t.abs) });
  // Ctrl+C or a kill from MCP: abort cleanly to save partial transcripts; second signal exits at once.
  let current = null;
  let currentRun = null;
  let abortController = null;
  let interrupted = false;
  const interruptError = () => Object.assign(new Error('interrupted'), { name: 'AbortError', exitCode: 130 });
  const onSignal = () => {
    if (interrupted) {
      activity.close();
      if (current) {
        writeFinished(env, {
          kind: 'transcribe',
          ...current,
          ok: false,
          noteId: currentRun?.note?.id ?? null,
          error: 'interrupted',
        });
      }
      process.exit(130);
    }
    interrupted = true;
    const err = interruptError();
    abortController?.abort(err);
    currentRun?.abort?.(err);
  };
  const signals = ['SIGINT', 'SIGTERM', 'SIGBREAK'];
  signals.forEach(s => process.on(s, onSignal));
  try {
    for (const [index, { abs, title, txt }] of targets.entries()) {
      if (interrupted) throw interruptError();
      current = { id: `${process.pid}-${index}`, title };
      let total = null;
      if (txt) {
        fs.mkdirSync(path.dirname(txt), { recursive: true });
        fs.writeFileSync(txt, ''); // claims the name while it runs
      }
      const run = new TranscriptionRun({
        env,
        store,
        note: { title, type: 'file', sourcePath: abs },
        options,
        log,
        onEvent: stream || undefined,
        textPath: txt,
      });
      currentRun = run;
      abortController = new AbortController();
      const started = Date.now();
      const tick = () =>
        activity.update({ totalSeconds: total, doneSeconds: Math.round(Math.min(run.transcribedSeconds, total ?? Infinity)) });
      activity.update({ index, title, file: abs, textPath: txt, phase: 'transcribing', totalSeconds: null, doneSeconds: 0 });
      const progress = setInterval(() => {
        const sec = run.transcribedSeconds;
        log(`  transcribed ${Math.round(sec)} s${total ? ` / ${Math.round(total)} s (${Math.round((sec / total) * 100)}%)` : ''}`);
      }, 15000);
      const ticker = setInterval(tick, 2000);
      try {
        await run.start();
        if (interrupted) throw interruptError();
        await native.decodeFile(env, abs, {
          signal: abortController.signal,
          onInfo: info => {
            total = info.duration > 0 ? info.duration : null;
            log(`transcribing ${path.basename(abs)}${total ? ` (${Math.round(total)} s)` : ''} on ${run.backend}, ${options.threads ?? 'default'} threads`);
            tick();
          },
          onChunk: chunk => run.feed(chunk),
        });
        if (interrupted) throw interruptError();
        clearInterval(ticker);
        activity.update({ phase: 'finishing' });
        const result = await run.finish();
        clearInterval(progress);
        if (txt) run.attachFile('text', txt, { format: 'timed' });
        result.sourcePath = abs;
        result.textPath = txt;
        result.elapsedSeconds = Math.round((Date.now() - started) / 100) / 10;
        log(`done: ${result.segments.length} segments, ${result.speakers.length} speakers, ${result.elapsedSeconds} s`);
        deliver(result, opts, { stream, title });
        writeFinished(env, { kind: 'transcribe', ...current, ok: true, noteId: result.noteId, textPath: txt });
        current = null;
        currentRun = null;
        abortController = null;
        results.push(result);
      } catch (err) {
        clearInterval(progress);
        clearInterval(ticker);
        const finalErr = interrupted ? interruptError() : err;
        if (txt && run.segments.length && run.note) run.attachFile('text', txt, { format: 'timed' });
        writeFinished(env, { kind: 'transcribe', ...current, ok: false, noteId: run.note?.id ?? null, error: finalErr.message });
        current = null;
        currentRun = null;
        abortController = null;
        throw await run.fail(finalErr);
      }
    }
  } finally {
    signals.forEach(s => process.off(s, onSignal));
    activity.close();
    store?.close();
  }
  return results;
}

module.exports = { cmdTranscribe, transcribeTargets };
