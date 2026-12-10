'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

const { parseArgs, stripFlags, parseDuration } = require('../src/args');
const { toAltEntries, fromAltEntries, render, clock } = require('../src/format');
const { WavWriter, HEADER_PATCH_BYTES, SAMPLE_RATE } = require('../src/audio');
const { Store } = require('../src/store');

test('parseArgs handles values, flags, negations and positionals', () => {
  const { opts, positionals } = parseArgs(['a.mp3', '--lang', 'ko', '--no-diarize', '--title=제목 x', 'b.wav', '--stream'], {
    values: ['lang', 'title'],
    booleans: ['diarize', 'stream'],
  });
  assert.deepEqual(opts, { lang: 'ko', diarize: false, title: '제목 x', stream: true });
  assert.deepEqual(positionals, ['a.mp3', 'b.wav']);
  assert.throws(() => parseArgs(['--nope'], {}), /Unknown option/);
  assert.throws(() => parseArgs(['--lang'], { values: ['lang'] }), /needs a value/);
  assert.deepEqual(
    stripFlags(['--title', '--detach', '--detach=true', '--no-stream', '--stream=yes', '--', '--detach'], ['detach', 'stream'], ['title']),
    ['--title', '--detach', '--', '--detach'],
  );
});

test('parseDuration', () => {
  assert.equal(parseDuration('90'), 90);
  assert.equal(parseDuration('90s'), 90);
  assert.equal(parseDuration('15m'), 900);
  assert.equal(parseDuration('1h30m'), 5400);
  assert.equal(parseDuration('1:02:03'), 3723);
  assert.throws(() => parseDuration('soon'));
});

test('segments round-trip through Alt transcript entries', () => {
  const flat = [
    { start: 0, end: 1500, speaker: 'SPEAKER_00', text: '안녕' },
    { start: 3500, end: 3750, speaker: 'SPEAKER_01', text: 'hi' },
    { start: 4000, end: 4500, text: 'no speaker' },
  ];
  const entries = toAltEntries(flat);
  assert.equal(entries[0].speaker, 'SPEAKER_00');
  assert.equal(entries[2].speaker, undefined);
  assert.deepEqual(fromAltEntries(entries), flat.map(s => ({ ...s, speaker: s.speaker })));
});

test('old Alt entries end at the next entry', () => {
  const flat = fromAltEntries([
    { originalText: 'a', relativeStart: 0 },
    { originalText: 'b', relativeStart: 2000 },
  ]);
  assert.equal(flat[0].end, 2000);
});

