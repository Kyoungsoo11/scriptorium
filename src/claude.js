'use strict';
// Registers or removes `scriptorium mcp` in Claude Desktop's config with backup.

const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');

const SERVER_NAME = 'scriptorium';
const CLI = path.join(__dirname, '..', 'bin', 'scriptorium.js');

function candidates() {
  const appData = process.env.APPDATA || path.join(os.homedir(), 'AppData', 'Roaming');
  const local = process.env.LOCALAPPDATA || path.join(os.homedir(), 'AppData', 'Local');
  const list = [path.join(appData, 'Claude', 'claude_desktop_config.json')];
  const scan = (dir, fn) => { if (fs.existsSync(dir)) for (const d of fs.readdirSync(dir)) fn(d); };
  scan(path.join(local, 'Claude-Data'), d => list.push(path.join(local, 'Claude-Data', d, 'claude_desktop_config.json')));
  scan(path.join(local, 'Packages'), d => /^Claude_/i.test(d) && list.push(path.join(local, 'Packages', d, 'LocalCache', 'Roaming', 'Claude', 'claude_desktop_config.json')));
  return list;
}

function findConfig() {
  const list = candidates();
  const existing = list.filter(fs.existsSync).map(f => ({ f, t: fs.statSync(f).mtimeMs })).sort((a, b) => b.t - a.t);
  if (existing.length) return { path: existing[0].f, others: existing.slice(1).map(e => e.f), created: false };
  return fs.existsSync(path.dirname(list[0])) ? { path: list[0], others: [], created: true } : null;
}

const serverEntry = env => ({ command: process.execPath, args: [CLI, 'mcp'], env: { SCRIPTORIUM_HOME: env.dataDir } });

function setupClaude(env, { configPath, remove = false, ifOwn = false, dryRun = false } = {}) {
  const found = configPath ? { path: path.resolve(configPath), others: [], created: !fs.existsSync(configPath) } : findConfig();
  if (!found) throw new Error('Claude Desktop config not found. Install Claude Desktop and open it once, or pass --config <path to claude_desktop_config.json>.');
  let config = {};
  if (fs.existsSync(found.path)) {
    const text = fs.readFileSync(found.path, 'utf8').replace(/^\uFEFF/, '');
    try { config = text.trim() ? JSON.parse(text) : {}; }
    catch (e) { throw new Error(`${found.path} is not valid JSON (${e.message}); fix it or pass --config`); }
  }
  const servers = { ...config.mcpServers }, before = servers[SERVER_NAME];
  let action, entry = null;
  if (remove) {
    if (!before) return { config: found.path, action: 'absent' };
    if (ifOwn && !(before.args || []).some(a => path.resolve(a) === path.resolve(CLI))) {
      return { config: found.path, action: 'kept', reason: 'registered by another Scriptorium copy', entry: before };
    }
    delete servers[SERVER_NAME];
    action = 'removed';
  } else {
    entry = serverEntry(env);
    if (JSON.stringify(before) === JSON.stringify(entry)) return { config: found.path, action: 'unchanged', entry };
    servers[SERVER_NAME] = entry;
    action = before ? 'updated' : 'added';
  }
  const result = { config: found.path, action, entry, otherConfigs: found.others, restartClaude: true };
  if (dryRun) return { ...result, dryRun: true };
  if (fs.existsSync(found.path)) {
    result.backup = `${found.path}.bak-${new Date().toISOString().replace(/[:.]/g, '-')}`;
    fs.copyFileSync(found.path, result.backup);
  } else fs.mkdirSync(path.dirname(found.path), { recursive: true });
  fs.writeFileSync(found.path, `${JSON.stringify({ ...config, mcpServers: servers }, null, 2)}\n`);
  return result;
}

module.exports = { setupClaude, findConfig, serverEntry, SERVER_NAME };
