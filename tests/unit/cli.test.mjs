import assert from 'node:assert/strict';
import { spawn, spawnSync } from 'node:child_process';
import { cpSync, existsSync, mkdirSync, mkdtempSync, readdirSync, readFileSync, rmSync, statSync, symlinkSync, writeFileSync } from 'node:fs';
import { createServer } from 'node:net';
import { join, resolve } from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { stripVTControlCharacters } from 'node:util';
import { after, test } from 'node:test';
import { buildSync } from 'esbuild';

const cli = fileURLToPath(new URL('../../dist/cli/relay.mjs', import.meta.url));
const root = fileURLToPath(new URL('../..', import.meta.url));
const directory = mkdtempSync(join(root, '.cli-test-'));
after(() => rmSync(directory, { recursive: true, force: true }));
const bundle = buildSync({
  stdin: {
    contents: "export { commands } from './src/cli/commands.ts'; export { parseCommand } from './src/cli/parser.ts'; export { parseDuration } from './src/cli/client.ts'; export { Session, resolveBackend, startPulse, pulseEnvironment, pulseScript } from './src/cli/host/supervisor.ts'; export { cmdRun, cmdRotate, detachedSupervisorSpawn } from './src/cli/host/session_commands.ts'; export { writePrivateFile, identity } from './src/cli/host/state.ts'; export { formatReady, nextStep } from './src/cli/output.ts'; export { planSetup } from './src/cli/host/setup.ts';",
    resolveDir: root,
  },
  bundle: true,
  external: ['yaml'],
  platform: 'node',
  format: 'esm',
  banner: { js: "import { createRequire } from 'node:module'; const require = createRequire(import.meta.url);" },
  write: false,
});
const bundlePath = join(directory, 'parser.mjs');
writeFileSync(bundlePath, bundle.outputFiles[0].contents);
const { commands, parseCommand, parseDuration, Session, resolveBackend, startPulse, pulseEnvironment, pulseScript, cmdRun, cmdRotate, detachedSupervisorSpawn, writePrivateFile, identity, formatReady, nextStep, planSetup } = await import(pathToFileURL(bundlePath).href);

test('every metadata example parses through the command parser', () => {
  for (const [name, command] of Object.entries(commands)) {
    assert.ok(command.examples.length > 0, name);
    for (const example of command.examples) {
      const argv = [...example.command.matchAll(/"([^"]*)"|'([^']*)'|(\S+)/g)]
        .map(match => match[1] ?? match[2] ?? match[3]);
      assert.equal(argv.shift(), 'screen-relay', example.command);
      assert.equal(parseCommand(argv, {}).command, name, example.command);
    }
  }
});

test('--allow-origin takes exact HTTPS and loopback HTTP origins from the flag or the environment', () => {
  const origins = 'https://app.example.com,https://host.example.net:8443,http://localhost:8081,http://127.0.0.1:3000';
  assert.equal(parseCommand(['up', '--allow-origin', origins], {})['allow-origin'], origins);
  assert.equal(parseCommand(['up'], { SCREEN_RELAY_ALLOW_ORIGIN: origins })['allow-origin'], origins);
  assert.equal(parseCommand(['up'], {})['allow-origin'], undefined);
  for (const value of ['*', 'null', 'https://*.example.com', 'http://app.example.com', 'http://app.example.com:8081',
    'http://localhost:80', 'http://127.0.0.1:80', 'http://LOCALHOST:8081', 'http://localhost.evil:8081',
    'http://localhost:8081/', 'http://localhost:08081', 'http://[::1]:8081', 'https://App.example.com',
    'https://app.example.com/', 'https://app.example.com:443', 'https://app.example.com:65536', 'https://user@app.example.com',
    'https://a.example.com, https://b.example.com', 'https://a.example.com,', Array.from({ length: 17 }, (_, index) => `https://h${index}.example.com`).join(',')]) {
    assert.throws(() => parseCommand(['up', '--allow-origin', value], {}), /Invalid allow-origin/, value);
    assert.throws(() => parseCommand(['up'], { SCREEN_RELAY_ALLOW_ORIGIN: value }), /Invalid SCREEN_RELAY_ALLOW_ORIGIN/, value);
  }
});

test('--encoder and repeated --ice-server take validated values from flags and the environment', () => {
  assert.equal(parseCommand(['up', '--encoder', 'x264'], {}).encoder, 'x264');
  assert.equal(parseCommand(['up'], { SCREEN_RELAY_ENCODER: 'h264_videotoolbox' }).encoder, 'h264_videotoolbox');
  assert.equal(parseCommand(['up'], {}).encoder, undefined);
  for (const value of ['x-264', 'x 264', 'x264!']) {
    assert.throws(() => parseCommand(['up', '--encoder', value], {}), /Invalid encoder/, value);
    assert.throws(() => parseCommand(['up'], { SCREEN_RELAY_ENCODER: value }), /Invalid SCREEN_RELAY_ENCODER/, value);
  }

  const cliServers = ['stun:stun.example.com', 'turn:turn.example.com:3478?transport=tcp'];
  const servers = ['stun:stun.example.com', 'turn:user:pass@turn.example.com:3478?transport=tcp'];
  assert.deepEqual(parseCommand(['up', '--ice-server', cliServers[0], '--ice-server', cliServers[1]], {})['ice-server'], cliServers);
  assert.deepEqual(parseCommand(['up'], { SCREEN_RELAY_ICE_SERVERS: servers.join(' ') })['ice-server'], servers);
  assert.throws(() => parseCommand(['up', '--ice-server', 'turn:u:s3cr3t-turn-pass@turn.example.com:3478?transport=tcp'], {}), (error) => /ICE server credentials cannot be passed in --ice-server/.test(error.message) && !error.message.includes('s3cr3t-turn-pass'));
  assert.throws(() => parseCommand(['up', '--ice-server', 'turn:u:s3cr3t-turn-pass@stun.example.com/path'], {}), (error) => /Invalid ice-server/.test(error.message) && !error.message.includes('s3cr3t-turn-pass'));
  assert.throws(() => parseCommand(['up'], { SCREEN_RELAY_ICE_SERVERS: 'stun:ok.example.com turn:u:s3cr3t-turn-pass@bad.example.com/path' }), (error) => /Invalid SCREEN_RELAY_ICE_SERVERS/.test(error.message) && !error.message.includes('s3cr3t-turn-pass'));
  const nine = Array.from({ length: 9 }, (_, index) => `stun:h${index}.example.com`);
  assert.throws(() => parseCommand(['up', ...nine.flatMap((server) => ['--ice-server', server])], {}), /At most 8 ICE server entries/);
  assert.equal(parseCommand(['up', ...nine.slice(0, 8).flatMap((server) => ['--ice-server', server])], {})['ice-server'].length, 8);
  assert.equal(parseCommand(['up'], { SCREEN_RELAY_ICE_SERVERS: '' })['ice-server'], undefined);
  assert.equal(parseCommand(['up'], { SCREEN_RELAY_ICE_SERVERS: '   ' })['ice-server'], undefined);
  const oversized = Array.from({ length: 8 }, (_, index) => `turn:u:${'a'.repeat(2100)}@h${index}.example.com`);
  assert.throws(() => parseCommand(['up'], { SCREEN_RELAY_ICE_SERVERS: oversized.join(' ') }), /16 KiB limit/);

  const detached = detachedSupervisorSpawn(
    ['up', '-d', '--ice-server', servers[0], `--ice-server=${servers[1]}`, '--port', '8081'],
    { PATH: '/usr/bin', SCREEN_RELAY_ICE_SERVERS: servers.join(' ') },
    join(directory, 'desk', 'ice-servers'),
  );
  assert.deepEqual(detached.args, ['up', '-d', '--port', '8081']);
  assert.equal(detached.env.SCREEN_RELAY_ICE_SERVERS, undefined);
  assert.equal(detached.env.SCREEN_RELAY_ICE_SERVERS_FILE, join(directory, 'desk', 'ice-servers'));
  assert.equal(detached.env.SCREEN_RELAY_READY_FD, '3');
  assert.ok(!JSON.stringify(detached).includes('user:pass'));
  assert.equal(detachedSupervisorSpawn(['up', '-d'], {}, undefined).env.SCREEN_RELAY_ICE_SERVERS_FILE, undefined);
});

test('an empty SCREEN_RELAY_CONFIG is treated as unset', () => {
  assert.equal(parseCommand(['up'], { SCREEN_RELAY_CONFIG: '' }).config, undefined);
});

test('--audio-output, --mic, --audio-background and --no-echo-cancellation take validated values', () => {
  const args = parseCommand(['up', '--audio-output', 'off', '--mic', 'off', '--audio-background', 'pause', '--no-echo-cancellation'], {});
  assert.equal(args['audio-output'], 'off');
  assert.equal(args.mic, 'off');
  assert.equal(args['audio-background'], 'pause');
  assert.equal(args['echo-cancellation'], false);
  assert.throws(() => parseCommand(['up', '--audio-output', 'loud'], {}), /Invalid audio-output.*auto, off/);
  assert.equal(parseCommand(['up'], { SCREEN_RELAY_AUDIO_MIC: 'off' }).mic, 'off');
});

test('link, share, grants, revoke, and rotate parse their options and reject invalid values', () => {
  const link = parseCommand(['link', '--ttl', '12h', '--label', 'owner.1'], {});
  assert.equal(link.command, 'link');
  assert.equal(link.ttl, '12h');
  assert.equal(link.label, 'owner.1');
  for (const ttl of ['0s', '13h', 'bad']) assert.throws(() => parseCommand(['link', '--ttl', ttl], {}), /Invalid ttl/, ttl);
  for (const label of ['bad/name', 'a'.repeat(33)]) assert.throws(() => parseCommand(['link', '--label', label], {}), /Invalid label/, label);

  const share = parseCommand(['share', '--label', 'alice'], {});
  assert.equal(share.command, 'share');
  assert.equal(share.control, false);
  assert.equal(parseCommand(['share', '--control', '--ttl', '15m'], {}).control, true);
  for (const ttl of ['0s', '2h']) assert.throws(() => parseCommand(['share', '--ttl', ttl], {}), /Invalid ttl/, ttl);

  assert.equal(parseCommand(['grants'], {}).command, 'grants');
  assert.equal(parseCommand(['revoke', '2'], {}).id, '2');
  assert.equal(parseCommand(['revoke', '--all'], {}).all, true);
  for (const argv of [['revoke'], ['revoke', '2', '--all'], ['revoke', '0'], ['revoke', 'x']]) {
    assert.throws(() => parseCommand(argv, {}), /grant id|positive integer/i, argv.join(' '));
  }
  assert.equal(parseCommand(['rotate', '--revoke-all'], {}).command, 'rotate');
});

