'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawn } = require('node:child_process');
const readline = require('node:readline');

const { setupClaude } = require('../src/claude');
const { TOOLS } = require('../src/mcp');

const env = { dataDir: path.join(os.tmpdir(), 'scriptorium-test-data') };

test('setup-claude adds the server, keeps others, backs up, and is idempotent', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-claude-'));
  const config = path.join(dir, 'claude_desktop_config.json');
  const original = { mcpServers: { other: { command: 'x.exe', args: ['mcp'] } }, preferences: { theme: 'dark' } };
  fs.writeFileSync(config, JSON.stringify(original));

  const added = setupClaude(env, { configPath: config });
  assert.equal(added.action, 'added');
  assert.ok(fs.existsSync(added.backup));
  const written = JSON.parse(fs.readFileSync(config, 'utf8'));
  assert.deepEqual(written.mcpServers.other, original.mcpServers.other);
  assert.deepEqual(written.preferences, original.preferences);
  assert.deepEqual(written.mcpServers.scriptorium.args.slice(-1), ['mcp']);
  assert.equal(written.mcpServers.scriptorium.env.SCRIPTORIUM_HOME, env.dataDir);

  assert.equal(setupClaude(env, { configPath: config }).action, 'unchanged');
  assert.equal(setupClaude(env, { configPath: config, dryRun: true, remove: true }).dryRun, true);
  assert.ok(JSON.parse(fs.readFileSync(config, 'utf8')).mcpServers.scriptorium, 'dry run must not write');

  // the uninstaller's --if-own leaves an entry that another copy registered
  const own = JSON.parse(fs.readFileSync(config, 'utf8'));
  const other = { ...own, mcpServers: { ...own.mcpServers, scriptorium: { command: 'x', args: ['D:\\other\\app\\bin\\scriptorium.js', 'mcp'] } } };
  fs.writeFileSync(config, JSON.stringify(other));
  assert.equal(setupClaude(env, { configPath: config, remove: true, ifOwn: true }).action, 'kept');
  fs.writeFileSync(config, JSON.stringify(own));
  assert.equal(setupClaude(env, { configPath: config, remove: true, ifOwn: true }).action, 'removed');
  assert.deepEqual(JSON.parse(fs.readFileSync(config, 'utf8')).mcpServers, original.mcpServers);
  assert.equal(setupClaude(env, { configPath: config, remove: true }).action, 'absent');
  fs.rmSync(dir, { recursive: true, force: true });
});

test('setup-claude refuses a config that is not JSON', () => {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-claude-'));
  const config = path.join(dir, 'claude_desktop_config.json');
  fs.writeFileSync(config, '{ broken');
  assert.throws(() => setupClaude(env, { configPath: config }), /not valid JSON/);
  assert.equal(fs.readFileSync(config, 'utf8'), '{ broken');
  fs.rmSync(dir, { recursive: true, force: true });
});

test('MCP reads run in-process and recording control is one tool', async () => {
  const { callTool } = require('../src/mcp');
  const { resolveEnv } = require('../src/env');
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-mcp-direct-'));
  const env = resolveEnv({ 'data-dir': dir });
  assert.deepEqual(await callTool(env, 'scriptorium_list_notes', {}), []);
  assert.deepEqual(await callTool(env, 'scriptorium_list_recordings', {}), { recording: false, recordings: [] });
  await assert.rejects(callTool(env, 'scriptorium_control_recording', { action: 'pause' }), /No recording is running/);
  await assert.rejects(callTool(env, 'scriptorium_get_transcript', { noteId: 'nope' }), /No note nope/);
  assert.deepEqual(
    TOOLS.map(t => t.name).filter(n => /recording/.test(n)),
    ['scriptorium_start_recording', 'scriptorium_control_recording', 'scriptorium_list_recordings'],
  );
  fs.rmSync(dir, { recursive: true, force: true });
});

test('tool definitions are well-formed', () => {
  const names = new Set();
  for (const t of TOOLS) {
    assert.match(t.name, /^scriptorium_[a-z_]+$/);
    assert.ok(!names.has(t.name), `duplicate ${t.name}`);
    names.add(t.name);
    assert.ok(t.description.length > 20, t.name);
    assert.equal(t.inputSchema.type, 'object');
    for (const r of t.inputSchema.required || []) assert.ok(t.inputSchema.properties[r], `${t.name}.${r}`);
  }
});

