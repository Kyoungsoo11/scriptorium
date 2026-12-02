'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawnSync } = require('node:child_process');

const { resolveEnv } = require('../src/env');
const { syncVersions, updateRc, updateManifest } = require('../scripts/sync-version');

test('sync-version keeps native rc and manifest aligned with package.json', () => {
  const check = syncVersions({ check: true });
  assert.deepEqual(check.changed, [], `out of sync: ${check.changed.join(', ')}`);

  const rc = updateRc(
    'FILEVERSION 0,4,0,0\nPRODUCTVERSION 0,4,0,0\nVALUE "FileVersion", "0.4.0"\nVALUE "ProductVersion", "0.4.0"\n',
    { major: 1, minor: 2, patch: 3, text: '1.2.3' },
  );
  assert.match(rc, /FILEVERSION 1,2,3,0/);
  assert.match(rc, /PRODUCTVERSION 1,2,3,0/);
  assert.match(rc, /VALUE "FileVersion", "1\.2\.3"/);
  assert.match(rc, /VALUE "ProductVersion", "1\.2\.3"/);

  const manifest = updateManifest(
    '<assemblyIdentity type="win32" name="Scriptorium.App" version="0.4.0.0" processorArchitecture="amd64"/>',
    { major: 1, minor: 2, patch: 3, text: '1.2.3' },
  );
  assert.match(manifest, /version="1\.2\.3\.0"/);

  // Temp workspace: detects mismatch in check mode and fixes it in write mode
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-ver-'));
  try {
    fs.mkdirSync(path.join(dir, 'native'), { recursive: true });
    fs.writeFileSync(path.join(dir, 'package.json'), JSON.stringify({ version: '2.5.1' }));
    fs.writeFileSync(path.join(dir, 'native', 'scriptorium-app.rc'), 'FILEVERSION 0,9,0,0\nPRODUCTVERSION 0,9,0,0\nVALUE "FileVersion", "0.9.0"\nVALUE "ProductVersion", "0.9.0"\n');
    fs.writeFileSync(path.join(dir, 'native', 'scriptorium-core.rc'), 'FILEVERSION 0,9,0,0\nPRODUCTVERSION 0,9,0,0\nVALUE "FileVersion", "0.9.0"\nVALUE "ProductVersion", "0.9.0"\n');
    fs.writeFileSync(path.join(dir, 'native', 'scriptorium-app.manifest'), '<assemblyIdentity type="win32" name="Scriptorium.App" version="0.9.0.0" processorArchitecture="amd64"/>');

    const before = syncVersions({ root: dir, check: true });
    assert.equal(before.changed.length, 3);
    const written = syncVersions({ root: dir, check: false });
    assert.equal(written.changed.length, 3);
    const after = syncVersions({ root: dir, check: true });
    assert.deepEqual(after.changed, []);
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});

test('Scriptorium.exe --probe runs cleanly, accepts file drops, and reports theme state', t => {
  const exe = resolveEnv().appExe;
  if (process.platform !== 'win32' || !fs.existsSync(exe)) {
    t.skip('Windows tray app not built');
    return;
  }
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'scriptorium-probe-'));
  const probeFile = path.join(dir, 'probe.json');
  try {
    const r = spawnSync(exe, ['--probe', probeFile, '--data-dir', dir], { timeout: 15000, windowsHide: true });
    assert.equal(r.status, 0);
    assert.ok(fs.existsSync(probeFile), 'probe file must be written');
    const info = JSON.parse(fs.readFileSync(probeFile, 'utf8'));
    assert.equal(info.ok, true);
    assert.equal(info.cliFound, true);
    assert.equal(info.dropAccept, true);
    assert.equal(info.hasOutputDevice, true);
    assert.equal(typeof info.darkMode, 'boolean');
  } finally {
    fs.rmSync(dir, { recursive: true, force: true });
  }
});