test('macOS attaches with its backend and starts apps without display variables', { skip: process.platform !== 'darwin' }, async () => {
  const platform = Object.getOwnPropertyDescriptor(process, 'platform');
  const keys = ['DISPLAY', 'WAYLAND_DISPLAY', 'XAUTHORITY', 'XDG_STATE_HOME', 'XDG_CONFIG_HOME', 'SCREEN_RELAY_TEST_BACKENDS'];
  const previous = Object.fromEntries(keys.map((key) => [key, process.env[key]]));
  const engine = join(directory, 'relay-engine');
  const stateHome = join(directory, 'state');
  const sessionDir = join(stateHome, 'screen-relay', 'desk');
  let session;
  try {
    Object.defineProperty(process, 'platform', { value: 'darwin' });
    Object.assign(process.env, { DISPLAY: ':9', WAYLAND_DISPLAY: 'wayland-9', XAUTHORITY: '/tmp/auth', XDG_STATE_HOME: stateHome, XDG_CONFIG_HOME: join(directory, 'session-config'), SCREEN_RELAY_TEST_BACKENDS: 'macos' });
    mkdirSync(sessionDir, { recursive: true });
    writeFileSync(engine, `#!/usr/bin/env node
import { createServer } from 'node:http';
import { writeFileSync } from 'node:fs';
if (process.argv.includes('--help')) {
  console.log('Compiled backends: ' + process.env.SCREEN_RELAY_TEST_BACKENDS);
} else if (process.argv.includes('invalid-output')) {
  console.error('Display invalid-output not found; active displays: 77 (1x1 points)');
  process.exitCode = 1;
} else {
  writeFileSync(process.env.SCREEN_RELAY_SESSION + '/engine-invocation.json', JSON.stringify({ args: process.argv.slice(2), env: process.env }));
  const image = Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=', 'base64');
  const port = Number(process.argv[process.argv.indexOf('--port') + 1]);
  createServer((req, res) => {
    if (req.method === 'POST' && req.url === '/grants/owner') { res.writeHead(200, { 'Content-Type': 'application/json' }); res.end(JSON.stringify({ id: '1', scope: 'owner', ticket: 'a'.repeat(64), ticket_expires_in: 600, expires_in: 43200 })); return; }
    if (req.url === '/capabilities') { res.writeHead(200, { 'Content-Type': 'application/json' }); res.end(JSON.stringify({ version: 1 })); return; }
    res.writeHead(200, { 'Content-Type': 'image/png' }); res.end(image);
  }).listen(port, '127.0.0.1', () => console.log(JSON.stringify({ ready: true, pid: process.pid })));
}
`, { mode: 0o755 });

    assert.equal(resolveBackend(undefined), 'macos');
    for (const backend of ['x11', 'wayland']) assert.throws(() => resolveBackend(backend), { reason: 'invalid_input' });
    process.env.SCREEN_RELAY_TEST_BACKENDS = 'x11';
    assert.throws(() => resolveBackend(undefined), { reason: 'missing_dependency' });
    process.env.SCREEN_RELAY_TEST_BACKENDS = 'macos';
    Object.defineProperty(process, 'platform', { value: 'linux' });
    assert.throws(() => resolveBackend('macos'), { reason: 'invalid_input' });
    Object.defineProperty(process, 'platform', { value: 'darwin' });

    const probe = createServer();
    await new Promise((resolve) => probe.listen(0, '127.0.0.1', resolve));
    const port = probe.address().port;
    await new Promise((resolve, reject) => probe.close((error) => error ? reject(error) : resolve()));
    session = new Session({ command: 'up', json: true, name: 'desk', port, desktop: 'xfce', output: '77', resolution: '1280x720', fps: 60, bitrateMin: 1000000, bitrateStart: 8000000, bitrateMax: 40000000, timeout: 5 }, sessionDir);
    const info = await session.start();
    assert.equal(info.viewer, `http://127.0.0.1:${port}/#join=${'a'.repeat(64)}`);
    assert.equal('token' in info, false);
    assert.equal(info.resolution, '1x1');
    assert.equal(session.data.backend, 'macos');
    assert.equal(session.data.desktop, 'none');
    assert.equal(session.data.ownsDisplay, false);
    assert.deepEqual(Object.keys(session.data.components), ['engine']);
    const invocation = JSON.parse(readFileSync(join(sessionDir, 'engine-invocation.json'), 'utf8'));
    assert.deepEqual(invocation.args.slice(-6), ['--backend', 'macos', '--output', '77', '--token-file', join(sessionDir, 'token')]);
    for (const key of ['DISPLAY', 'WAYLAND_DISPLAY', 'XAUTHORITY']) assert.equal(invocation.env[key], undefined);

    process.env.XDG_CONFIG_HOME = join(directory, 'different-config');
    const app = "process.stdout.write(JSON.stringify({ DISPLAY: process.env.DISPLAY, WAYLAND_DISPLAY: process.env.WAYLAND_DISPLAY, XAUTHORITY: process.env.XAUTHORITY, SCREEN_RELAY_SESSION: process.env.SCREEN_RELAY_SESSION, XDG_CONFIG_HOME: process.env.XDG_CONFIG_HOME }))";
    assert.equal(await cmdRun({ command: 'run', json: true, name: 'desk', app: process.execPath, args: ['-e', app] }), 0);
    const appEnv = JSON.parse(readFileSync(join(sessionDir, 'apps.log'), 'utf8'));
    assert.deepEqual(appEnv, { SCREEN_RELAY_SESSION: sessionDir, XDG_CONFIG_HOME: join(directory, 'session-config') });
    await session.cleanup();
    session = undefined;

    const badDir = join(stateHome, 'screen-relay', 'bad');
    mkdirSync(badDir, { recursive: true });
    session = new Session({ command: 'up', json: true, name: 'bad', port, output: 'invalid-output', resolution: '1280x720', fps: 60, bitrateMin: 1000000, bitrateStart: 8000000, bitrateMax: 40000000, timeout: 5 }, badDir);
    await assert.rejects(session.start(), { reason: 'component_failed', message: /Display invalid-output not found; active displays: 77/ });
  } finally {
    if (session) await session.cleanup();
    rmSync(engine, { force: true });
    if (platform) Object.defineProperty(process, 'platform', platform);
    for (const key of keys) {
      if (previous[key] === undefined) delete process.env[key];
      else process.env[key] = previous[key];
    }
  }
});

test('up forwards the encoder and every ICE server to the engine', async () => {
  const platform = Object.getOwnPropertyDescriptor(process, 'platform');
  const keys = ['DISPLAY', 'WAYLAND_DISPLAY', 'XAUTHORITY', 'XDG_STATE_HOME', 'XDG_CONFIG_HOME', 'SCREEN_RELAY_ENCODER', 'SCREEN_RELAY_ICE_SERVERS'];
  const previous = Object.fromEntries(keys.map((key) => [key, process.env[key]]));
  const engine = join(directory, 'relay-engine');
  const sessionDir = join(directory, 'encode-session');
  mkdirSync(sessionDir, { recursive: true });
  writeFileSync(engine, `#!/usr/bin/env node
import { createServer } from 'node:http';
import { writeFileSync } from 'node:fs';
if (process.argv.includes('--help')) {
  console.log('Compiled backends: macos');
} else {
  writeFileSync(process.env.SCREEN_RELAY_SESSION + '/engine-invocation.json', JSON.stringify({ args: process.argv.slice(2) }));
  const image = Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=', 'base64');
  const port = Number(process.argv[process.argv.indexOf('--port') + 1]);
  createServer((req, res) => {
    if (req.method === 'POST' && req.url === '/grants/owner') { res.writeHead(200, { 'Content-Type': 'application/json' }); res.end(JSON.stringify({ id: '1', scope: 'owner', ticket: 'a'.repeat(64), ticket_expires_in: 600, expires_in: 43200 })); return; }
    if (req.url === '/capabilities') { res.writeHead(200, { 'Content-Type': 'application/json' }); res.end(JSON.stringify({ version: 1 })); return; }
    res.writeHead(200, { 'Content-Type': 'image/png' }); res.end(image);
  }).listen(port, '127.0.0.1', () => console.log(JSON.stringify({ ready: true, pid: process.pid })));
}
`, { mode: 0o755 });
  let session;
  try {
    Object.defineProperty(process, 'platform', { value: 'darwin' });
    Object.assign(process.env, { XDG_STATE_HOME: join(directory, 'encode-state'), XDG_CONFIG_HOME: join(directory, 'encode-config') });
    for (const key of ['DISPLAY', 'WAYLAND_DISPLAY', 'XAUTHORITY', 'SCREEN_RELAY_ENCODER', 'SCREEN_RELAY_ICE_SERVERS']) delete process.env[key];
    const probe = createServer();
    await new Promise((resolve) => probe.listen(0, '127.0.0.1', resolve));
    const port = probe.address().port;
    await new Promise((resolve, reject) => probe.close((error) => error ? reject(error) : resolve()));
    const servers = ['stun:stun.example.com', 'turns:user:pass@turn.example.com:5349?transport=tcp'];
    session = new Session({ command: 'up', json: true, name: 'encode', port, resolution: '1280x720', fps: 60, bitrateMin: 1000000, bitrateStart: 8000000, bitrateMax: 40000000, timeout: 5, encoder: 'x264', 'ice-server': servers }, sessionDir);
    const info = await session.start();
    assert.equal(info.viewer, `http://127.0.0.1:${port}/#join=${'a'.repeat(64)}`);
    assert.equal('token' in info, false);
    const { args } = JSON.parse(readFileSync(join(sessionDir, 'engine-invocation.json'), 'utf8'));
    const encoder = args.indexOf('--encoder');
    assert.deepEqual(args.slice(encoder, encoder + 2), ['--encoder', 'x264']);
    assert.ok(!args.includes('--ice-server'));
    assert.ok(!args.some((value) => value.includes('user:pass')));
    const iceFileFlag = args.indexOf('--ice-servers-file');
    assert.ok(iceFileFlag >= 0);
    const iceFilePath = args[iceFileFlag + 1];
    assert.equal(readFileSync(iceFilePath, 'utf8'), `${servers.join('\n')}\n`);
    if (process.platform !== 'win32') assert.equal(statSync(iceFilePath).mode & 0o777, 0o600);
    await session.cleanup();
    session = undefined;
    assert.equal(existsSync(iceFilePath), false);

    writePrivateFile(iceFilePath, `${servers.join('\n')}\n`);
    session = new Session({ command: 'up', json: true, name: 'encode', port, resolution: '1280x720', fps: 60, bitrateMin: 1000000, bitrateStart: 8000000, bitrateMax: 40000000, timeout: 5, 'ice-servers-file': iceFilePath }, sessionDir);
    await session.start();
    const prepared = JSON.parse(readFileSync(join(sessionDir, 'engine-invocation.json'), 'utf8')).args;
    assert.equal(prepared[prepared.indexOf('--ice-servers-file') + 1], iceFilePath);
    assert.ok(!prepared.some((value) => value.includes('user:pass')));
    assert.equal(readFileSync(iceFilePath, 'utf8'), `${servers.join('\n')}\n`);
    await session.cleanup();
    session = undefined;
    assert.equal(existsSync(iceFilePath), false);
  } finally {
    if (session) await session.cleanup();
    rmSync(engine, { force: true });
    if (platform) Object.defineProperty(process, 'platform', platform);
    for (const key of keys) {
      if (previous[key] === undefined) delete process.env[key];
      else process.env[key] = previous[key];
    }
  }
});

