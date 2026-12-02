'use strict';
// Keeps Scriptorium.exe running in background while CLI/MCP work runs.

const fs = require('node:fs');
const path = require('node:path');
const { spawn } = require('node:child_process');
const { alive } = require('./activity');

function trayAppRunning(env) {
  try {
    const { pid } = JSON.parse(fs.readFileSync(path.join(env.runDir, 'app.json'), 'utf8'));
    return Number.isInteger(pid) && alive(pid);
  } catch { return false; }
}

function launchTrayApp(env) {
  const c = spawn(env.appExe, ['--background', '--data-dir', env.dataDir], { detached: true, stdio: 'ignore' });
  c.on('error', () => {});
  c.unref();
}

function keepTrayApp(env, { launch = launchTrayApp, running = trayAppRunning, intervalMs = 5000 } = {}) {
  if (process.env.SCRIPTORIUM_NO_GUI === '1' || process.platform !== 'win32' || !env.appExe || !fs.existsSync(env.appExe)) return () => {};
  const check = () => { try { if (!running(env)) launch(env); } catch {} };
  check();
  const timer = setInterval(check, intervalMs);
  timer.unref();
  return () => clearInterval(timer);
}

module.exports = { keepTrayApp, trayAppRunning };
