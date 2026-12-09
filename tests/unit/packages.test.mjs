import assert from 'node:assert/strict';
import { mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { after, test } from 'node:test';
import { join } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { buildSync } from 'esbuild';

const root = fileURLToPath(new URL('../..', import.meta.url));
mkdirSync(join(root, 'build'), { recursive: true });
const directory = mkdtempSync(join(root, 'build', 'packages-test-'));
after(() => rmSync(directory, { recursive: true, force: true }));
const bundle = buildSync({
  entryPoints: [join(root, 'src/cli/host/packages.ts')],
  bundle: true,
  platform: 'node',
  format: 'esm',
  write: false,
});
const bundlePath = join(directory, 'packages.mjs');
writeFileSync(bundlePath, bundle.outputFiles[0].contents);
const { audioSetup, detectFamily, installedCheck, packagesFor, rows } = await import(pathToFileURL(bundlePath).href);
const setupBundle = buildSync({
  entryPoints: [join(root, 'src/cli/host/setup.ts')],
  bundle: true,
  external: ['yaml'],
  platform: 'node',
  format: 'esm',
  banner: { js: "import { createRequire } from 'node:module'; const require = createRequire(import.meta.url);" },
  write: false,
});
const setupPath = join(directory, 'setup.mjs');
writeFileSync(setupPath, setupBundle.outputFiles[0].contents);
const { audioAction, optionalAudio } = await import(pathToFileURL(setupPath).href);

test('detectFamily maps os-release ID and ID_LIKE to a package family', () => {
  const cases = [
    ['debian13', 'ID=debian\n', 'apt'],
    ['ubuntu2604', 'ID=ubuntu\nID_LIKE=debian\n', 'apt'],
    ['fedora44', 'ID=fedora\n', 'dnf'],
    ['alpine324', 'ID=alpine\n', 'apk'],
    ['omarchy', 'ID=omarchy\nID_LIKE=arch\n', 'pacman'],
    ['rocky10', 'ID=rocky\nID_LIKE="rhel centos fedora"\n', undefined],
    ['gentoo', 'ID=gentoo\n', undefined],
  ];
  for (const [name, osRelease, family] of cases) {
    assert.equal(detectFamily(osRelease), family, name);
  }
});

test('packagesFor maps logical names to distro packages, skipping unavailable cells', () => {
  assert.deepEqual(packagesFor('apt', ['xprop', 'xwininfo']), ['x11-utils']);
  assert.deepEqual(packagesFor('pacman', ['wayland-dev']), ['wayland', 'wayland-protocols']);
  assert.deepEqual(packagesFor('apt', ['linux-headers']), []);
  assert.throws(() => packagesFor('apt', ['no-such-package']), /unknown package name: no-such-package/);
});

test('packagesFor resolves the audio and pipewire names on every family', () => {
  const names = ['opus-dev', 'pulse-dev', 'pulseaudio', 'alsa-pulse', 'pipewire-pulse', 'pipewire-alsa'];
  for (const family of ['apt', 'dnf', 'pacman', 'apk']) {
    for (const name of names) {
      assert.ok(packagesFor(family, [name]).length > 0, `${family} ${name}`);
    }
  }
  assert.deepEqual(packagesFor('apt', ['pipewire-audio']), ['pipewire-audio']);
  assert.deepEqual(packagesFor('dnf', ['pipewire-audio']), []);
});

test('audioSetup reports present, an install, or PipeWire on every family', () => {
  assert.equal(audioSetup('apt', true, true, () => false), 'present');
  assert.equal(audioSetup('apt', true, false, () => false), 'install');
  assert.equal(audioSetup('apt', false, false, (name) => name === 'pipewire-pulse'), 'pipewire');
  assert.equal(audioSetup('dnf', false, false, (name) => name === 'pipewire-pulseaudio'), 'pipewire');
  assert.equal(audioSetup('pacman', false, false, (name) => name === 'pipewire-pulse'), 'pipewire');
  assert.equal(audioSetup('apk', false, false, (name) => name === 'pipewire-pulse'), 'pipewire');
});

test('audioAction decides when install and up touch audio', () => {
  assert.equal(audioAction('ready', 'install', 'install', true), 'install');
  assert.equal(audioAction('ready', 'install', 'up', true), 'none');
  assert.equal(audioAction('needs-build', 'install', 'up', false), 'ask');
  assert.equal(audioAction('ready', 'pipewire', 'install', true), 'skip-pipewire');
  assert.equal(audioAction('needs-packages', 'install', 'up', true), 'install');
  assert.equal(audioAction('needs-build', 'present', 'up', false), 'none');
  assert.equal(audioAction('needs-build', 'unsupported', 'install', true), 'none');
});

const supportedLinux = process.platform === 'linux' && detectFamily(readFileSync('/etc/os-release', 'utf8')) !== undefined;

test('optionalAudio warns instead of throwing when elevation is forbidden', { skip: !supportedLinux || process.getuid?.() === 0 }, async () => {
  const empty = mkdtempSync(join(root, 'build', 'empty-path-'));
  const path = process.env.PATH;
  process.env.PATH = empty;
  try {
    assert.equal(await optionalAudio({ state: 'ready', audio: 'install' }, 'install', { yes: true, json: true }), false);
  } finally {
    if (path === undefined) delete process.env.PATH;
    else process.env.PATH = path;
    rmSync(empty, { recursive: true, force: true });
  }
});

test('installedCheck returns the per-family probe argv', () => {
  assert.deepEqual(installedCheck('apt', 'pulseaudio'), ['dpkg-query', '-W', '-f=${Status}', 'pulseaudio']);
  assert.deepEqual(installedCheck('dnf', 'pulseaudio'), ['rpm', '-q', 'pulseaudio']);
  assert.deepEqual(installedCheck('pacman', 'pulseaudio'), ['pacman', '-Q', 'pulseaudio']);
  assert.deepEqual(installedCheck('apk', 'pulseaudio'), ['apk', 'info', '-e', 'pulseaudio']);
});

test('every packages.tsv row has six non-empty fields and no repeated logical name', () => {
  for (const row of rows()) {
    assert.equal(row.length, 6, row.join(' | '));
    assert.ok(row.every((field) => field !== ''), row.join(' | '));
  }
  const logical = rows().map((row) => row[1]);
  assert.equal(new Set(logical).size, logical.length);
});