test('up mints a one-time owner link unless --no-link is passed', async () => {
  const platform = Object.getOwnPropertyDescriptor(process, 'platform');
  const keys = ['DISPLAY', 'WAYLAND_DISPLAY', 'XAUTHORITY', 'XDG_STATE_HOME', 'XDG_CONFIG_HOME', 'SCREEN_RELAY_TEST_BACKENDS'];
  const previous = Object.fromEntries(keys.map((key) => [key, process.env[key]]));
  const engine = join(directory, 'relay-engine');
  const stateHome = join(directory, 'link-state');
  mkdirSync(stateHome, { recursive: true });
  let session;
  writeFileSync(engine, `#!/usr/bin/env node
import { createServer } from 'node:http';
import { appendFileSync } from 'node:fs';
if (process.argv.includes('--help')) {
  console.log('Compiled backends: macos');
} else {
  const image = Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=', 'base64');
  const port = Number(process.argv[process.argv.indexOf('--port') + 1]);
  createServer((req, res) => {
    appendFileSync(process.env.SCREEN_RELAY_SESSION + '/requests.log', req.method + ' ' + req.url + '\\n');
    if (req.method === 'POST' && req.url === '/grants/owner') { res.writeHead(200, { 'Content-Type': 'application/json' }); res.end(JSON.stringify({ id: '1', scope: 'owner', ticket: 'a'.repeat(64), ticket_expires_in: 600, expires_in: 43200 })); return; }
    if (req.url === '/capabilities') { res.writeHead(200, { 'Content-Type': 'application/json' }); res.end(JSON.stringify({ version: 1 })); return; }
    res.writeHead(200, { 'Content-Type': 'image/png' }); res.end(image);
  }).listen(port, '127.0.0.1', () => console.log(JSON.stringify({ ready: true, pid: process.pid })));
}
`, { mode: 0o755 });
  try {
    Object.defineProperty(process, 'platform', { value: 'darwin' });
    Object.assign(process.env, { XDG_STATE_HOME: stateHome, XDG_CONFIG_HOME: join(directory, 'link-config'), SCREEN_RELAY_TEST_BACKENDS: 'macos' });
    for (const key of ['DISPLAY', 'WAYLAND_DISPLAY', 'XAUTHORITY']) delete process.env[key];
    const linkedDir = join(stateHome, 'screen-relay', 'linked');
    mkdirSync(linkedDir, { recursive: true });
    session = new Session({ command: 'up', json: true, name: 'linked', port: await freePort(), public: 'https://desk.example.com',
      resolution: '1280x720', fps: 60, bitrateMin: 1000000, bitrateStart: 8000000, bitrateMax: 40000000, timeout: 5 }, linkedDir);
    const linked = await session.start();
    assert.equal(linked.viewer, `https://desk.example.com/#join=${'a'.repeat(64)}`);
    assert.equal('token' in linked, false);
    assert.equal(readFileSync(join(linkedDir, 'requests.log'), 'utf8').split('\n').filter((line) => line === 'POST /grants/owner').length, 1);
    await session.cleanup();
    session = undefined;

    const bareDir = join(stateHome, 'screen-relay', 'bare');
    mkdirSync(bareDir, { recursive: true });
    session = new Session({ command: 'up', json: true, name: 'bare', port: await freePort(), public: 'https://desk.example.com', 'no-link': true,
      resolution: '1280x720', fps: 60, bitrateMin: 1000000, bitrateStart: 8000000, bitrateMax: 40000000, timeout: 5 }, bareDir);
    const bare = await session.start();
    assert.equal(bare.viewer, 'https://desk.example.com');
    assert.equal('token' in bare, false);
    assert.ok(!readFileSync(join(bareDir, 'requests.log'), 'utf8').split('\n').includes('POST /grants/owner'));
  } finally {
    if (session) await session.cleanup();
    rmSync(engine, { force: true });
    if (platform) Object.defineProperty(process, 'platform', platform);
    for (const key of keys) {
      if (previous[key] === undefined) delete process.env[key];
      else process.env[key] = previous[key];
    }
  }
});

test('a private session file replaces a symlink at its path instead of writing through it', { skip: process.platform === 'win32' }, () => {
  const target = join(directory, 'symlink-target.txt');
  writeFileSync(target, 'keep');
  const path = join(directory, 'symlink-ice-servers');
  symlinkSync(target, path);
  writePrivateFile(path, 'turn:user:pass@turn.example.com:3478\n');
  assert.equal(readFileSync(target, 'utf8'), 'keep');
  assert.equal(readFileSync(path, 'utf8'), 'turn:user:pass@turn.example.com:3478\n');
  assert.equal(statSync(path).mode & 0o777, 0o600);
  rmSync(path, { force: true });
  rmSync(target, { force: true });
});

test('down removes a private ICE server file left in the session directory', () => {
  const state = join(directory, 'down-state');
  const sessionDir = join(state, 'screen-relay', 'desk');
  mkdirSync(sessionDir, { recursive: true, mode: 0o700 });
  const file = join(sessionDir, 'ice-servers');
  writeFileSync(file, 'turn:user:pass@turn.example.com:3478\n', { mode: 0o600 });
  const result = spawnSync(process.execPath, [cli, 'down', '--name', 'desk', '--json'], {
    encoding: 'utf8', timeout: 15000, env: { ...process.env, XDG_STATE_HOME: state },
  });
  assert.ifError(result.error);
  assert.equal(result.status, 0, result.stderr);
  assert.equal(existsSync(file), false);
});

test('--public keeps the engine on loopback unless a bind address is supplied', { skip: process.platform !== 'linux' }, async () => {
  const engine = join(directory, 'relay-engine');
  writeFileSync(engine, `#!/usr/bin/env node
import { createServer } from 'node:http';
import { readFileSync } from 'node:fs';

if (process.argv.includes('--help')) {
  console.log('Compiled backends: x11');
} else {
  const option = (name) => process.argv[process.argv.indexOf(name) + 1];
  const token = readFileSync(option('--token-file'), 'utf8').trim();
  const image = Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=', 'base64');
  const listener = createServer((req, res) => {
    if (req.headers.authorization !== 'Bearer ' + token) { res.writeHead(401).end(); return; }
    if (req.method === 'POST' && req.url === '/grants/owner') {
      res.writeHead(200, { 'Content-Type': 'application/json' }).end(JSON.stringify({
        id: '1', scope: 'owner', ticket: 'a'.repeat(64), ticket_expires_in: 600, expires_in: 43200,
      }));
      return;
    }
    res.writeHead(200, { 'Content-Type': 'image/png' }).end(image);
  });
  listener.listen(Number(option('--port')), option('--bind'), () => {
    console.log(JSON.stringify({ ready: true, pid: process.pid, bind: listener.address().address }));
  });
}
`, { mode: 0o755 });
  try {
    for (const [bind, expected] of [[undefined, '127.0.0.1'], ['127.0.0.1', '127.0.0.1'], ['0.0.0.0', '0.0.0.0']]) {
      const probe = createServer();
      await new Promise((resolve) => probe.listen(0, '127.0.0.1', resolve));
      const port = probe.address().port;
      await new Promise((resolve, reject) => probe.close((error) => error ? reject(error) : resolve()));
      const sessionDir = mkdtempSync(join(directory, 'proxy-'));
      const session = new Session({ command: 'up', json: true, name: 'proxy', port, bind,
        backend: 'x11', display: ':77', desktop: 'none', public: 'https://desk.example.com',
        resolution: '1280x720', fps: 60, bitrateMin: 1000000, bitrateStart: 8000000, bitrateMax: 40000000, timeout: 5 }, sessionDir);
      try {
        const info = await session.start();
        assert.equal(info.bind, expected);
        const started = JSON.parse(readFileSync(join(sessionDir, 'engine.log'), 'utf8').trim());
        assert.equal(started.bind, expected);
        assert.equal(info.url, 'https://desk.example.com');
        assert.equal((await fetch(`http://127.0.0.1:${port}/screenshot.png`)).status, 401);
      } finally {
        await session.cleanup();
      }
    }
  } finally {
    rmSync(engine, { force: true });
  }
});

test('startup output points a public direct TLS session at --bind when it stays on loopback', () => {
  const base = { name: 'desk', viewer: 'https://desk.example.com/#token=abc', logs: '/tmp/desk', url: 'https://desk.example.com', port: 8080, public: true };
  const tls = { 'tls-cert': 'cert.pem' };
  const loopback = formatReady({ ...base, bind: '127.0.0.1' }, tls);
  assert.ok(loopback.includes('127.0.0.1:8080; pass --bind <ADDR> to accept remote clients'));
  assert.ok(!loopback.includes('TLS proxy'));
  assert.ok(!formatReady({ ...base, bind: '0.0.0.0' }, tls).includes('pass --bind'));
  const proxy = formatReady({ ...base, bind: '127.0.0.1' }, {});
  assert.ok(proxy.includes('Forward https://desk.example.com to http://127.0.0.1:8080'));
  assert.ok(!proxy.includes('pass --bind'));
  assert.ok(!formatReady({ ...base, public: false, url: 'http://127.0.0.1:8080', bind: '127.0.0.1' }, {}).includes('Listening'));
  assert.ok(formatReady({ ...base, public: false, url: 'http://0.0.0.0:8080', bind: '0.0.0.0' }, {}).includes('use a loopback port publish or SSH tunnel'));
});

test('styled hints preserve printable arguments and never suggest a different path', () => {
  const tty = Object.getOwnPropertyDescriptor(process.stderr, 'isTTY');
  const previous = Object.fromEntries(['TERM', 'FORCE_COLOR', 'NO_COLOR'].map(key => [key, process.env[key]]));
  try {
    Object.defineProperty(process.stderr, 'isTTY', { value: true, configurable: true });
    process.env.TERM = 'xterm';
    process.env.FORCE_COLOR = '1';
    delete process.env.NO_COLOR;
    const command = "screen-relay screenshot --token-file 'my token'";
    const styled = nextStep('Check\nthe screen', command);
    const plain = stripVTControlCharacters(styled);
    assert.notEqual(styled, plain);
    assert.equal(plain, `\n  Check the screen:\n    ${command}`);
    const omitted = nextStep('Check the screen', command.replace('my token', 'my\ttoken'));
    assert.match(omitted, /Command omitted/);
    assert.ok(!omitted.includes('screen-relay screenshot'));
  } finally {
    if (tty) Object.defineProperty(process.stderr, 'isTTY', tty);
    else delete process.stderr.isTTY;
    for (const [key, value] of Object.entries(previous)) {
      if (value === undefined) delete process.env[key]; else process.env[key] = value;
    }
  }
});