test('MCP: the language defaults to Korean, and only a given one is passed on', () => {
  const { transcribeArgs } = require('../src/mcp');
  for (const name of ['scriptorium_transcribe_file', 'scriptorium_start_recording']) {
    assert.equal(TOOLS.find(t => t.name === name).inputSchema.properties.language.default, 'ko', name);
  }
  assert.deepEqual(transcribeArgs({}), [], 'left to the CLI default');
  assert.deepEqual(transcribeArgs({ language: 'en' }), ['--lang', 'en']);
  assert.deepEqual(transcribeArgs({ language: 'auto' }), ['--lang', 'auto']);
});

test('mcp server answers initialize, tools/list, errors and notifications', async () => {
  const p = spawn(process.execPath, [path.join(__dirname, '..', 'bin', 'scriptorium.js'), 'mcp'], {
    env: { ...process.env, SCRIPTORIUM_HOME: env.dataDir },
  });
  const replies = new Map();
  const lines = readline.createInterface({ input: p.stdout });
  lines.on('line', l => {
    const m = JSON.parse(l);
    replies.get(m.id)?.(m);
  });
  const rpc = (id, method, params) =>
    new Promise(resolve => {
      replies.set(id, resolve);
      p.stdin.write(`${JSON.stringify({ jsonrpc: '2.0', id, method, params })}\n`);
    });
  const init = await rpc(1, 'initialize', { protocolVersion: '2025-06-18', capabilities: {} });
  assert.equal(init.result.serverInfo.name, 'scriptorium');
  assert.equal(init.result.protocolVersion, '2025-06-18');
  assert.ok(init.result.capabilities.tools);
  p.stdin.write(`${JSON.stringify({ jsonrpc: '2.0', method: 'notifications/initialized' })}\n`);
  const list = await rpc(2, 'tools/list', {});
  assert.equal(list.result.tools.length, TOOLS.length);
  const missing = await rpc(3, 'tools/call', { name: 'scriptorium_get_transcript', arguments: {} });
  assert.equal(missing.result.isError, true);
  assert.match(missing.result.content[0].text, /noteId is required/);
  const unknown = await rpc(4, 'nope/nope', {});
  assert.equal(unknown.error.code, -32601);
  p.stdin.end();
  await new Promise(r => p.on('close', r));
});

test('MCP: start_recording passes outputDevice and app, and the tool documents them', () => {
  const { recordArgs } = require('../src/mcp');
  assert.deepEqual(recordArgs({ app: 'chrome.exe', mic: 'none' }), ['record', '--detach', '--mic', 'none', '--app', 'chrome.exe']);
  assert.deepEqual(recordArgs({ outputDevice: '{dev-1}', mic: 'none' }), ['record', '--detach', '--mic', 'none', '--output-device', '{dev-1}']);
  assert.deepEqual(recordArgs({ outputDevice: '{dev-1}', app: 'chrome.exe' }), [
    'record',
    '--detach',
    '--output-device',
    '{dev-1}',
    '--app',
    'chrome.exe',
  ]);
  assert.deepEqual(recordArgs({ outputDevice: '' }), ['record', '--detach'], 'an empty outputDevice means default');
  assert.deepEqual(recordArgs({ app: 1234 }), ['record', '--detach', '--app', '1234']);
  assert.deepEqual(recordArgs({ app: '' }), ['record', '--detach'], 'an empty app means all programs');
  assert.deepEqual(recordArgs({ systemAudio: false }), ['record', '--detach', '--no-system']);
  const props = TOOLS.find(t => t.name === 'scriptorium_start_recording').inputSchema.properties;
  assert.equal(props.app.type, 'string');
  assert.equal(props.outputDevice.type, 'string');
  assert.equal('prompt' in props, false, 'legacy Whisper prompt arg must be removed');
  assert.equal(props.style.type, 'string');
});