test('renderers', () => {
  const segs = [{ start: 3723004, end: 3725000, speaker: 'SPEAKER_00', text: '문장' }];
  assert.equal(clock(3723004, ','), '01:02:03,004');
  assert.match(render(segs, 'srt', { speakerNames: { SPEAKER_00: '김' } }), /^1\n01:02:03,004 --> 01:02:05,000\n\[김\] 문장\n/);
  assert.match(render(segs, 'vtt'), /^WEBVTT\n\n01:02:03\.004 --> 01:02:05\.000\n<v SPEAKER_00>문장/);
  assert.equal(render(segs, 'txt'), '문장\n');
  assert.match(render(segs, 'md', { title: 'T' }), /^# T\n\n\*\*SPEAKER_00\*\* \(1:02:03\)\n문장/);
});

test('WavWriter writes a valid header and readWavMonoFloat round-trips samples and edge cases', () => {
  const { readWavMonoFloat } = require('../src/audio');
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-wav-read-'));
  try {
    const file = path.join(dir, 'sample.wav');
    const w = new WavWriter(file);
    // > 32,768 samples (> 65,536 bytes) to exercise multi-chunk reading
    w.write(new Float32Array(40000).fill(0.5));
    w.write(new Float32Array([0.25, -0.25]));
    assert.equal(w.close().seconds, 40002 / 16000);
    assert.throws(() => w.write(new Float32Array([0.1])), /closed/);
    const buf = fs.readFileSync(file);
    assert.equal(buf.toString('ascii', 0, 4), 'RIFF');
    assert.equal(buf.readUInt32LE(40), 80004);
    assert.equal(buf.readInt16LE(44), Math.round(0.5 * 0x7fff));
    const back = readWavMonoFloat(file);
    assert.equal(back.length, 40002);
    assert.ok(Math.abs(back[0] - 0.5) < 1e-3);
    assert.ok(Math.abs(back[40000] - 0.25) < 1e-3);
    assert.ok(Math.abs(back[40001] + 0.25) < 1e-3);

    // Extra JUNK chunk before data chunk is skipped cleanly
    const junk = Buffer.alloc(12);
    junk.write('JUNK', 0); junk.writeUInt32LE(4, 4);
    const withJunk = Buffer.concat([buf.subarray(0, 36), junk, buf.subarray(36)]);
    withJunk.writeUInt32LE(withJunk.length - 8, 4);
    const junkFile = path.join(dir, 'junk.wav');
    fs.writeFileSync(junkFile, withJunk);
    assert.equal(readWavMonoFloat(junkFile).length, 40002);

    // Empty / truncated files return empty Float32Array; non-WAV throws
    const emptyFile = path.join(dir, 'empty.wav');
    fs.writeFileSync(emptyFile, Buffer.alloc(10));
    assert.equal(readWavMonoFloat(emptyFile).length, 0);
    const badFile = path.join(dir, 'bad.wav');
    fs.writeFileSync(badFile, Buffer.alloc(64, 0x41));
    assert.throws(() => readWavMonoFloat(badFile), /Invalid WAV/);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('WavWriter patches header periodically and on flushHeader() so crashed recordings remain valid', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-wav-patch-'));
  const file = path.join(dir, 'crash.wav');
  const w = new WavWriter(file);
  try {
    assert.equal(HEADER_PATCH_BYTES, SAMPLE_RATE * 2 * 10);
    // Write 10 seconds in 1 s chunks -> triggers automatic header patch at 10 s without close()
    for (let s = 0; s < 10; s++) {
      w.write(new Float32Array(SAMPLE_RATE).fill(s === 9 ? 0.25 : 0.5));
    }
    const after10s = fs.readFileSync(file);
    assert.equal(after10s.length, 44 + HEADER_PATCH_BYTES);
    assert.equal(after10s.readUInt32LE(4), 36 + HEADER_PATCH_BYTES);
    assert.equal(after10s.readUInt32LE(40), HEADER_PATCH_BYTES);

    // Write 1 more second after the periodic patch: must write at offset 44 + 10s, not overwrite offset 44
    w.write(new Float32Array(SAMPLE_RATE).fill(-0.25));
    const beforeFlush = fs.readFileSync(file);
    assert.equal(beforeFlush.length, 44 + SAMPLE_RATE * 2 * 11);
    assert.equal(beforeFlush.readInt16LE(44), Math.round(0.5 * 0x7fff));
    assert.equal(beforeFlush.readInt16LE(44 + SAMPLE_RATE * 2 * 10), Math.round(-0.25 * 0x8000));

    // Explicit flushHeader() updates header sizes before close()
    w.flushHeader();
    const afterFlush = fs.readFileSync(file);
    assert.equal(afterFlush.readUInt32LE(4), 36 + SAMPLE_RATE * 2 * 11);
    assert.equal(afterFlush.readUInt32LE(40), SAMPLE_RATE * 2 * 11);

    assert.equal(w.close().seconds, 11);
  } finally {
    try {
      w.close();
    } catch {
      // already closed
    }
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('Store keeps notes, transcripts and search', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-store-'));
  const store = new Store(path.join(dir, 'db.sqlite'));
  const note = store.createNote({ title: 'OS', type: 'file' });
  assert.equal('folder_id' in note, false, 'folders are gone from what notes look like');
  const t = store.addComponent({ noteId: note.id, type: 'transcript', title: 'Transcript', contentText: '[]', metadata: { speakerNames: {} } });
  store.updateComponent(t.id, { contentText: JSON.stringify(toAltEntries([{ start: 0, end: 1, text: '스케줄링' }])) });
  assert.equal(store.listNotes({ search: '스케줄링' }).length, 1);
  assert.equal(store.listNotes().length, 1);
  store.updateNote(note.id, { title: '운영체제' });
  assert.equal(store.getNote(note.id).title, '운영체제');
  store.deleteNote(note.id);
  assert.throws(() => store.getNote(note.id), /No note/);
  store.close();
  fs.rmSync(dir, { recursive: true, force: true });
});

test('app command reports a missing tray app instead of failing silently', () => {
  const { spawnSync } = require('node:child_process');
  const missing = path.join(os.tmpdir(), `scriptorium-no-app-${process.pid}.exe`);
  const r = spawnSync(process.execPath, [path.join(__dirname, '..', 'bin', 'scriptorium.js'), 'app'], {
    env: { ...process.env, SCRIPTORIUM_APP: missing },
    encoding: 'utf8',
  });
  assert.equal(r.status, 1);
  assert.match(r.stderr, /tray app is missing/);
  assert.match(r.stderr, /scripts\\build-app\.cmd/);
});

test('resolveEnv points at the tray app and Transcribe 2 Nano model, with --model override', () => {
  const { resolveEnv, MODEL_FILES } = require('../src/env');
  const env = resolveEnv();
  assert.equal(path.basename(env.appExe), 'Scriptorium.exe');
  assert.equal(path.basename(env.asrModel), MODEL_FILES.asr);
  assert.equal('whisperModel' in env, false);
  assert.equal('cacheDir' in env, false);
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-models-'));
  try {
    assert.equal(path.basename(resolveEnv({ 'models-dir': dir }).asrModel), 'cohere-transcribe-2.0-nano-Q4_K_M.gguf');
    const custom = path.join(dir, 'custom.gguf');
    assert.equal(resolveEnv({ model: custom }).asrModel, path.resolve(custom));
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('removed legacy Whisper CLI options (--prompt, --beam, --whisper-model) are rejected', () => {
  const { parseArgs } = require('../src/args');
  const { GLOBAL_VALUES, GLOBAL_BOOLEANS, TRANSCRIBE_VALUES, TRANSCRIBE_BOOLEANS } = require('../src/commands/common');
  const spec = { values: [...GLOBAL_VALUES, ...TRANSCRIBE_VALUES], booleans: [...GLOBAL_BOOLEANS, ...TRANSCRIBE_BOOLEANS] };
  for (const flag of ['--prompt', '--beam', '--whisper-model']) {
    assert.throws(() => parseArgs([flag, 'x'], spec), /Unknown option/);
  }
});

test('activity files: transcribe state is written whole and removed, finished notices are safe names', () => {
  const { writeFinished, TranscribeState } = require('../src/activity');
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-run-'));
  const env = { runDir: path.join(dir, 'run') };

  const state = new TranscribeState(env, { count: 2 });
  state.update({ index: 1, title: '3주차', phase: 'transcribing', totalSeconds: 100, doneSeconds: 40 });
  const written = JSON.parse(fs.readFileSync(state.file, 'utf8'));
  assert.equal(written.kind, 'transcribe');
  assert.equal(written.pid, process.pid);
  assert.equal(written.count, 2);
  assert.equal(written.doneSeconds, 40);
  assert.deepEqual(fs.readdirSync(env.runDir).filter(f => f.endsWith('.tmp')), []);
  state.close();
  assert.equal(fs.existsSync(state.file), false);

  writeFinished(env, { kind: 'recording', id: 'a/b:c', title: '회의', ok: false, error: 'x'.repeat(900) });
  const files = fs.readdirSync(env.runDir);
  assert.deepEqual(files, ['finished-recording-a_b_c.json']);
  const notice = JSON.parse(fs.readFileSync(path.join(env.runDir, files[0]), 'utf8'));
  assert.equal(notice.ok, false);
  assert.equal(notice.error.length, 500);
  assert.equal(notice.title, '회의');

  // never throws, even when the folder cannot be written
  writeFinished({ runDir: path.join(dir, 'run', files[0]) }, { kind: 'transcribe', id: 1, title: 't', ok: true });
  fs.rmSync(dir, { recursive: true, force: true });
});

test('writeJsonAtomic waits out a reader that holds the file open (Windows rename EPERM)', async () => {
  const { spawn } = require('node:child_process');
  const { writeJsonAtomic } = require('../src/activity');
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-atomic-'));
  const file = path.join(dir, 'recording-x.json');
  fs.writeFileSync(file, '{"v":0}');
  // another process opens the file (as the tray app does every second) and keeps it for 300 ms
  const holder = spawn(process.execPath, [
    '-e',
    `const fs=require('fs');const fd=fs.openSync(${JSON.stringify(file)},'r');process.stdout.write('open');setTimeout(()=>fs.closeSync(fd),300);`,
  ]);
  await new Promise(r => holder.stdout.once('data', r));
  writeJsonAtomic(file, { v: 1 });
  assert.deepEqual(JSON.parse(fs.readFileSync(file, 'utf8')), { v: 1 });
  assert.deepEqual(fs.readdirSync(dir), ['recording-x.json']);
  await new Promise(r => holder.once('exit', r));
  fs.rmSync(dir, { recursive: true, force: true });
});

test('writeJsonAtomicAsync serializes writes and retries EPERM without blocking the event loop', async () => {
  const { spawn } = require('node:child_process');
  const { writeJsonAtomicAsync, flushJsonAtomic } = require('../src/activity');
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-atomic-async-'));
  const file = path.join(dir, 'recording-async.json');
  fs.writeFileSync(file, '{"v":0}');
  const holder = spawn(process.execPath, [
    '-e',
    `const fs=require('fs');const fd=fs.openSync(${JSON.stringify(file)},'r');process.stdout.write('open');setTimeout(()=>fs.closeSync(fd),250);`,
  ]);
  const holderExit = holder.exitCode !== null ? Promise.resolve() : new Promise(r => holder.once('exit', r));
  await new Promise(r => holder.stdout.once('data', r));

  let ticks = 0;
  const timer = setInterval(() => ticks++, 25);
  try {
    const p1 = writeJsonAtomicAsync(file, { v: 1 });
    const p2 = writeJsonAtomicAsync(file, { v: 2 });
    await Promise.all([p1, p2]);
    await flushJsonAtomic(file);
    assert.ok(ticks >= 3, `expected event loop to keep ticking during async retry, got ${ticks}`);
    assert.deepEqual(JSON.parse(fs.readFileSync(file, 'utf8')), { v: 2 });
    assert.deepEqual(fs.readdirSync(dir), ['recording-async.json']);
  } finally {
    clearInterval(timer);
    await holderExit;
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('record --detach rejects a bad option before starting anything', () => {
  const { spawnSync } = require('node:child_process');
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-detach-'));
  const cli = path.join(__dirname, '..', 'bin', 'scriptorium.js');
  const run = (...args) => spawnSync(process.execPath, [cli, 'record', '--detach', '--data-dir', dir, ...args], { encoding: 'utf8' });
  let r = run('--duration', 'soon');
  assert.equal(r.status, 2);
  assert.match(r.stderr, /soon/);
  r = run('--mic', 'none', '--no-system');
  assert.equal(r.status, 2);
  assert.match(r.stderr, /Nothing to record/);
  assert.equal(fs.existsSync(path.join(dir, 'run')), false, 'no recorder was started');
  fs.rmSync(dir, { recursive: true, force: true });
});

test('keepTrayApp starts the app only while it is not running, and stops checking when asked', async () => {
  const { keepTrayApp, trayAppRunning } = require('../src/tray');
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-tray-'));
  const env = { runDir: path.join(dir, 'run'), dataDir: dir, appExe: process.execPath };
  fs.mkdirSync(env.runDir);
  const saved = process.env.SCRIPTORIUM_NO_GUI;
  delete process.env.SCRIPTORIUM_NO_GUI;
  try {
    assert.equal(trayAppRunning(env), false);
    fs.writeFileSync(path.join(env.runDir, 'app.json'), JSON.stringify({ pid: process.pid }));
    assert.equal(trayAppRunning(env), true);
    fs.writeFileSync(path.join(env.runDir, 'app.json'), JSON.stringify({ pid: 2 ** 31 - 2 }));
    assert.equal(trayAppRunning(env), false, 'a dead pid is not a running app');

    let launches = 0;
    let up = false;
    const stop = keepTrayApp(env, { launch: () => launches++, running: () => up, intervalMs: 20 });
    assert.equal(launches, 1, 'checks at once');
    up = true;
    await new Promise(r => setTimeout(r, 70));
    assert.equal(launches, 1, 'no launch while the app runs');
    up = false;
    await new Promise(r => setTimeout(r, 70));
    assert.ok(launches >= 2, 'relaunched after the app went away');
    stop();
    const after = launches;
    await new Promise(r => setTimeout(r, 70));
    assert.equal(launches, after, 'stopped');

    process.env.SCRIPTORIUM_NO_GUI = '1';
    let off = 0;
    keepTrayApp(env, { launch: () => off++, running: () => false, intervalMs: 20 })();
    assert.equal(off, 0, 'SCRIPTORIUM_NO_GUI=1 turns it off');
  } finally {
    if (saved === undefined) delete process.env.SCRIPTORIUM_NO_GUI;
    else process.env.SCRIPTORIUM_NO_GUI = saved;
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('record: --app and --output-device need system audio and a value', () => {
  const { checkSources } = require('../src/commands/record');
  assert.doesNotThrow(() => checkSources({ app: 'chrome.exe' }));
  assert.doesNotThrow(() => checkSources({ app: 'zoom', mic: 'none' }), 'one program, no microphone');
  assert.doesNotThrow(() => checkSources({ 'output-device': '{0.0.0.00000000}.{test}' }));
  assert.doesNotThrow(() => checkSources({ 'output-device': 'default', app: 'chrome.exe', mic: 'none' }));
  assert.doesNotThrow(() => checkSources({}));
  assert.throws(() => checkSources({ app: 'chrome.exe', system: false }), /cannot go with --no-system/);
  assert.throws(() => checkSources({ app: '  ' }), /needs a program name/);
  assert.throws(() => checkSources({ 'output-device': '{dev}', system: false }), /cannot go with --no-system/);
  assert.throws(() => checkSources({ 'output-device': '  ' }), /needs an output device id/);
  assert.throws(() => checkSources({ mic: 'none', system: false }), /Nothing to record/);
});

test('record: --app and --output-device are record options', () => {
  const cli = path.join(__dirname, '..', 'bin', 'scriptorium.js');
  const r = require('node:child_process').spawnSync(
    process.execPath,
    [cli, 'record', '--app', 'x.exe', '--no-system'],
    { encoding: 'utf8' },
  );
  assert.equal(r.status, 2);
  assert.match(r.stderr, /cannot go with --no-system/);

  const r2 = require('node:child_process').spawnSync(
    process.execPath,
    [cli, 'record', '--output-device', '{dev}', '--no-system'],
    { encoding: 'utf8' },
  );
  assert.equal(r2.status, 2);
  assert.match(r2.stderr, /cannot go with --no-system/);
});

test('render md merges consecutive segments from the same speaker into one paragraph', () => {
  const segs = [
    { start: 0, end: 2000, speaker: 'SPEAKER_00', text: '첫 번째 문장.' },
    { start: 2100, end: 4000, speaker: 'SPEAKER_00', text: '두 번째 문장.' },
    { start: 5000, end: 7000, speaker: 'SPEAKER_01', text: '응답입니다.' },
    { start: 8000, end: 9000, text: '화자 없음 1' },
    { start: 9500, end: 10500, text: '화자 없음 2' },
  ];
  const md = render(segs, 'md', { title: '회의', speakerNames: { SPEAKER_00: '김교수' } });
  assert.equal(
    md,
    '# 회의\n\n**김교수** (00:00)\n첫 번째 문장. 두 번째 문장.\n\n**SPEAKER_01** (00:05)\n응답입니다.\n\n(00:08)\n화자 없음 1\n\n(00:09)\n화자 없음 2\n',
  );
});

test('Store FTS5 search ignores JSON keys, handles short/wildcard/special queries, and backfills legacy DBs', () => {
  const { DatabaseSync } = require('node:sqlite');
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-fts5-'));
  const dbPath = path.join(dir, 'scriptorium.db');
  try {
    // 1. Simulate a pre-FTS5 legacy database without note_search_fts
    const raw = new DatabaseSync(dbPath);
    raw.exec(`
      CREATE TABLE lecture_notes (
        id TEXT PRIMARY KEY, title TEXT NOT NULL, folder_id TEXT,
        lecture_date TEXT NOT NULL, type TEXT NOT NULL, status TEXT NOT NULL,
        source_path TEXT, created_at TEXT NOT NULL, updated_at TEXT NOT NULL
      );
      CREATE TABLE note_components (
        id TEXT PRIMARY KEY, note_id TEXT NOT NULL, component_type TEXT NOT NULL,
        title TEXT NOT NULL, content_text TEXT, metadata TEXT, file_path TEXT,
        created_at TEXT NOT NULL, updated_at TEXT NOT NULL
      );
    `);
    const t = new Date().toISOString();
    raw
      .prepare('INSERT INTO lecture_notes VALUES (?, ?, NULL, ?, ?, ?, NULL, ?, ?)')
      .run('legacy-1', '운영체제 7주차', t, 'file', 'completed', t, t);
    raw
      .prepare('INSERT INTO note_components VALUES (?, ?, ?, ?, ?, ?, NULL, ?, ?)')
      .run(
        'comp-1',
        'legacy-1',
        'transcript',
        'Transcript',
        JSON.stringify(
          toAltEntries([
            { start: 0, end: 2000, speaker: 'SPEAKER_00', text: '페이지 교체와 LRU 알고리즘을 50% 진행했습니다.' },
          ]),
        ),
        '{}',
        t,
        t,
      );
    raw.close();

    // 2. Opening with Store auto-backfills FTS5
    const store = new Store(dbPath);
    const n2 = store.createNote({ title: 'C++ 동시성', type: 'recording' });
    store.addComponent({
      noteId: n2.id,
      type: 'transcript',
      title: 'Transcript',
      contentText: JSON.stringify(toAltEntries([{ start: 0, end: 1000, speaker: 'SPEAKER_01', text: '500ms 대기 및 foo_bar 처리' }])),
    });

    // Must NOT match JSON structural keys or speaker ids that aren't in spoken text/title
    for (const key of ['speaker', 'segments', 'start', 'SPEAKER_00', 'SPEAKER_01']) {
      assert.equal(store.listNotes({ search: key }).length, 0, `must not match JSON key "${key}"`);
    }

    // 3+ char trigram match (Korean + English case-insensitive + multi-token across title/body)
    assert.deepEqual(store.listNotes({ search: '알고리즘' }).map(n => n.id), ['legacy-1']);
    assert.deepEqual(store.listNotes({ search: 'lru' }).map(n => n.id), ['legacy-1']);
    assert.deepEqual(store.listNotes({ search: '운영체제 LRU' }).map(n => n.id), ['legacy-1']);

    // Short (<3 char) and LIKE wildcard escaping (% and _ must match literally)
    assert.deepEqual(store.listNotes({ search: '50%' }).map(n => n.id), ['legacy-1']);
    assert.deepEqual(store.listNotes({ search: '%' }).map(n => n.id), ['legacy-1']);
    assert.deepEqual(store.listNotes({ search: 'foo_bar' }).map(n => n.id), [n2.id]);
    assert.deepEqual(store.listNotes({ search: '_' }).map(n => n.id), [n2.id]);

    // Special FTS syntax characters must not throw
    assert.deepEqual(store.listNotes({ search: 'C++' }).map(n => n.id), [n2.id]);
    assert.doesNotThrow(() => store.listNotes({ search: '"AND" OR NOT (a:b)*' }));

    // Title updates and deletes stay in sync
    store.updateNote('legacy-1', { title: '분산시스템' });
    assert.deepEqual(store.listNotes({ search: '운영체제' }).map(n => n.id), []);
    assert.deepEqual(store.listNotes({ search: '분산시스템' }).map(n => n.id), ['legacy-1']);

    store.deleteNote('legacy-1');
    assert.deepEqual(store.listNotes({ search: '알고리즘' }).map(n => n.id), []);
    store.close();
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