test('--json failures write one JSON line to stderr and nothing to stdout', () => {
  for (const [argv, exit] of [
    [['frob'], 2],
    [['click', '2', '0.5'], 2],
    [['status', '--url', 'http://127.0.0.1:1'], 1],
  ]) {
    const result = spawnSync(process.execPath, [cli, ...argv, '--json'], {
      encoding: 'utf8',
      timeout: 15000,
      env: { ...process.env, SCREEN_RELAY_URL: '', SCREEN_RELAY_TOKEN_FILE: '' },
    });
    assert.ifError(result.error);
    assert.equal(result.status, exit, `${argv.join(' ')}: ${result.stderr}`);
    assert.equal(result.stdout, '');
    assert.match(result.stderr, /^[^\r\n]+\n$/);
    const error = JSON.parse(result.stderr);
    assert.ok(['error', 'action_required'].includes(error.status));
    assert.match(error.reason, /^[a-z][a-z0-9_]*$/);
    assert.equal(typeof error.message, 'string');
    assert.ok(error.message.length > 0);
  }
});

test('invalid URL diagnostics redact credentials and query strings', () => {
  for (const [url, safe] of [
    ['https://user:abc@def@[?token=secret', 'https:'],
    ['https://user:abc def@[', 'https:'],
    ['https://user:abc@example.com/path?token=secret', 'https://example.com/path'],
  ]) {
    const result = spawnSync(process.execPath, [cli, 'status', '--url', url], {
      encoding: 'utf8',
      timeout: 15000,
    });
    assert.ifError(result.error);
    assert.equal(result.status, 2);
    assert.doesNotMatch(result.stderr, /user|abc|def|secret/);
    assert.ok(result.stderr.includes(`Invalid server URL: ${safe}`));
  }
});

test('invalid URL recovery is a sentence in human mode and has no next command in --json', () => {
  const env = { ...process.env, SCREEN_RELAY_URL: '', SCREEN_RELAY_TOKEN_FILE: '' };
  const json = spawnSync(process.execPath, [cli, 'status', '--url', 'ftp://example.com', '--json'], { encoding: 'utf8', timeout: 15000, env });
  assert.ifError(json.error);
  assert.equal(json.status, 2);
  assert.equal(JSON.parse(json.stderr).next, undefined);
  const human = spawnSync(process.execPath, [cli, 'status', '--url', 'ftp://example.com'], { encoding: 'utf8', timeout: 15000, env });
  assert.ifError(human.error);
  assert.equal(human.status, 2);
  assert.match(human.stderr, /\n {2}Use an HTTPS origin or a local address:\n {4}Pass --url https:\/\/desktop\.example\.com or --url http:\/\/127\.0\.0\.1:8080\.\n$/);
});

test('up and install refuse to install system packages without a terminal unless --yes is passed', { skip: process.platform !== 'linux' && process.platform !== 'darwin' }, () => {
  const empty = join(directory, 'no-tools');
  mkdirSync(empty, { recursive: true });
  const env = { ...process.env, PATH: empty, XDG_DATA_HOME: join(directory, 'data'), XDG_STATE_HOME: join(directory, 'setup-state'), XDG_CONFIG_HOME: join(directory, 'setup-config'), SCREEN_RELAY_AGENT: '1' };
  delete env.SCREEN_RELAY_BACKEND;
  const flag = process.platform === 'darwin' ? '' : ' --backend x11';
  for (const argv of [['up', '-d', '--json'], ['install', '--json']]) {
    const result = spawnSync(process.execPath, [cli, ...argv], { encoding: 'utf8', timeout: 15000, env });
    assert.ifError(result.error);
    assert.equal(result.status, 2, result.stderr);
    assert.equal(result.stdout, '');
    const failure = JSON.parse(result.stderr);
    assert.equal(failure.reason, 'missing_input');
    assert.equal(failure.next[0].command, `screen-relay install${flag} --yes`);
  }
});

test('setup installs the XFCE packages only when the requested X11 session uses XFCE', { skip: process.platform !== 'linux' && process.platform !== 'darwin' }, () => {
  const engine = join(directory, 'relay-engine');
  writeFileSync(engine, "#!/bin/sh\necho 'Compiled backends: x11'\n", { mode: 0o755 });
  cpSync(join(root, 'packages.tsv'), join(directory, 'packages.tsv'));
  try {
    assert.deepEqual(planSetup({ backends: ['wayland'] }).groups, ['core', 'x11', 'wayland']);
    assert.deepEqual(planSetup({ backends: ['android'] }).groups, ['core', 'x11', 'android']);
    assert.deepEqual(planSetup({ backends: ['x11', 'wayland'], desktop: 'none' }).groups, ['core', 'x11', 'wayland']);
    assert.deepEqual(planSetup({ backends: ['x11', 'wayland'] }).groups, ['core', 'x11', 'wayland', 'xfce']);
  } finally {
    rmSync(engine, { force: true });
  }
});

test('install reports a failed build as one JSON error, takes over a setup lock nobody holds, builds once when two run together, and leaves other files alone', { skip: process.platform !== 'linux' && process.platform !== 'darwin', timeout: 120000 }, async () => {
  const tools = join(directory, 'fake-tools');
  mkdirSync(tools, { recursive: true });
  writeFileSync(join(tools, 'make'), `#!/bin/sh
dir=.; backends=; target=
while [ $# -gt 0 ]; do
  case "$1" in -C) dir=$2; shift ;; BACKENDS=*) backends=\${1#BACKENDS=} ;; -*) ;; *) target=$1 ;; esac
  shift
done
[ "$target" = deps ] && exit 0
[ -z "$FAKE_MAKE_FAIL" ] || { echo 'fake compiler error'; exit 2; }
sleep "\${FAKE_MAKE_SLEEP:-0}"
printf '#!/bin/sh\\necho "Compiled backends: %s"\\n' "$(echo "$backends" | sed 's/ /, /g')" > "$dir/relay-engine"
chmod +x "$dir/relay-engine"
`, { mode: 0o755 });
  for (const program of ['setpriv', 'Xvfb', 'xauth']) writeFileSync(join(tools, program), '#!/bin/sh\n', { mode: 0o755 });
  const data = join(directory, 'install-data');
  const engines = join(data, 'screen-relay', 'engine');
  mkdirSync(join(engines, '9.9.9'), { recursive: true });
  writeFileSync(join(engines, '9.9.9', 'relay-engine'), 'old');
  writeFileSync(join(engines, 'notes.txt'), 'keep');
  const env = { ...process.env, PATH: `${tools}:/bin:/usr/bin`, XDG_DATA_HOME: data, XDG_CONFIG_HOME: join(directory, 'install-config'), SCREEN_RELAY_AGENT: '1' };
  for (const key of ['SCREEN_RELAY_BACKEND', 'SCREEN_RELAY_DESKTOP', 'SCREEN_RELAY_CONFIG']) delete env[key];
  const argv = [cli, 'install', '--json', ...(process.platform === 'darwin' ? [] : ['--backend', 'x11', '--desktop', 'none'])];
  const install = (extra = {}) => new Promise((resolve) => {
    const child = spawn(process.execPath, argv, { env: { ...env, ...extra } });
    let stdout = '';
    let stderr = '';
    child.stdout.on('data', (chunk) => { stdout += chunk; });
    child.stderr.on('data', (chunk) => { stderr += chunk; });
    child.on('close', (status) => resolve({ status, stdout, stderr }));
  });

  for (const abandoned of ['', JSON.stringify({ pid: process.pid, start: 'an earlier process' })]) {
    writeFileSync(join(data, 'screen-relay', 'setup.lock'), abandoned);
    const failed = await install({ FAKE_MAKE_FAIL: '1' });
    assert.equal(failed.status, 1, failed.stderr);
    assert.equal(failed.stdout, '');
    const failure = JSON.parse(failed.stderr);
    assert.equal(failure.reason, 'missing_dependency');
    assert.match(failure.data.log, /fake compiler error/);
  }

  const both = await Promise.all([install({ FAKE_MAKE_SLEEP: '1' }), install({ FAKE_MAKE_SLEEP: '1' })]);
  for (const result of both) assert.deepEqual([result.status, result.stderr], [0, '']);
  assert.deepEqual(both.map((result) => JSON.parse(result.stdout).outcome).sort(), ['installed', 'unchanged']);
  const { version } = JSON.parse(readFileSync(join(root, 'package.json'), 'utf8'));
  assert.deepEqual(readdirSync(engines).sort(), ['9.9.9', version, 'notes.txt'].sort());
  assert.equal(readFileSync(join(engines, 'notes.txt'), 'utf8'), 'keep');
  assert.equal(readFileSync(join(engines, '9.9.9', 'relay-engine'), 'utf8'), 'old');
  assert.equal(existsSync(join(data, 'screen-relay', 'setup.lock')), false);
});

test('a skill name used as the skills action points at its get command', () => {
  const env = { ...process.env, SCREEN_RELAY_AGENT: '0', SCREEN_RELAY_URL: '', SCREEN_RELAY_TOKEN_FILE: '' };
  const human = spawnSync(process.execPath, [cli, 'skills', 'core'], { encoding: 'utf8', timeout: 15000, env });
  assert.ifError(human.error);
  assert.equal(human.status, 2);
  assert.match(human.stderr, /relay skills get core/);
  const json = spawnSync(process.execPath, [cli, 'skills', 'core', '--json'], { encoding: 'utf8', timeout: 15000, env });
  assert.ifError(json.error);
  assert.equal(json.status, 2);
  assert.deepEqual(JSON.parse(json.stderr).next, [{ command: 'screen-relay skills get core', argv: ['screen-relay', 'skills', 'get', 'core'] }]);
});

const help = (value, argv = ['--help']) => spawnSync(process.execPath, [cli, ...argv], {
  encoding: 'utf8',
  timeout: 15000,
  env: { ...process.env, SCREEN_RELAY_AGENT: value },
});