test('MCP: envArgs and child CLI invocations propagate --data-dir, --models-dir, --model and --native', async () => {
  const { envArgs, transcribeArgs } = require('../src/mcp');
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-mcp-env-'));
  const homeDir = path.join(root, 'ignored-home');
  const dataDir = path.join(root, 'custom-data');
  const modelsDir = path.join(root, 'custom-models');
  const asrModel = path.join(root, 'custom-model.gguf');
  const nativeDir = path.join(root, 'custom-native');
  const audioFile = path.join(root, 'sample.wav');
  fs.mkdirSync(homeDir, { recursive: true });
  fs.writeFileSync(audioFile, 'not-real-wav');

  try {
    assert.deepEqual(envArgs({ dataDir, modelsDir, asrModel, nativeDir }), [
      '--data-dir',
      dataDir,
      '--models-dir',
      modelsDir,
      '--model',
      asrModel,
      '--native',
      nativeDir,
    ]);
    assert.deepEqual(envArgs({}), []);
    assert.deepEqual(transcribeArgs({ style: 'clean', language: 'ko' }), ['--lang', 'ko', '--style', 'clean']);

    const p = spawn(
      process.execPath,
      [
        path.join(__dirname, '..', 'bin', 'scriptorium.js'),
        'mcp',
        '--data-dir',
        dataDir,
        '--models-dir',
        modelsDir,
        '--model',
        asrModel,
        '--native',
        nativeDir,
      ],
      { env: { ...process.env, SCRIPTORIUM_HOME: homeDir, SCRIPTORIUM_NO_GUI: '1' } },
    );
    const replies = new Map();
    const lines = readline.createInterface({ input: p.stdout });
    lines.on('line', l => {
      const m = JSON.parse(l);
      replies.get(m.id)?.(m);
    });
    const rpc = (id, method, params) =>
      new Promise(resolve => {
        replies.set(id, resolve);
        p.stdin.write(`${JSON.stringify({ jsonrpc: '2.0', id, method, params })}\n`);
      });

    await rpc(1, 'initialize', { protocolVersion: '2025-06-18', capabilities: {} });

    // scriptorium_start_recording calls runCli() -> child should use custom --native / --model / --models-dir / --data-dir
    const rec = await rpc(2, 'tools/call', { name: 'scriptorium_start_recording', arguments: { title: 'mcp-env-test' } });
    assert.equal(rec.result.isError, true);
    const recMsg = rec.result.content[0].text;
    assert.ok(recMsg.includes(path.join(nativeDir, 'scriptorium-core.exe')), recMsg);
    assert.ok(recMsg.includes(asrModel), recMsg);
    assert.ok(recMsg.includes(path.join(modelsDir, 'silero_vad.onnx')), recMsg);

    // scriptorium_transcribe_file calls startJob() -> job & log land in custom dataDir, referencing custom native/models
    const tr = await rpc(3, 'tools/call', { name: 'scriptorium_transcribe_file', arguments: { path: audioFile } });
    assert.equal(tr.result.isError, undefined);
    const job = JSON.parse(tr.result.content[0].text);
    assert.ok(fs.existsSync(path.join(dataDir, 'run', 'jobs', `${job.jobId}.json`)));
    assert.equal(fs.existsSync(path.join(homeDir, 'run')), false, 'must not write to SCRIPTORIUM_HOME when --data-dir is set');

    // Wait briefly for the detached transcribe child to write its failure into job log
    const deadline = Date.now() + 10000;
    let status;
    while (Date.now() < deadline) {
      const check = await rpc(100 + Math.floor(Math.random() * 10000), 'tools/call', {
        name: 'scriptorium_get_job',
        arguments: { jobId: job.jobId },
      });
      status = JSON.parse(check.result.content[0].text);
      if (status.status !== 'running') break;
      await new Promise(r => setTimeout(r, 100));
    }
    assert.equal(status.status, 'failed');
    assert.ok(status.error.includes(path.join(nativeDir, 'scriptorium-core.exe')), status.error);
    assert.ok(status.error.includes(asrModel), status.error);

    p.stdin.end();
    await new Promise(r => p.on('close', r));
  } finally {
    fs.rmSync(root, { recursive: true, force: true });
  }
});
