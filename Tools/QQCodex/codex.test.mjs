import { test } from 'node:test';
import assert from 'node:assert/strict';
import { join, resolve } from 'node:path';
import { findDesktop, locateCli } from './codex.mjs';

const store = resolve('Store Apps', 'OpenAI.Codex_新版');
const bundled = join(store, 'app', 'resources', 'codex.exe');

test('launcher selection is used for both RPC and standalone chat without probing the Store', () => {
  const selected = resolve('手动安装', 'resources', 'codex.exe');
  const options = {
    env: { QQ_CODEX_EXE: selected },
    exists: path => path === selected,
    discover: () => assert.fail('unnecessary package lookup'),
  };
  assert.equal(findDesktop(options), selected);
  assert.deepEqual(locateCli(options), [selected, []]);
});

test('a Store-only installation works without npm and recovers from stale or relative paths', () => {
  for (const selected of [undefined, resolve('old', 'codex.exe'), 'codex.exe']) {
    const options = {
      env: { QQ_CODEX_EXE: selected },
      exists: path => path === bundled || path === 'codex.exe',
      discover: () => store,
    };
    assert.equal(findDesktop(options), bundled);
    assert.deepEqual(locateCli(options), [bundled, []]);
  }
});

test('npm fallback is standalone only and preserves native and JS launch paths', () => {
  const appdata = resolve('AppData', 'Roaming');
  const npm = join(appdata, 'npm', 'node_modules', '@openai', 'codex');
  const native = join(npm, 'node_modules', '@openai', 'codex-win32-x64',
    'vendor', 'x86_64-pc-windows-msvc', 'bin', 'codex.exe');
  const js = join(npm, 'bin', 'codex.js');
  const files = new Set([js, native]);
  const options = { env: { APPDATA: appdata }, exists: path => files.has(path), discover: () => store };
  assert.equal(findDesktop(options), null);
  assert.deepEqual(locateCli(options), [native, []]);
  files.delete(native);
  assert.deepEqual(locateCli(options), [process.execPath, [js]]);
  files.delete(js);
  assert.throws(() => locateCli(options), /CLI_NOT_FOUND/);
  assert.throws(() => locateCli({ env: {}, discover: () => '' }), /CLI_NOT_FOUND/);
});