test('human help is piped plain text with the command hint', () => {
  for (const argv of [['--help'], ['click', '--help'], ['skills', '--help']]) {
    const result = help('0', argv);
    assert.ifError(result.error);
    assert.equal(result.status, 0);
    assert.doesNotMatch(result.stdout, /\u001b\[/);
    assert.doesNotMatch(result.stdout, /Start here \(for AI agents\):/);
  }
  const root = help('0');
  assert.match(root.stdout, /^screen-relay \d+\.\d+\.\d+\n\n▲ screen-relay \[options\] <command>\n\nFor command help, run `screen-relay <command> --help`\n\nHost commands \(run on the Linux, macOS, or Windows machine that shows the desktop\):\n\n {4}up /);
  const click = help('0', ['click', '--help']);
  assert.match(click.stdout, /^click\n\n▲ screen-relay click <x> <y> \[options\]\n\nClick at screen coordinates\nRuns on the host, or on another machine with --url and a token file\.\n\nOptions:\n\n {4}--button <BUTTON> +Select the mouse button\. Values: left, middle, right \[default: left\]\n/);
  assert.match(click.stdout, /– Click the center\n\n {2}\$ screen-relay click 0\.5 0\.5\n\n$/);
});

test('human help lists up under the host section and click under the client section', () => {
  const result = help('0');
  assert.ifError(result.error);
  assert.equal(result.status, 0);
  const vm = result.stdout.slice(result.stdout.indexOf('Host commands'), result.stdout.indexOf('Client commands'));
  assert.match(vm, /^ {4}up /m);
  assert.doesNotMatch(vm, /^ {4}click /m);
  const client = result.stdout.slice(result.stdout.indexOf('Client commands'), result.stdout.indexOf('Other commands'));
  assert.match(client, /^ {4}click /m);
  assert.doesNotMatch(client, /^ {4}up /m);
});

test('human help shows command notes before the examples', () => {
  const result = help('0', ['up', '--help']);
  assert.ifError(result.error);
  assert.equal(result.status, 0);
  assert.match(result.stdout, /\n\nNotes:\n\n {4}Without --detach, Ctrl\+C stops the session\.\n/);
  assert.ok(result.stdout.indexOf('Notes:') < result.stdout.indexOf('Examples:'));
});

test('SCREEN_RELAY_AGENT=1 help keeps the agent block as plain text', () => {
  const result = help('1');
  assert.ifError(result.error);
  assert.equal(result.status, 0);
  assert.match(result.stdout, /Start here \(for AI agents\):/);
  assert.doesNotMatch(result.stdout, /For command help, run/);
  assert.doesNotMatch(result.stdout, /\u001b\[/);
});

test('agent detection changes help only', () => {
  const run = (value) => spawnSync(process.execPath, [cli, 'status', '--url', 'ftp://example.com'], {
    encoding: 'utf8',
    timeout: 15000,
    env: { ...process.env, SCREEN_RELAY_AGENT: value, SCREEN_RELAY_URL: '', SCREEN_RELAY_TOKEN_FILE: '' },
  });
  const off = run('0');
  const on = run('1');
  assert.ifError(off.error);
  assert.ifError(on.error);
  assert.equal(on.status, off.status);
  assert.equal(on.stdout, off.stdout);
  assert.equal(on.stderr, off.stderr);
});

test('piped help and errors contain no ANSI escape codes', () => {
  for (const argv of [['--help'], ['click', '--help'], ['status', '--url', 'https://user:x y@[']]) {
    const result = spawnSync(process.execPath, [cli, ...argv], {
      encoding: 'utf8',
      timeout: 15000,
      env: { ...process.env, SCREEN_RELAY_AGENT: '0' },
    });
    assert.ifError(result.error);
    assert.doesNotMatch(result.stdout + result.stderr, /\u001b\[/);
  }
});

function writeFakePulseAudio(bin) {
  writeFileSync(join(bin, 'pulseaudio'), `#!/usr/bin/env node
import { createServer } from 'node:net';
import { readFileSync } from 'node:fs';
const file = process.argv[process.argv.indexOf('-F') + 1];
const line = readFileSync(file, 'utf8').split('\\n').find((entry) => entry.includes('module-native-protocol-unix'));
const socket = /socket=(\\S+)/.exec(line)[1];
createServer(() => {}).listen(socket);
`, { mode: 0o755 });
}

test('startPulse waits for the native socket and fails when pulseaudio exits', { skip: process.platform !== 'linux' }, async () => {
  const environment = pulseEnvironment('/tmp/relay-audio');
  assert.equal(environment.PULSE_SERVER, 'unix:/tmp/relay-audio/native');
  assert.equal(environment.PULSE_SINK, 'relay_speaker');
  assert.equal(environment.PULSE_SOURCE, 'relay_mic');
  assert.equal(environment.PULSE_COOKIE, '/tmp/relay-audio/cookie');
  assert.equal(environment.ALSA_CONFIG_PATH, existsSync('/usr/share/alsa/alsa.conf')
    ? '/usr/share/alsa/alsa.conf:/tmp/relay-audio/asound.conf'
    : '/tmp/relay-audio/asound.conf');

  const bin = mkdtempSync(join(directory, 'pulse-bin-'));
  const pulseaudio = join(bin, 'pulseaudio');
  const previousPath = process.env.PATH;
  process.env.PATH = `${bin}:${previousPath}`;
  const start = (command, options) => spawn(command[0], command.slice(1), options);
  const first = join(directory, 'pulse-first');
  mkdirSync(first, { mode: 0o700 });
  try {
    writeFakePulseAudio(bin);
    const child = await startPulse(start, first);
    assert.equal(child.exitCode, null);
    assert.equal(statSync(join(first, 'native')).isSocket(), true);
    assert.equal(readFileSync(join(first, 'pulse.pa'), 'utf8'), pulseScript(first));
    child.kill('SIGTERM');
    await new Promise((resolve) => child.once('exit', resolve));

    writeFileSync(pulseaudio, '#!/usr/bin/env node\nprocess.exit(1);\n', { mode: 0o755 });
    mkdirSync(join(directory, 'pulse-second'), { mode: 0o700 });
    await assert.rejects(startPulse(start, join(directory, 'pulse-second')), (error) => error.reason === 'component_failed' && error.data.component === 'audio');
  } finally {
    process.env.PATH = previousPath;
    rmSync(bin, { recursive: true, force: true });
  }
});

function writeFakeX11Engine() {
  writeFileSync(join(directory, 'relay-engine'), `#!/usr/bin/env node
import { createServer } from 'node:http';
import { writeFileSync } from 'node:fs';
if (process.argv.includes('--help')) {
  console.log('Compiled backends: x11');
} else {
  writeFileSync(process.env.SCREEN_RELAY_SESSION + '/engine-invocation.json', JSON.stringify({ args: process.argv.slice(2) }));
  const image = Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=', 'base64');
  const port = Number(process.argv[process.argv.indexOf('--port') + 1]);
  createServer((req, res) => {
    if (req.method === 'POST' && req.url === '/grants/owner') { res.writeHead(200, { 'Content-Type': 'application/json' }); res.end(JSON.stringify({ id: '1', scope: 'owner', ticket: 'a'.repeat(64), ticket_expires_in: 600, expires_in: 43200 })); return; }
    if (req.url === '/capabilities') { res.writeHead(200, { 'Content-Type': 'application/json' }); res.end(JSON.stringify({ version: 1 })); return; }
    res.writeHead(200, { 'Content-Type': 'image/png' }); res.end(image);
  }).listen(port, '127.0.0.1', () => console.log(JSON.stringify({ ready: true, pid: process.pid })));
}
`, { mode: 0o755 });
}

function writeFakeXvfb(bin) {
  writeFileSync(join(bin, 'Xvfb'), `#!/usr/bin/env node
import { existsSync, writeFileSync } from 'node:fs';
const server = process.env.PULSE_SERVER ?? '';
writeFileSync(process.env.SCREEN_RELAY_SESSION + '/xvfb-socket.json', JSON.stringify({ server, exists: server.startsWith('unix:') && existsSync(server.slice(5)) }));
writeFileSync(process.env.SCREEN_RELAY_SESSION + '/xvfb-env.json', JSON.stringify(process.env));
writeFileSync(3, '77\\n');
setInterval(() => {}, 1000);
`, { mode: 0o755 });
  writeFileSync(join(bin, 'xauth'), '#!/bin/sh\nexit 0\n', { mode: 0o755 });
}

async function freePort() {
  const probe = createServer();
  await new Promise((resolve) => probe.listen(0, '127.0.0.1', resolve));
  const port = probe.address().port;
  await new Promise((resolve, reject) => probe.close((error) => error ? reject(error) : resolve()));
  return port;
}

test('a managed silent session keeps host audio out of the desktop and saves an isolated environment', { skip: process.platform !== 'linux' }, async () => {
  const keys = ['PULSE_SERVER', 'PULSE_COOKIE', 'ALSA_CONFIG_PATH'];
  const previous = Object.fromEntries(keys.map((key) => [key, process.env[key]]));
  const previousPath = process.env.PATH;
  const bin = mkdtempSync(join(directory, 'silent-bin-'));
  const sessionDir = mkdtempSync(join(directory, 'silent-audio-'));
  const created = [];
  let session;
  try {
    writeFakeX11Engine();
    writeFakeXvfb(bin);
    process.env.PATH = `${bin}:${previousPath}`;
    Object.assign(process.env, { PULSE_SERVER: 'unix:/host/pulse/native', PULSE_COOKIE: '/host/cookie', ALSA_CONFIG_PATH: '/host/asound.conf' });
    session = new Session({ command: 'up', json: true, name: 'silent', port: await freePort(), backend: 'x11', desktop: 'none',
      'audio-output': 'off', mic: 'off', resolution: '1280x720', fps: 60, bitrateMin: 1000000, bitrateStart: 8000000, bitrateMax: 40000000, timeout: 5 }, sessionDir);
    await session.start();
    const environment = JSON.parse(readFileSync(join(sessionDir, 'xvfb-env.json'), 'utf8'));
    const match = /^unix:\/tmp\/sr-pa-([A-Za-z0-9]{6})\/native$/.exec(environment.PULSE_SERVER);
    assert.ok(match, environment.PULSE_SERVER);
    const audioDir = `/tmp/sr-pa-${match[1]}`;
    created.push(audioDir);
    assert.notEqual(environment.PULSE_SERVER, 'unix:/host/pulse/native');
    assert.equal(environment.PULSE_COOKIE, `${audioDir}/cookie`);
    assert.ok(environment.ALSA_CONFIG_PATH.endsWith(`${audioDir}/asound.conf`), environment.ALSA_CONFIG_PATH);
    assert.match(readFileSync(join(audioDir, 'asound.conf'), 'utf8'), /type null/);
    assert.equal(JSON.parse(readFileSync(join(sessionDir, 'xvfb-socket.json'), 'utf8')).exists, false);
    assert.equal(session.children.has('audio'), false);
    const saved = JSON.parse(readFileSync(join(sessionDir, 'session.json'), 'utf8'));
    for (const key of ['PULSE_SERVER', 'PULSE_SINK', 'PULSE_SOURCE', 'PULSE_COOKIE', 'ALSA_CONFIG_PATH']) assert.ok(saved.environment[key], key);
    assert.equal(saved.environment.PULSE_SERVER, environment.PULSE_SERVER);
    assert.equal(saved.audioDir, audioDir);
    assert.deepEqual(Object.keys(saved.audioIdentity).sort(), ['dev', 'ino', 'uid']);
    await session.cleanup();
    session = undefined;
    assert.equal(existsSync(audioDir), false);
  } finally {
    if (session) await session.cleanup();
    process.env.PATH = previousPath;
    for (const key of keys) {
      if (previous[key] === undefined) delete process.env[key];
      else process.env[key] = previous[key];
    }
    rmSync(join(directory, 'relay-engine'), { force: true });
    rmSync(bin, { recursive: true, force: true });
    for (const audioDir of created) rmSync(audioDir, { recursive: true, force: true });
  }
});

test('a managed audio session starts the private daemon before the display and loads the pulse config', { skip: process.platform !== 'linux' }, async () => {
  const previousPath = process.env.PATH;
  const bin = mkdtempSync(join(directory, 'managed-bin-'));
  const sessionDir = mkdtempSync(join(directory, 'managed-audio-'));
  const created = [];
  let session;
  try {
    writeFakeX11Engine();
    writeFakeXvfb(bin);
    writeFakePulseAudio(bin);
    process.env.PATH = `${bin}:${previousPath}`;
    session = new Session({ command: 'up', json: true, name: 'managed', port: await freePort(), backend: 'x11', desktop: 'none',
      resolution: '1280x720', fps: 60, bitrateMin: 1000000, bitrateStart: 8000000, bitrateMax: 40000000, timeout: 5 }, sessionDir);
    await session.start();
    const environment = JSON.parse(readFileSync(join(sessionDir, 'xvfb-env.json'), 'utf8'));
    const match = /^unix:\/tmp\/sr-pa-([A-Za-z0-9]{6})\/native$/.exec(environment.PULSE_SERVER);
    assert.ok(match, environment.PULSE_SERVER);
    const audioDir = `/tmp/sr-pa-${match[1]}`;
    created.push(audioDir);
    assert.equal(session.children.has('audio'), true);
    assert.equal(session.children.get('audio').exitCode, null);
    assert.match(readFileSync(join(audioDir, 'asound.conf'), 'utf8'), /type pulse/);
    assert.equal(JSON.parse(readFileSync(join(sessionDir, 'xvfb-socket.json'), 'utf8')).exists, true);
    await session.cleanup();
    session = undefined;
    assert.equal(existsSync(audioDir), false);
  } finally {
    if (session) await session.cleanup();
    process.env.PATH = previousPath;
    rmSync(join(directory, 'relay-engine'), { force: true });
    rmSync(bin, { recursive: true, force: true });
    for (const audioDir of created) rmSync(audioDir, { recursive: true, force: true });
  }
});

test('an attached session forwards audio flags but never starts the private daemon', { skip: process.platform !== 'linux' }, async () => {
  const engine = join(directory, 'relay-engine');
  const sessionDir = mkdtempSync(join(directory, 'audio-session-'));
  const previousPath = process.env.PATH;
  const bin = mkdtempSync(join(directory, 'attached-bin-'));
  let session;
  try {
    writeFakeX11Engine();
    writeFakePulseAudio(bin);
    process.env.PATH = `${bin}:${previousPath}`;
    session = new Session({ command: 'up', json: true, name: 'audio', port: await freePort(), backend: 'x11', display: ':77', desktop: 'none',
      'audio-output': 'auto', mic: 'off', 'echo-cancellation': false, 'noise-suppression': 'on',
      resolution: '1280x720', fps: 60, bitrateMin: 1000000, bitrateStart: 8000000, bitrateMax: 40000000, timeout: 5 }, sessionDir);
    await session.start();
    const { args } = JSON.parse(readFileSync(join(sessionDir, 'engine-invocation.json'), 'utf8'));
    assert.ok(args.includes('--audio-attached'));
    for (const [flag, value] of [['--audio-output', 'auto'], ['--mic', 'off'], ['--echo-cancellation', 'off'], ['--noise-suppression', 'on']]) {
      assert.equal(args[args.indexOf(flag) + 1], value, flag);
    }
    assert.equal(session.children.has('audio'), false);
  } finally {
    if (session) await session.cleanup();
    process.env.PATH = previousPath;
    rmSync(engine, { force: true });
    rmSync(bin, { recursive: true, force: true });
  }
});

test('checkChildren ignores an exited audio child but not the engine', { skip: process.platform !== 'linux' }, async () => {
  const session = new Session({ command: 'up', json: true, name: 'children', port: 1, resolution: '1280x720', fps: 60, bitrateMin: 1, bitrateStart: 1, bitrateMax: 1 }, mkdtempSync(join(directory, 'children-')));
  const finished = spawn('true', [], { stdio: 'ignore' });
  await new Promise((resolve) => finished.once('exit', resolve));
  session.children.set('audio', finished);
  assert.doesNotThrow(() => session.checkChildren());
  session.children.set('engine', finished);
  assert.throws(() => session.checkChildren(), { reason: 'component_failed' });
});

test('--stdin reads a pipe that is still being written', async () => {
  const received = [];
  const { createServer: createHttpServer } = await import('node:http');
  const server = createHttpServer(async (request, response) => {
    const chunks = [];
    for await (const chunk of request) chunks.push(chunk);
    received.push(Buffer.concat(chunks).toString('utf8'));
    response.setHeader('content-type', 'application/json');
    response.end(JSON.stringify({ length: Buffer.concat(chunks).length }));
  });
  server.listen(0, '127.0.0.1');
  await new Promise((resolve) => server.once('listening', resolve));
  try {
    const child = spawn(process.execPath, [cli, 'clipboard', 'set', '--stdin', '--json', '--url', `http://127.0.0.1:${server.address().port}`], { timeout: 15000 });
    let stdout = '', stderr = '';
    child.stdout.on('data', (chunk) => { stdout += chunk; });
    child.stderr.on('data', (chunk) => { stderr += chunk; });
    child.stdin.write('first ');
    await new Promise((resolve) => setTimeout(resolve, 300));
    child.stdin.end('second');
    const status = await new Promise((resolve) => child.on('close', resolve));
    assert.equal(status, 0, stderr);
    assert.deepEqual(JSON.parse(stdout), { clipboard: { bytes: 12 }, outcome: 'set' });
    assert.deepEqual(received, ['first second']);
  } finally { server.close(); }
});

test('audio recording durations convert to milliseconds and enforce their bounds', () => {
  for (const [input, ms] of [['500ms', 500], ['3s', 3000], ['2m', 120000], ['1.5', 1500], ['1ms', 1], ['10m', 600000]]) {
    assert.equal(parseDuration(input), ms, input);
  }
  for (const input of ['0.5ms', '600001ms']) assert.equal(parseDuration(input), undefined, input);
});

test('audio record and inject validate their duration, format, and stdout flags', () => {
  assert.throws(() => parseCommand(['audio', 'record', 'out.wav'], {}), /needs --duration/);
  assert.throws(() => parseCommand(['audio', 'record', '-', '--duration', '1s', '--json'], {}), /WAV stdout cannot be combined with --json/);
  const parsed = parseCommand(['audio', 'record', 'x.wav', '--duration', '2m'], {});
  assert.equal(parsed.command, 'audio');
  assert.equal(parsed.action, 'record');
  assert.equal(parsed.file, 'x.wav');
  assert.equal(parsed.duration, '2m');
  for (const duration of ['0', '11m', 'fast']) {
    assert.throws(() => parseCommand(['audio', 'record', 'x.wav', '--duration', duration], {}), /Invalid duration/, duration);
  }
  assert.throws(() => parseCommand(['audio', 'inject', 'x.wav', '--duration', '1s'], {}), /--duration only applies/);
  assert.throws(() => parseCommand(['audio', 'record', 'x.wav', '--duration', '1s', '--format', 'wav'], {}), /--format only applies/);
});

test('audio inject reports invalid audio as a JSON usage error before connecting', () => {
  const mp3 = join(directory, 'voice.mp3');
  writeFileSync(mp3, Buffer.concat([Buffer.from('ID3'), Buffer.alloc(64)]));
  const url = 'http://127.0.0.1:1';
  const result = spawnSync(process.execPath, [cli, 'audio', 'inject', mp3, '--url', url, '--json'], {
    encoding: 'utf8', timeout: 15000, env: { ...process.env, SCREEN_RELAY_URL: '', SCREEN_RELAY_TOKEN_FILE: '' },
  });
  assert.ifError(result.error);
  assert.equal(result.status, 2, result.stderr);
  assert.equal(result.stdout, '');
  const failure = JSON.parse(result.stderr);
  assert.equal(failure.reason, 'invalid_input', result.stderr);
  assert.match(failure.message, /MP3 audio is not supported/);
});

test('status prints audio output and microphone availability from capabilities', async () => {
  const { createServer: createHttpServer } = await import('node:http');
  const server = createHttpServer((request, response) => {
    response.setHeader('content-type', 'application/json');
    response.end(JSON.stringify(request.url === '/capabilities'
      ? { version: 1, backend: 'x11', width: 1280, height: 720, audio: true, audio_info: { output: true, microphone: false, mic_demand: true, loopback_mix: false, codecs: ['opus', 'pcm-s16le'], sample_rate: 48000 } }
      : { frames_encoded: 12 }));
  });
  server.listen(0, '127.0.0.1');
  await new Promise((resolve) => server.once('listening', resolve));
  try {
    const child = spawn(process.execPath, [cli, 'status', '--url', `http://127.0.0.1:${server.address().port}`], {
      timeout: 15000, env: { ...process.env, SCREEN_RELAY_URL: '', SCREEN_RELAY_TOKEN_FILE: '' },
    });
    let stdout = '', stderr = '';
    child.stdout.on('data', (chunk) => { stdout += chunk; });
    child.stderr.on('data', (chunk) => { stderr += chunk; });
    assert.equal(await new Promise((resolve) => child.on('close', resolve)), 0, stderr);
    assert.match(stdout, /Audio output\s+available/);
    assert.match(stdout, /Microphone\s+unavailable/);
  } finally { server.close(); }
});

test('clipboard help describes the fields each subcommand prints', async () => {
  const help = spawnSync(process.execPath, [cli, 'help', 'clipboard', '--json'], { encoding: 'utf8', timeout: 15000 });
  assert.ifError(help.error);
  assert.equal(help.status, 0, help.stderr);
  const helpDocument = JSON.parse(help.stdout);
  assert.deepEqual(helpDocument.resultSchema, {});
  const schemas = Object.fromEntries(helpDocument.subcommands.map(({ name, resultSchema }) => [name, resultSchema]));
  const { createServer: createHttpServer } = await import('node:http');
  const server = createHttpServer(async (request, response) => {
    const chunks = [];
    for await (const chunk of request) chunks.push(chunk);
    response.setHeader('content-type', 'application/json');
    response.end(JSON.stringify(request.method === 'GET' ? { text: 'hello' } : { length: Buffer.concat(chunks).length }));
  });
  server.listen(0, '127.0.0.1');
  await new Promise((resolve) => server.once('listening', resolve));
  try {
    const url = `http://127.0.0.1:${server.address().port}`;
    for (const [action, args] of [['get', ['clipboard', 'get']], ['set', ['clipboard', 'set', 'hello']]]) {
      const child = spawn(process.execPath, [cli, ...args, '--json', '--url', url], { timeout: 15000 });
      let stdout = '', stderr = '';
      child.stdout.on('data', (chunk) => { stdout += chunk; });
      child.stderr.on('data', (chunk) => { stderr += chunk; });
      assert.equal(await new Promise((resolve) => child.on('close', resolve)), 0, stderr);
      const printed = JSON.parse(stdout);
      assert.deepEqual(Object.keys(schemas[action]).sort(), Object.keys(printed).sort());
      assert.deepEqual(Object.keys(schemas[action].clipboard).sort(), Object.keys(printed.clipboard).sort());
    }
  } finally { server.close(); }
});

test('link, share, grants, and revoke call the documented grant endpoints', async () => {
  const { createServer: createHttpServer } = await import('node:http');
  const requests = [];
  const tickets = { watch: 'c'.repeat(64), control: 'd'.repeat(64), owner: 'e'.repeat(64) };
  const server = createHttpServer(async (request, response) => {
    for await (const chunk of request);
    requests.push({ method: request.method, url: request.url, authorization: request.headers.authorization });
    response.setHeader('content-type', 'application/json');
    const parsed = new URL(request.url, 'http://relay.test');
    if (request.method === 'POST' && parsed.pathname.startsWith('/grants/')) {
      const scope = parsed.pathname.split('/').pop();
      const label = parsed.searchParams.get('label');
      return response.end(JSON.stringify({ id: scope === 'watch' ? '7' : scope === 'control' ? '8' : '9', scope, ticket: tickets[scope],
        ticket_expires_in: 600, expires_in: scope === 'owner' ? 43200 : 3600, ...(label ? { label } : {}) }));
    }
    if (request.method === 'GET' && parsed.pathname === '/grants') {
      return response.end(JSON.stringify({ grants: [{ id: '7', scope: 'watch', expires_in: 600, redeemed: false, label: 'alice' }] }));
    }
    if (request.method === 'DELETE' && parsed.pathname === '/grants') return response.end(JSON.stringify({ revoked: 3 }));
    if (request.method === 'DELETE' && parsed.pathname.startsWith('/grants/')) return response.end(JSON.stringify({ revoked: 1 }));
    response.statusCode = 404;
    response.end('{}');
  });
  server.listen(0, '127.0.0.1');
  await new Promise((resolve) => server.once('listening', resolve));
  const token = 'f'.repeat(64);
  const tokenFile = join(directory, 'client-token');
  writeFileSync(tokenFile, `${token}\n`);
  const url = `http://127.0.0.1:${server.address().port}`;
  const { execFile } = await import('node:child_process');
  const run = (argv, env = process.env) => new Promise((resolve, reject) => {
    execFile(process.execPath, [cli, ...argv, '--url', url, '--token-file', tokenFile, '--json'], {
      encoding: 'utf8', timeout: 15000, env,
    }, (error, stdout, stderr) => {
      if (error && typeof error.code !== 'number') reject(error);
      else resolve({ status: error ? error.code : 0, stdout, stderr });
    });
  });
  try {
    const link = await run(['link', '--ttl', '1h', '--label', 'owner-link']);
    assert.equal(link.status, 0, link.stderr);
    assert.deepEqual(JSON.parse(link.stdout), {
      grant: { id: '9', scope: 'owner', label: 'owner-link', viewer: `${url}/#join=${tickets.owner}`, ticket_expires_in: 600, expires_in: 43200 },
      outcome: 'created',
    });
    assert.deepEqual(requests.at(-1), { method: 'POST', url: '/grants/owner?ttl=3600&label=owner-link', authorization: `Bearer ${token}` });

    const watch = await run(['share', '--label', 'alice']);
    assert.equal(watch.status, 0, watch.stderr);
    assert.equal(JSON.parse(watch.stdout).grant.scope, 'watch');
    assert.equal(JSON.parse(watch.stdout).grant.viewer, `${url}/#join=${tickets.watch}`);
    assert.deepEqual(requests.at(-1), { method: 'POST', url: '/grants/watch?ttl=600&label=alice', authorization: `Bearer ${token}` });

    const control = await run(['share', '--control', '--ttl', '15m', '--label', 'bob']);
    assert.equal(control.status, 0, control.stderr);
    assert.equal(JSON.parse(control.stdout).grant.scope, 'control');
    assert.deepEqual(requests.at(-1), { method: 'POST', url: '/grants/control?ttl=900&label=bob', authorization: `Bearer ${token}` });

    const listed = await run(['grants']);
    assert.equal(listed.status, 0, listed.stderr);
    assert.deepEqual(JSON.parse(listed.stdout), { grants: [{ id: '7', scope: 'watch', expires_in: 600, redeemed: false, label: 'alice' }] });
    assert.deepEqual(requests.at(-1), { method: 'GET', url: '/grants', authorization: `Bearer ${token}` });

    const one = await run(['revoke', '2']);
    assert.equal(one.status, 0, one.stderr);
    assert.deepEqual(JSON.parse(one.stdout), { grant: { id: '2' }, outcome: 'revoked' });
    assert.deepEqual(requests.at(-1), { method: 'DELETE', url: '/grants/2', authorization: `Bearer ${token}` });

    const all = await run(['revoke', '--all']);
    assert.equal(all.status, 0, all.stderr);
    assert.deepEqual(JSON.parse(all.stdout), { revoked: 3, outcome: 'revoked' });
    assert.deepEqual(requests.at(-1), { method: 'DELETE', url: '/grants', authorization: `Bearer ${token}` });

    const unlinked = await new Promise((resolve, reject) => {
      execFile(process.execPath, [cli, 'link', '--url', url, '--json'], {
        encoding: 'utf8', timeout: 15000, env: { ...process.env, SCREEN_RELAY_TOKEN_FILE: '' },
      }, (error, stdout, stderr) => {
        if (error && typeof error.code !== 'number') reject(error);
        else resolve({ status: error ? error.code : 0, stdout, stderr });
      });
    });
    assert.equal(unlinked.status, 2, unlinked.stderr);
    assert.equal(JSON.parse(unlinked.stderr).reason, 'invalid_option');
  } finally {
    server.closeAllConnections();
    server.close();
  }
});

test('rotate swaps the token file atomically and restores it when the admin endpoint fails', async () => {
  const { createServer: createHttpServer } = await import('node:http');
  const previousState = process.env.XDG_STATE_HOME;
  const stateHome = mkdtempSync(join(directory, 'rotate-state-'));
  process.env.XDG_STATE_HOME = stateHome;
  const sessionDir = join(stateHome, 'screen-relay', 'rotate');
  mkdirSync(sessionDir, { recursive: true });
  const tokenFile = join(sessionDir, 'token');
  const oldToken = 'a'.repeat(64);
  writeFileSync(tokenFile, `${oldToken}\n`);
  const requests = [];
  let status = 200;
  const server = createHttpServer(async (request, response) => {
    for await (const chunk of request);
    requests.push({ method: request.method, url: request.url, authorization: request.headers.authorization });
    response.writeHead(status, { 'content-type': 'application/json' });
    response.end(JSON.stringify(status === 200 ? { rotated: true, revoked_grants: 2 } : { error: 'boom' }));
  });
  server.listen(0, '127.0.0.1');
  try {
    await new Promise((resolve) => server.once('listening', resolve));
    writeFileSync(join(sessionDir, 'session.json'), JSON.stringify({ state: 'ready', supervisor: identity(process.pid), tokenFile, adminPort: server.address().port }));
    assert.equal(await cmdRotate({ command: 'rotate', json: true, name: 'rotate' }), 0);
    const rotated = readFileSync(tokenFile, 'utf8').trim();
    assert.match(rotated, /^[0-9a-f]{64}$/);
    assert.notEqual(rotated, oldToken);
    assert.deepEqual(requests.at(-1), { method: 'POST', url: '/token', authorization: `Bearer ${oldToken}` });
    assert.equal(statSync(tokenFile).mode & 0o777, 0o600);
    assert.equal(existsSync(`${tokenFile}.tmp`), false);

    writeFileSync(tokenFile, `${oldToken}\n`);
    assert.equal(await cmdRotate({ command: 'rotate', json: true, name: 'rotate', 'revoke-all': true }), 0);
    assert.equal(requests.at(-1).url, '/token?revoke_grants=1');

    writeFileSync(tokenFile, `${oldToken}\n`);
    status = 500;
    await assert.rejects(cmdRotate({ command: 'rotate', json: true, name: 'rotate' }), { reason: 'component_failed' });
    assert.equal(readFileSync(tokenFile, 'utf8'), `${oldToken}\n`);

    let activeToken = oldToken;
    let activeGrants = [{ id: '1', scope: 'owner', expires_in: 3600, redeemed: true }];
    const dropServer = createHttpServer(async (request, response) => {
      for await (const chunk of request);
      if (request.method === 'POST' && request.url === '/token') {
        activeToken = readFileSync(tokenFile, 'utf8').trim();
        activeGrants = [];
        request.socket.destroy();
        return;
      }
      if (request.headers.authorization !== `Bearer ${activeToken}`) {
        response.writeHead(401, { 'content-type': 'application/json' });
        response.end('{"error":"unauthorized"}');
        return;
      }
      response.writeHead(200, { 'content-type': 'application/json' });
      response.end(JSON.stringify(request.url === '/grants' ? { grants: activeGrants } : { version: 1 }));
    });
    dropServer.listen(0, '127.0.0.1');
    try {
      await new Promise((resolve) => dropServer.once('listening', resolve));
      const dropPort = dropServer.address().port;
      writeFileSync(tokenFile, `${oldToken}\n`);
      writeFileSync(join(sessionDir, 'session.json'), JSON.stringify({
        state: 'ready', supervisor: identity(process.pid), tokenFile, adminPort: dropPort, localUrl: `http://127.0.0.1:${dropPort}`,
      }));
      let captured = '';
      const originalWrite = process.stdout.write.bind(process.stdout);
      process.stdout.write = (chunk) => { captured += String(chunk); return true; };
      try {
        assert.equal(await cmdRotate({ command: 'rotate', json: true, name: 'rotate' }), 0);
      } finally {
        process.stdout.write = originalWrite;
      }
      assert.deepEqual(JSON.parse(captured), { rotated: true, revoked_grants: 1, outcome: 'rotated' });
      assert.equal(readFileSync(tokenFile, 'utf8').trim(), activeToken);
    } finally {
      dropServer.closeAllConnections();
      dropServer.close();
    }
  } finally {
    server.closeAllConnections();
    server.close();
    if (previousState === undefined) delete process.env.XDG_STATE_HOME;
    else process.env.XDG_STATE_HOME = previousState;
  }
});

test('screenshot accepts width, format, and quality values and rejects invalid combinations', () => {
  const parsed = parseCommand(['screenshot', '--width', '1024', '--format', 'jpeg', '--quality', '55', 'shot.jpg'], {});
  assert.equal(parsed.command, 'screenshot');
  assert.equal(parsed.file, 'shot.jpg');
  assert.equal(parsed.width, 1024);
  assert.equal(parsed.format, 'jpeg');
  assert.equal(parsed.quality, 55);
  assert.equal(parseCommand(['screenshot'], {}).file, 'screen.png');
  assert.equal(parseCommand(['screenshot', '--format', 'png', 'shot.png'], {}).format, 'png');
  assert.throws(() => parseCommand(['screenshot', '--quality', '55'], {}), (error) => error.reason === 'invalid_input' && error.message === '--quality requires --format jpeg');
  assert.throws(() => parseCommand(['screenshot', '--format', 'png', '--quality', '55'], {}), /--quality requires --format jpeg/);
  assert.throws(() => parseCommand(['screenshot', '--format', 'webp'], {}), /Invalid format: 'webp'\. Expected png, jpeg\./);
  assert.throws(() => parseCommand(['screenshot', '-', '--json'], {}), /--json cannot be combined with binary image output on stdout/);
  for (const width of ['0', '-1', '16385', '12.5', 'wide']) {
    assert.throws(() => parseCommand(['screenshot', '--width', width], {}), /Invalid width/, width);
  }
  for (const quality of ['0', '-1', '101', '50.5', 'high']) {
    assert.throws(() => parseCommand(['screenshot', '--format', 'jpeg', '--quality', quality], {}), /Invalid quality/, quality);
  }
  assert.equal(parseCommand(['screenshot', '--width', '1'], {}).width, 1);
  assert.equal(parseCommand(['screenshot', '--width', '16384'], {}).width, 16384);
  assert.equal(parseCommand(['screenshot', '--format', 'jpeg', '--quality', '1'], {}).quality, 1);
  assert.equal(parseCommand(['screenshot', '--format', 'jpeg', '--quality', '100'], {}).quality, 100);
});

function sof0(width, height, components = 3) {
  const sof = Buffer.alloc(10 + components * 3);
  sof.set([0xff, 0xc0, 0x00, 8 + components * 3, 0x08]);
  sof.writeUInt16BE(height, 5);
  sof.writeUInt16BE(width, 7);
  sof[9] = components;
  for (let component = 1; component <= components; component++) sof.set([component, 0x11, 0x00], 10 + (component - 1) * 3);
  return sof;
}

function sos(selector) {
  return Buffer.from([0xff, 0xda, 0x00, 0x08, 0x01, selector, 0x00, 0x00, 0x3f, 0x00]);
}

const macosJpeg = readFileSync(join(root, 'docs/public/demos/macos.jpg'));

async function runCli(argv) {
  const child = spawn(process.execPath, [cli, ...argv], {
    timeout: 15000, env: { ...process.env, SCREEN_RELAY_URL: '', SCREEN_RELAY_TOKEN_FILE: '' },
  });
  let stdout = '', stderr = '';
  child.stdout.on('data', (chunk) => { stdout += chunk; });
  child.stderr.on('data', (chunk) => { stderr += chunk; });
  const status = await new Promise((closed) => child.on('close', closed));
  return { status, stdout, stderr };
}

test('screenshot with width, format, and quality saves a JPEG from /screenshot and reports its dimensions', async () => {
  const { createServer: createHttpServer } = await import('node:http');
  const jpeg = macosJpeg;
  let requested = '';
  const server = createHttpServer((request, response) => {
    requested = request.url;
    response.writeHead(200, { 'content-type': 'image/jpeg' });
    response.end(jpeg);
  });
  server.listen(0, '127.0.0.1');
  await new Promise((listening) => server.once('listening', listening));
  try {
    const file = join(directory, 'downscaled.jpg');
    const result = await runCli(['screenshot', file, '--width', '1024', '--format', 'jpeg', '--quality', '55', '--json', '--url', `http://127.0.0.1:${server.address().port}`]);
    assert.equal(result.status, 0, result.stderr);
    assert.equal(requested, '/screenshot?width=1024&format=jpeg&quality=55');
    assert.deepEqual(readFileSync(file), jpeg);
    assert.deepEqual(JSON.parse(result.stdout), { screenshot: { path: resolve(file), bytes: jpeg.length, width: 1920, height: 1080 }, outcome: 'saved' });
  } finally { server.close(); }
});

test('screenshot without image flags still saves a PNG and reports its dimensions', async () => {
  const { createServer: createHttpServer } = await import('node:http');
  const png = Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=', 'base64');
  const server = createHttpServer((request, response) => {
    response.writeHead(200, { 'content-type': 'image/png' });
    response.end(png);
  });
  server.listen(0, '127.0.0.1');
  await new Promise((listening) => server.once('listening', listening));
  try {
    const file = join(directory, 'plain.png');
    const result = await runCli(['screenshot', file, '--json', '--url', `http://127.0.0.1:${server.address().port}`]);
    assert.equal(result.status, 0, result.stderr);
    assert.deepEqual(readFileSync(file), png);
    assert.deepEqual(JSON.parse(result.stdout), { screenshot: { path: resolve(file), bytes: png.length, width: 1, height: 1 }, outcome: 'saved' });
  } finally { server.close(); }
});

test('screenshot rejects a PNG response when JPEG was requested', async () => {
  const { createServer: createHttpServer } = await import('node:http');
  const png = Buffer.from('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=', 'base64');
  const server = createHttpServer((request, response) => {
    response.writeHead(200, { 'content-type': 'image/png' });
    response.end(png);
  });
  server.listen(0, '127.0.0.1');
  await new Promise((listening) => server.once('listening', listening));
  try {
    const file = join(directory, 'not-jpeg.jpg');
    const result = await runCli(['screenshot', file, '--format', 'jpeg', '--json', '--url', `http://127.0.0.1:${server.address().port}`]);
    assert.equal(result.status, 1, result.stderr);
    const failure = JSON.parse(result.stderr);
    assert.equal(failure.reason, 'internal');
    assert.equal(failure.message, 'Engine did not return a JPEG');
    assert.equal(existsSync(file), false);
  } finally { server.close(); }
});

test('screenshot rejects malformed or incomplete JPEG responses', async () => {
  const { createServer: createHttpServer } = await import('node:http');
  let body = Buffer.alloc(0);
  const server = createHttpServer((request, response) => {
    response.writeHead(200, { 'content-type': 'image/jpeg' });
    response.end(body);
  });
  server.listen(0, '127.0.0.1');
  await new Promise((listening) => server.once('listening', listening));
  try {
    const valid = macosJpeg;
    const zeroComponents = sof0(320, 240, 1);
    zeroComponents[9] = 0;
    const shortSof = sof0(320, 240, 3);
    shortSof.writeUInt16BE(10, 2);
    const mismatchedSof = sof0(320, 240, 3);
    mismatchedSof.writeUInt16BE(12, 2);
    const badPrecision = Buffer.from(valid);
    const sofOffset = badPrecision.indexOf(Buffer.from([0xff, 0xc0]));
    assert.ok(sofOffset >= 0);
    badPrecision[sofOffset + 4] = 12;
    const dqt0 = Buffer.concat([Buffer.from([0xff, 0xdb, 0x00, 0x43, 0x00]), Buffer.alloc(64, 1)]);
    const dhtDc = Buffer.from([0xff, 0xc4, 0x00, 0x14, 0x00, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]);
    const dhtAc = Buffer.from([0xff, 0xc4, 0x00, 0x14, 0x10, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]);
    const tables = Buffer.concat([dqt0, dhtDc, dhtAc]);
    const cases = [
      ['SOF without SOS', Buffer.concat([Buffer.from([0xff, 0xd8]), tables, sof0(320, 240), Buffer.from([0xff, 0xd9])])],
      ['SOF with zero components', Buffer.concat([Buffer.from([0xff, 0xd8]), tables, zeroComponents, Buffer.from([0xff, 0xd9])])],
      ['SOF length below the minimum', Buffer.concat([Buffer.from([0xff, 0xd8]), tables, shortSof, Buffer.from([0xff, 0xd9])])],
      ['SOF length mismatched with components', Buffer.concat([Buffer.from([0xff, 0xd8]), tables, mismatchedSof, Buffer.from([0xff, 0xd9])])],
      ['SOF0 with invalid sample precision', badPrecision],
      ['SOS without entropy data', Buffer.concat([Buffer.from([0xff, 0xd8]), tables, sof0(320, 240), sos(1), Buffer.from([0xff, 0xd9])])],
      ['SOS followed by double EOI without scan data', Buffer.concat([Buffer.from([0xff, 0xd8]), tables, sof0(320, 240), sos(1), Buffer.from([0xff, 0xd9, 0xff, 0xd9])])],
      ['trailing EOI after valid JPEG', Buffer.concat([valid, Buffer.from([0xff, 0xd9])])],
      ['SOS referencing an undeclared component', Buffer.concat([Buffer.from([0xff, 0xd8]), tables, sof0(320, 240, 1), sos(2), Buffer.from([0x12, 0x34, 0xff, 0xd9])])],
      ['early EOI before SOF', Buffer.concat([Buffer.from([0xff, 0xd8, 0xff, 0xd9]), valid.subarray(2)])],
    ];
    for (const [name, jpeg] of cases) {
      body = jpeg;
      const file = join(directory, `${name.replaceAll(' ', '-')}.jpg`);
      const result = await runCli(['screenshot', file, '--format', 'jpeg', '--json', '--url', `http://127.0.0.1:${server.address().port}`]);
      assert.equal(result.status, 1, `${name}: ${result.stderr}`);
      const failure = JSON.parse(result.stderr);
      assert.equal(failure.reason, 'internal', name);
      assert.equal(failure.message, 'Engine did not return a JPEG', name);
      assert.equal(existsSync(file), false, name);
    }
  } finally { server.close(); }
});
