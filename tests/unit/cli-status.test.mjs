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
