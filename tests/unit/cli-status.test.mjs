import assert from 'node:assert/strict';
import { execFile } from 'node:child_process';
import { createServer } from 'node:http';
import { test } from 'node:test';
import { fileURLToPath } from 'node:url';
import { promisify } from 'node:util';

const exec = promisify(execFile);
const cli = fileURLToPath(new URL('../../dist/cli/relay.mjs', import.meta.url));
const env = { ...process.env, SCREEN_RELAY_AGENT: '0', SCREEN_RELAY_TOKEN_FILE: '', TERM: 'dumb' };

function run(...args) {
  return exec(process.execPath, [cli, ...args], { env, timeout: 10000 });
}

test('remote status formats human rows and preserves the engine responses in JSON', async (t) => {
  let capabilities = { backend: 'café\n東京\u007f', width: 1280, height: 720 };
  let metrics = { frames_encoded: 0 };
  const server = createServer((request, response) => {
    response.setHeader('Content-Type', 'application/json');
    response.end(JSON.stringify(request.url === '/capabilities' ? capabilities : metrics));
  });
  await new Promise((resolve, reject) => { server.once('error', reject); server.listen(0, '127.0.0.1', resolve); });
  t.after(() => new Promise(resolve => server.close(resolve)));
  const url = `http://127.0.0.1:${server.address().port}`;
  const status = (...args) => run('status', '--url', url, ...args);
  const json = async () => assert.deepEqual(JSON.parse((await status('--json')).stdout), { session: { url, state: 'ready', capabilities, metrics } });

  const { stdout, stderr } = await status();
  assert.equal(stderr, '');
  assert.deepEqual(stdout.trimEnd().split('\n'), [
    `URL             ${url}`, 'State           ready', 'Backend         café 東京',
    'Resolution      1280x720', 'Frames encoded  0',
  ]);
  await json();

  capabilities = { backend: { name: 'x11' }, width: '1280', height: -1 };
  metrics = { frames_encoded: 1.5 };
  assert.match((await status()).stdout, /Backend +\?\nResolution +\?\nFrames encoded +\?\n$/);
  await json();

  capabilities = { backend: ' \t', width: 0, height: 720 };
  metrics = null;
  assert.match((await status()).stdout, /Backend +\?\nResolution +\?\nFrames encoded +\?\n$/);
  capabilities = null;
  assert.match((await status()).stdout, /Resolution +\?\n/);
  await json();
});

test('human errors format individual control characters without changing the JSON message', async () => {
  const name = `desk${String.fromCharCode(27)}top`;
  await assert.rejects(run(name), error => error.code === 2 && error.stderr.includes("Unknown command 'desktop'") && !error.stderr.includes(name));
  await assert.rejects(run(name, '--json'), error => error.code === 2 && JSON.parse(error.stderr).message.includes(name));
});

function mulberry32(seed) {
  let value = seed;
  return () => {
    value = (value + 0x6d2b79f5) | 0;
    let result = Math.imul(value ^ (value >>> 15), 1 | value);
    result = (result + Math.imul(result ^ (result >>> 7), 61 | result)) ^ result;
    return ((result ^ (result >>> 14)) >>> 0) / 4294967296;
  };
}

function sanitizedSampleCorpus() {
  const controls = [...Array(0x20).keys(), ...Array.from({ length: 0x21 }, (_, index) => 0x7f + index)];
  const bidi = [0x061c, 0x200e, 0x200f, 0x202a, 0x202b, 0x202c, 0x202d, 0x202e, 0x2066, 0x2067, 0x2068, 0x2069];
  const printable = [...'abcXYZ019 _-.:/'].map(character => character.codePointAt(0));
  const pool = [...controls, ...bidi, ...printable, 0xe9, 0x6771, 0x4eac, 0x1f680, 0x2028, 0x2029, 0x85];
  const samples = [
    `${String.fromCodePoint(...controls)}digits`,
    `${String.fromCodePoint(...bidi)}bidi`,
    'plain café 東京 🚀',
    ' \t\u0000',
    '\u2028a\u2029b\u0085c',
  ];
  const random = mulberry32(20261213);
  for (let index = 0; index < 3; index += 1) {
    const length = Math.floor(random() * 16);
    let sample = '';
    for (let position = 0; position < length; position += 1) sample += String.fromCodePoint(pool[Math.floor(random() * pool.length)]);
    samples.push(sample);
  }
  return samples;
}

test('human status strips control and bidi characters while JSON keeps the raw strings', async (t) => {
  const state = { capabilities: { backend: '', width: 1280, height: 720 }, metrics: { frames_encoded: 0 } };
  const server = createServer((request, response) => {
    response.setHeader('Content-Type', 'application/json');
    response.end(JSON.stringify(request.url === '/capabilities' ? state.capabilities : state.metrics));
  });
  await new Promise((resolve, reject) => { server.once('error', reject); server.listen(0, '127.0.0.1', resolve); });
  t.after(() => new Promise(resolve => server.close(resolve)));
  const url = `http://127.0.0.1:${server.address().port}`;
  for (const sample of sanitizedSampleCorpus()) {
    state.capabilities = { backend: sample, width: 1280, height: 720 };
    const human = await exec(process.execPath, [cli, 'status', '--url', url], { env, timeout: 10000 });
    const lines = human.stdout.trimEnd().split('\n');
    for (const line of lines) assert.doesNotMatch(line, /[\p{Cc}\p{Bidi_Control}]/u);
    const expected = sample.replace(/[\t\r\n\u0085\u2028\u2029]+/g, ' ').replace(/[\p{Cc}\p{Bidi_Control}]/gu, '');
    assert.equal(lines[2], `${'Backend'.padEnd(16)}${expected.trim() ? expected : '?'}`);
    const json = await exec(process.execPath, [cli, 'status', '--url', url, '--json'], { env, timeout: 10000 });
    assert.equal(JSON.parse(json.stdout).session.capabilities.backend, sample);
  }
});
