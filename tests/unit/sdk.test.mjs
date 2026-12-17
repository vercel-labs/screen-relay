import { test } from 'node:test';
import assert from 'node:assert/strict';
import { createServer } from 'node:http';
import { once } from 'node:events';
import { capabilities, connect, createClient, damageEvents, screenshot, status } from '../../dist/sdk/index.js';
import { encodeAuth } from '../../dist/protocol/index.js';
import { nsl1Envelope } from './nsl1-envelope.mjs';

test('HTTP status paths request engine metrics', async () => {
  const server = createServer((request, response) => {
    response.writeHead(request.url === '/metrics' ? 200 : 404, { 'content-type': 'application/json' });
    response.end(JSON.stringify({ path: request.url }));
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  try {
    const options = { url: `http://127.0.0.1:${server.address().port}` };
    assert.deepEqual(await createClient(options).status(), { path: '/metrics' });
    assert.deepEqual(await status(options), { path: '/metrics' });
  } finally {
    server.close();
    await once(server, 'close');
  }
});

test('SDK grants create, list, and revoke call the documented endpoints', async () => {
  const requests = [];
  const ticket = 'ab'.repeat(32);
  const server = createServer(async (request, response) => {
    for await (const chunk of request);
    requests.push({ method: request.method, url: request.url, authorization: request.headers.authorization });
    response.setHeader('content-type', 'application/json');
    const parsed = new URL(request.url, 'http://relay.test');
    if (request.method === 'POST' && parsed.pathname.startsWith('/grants/')) {
      const scope = parsed.pathname.split('/').pop();
      const label = parsed.searchParams.get('label');
      if (label === 'full') {
        response.statusCode = 503;
        return response.end(JSON.stringify({ error: 'grant_limit' }));
      }
      return response.end(JSON.stringify({ id: scope === 'owner' ? '3' : scope === 'control' ? '2' : '1', scope, ticket,
        ticket_expires_in: 600, expires_in: scope === 'owner' ? 43200 : 3600, ...(label ? { label } : {}) }));
    }
    if (request.method === 'GET' && parsed.pathname === '/grants') {
      return response.end(JSON.stringify({ grants: [{ id: '1', scope: 'watch', expires_in: 600, redeemed: false, label: 'alice' }] }));
    }
    if (request.method === 'DELETE' && parsed.pathname === '/grants') return response.end(JSON.stringify({ revoked: 4 }));
    if (request.method === 'DELETE' && parsed.pathname.startsWith('/grants/')) return response.end(JSON.stringify({ revoked: 1 }));
    response.statusCode = 404;
    response.end('{}');
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  try {
    const token = 'cd'.repeat(32);
    const client = createClient({ url: `http://127.0.0.1:${server.address().port}`, token });
    assert.deepEqual(await client.grants.create('watch', { ttl: 600, label: 'alice' }), {
      id: '1', scope: 'watch', ticket, ticket_expires_in: 600, expires_in: 3600, label: 'alice',
    });
    assert.equal((await client.grants.create('control')).scope, 'control');
    assert.equal((await client.grants.create('owner')).expires_in, 43200);
    await assert.rejects(() => client.grants.create('watch', { label: 'full' }), {
      reason: 'busy',
      message: 'The engine already has the maximum number of active grants.',
    });
    assert.deepEqual(await client.grants.list(), [{ id: '1', scope: 'watch', expires_in: 600, redeemed: false, label: 'alice' }]);
    await client.grants.revoke('2');
    assert.equal(await client.grants.revokeAll(), 4);
    assert.deepEqual(requests.map(({ method, url, authorization }) => [method, url, authorization]), [
      ['POST', '/grants/watch?ttl=600&label=alice', `Bearer ${token}`],
      ['POST', '/grants/control', `Bearer ${token}`],
      ['POST', '/grants/owner', `Bearer ${token}`],
      ['POST', '/grants/watch?label=full', `Bearer ${token}`],
      ['GET', '/grants', `Bearer ${token}`],
      ['DELETE', '/grants/2', `Bearer ${token}`],
      ['DELETE', '/grants', `Bearer ${token}`],
    ]);
  } finally {
    server.closeAllConnections();
    server.close();
    await once(server, 'close');
  }
});

test('SDK grants validate scope, ttl, label, and grant id before sending', async () => {
  const client = createClient({ url: 'http://127.0.0.1:1', token: 'ef'.repeat(32) });
  await assert.rejects(client.grants.create('admin'), { code: 'INVALID_ARGUMENT', reason: 'invalid_input' });
  for (const [scope, ttl] of [['watch', 0], ['watch', 3601], ['control', 3601], ['owner', 43201]]) {
    await assert.rejects(client.grants.create(scope, { ttl }), { code: 'INVALID_ARGUMENT', reason: 'invalid_input' });
  }
  for (const label of ['bad/name', 'a'.repeat(33), '']) {
    await assert.rejects(client.grants.create('watch', { label }), { code: 'INVALID_ARGUMENT', reason: 'invalid_input' });
  }
  for (const id of ['0', 'abc', '01', '']) await assert.rejects(client.grants.revoke(id), { code: 'INVALID_ARGUMENT', reason: 'invalid_input' });
});

test('HTTP input batches events and validates before sending', async () => {
  const received = [];
  const server = createServer(async (request, response) => {
    response.setHeader('content-type', 'application/json');
    if (request.url === '/capabilities') return response.end(JSON.stringify({ max_input_batch: 2 }));
    const chunks = [];
    for await (const chunk of request) chunks.push(chunk);
    const body = Buffer.concat(chunks);
    received.push(body);
    response.end(JSON.stringify({ applied: body.length / 16 }));
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  try {
    const client = createClient({ url: `http://127.0.0.1:${server.address().port}` });
    assert.deepEqual(await client.input([{ type: 'releaseAll' }, { type: 'releaseAll' }, { type: 'releaseAll' }]), { events: 3 });
    assert.deepEqual(received.map(body => body.length), [32, 16]);
    await assert.rejects(client.key('ctrl+l'), { code: 'INVALID_ARGUMENT' });
    await assert.rejects(client.input([{ type: 'releaseAll' }, { type: 'keyDown', key: 999 }]), { code: 'INVALID_ARGUMENT' });
    assert.equal(received.length, 2);
  } finally {
    server.close();
    await once(server, 'close');
  }
});

test('HTTP input reports the records applied before a cancelled batch', async () => {
  let batches = 0;
  const server = createServer(async (request, response) => {
    response.setHeader('content-type', 'application/json');
    if (request.url === '/capabilities') return response.end(JSON.stringify({ max_input_batch: 2 }));
    for await (const chunk of request);
    if (batches++ === 0) return response.end(JSON.stringify({ applied: 2 }));
    response.statusCode = 409;
    response.end(JSON.stringify({ error: 'busy', applied: 1 }));
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  try {
    const client = createClient({ url: `http://127.0.0.1:${server.address().port}` });
    await assert.rejects(client.input([{ type: 'releaseAll' }, { type: 'releaseAll' }, { type: 'releaseAll' }, { type: 'releaseAll' }]),
      { code: 'BUSY', applied: 3, data: { httpStatus: 409, applied: 3 } });
  } finally {
    server.close();
    await once(server, 'close');
  }
});

test('HTTP input counts a rejected batch prefix from its failure index', async () => {
  let batches = 0;
  const server = createServer(async (request, response) => {
    response.setHeader('content-type', 'application/json');
    if (request.url === '/capabilities') return response.end(JSON.stringify({ max_input_batch: 2 }));
    for await (const chunk of request);
    if (batches++ === 0) return response.end(JSON.stringify({ applied: 2 }));
    response.statusCode = 422;
    response.end(JSON.stringify({ error: 'unsupported_input', index: 1 }));
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  try {
    const client = createClient({ url: `http://127.0.0.1:${server.address().port}` });
    await assert.rejects(client.input(Array.from({ length: 4 }, () => ({ type: 'releaseAll' }))),
      { code: 'UNSUPPORTED', applied: 3, data: { httpStatus: 422, index: 1, applied: 3 } });
  } finally {
    server.close();
    await once(server, 'close');
  }
});

test('custom HTTP transport enforces the overall request deadline', async () => {
  const server = createServer((request, response) => {
    response.writeHead(200, { 'content-type': 'application/json' });
    const interval = setInterval(() => response.write(' '), 10);
    response.on('close', () => clearInterval(interval));
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  try {
    const client = createClient({ url: `http://127.0.0.1:${server.address().port}`, connect: '127.0.0.1', timeout: 50 });
    await assert.rejects(client.capabilities(), { code: 'TIMEOUT' });
  } finally {
    server.closeAllConnections();
    await new Promise(resolve => server.close(resolve));
  }
});

function incompleteResponseServer() {
  return createServer((request, response) => {
    response.on('error', () => {});
    response.writeHead(200, { 'content-type': 'application/json', 'content-length': '128' });
    response.write('{"version":1', () => { if (response.socket) response.socket.end(); else response.destroy(); });
  });
}

function oversizedResponseServer(status) {
  return createServer((request, response) => {
    response.on('error', () => {});
    response.writeHead(status, { 'content-type': 'application/json' });
    const chunk = 'x'.repeat(64 * 1024);
    const limit = 8 * 1024 * 1024 + chunk.length * 2;
    let sent = 0;
    const pump = () => {
      try {
        while (sent < limit && !response.destroyed) {
          sent += chunk.length;
          if (!response.write(chunk)) { response.once('drain', pump); return; }
        }
        if (!response.destroyed) response.end();
      } catch {}
    };
    pump();
  });
}

async function withServer(server, run) {
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  try { await run(`http://127.0.0.1:${server.address().port}`); }
  finally {
    server.closeAllConnections();
    await new Promise(resolve => server.close(resolve));
  }
}

test('custom transport returns a normal response', async () => {
  const server = createServer((request, response) => {
    response.writeHead(200, { 'content-type': 'application/json' });
    response.end('{"version":7}');
  });
  await withServer(server, async (url) => {
    assert.deepEqual(await createClient({ url, connect: '127.0.0.1' }).capabilities(), { version: 7 });
  });
});

for (const [transport, options] of [['fetch', {}], ['custom', { connect: '127.0.0.1' }]]) {
  test(`${transport} transport reports an incomplete response as disconnected`, async () => {
    await withServer(incompleteResponseServer(), async (url) => {
      await assert.rejects(capabilities({ ...options, url, timeout: 5000 }), {
        code: 'DISCONNECTED', reason: 'disconnected',
      });
    });
  });
}

test('custom transport bounds success and error bodies', async () => {
  for (const status of [200, 500]) {
    await withServer(oversizedResponseServer(status), async (url) => {
      await assert.rejects(createClient({ url, connect: '127.0.0.1', timeout: 10000 }).capabilities(), { code: 'PROTOCOL_ERROR' });
    });
  }
});

test('fetch transport bounds success and error bodies', async () => {
  for (const status of [200, 500]) {
    await withServer(oversizedResponseServer(status), async (url) => {
      await assert.rejects(capabilities({ url, timeout: 10000 }), { code: 'PROTOCOL_ERROR' });
    });
  }
});

test('a token connection sends the type 12 auth frame on open', async () => {
  const original = globalThis.WebSocket;
  class AuthSocket extends EventTarget {
    static CLOSING = 2;
    constructor(url, protocols) {
      super();
      assert.equal(url.protocol, 'wss:');
      assert.deepEqual(protocols, ['nsl1']);
      this.readyState = 1;
      this.sent = [];
      AuthSocket.current = this;
      queueMicrotask(() => {
        this.dispatchEvent(new Event('open'));
        this.dispatchEvent(new MessageEvent('message', { data: nsl1Envelope(4, 7, 0, Buffer.from([5, 0, 2, 208])) }));
      });
    }
    send(data) { this.sent.push(Buffer.from(data)); }
    close() { this.readyState = 3; }
  }
  globalThis.WebSocket = AuthSocket;
  const credential = 'ab'.repeat(32);
  try {
    const session = await connect({ url: 'https://remote.invalid', token: credential });
    assert.equal(AuthSocket.current.sent.length, 1);
    assert.deepEqual(AuthSocket.current.sent[0], Buffer.from(encodeAuth(credential)));
    session.close();
  } finally { globalThis.WebSocket = original; }
});

test('a policy close reports forbidden and expired credentials as permission errors', async () => {
  const original = globalThis.WebSocket;
  for (const [reason, expected] of [['forbidden', 'forbidden'], ['grant ended', 'unauthorized'], ['token rotated', 'unauthorized']]) {
    class CloseSocket extends EventTarget {
      static CLOSING = 2;
      constructor() {
        super();
        this.readyState = 1;
        queueMicrotask(() => this.dispatchEvent(Object.assign(new Event('close'), { code: 1008, reason })));
      }
      send() {}
      close() { this.readyState = 3; }
    }
    globalThis.WebSocket = CloseSocket;
    try {
      await assert.rejects(connect({ url: 'https://remote.invalid', token: 'ab'.repeat(32) }), { reason: expected });
    } finally { globalThis.WebSocket = original; }
  }
});

test('control connections reject unsupported transport overrides', async () => {
  await assert.rejects(connect({ ca: 'ca.pem' }), { code: 'INVALID_ARGUMENT', message: /do not support ca, certificate, or connect/ });
  await assert.rejects(connect({ certificate: 'cert.pem' }), { code: 'INVALID_ARGUMENT', message: /do not support ca, certificate, or connect/ });
  await assert.rejects(connect({ connect: '127.0.0.1' }), { code: 'INVALID_ARGUMENT', message: /do not support ca, certificate, or connect/ });
});

class FakeSocket extends EventTarget {
  static CLOSING = 2;
  constructor(url, protocol) {
    super(); assert.equal(url.pathname, '/control'); assert.deepEqual(protocol, ['nsl1']);
    this.readyState = 1;
    FakeSocket.current = this;
    queueMicrotask(() => this.dispatchEvent(new MessageEvent('message', { data: nsl1Envelope(4, 7, 0, Buffer.from([5, 0, 2, 208])) })));
  }
  send(data) { this.sent = Buffer.from(data); }
  reply(sequence, status = 0) { this.dispatchEvent(new MessageEvent('message', { data: nsl1Envelope(5, 7, sequence, Buffer.from([status])) })); }
  close() { this.readyState = 3; this.dispatchEvent(new Event('close')); }
}

test('control input uses the protocol and awaits its matching acknowledgement', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  try {
    const session = await connect();
    assert.deepEqual(session.surface, { width: 1280, height: 720 });
    const pending = session.input({ type: 'buttonDown', button: 1, x: 0.5, y: 1 });
    const b = FakeSocket.current.sent;
    assert.equal(b.readUInt32BE(8), 7); assert.equal(b.readUInt32BE(12), 1);
    assert.equal(b[20], 4); assert.equal(b.readUInt16BE(22), 1);
    assert.equal(b.readUInt16BE(28), 32768); assert.equal(b.readUInt16BE(30), 65535);
    FakeSocket.current.reply(1); await pending;
    const rejected = session.input({ type: 'keyDown', key: 4 });
    FakeSocket.current.reply(2, 2);
    await assert.rejects(rejected, { code: 'UNSUPPORTED' });
    await assert.rejects(session.input({ type: 'pointerMove', x: NaN, y: 0 }), { code: 'INVALID_ARGUMENT' });
    for (const type of ['__proto__', 'toString', null]) await assert.rejects(session.input({ type }), { code: 'INVALID_ARGUMENT' });
    session.close();
    await assert.rejects(session.input({ type: 'releaseAll' }), { code: 'DISCONNECTED' });
  } finally { globalThis.WebSocket = original; }
});

test('input timeout closes the session and rejects other pending input', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  try {
    const session = await connect({ timeout: 30 });
    const first = session.input({ type: 'releaseAll' });
    const second = session.input({ type: 'releaseAll' });
    const results = await Promise.allSettled([first, second]);
    assert.equal(results[0].reason.code, 'TIMEOUT');
    assert.equal(results[1].reason.code, 'DISCONNECTED');
    assert.equal(FakeSocket.current.readyState, 3);
  } finally { globalThis.WebSocket = original; }
});

test('malformed response closes session and rejects pending input', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  try {
    const session = await connect();
    const pending = session.input({ type: 'releaseAll' });
    FakeSocket.current.dispatchEvent(new MessageEvent('message', { data: nsl1Envelope(5, 99, 1, Buffer.from([0])) }));
    await assert.rejects(pending, { code: 'PROTOCOL_ERROR' });
    assert.equal(FakeSocket.current.readyState, 3);
  } finally { globalThis.WebSocket = original; }
});

test('control bounds outstanding input and rejects it when closed', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  try {
    const session = await connect();
    const pending = Array.from({ length: 32 }, () => session.input({ type: 'releaseAll' }));
    const results = Promise.allSettled(pending);
    await assert.rejects(session.input({ type: 'releaseAll' }), { code: 'BUSY' });
    session.close();
    assert.ok((await results).every(result => result.reason.code === 'DISCONNECTED'));
  } finally { globalThis.WebSocket = original; }
});

test('disconnect rejects in-flight input', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  try {
    const session = await connect();
    const pending = session.input({ type: 'releaseAll' });
    FakeSocket.current.close();
    await assert.rejects(pending, { code: 'DISCONNECTED' });
  } finally { globalThis.WebSocket = original; }
});

test('connection failure closes the socket before rejecting', async () => {
  const original = globalThis.WebSocket;
  class FailedSocket extends EventTarget {
    static CLOSING = 2;
    constructor() { super(); this.readyState = 0; FailedSocket.current = this; queueMicrotask(() => this.dispatchEvent(new Event('error'))); }
    close() { this.readyState = 3; this.dispatchEvent(new Event('close')); }
  }
  globalThis.WebSocket = FailedSocket;
  try {
    await assert.rejects(connect(), { code: 'NETWORK_ERROR' });
    assert.equal(FailedSocket.current.readyState, 3);
  } finally { globalThis.WebSocket = original; }
});

test('JSON parse errors and body timeouts have stable codes', async () => {
  const original = globalThis.fetch;
  try {
    globalThis.fetch = async () => new Response('{');
    await assert.rejects(capabilities(), { code: 'PROTOCOL_ERROR' });
    globalThis.fetch = async () => new Response(new ReadableStream({ pull() { return new Promise(() => {}); } }));
    await assert.rejects(capabilities({ timeout: 20 }), { code: 'TIMEOUT' });
  } finally { globalThis.fetch = original; }
});

test('aborting during a fetch response body reports cancellation', async () => {
  const original = globalThis.fetch;
  const abort = new AbortController();
  try {
    globalThis.fetch = async (_url, { signal }) => new Response(new ReadableStream({
      pull(body) {
        abort.abort();
        body.error(signal.reason);
      },
    }, { highWaterMark: 0 }));
    await assert.rejects(capabilities({ signal: abort.signal }), { code: 'CANCELED', reason: 'canceled' });
  } finally { globalThis.fetch = original; }
});

test('HTTP error bodies distinguish screenshot contention from service failure', async () => {
  const original = globalThis.fetch;
  try {
    globalThis.fetch = async () => new Response('{"error":"busy"}', { status: 503 });
    await assert.rejects(capabilities(), { code: 'BUSY', reason: 'busy', class: 'conflict' });
    globalThis.fetch = async () => new Response('{"error":"screenshot_unavailable"}', { status: 503 });
    await assert.rejects(capabilities(), {
      code: 'HTTP_ERROR', reason: 'component_failed', class: 'platform',
      message: 'The engine could not take a screenshot. Read the engine log with screen-relay logs engine.',
    });
  } finally { globalThis.fetch = original; }
});

test('screenshot body failures and file failures have stable codes', async () => {
  const originalSocket = globalThis.WebSocket, originalFetch = globalThis.fetch;
  globalThis.WebSocket = FakeSocket;
  try {
    const session = await connect();
    globalThis.fetch = async () => new Response(new ReadableStream({ pull(controller) { controller.error(new Error('broken body')); } }));
    await assert.rejects(session.screenshot(), { code: 'DISCONNECTED', reason: 'disconnected' });
    globalThis.fetch = async () => new Response(new Uint8Array([1, 2, 3]));
    await assert.rejects(session.screenshot('/nonexistent-directory/screen.png'), { code: 'IO_ERROR' });
    session.close();
  } finally { globalThis.WebSocket = originalSocket; globalThis.fetch = originalFetch; }
});

test('SDK screenshots do not open a control connection', async () => {
  const original = globalThis.WebSocket, originalFetch = globalThis.fetch;
  globalThis.WebSocket = class { constructor() { throw new Error('Unexpected control connection'); } };
  globalThis.fetch = async url => { assert.equal(url.pathname, '/screenshot.png'); assert.equal(url.search, ''); return new Response(new Uint8Array([1, 2, 3])); };
  try {
    assert.deepEqual(await screenshot(), Buffer.from([1, 2, 3]));
  } finally {
    globalThis.WebSocket = original; globalThis.fetch = originalFetch;
  }
});

test('remote credentials require HTTPS and are not forwarded through redirects', async () => {
  const token = 'ab'.repeat(32);
  for (const options of [
    { url: 'http://remote.invalid', token },
    { url: 'https://remote.invalid' },
    { url: 'https://remote.invalid', token: 'short' },
    { url: 'https://user:password@remote.invalid', token },
    { url: 'https://remote.invalid/path', token },
  ]) await assert.rejects(capabilities(options), { code: 'INVALID_ARGUMENT' });
  let redirected = 0;
  const target = createServer((req, res) => { redirected++; res.end('{}'); });
  target.listen(0, '127.0.0.1'); await once(target, 'listening');
  const server = createServer((req, res) => {
    if (req.headers.authorization !== `Bearer ${token}`) { res.writeHead(401); res.end('{}'); }
    else if (req.url === '/screenshot.png') { res.writeHead(302, { Location: `http://127.0.0.1:${target.address().port}/` }); res.end(); }
    else { res.setHeader('Content-Type', 'application/json'); res.end('{"version":1}'); }
  });
  server.listen(0, '127.0.0.1'); await once(server, 'listening');
  const url = `http://127.0.0.1:${server.address().port}`;
  try {
    await assert.rejects(capabilities({ url }), { code: 'UNAUTHORIZED' });
    assert.deepEqual(await capabilities({ url, token }), { version: 1 });
    await assert.rejects(screenshot({ url, token }), { code: 'NETWORK_ERROR' });
    assert.equal(redirected, 0);
  } finally {
    server.closeAllConnections(); target.closeAllConnections();
    await Promise.all([new Promise(resolve => server.close(resolve)), new Promise(resolve => target.close(resolve))]);
  }
});

test('a refused control connection reports busy', async () => {
  const original = globalThis.WebSocket;
  class RefusedSocket extends EventTarget {
    static CLOSING = 2;
    constructor() { super(); this.readyState = 1; queueMicrotask(() => { this.readyState = 3; this.dispatchEvent(Object.assign(new Event('close'), { code: 4003 })); }); }
    close() { this.readyState = 3; }
    send() {}
  }
  globalThis.WebSocket = RefusedSocket;
  try {
    await assert.rejects(connect(), { code: 'BUSY', reason: 'busy' });
  } finally { globalThis.WebSocket = original; }
});

test('takeover ends session input and screenshots but leaves HTTP status and capabilities available', async () => {
  const server = createServer((request, response) => {
    response.writeHead(['/capabilities', '/metrics'].includes(request.url) ? 200 : 404, { 'content-type': 'application/json' });
    response.end(JSON.stringify({ path: request.url }));
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  try {
    const session = await connect({ url: `http://127.0.0.1:${server.address().port}` });
    const pending = session.input({ type: 'releaseAll' });
    FakeSocket.current.readyState = 3;
    FakeSocket.current.dispatchEvent(Object.assign(new Event('close'), { code: 4001 }));
    await assert.rejects(pending, { reason: 'control_taken' });
    await assert.rejects(session.input({ type: 'releaseAll' }), { reason: 'control_taken' });
    await assert.rejects(session.screenshot(), { reason: 'control_taken' });
    assert.deepEqual(await session.capabilities(), { path: '/capabilities' });
    assert.deepEqual(await session.status(), { path: '/metrics' });
  } finally {
    globalThis.WebSocket = original;
    await new Promise(resolve => server.close(resolve));
  }
});

test('clipboard text round-trips as UTF-8 and engine refusals keep their reasons', async () => {
  let stored = '', error;
  const server = createServer(async (request, response) => {
    response.setHeader('content-type', 'application/json');
    if (error) { response.writeHead(503); return response.end(JSON.stringify({ error })); }
    if (request.method === 'GET') return response.end(JSON.stringify({ text: stored }));
    const chunks = [];
    for await (const chunk of request) chunks.push(chunk);
    stored = Buffer.concat(chunks).toString('utf8');
    response.end(JSON.stringify({ length: Buffer.concat(chunks).length }));
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  try {
    const client = createClient({ url: `http://127.0.0.1:${server.address().port}` });
    await client.setClipboard('naïve ✓ 🚀\nline');
    assert.equal(await client.clipboard(), 'naïve ✓ 🚀\nline');
    await client.setClipboard('');
    assert.equal(await client.clipboard(), '');
    await assert.rejects(client.setClipboard('a\0b'), { reason: 'invalid_input' });
    await assert.rejects(client.setClipboard('é'.repeat(131073)), { reason: 'invalid_input' });
    error = 'clipboard_unavailable';
    await assert.rejects(client.clipboard(), { reason: 'clipboard_unavailable' });
    error = 'clipboard_busy';
    await assert.rejects(client.clipboard(), { reason: 'busy', hint: 'Wait briefly, then retry.' });
  } finally {
    server.close();
    await once(server, 'close');
  }
});

test('screenshots pass width, format, and quality query options', async () => {
  const seen = [];
  const body = Buffer.from([0xff, 0xd8, 0xff, 0xe0, 0x11, 0x22, 0x33]);
  const server = createServer((request, response) => {
    seen.push(request.url);
    response.writeHead(200, { 'content-type': 'application/octet-stream' });
    response.end(body);
  });
  await withServer(server, async (url) => {
    assert.deepEqual(await screenshot({ url }), body);
    assert.deepEqual(await screenshot({ url, width: 640 }), body);
    assert.deepEqual(await screenshot({ url, format: 'png' }), body);
    assert.deepEqual(await screenshot({ url, quality: 55, format: 'jpeg', width: 1024 }), body);
    const client = createClient({ url });
    assert.deepEqual(await client.screenshot(), body);
    assert.deepEqual(await client.screenshot({ width: 1024, format: 'jpeg', quality: 55 }), body);
    const original = globalThis.WebSocket;
    globalThis.WebSocket = FakeSocket;
    try {
      const session = await connect({ url });
      assert.deepEqual(await session.screenshot(undefined, { width: 1024, format: 'jpeg', quality: 55 }), body);
      session.close();
    } finally {
      globalThis.WebSocket = original;
    }
    assert.deepEqual(seen, [
      '/screenshot.png',
      '/screenshot?width=640',
      '/screenshot?format=png',
      '/screenshot?width=1024&format=jpeg&quality=55',
      '/screenshot.png',
      '/screenshot?width=1024&format=jpeg&quality=55',
      '/screenshot?width=1024&format=jpeg&quality=55',
    ]);
  });
});

test('session screenshots ignore transport and connection keys on screenshot options', async () => {
  const seen = [];
  const body = Buffer.from([0xff, 0xd8, 0xff, 0xe0, 0x11, 0x22, 0x33]);
  const token = 'ab'.repeat(32);
  class TokenSocket extends EventTarget {
    static CLOSING = 2;
    constructor(url, protocol) {
      super();
      assert.equal(url.pathname, '/control');
      assert.deepEqual(protocol, ['nsl1', `bearer.${token}`]);
      this.readyState = 1;
      queueMicrotask(() => this.dispatchEvent(new MessageEvent('message', { data: nsl1Envelope(4, 7, 0, Buffer.from([5, 0, 2, 208])) })));
    }
    send() {}
    close() { this.readyState = 3; this.dispatchEvent(new Event('close')); }
  }
  const server = createServer((request, response) => {
    seen.push({ url: request.url, authorization: request.headers.authorization });
    response.writeHead(200, { 'content-type': 'application/octet-stream' });
    response.end(body);
  });
  await withServer(server, async (url) => {
    const original = globalThis.WebSocket;
    globalThis.WebSocket = TokenSocket;
    try {
      const session = await connect({ url, token });
      const bytes = await session.screenshot(undefined, {
        format: 'jpeg',
        connect: 'http://127.0.0.1:1',
        token: 'evil',
        url: 'http://127.0.0.1:1',
      });
      assert.deepEqual(bytes, body);
      session.close();
    } finally {
      globalThis.WebSocket = original;
    }
    assert.deepEqual(seen, [{ url: '/screenshot?format=jpeg', authorization: `Bearer ${token}` }]);
  });
});

test('screenshot options are validated before sending', async () => {
  const originalFetch = globalThis.fetch;
  let requests = 0;
  globalThis.fetch = async () => { requests += 1; return new Response(new Uint8Array([1, 2, 3])); };
  try {
    const invalid = [
      [{ quality: 55 }, 'quality is only supported when format is "jpeg".'],
      [{ format: 'png', quality: 55 }, 'quality is only supported when format is "jpeg".'],
      [{ format: 'webp' }, /format/],
      [{ format: 1 }, /format/],
      [{ width: 0 }, /width/],
      [{ width: 16385 }, /width/],
      [{ width: 12.5 }, /width/],
      [{ format: 'jpeg', quality: 0 }, /quality/],
      [{ format: 'jpeg', quality: 101 }, /quality/],
      [{ format: 'jpeg', quality: 55.5 }, /quality/],
    ];
    for (const [options, message] of invalid) {
      await assert.rejects(screenshot(options), { code: 'INVALID_ARGUMENT', reason: 'invalid_option', message });
      await assert.rejects(createClient().screenshot(options), { code: 'INVALID_ARGUMENT', reason: 'invalid_option', message });
    }
    assert.equal(requests, 0);
    assert.deepEqual(await screenshot({ width: 1, format: 'jpeg', quality: 1 }), Buffer.from([1, 2, 3]));
    assert.deepEqual(await screenshot({ width: 16384, format: 'jpeg', quality: 100 }), Buffer.from([1, 2, 3]));
    assert.equal(requests, 2);
  } finally {
    globalThis.fetch = originalFetch;
  }
  const originalSocket = globalThis.WebSocket;
  globalThis.WebSocket = FakeSocket;
  try {
    const session = await connect();
    await assert.rejects(session.screenshot(undefined, { quality: 55 }), {
      code: 'INVALID_ARGUMENT', reason: 'invalid_option', message: 'quality is only supported when format is "jpeg".',
    });
    session.close();
  } finally {
    globalThis.WebSocket = originalSocket;
  }
});

const sseReady = (width = 1280, height = 720) => `event: ready\ndata: ${JSON.stringify({ width, height })}\n\n`;
const sseDamage = (event) => `id: ${event.sequence}\nevent: damage\ndata: ${JSON.stringify(event)}\n\n`;
const sseTransports = [['fetch', {}], ['custom', { connect: '127.0.0.1' }]];

for (const [transport, extra] of sseTransports) {
  test(`${transport} damage events expose the surface and parse damage frames`, async () => {
    const requests = [];
    const token = 'ab'.repeat(32);
    const server = createServer((request, response) => {
      requests.push({
        method: request.method,
        url: request.url,
        accept: request.headers.accept,
        authorization: request.headers.authorization,
      });
      response.writeHead(200, { 'content-type': 'Text/Event-Stream; charset=utf-8' });
      response.write(sseReady(1280, 720));
      response.write(': keepalive\n\n');
      response.write('event: future\ndata: {"ignored":true}\n\n');
      response.write(sseDamage({
        sequence: 42, timestamp_us: 1234567, width: 1920, height: 1080, full: false,
        rects: [{ x: 1, y: 2, width: 3, height: 4 }, { x: 10, y: 20, width: 30, height: 40 }],
      }));
      response.write(sseDamage({ sequence: 43, timestamp_us: 7654321, width: 1920, height: 1080, full: true, rects: [] }));
    });
    await withServer(server, async (url) => {
      const stream = await damageEvents({ ...extra, url, token, timeout: 5000 });
      assert.deepEqual(stream.surface, { width: 1280, height: 720 });
      const iterator = stream[Symbol.asyncIterator]();
      assert.deepEqual(await iterator.next(), {
        done: false,
        value: {
          sequence: 42, timestampUs: 1234567, width: 1920, height: 1080, full: false,
          rects: [{ x: 1, y: 2, width: 3, height: 4 }, { x: 10, y: 20, width: 30, height: 40 }],
        },
      });
      assert.deepEqual(await iterator.next(), {
        done: false,
        value: { sequence: 43, timestampUs: 7654321, width: 1920, height: 1080, full: true, rects: [] },
      });
      stream.close();
      assert.deepEqual(await iterator.next(), { value: undefined, done: true });
      assert.deepEqual(requests, [{ method: 'GET', url: '/events', accept: 'text/event-stream', authorization: `Bearer ${token}` }]);
    });
  });

  test(`${transport} damage events parse frames split across chunks and CRLF line endings`, async () => {
    const server = createServer(async (request, response) => {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.write('event: ready\r\ndata: {"wid');
      await new Promise(resolve => setTimeout(resolve, 20));
      response.write('th":800,"heigh');
      await new Promise(resolve => setTimeout(resolve, 20));
      response.write('t":600}\r');
      await new Promise(resolve => setTimeout(resolve, 20));
      response.write('\n\r\n: comment\r\n\r\nevent: damage\r\ndata: {"sequence":1,"timestamp_us":10,"width":800,"height":600,"full":false,"rects":[{"x":0,"y":0,"width":10,"height":20}]}\r\n');
      await new Promise(resolve => setTimeout(resolve, 20));
      response.write('\r\n');
    });
    await withServer(server, async (url) => {
      const stream = await damageEvents({ ...extra, url, timeout: 5000 });
      assert.deepEqual(stream.surface, { width: 800, height: 600 });
      const iterator = stream[Symbol.asyncIterator]();
      assert.deepEqual(await iterator.next(), {
        done: false,
        value: { sequence: 1, timestampUs: 10, width: 800, height: 600, full: false, rects: [{ x: 0, y: 0, width: 10, height: 20 }] },
      });
      stream.close();
    });
  });

  test(`${transport} damage events accept a UTF-8 BOM at the start of the stream`, async () => {
    for (const split of [false, true]) {
      const server = createServer(async (request, response) => {
        response.writeHead(200, { 'content-type': 'text/event-stream' });
        const bom = Buffer.from([0xef, 0xbb, 0xbf]);
        if (!split) {
          response.write(bom);
          response.write(sseReady(800, 600));
          return;
        }
        response.write(bom.subarray(0, 2));
        await new Promise(resolve => setTimeout(resolve, 20));
        response.write(bom.subarray(2));
        await new Promise(resolve => setTimeout(resolve, 20));
        response.write(sseReady(800, 600));
      });
      await withServer(server, async (url) => {
        const stream = await damageEvents({ ...extra, url, timeout: 5000 });
        assert.deepEqual(stream.surface, { width: 800, height: 600 });
        stream.close();
      });
    }
  });

  test(`${transport} damage events reject overlong SSE lines`, async () => {
    let closed;
    const server = createServer((request, response) => {
      response.on('error', () => {});
      closed = new Promise(resolve => response.on('close', resolve));
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.write(sseReady(800, 600));
      response.write(`data: ${'x'.repeat(64 * 1024)}`);
    });
    await withServer(server, async (url) => {
      const stream = await damageEvents({ ...extra, url, timeout: 5000 });
      const iterator = stream[Symbol.asyncIterator]();
      await assert.rejects(iterator.next(), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
      await assert.rejects(iterator.next(), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
      await closed;
    });
  });

  test(`${transport} damage events reject overlong multi-line event data`, async () => {
    let closed;
    const server = createServer((request, response) => {
      response.on('error', () => {});
      closed = new Promise(resolve => response.on('close', resolve));
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.write(sseReady(800, 600));
      for (let line = 0; line < 17; line++) response.write(`data: ${'a'.repeat(4096)}\n`);
    });
    await withServer(server, async (url) => {
      const stream = await damageEvents({ ...extra, url, timeout: 5000 });
      const iterator = stream[Symbol.asyncIterator]();
      await assert.rejects(iterator.next(), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
      await assert.rejects(iterator.next(), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
      await closed;
    });
  });

  test(`${transport} damage events dispatch CR-only frames split across chunks`, async () => {
    const server = createServer(async (request, response) => {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.write('event: ready\rdata: {"width":800,');
      await new Promise(resolve => setTimeout(resolve, 20));
      response.write('"height":600}\r');
      await new Promise(resolve => setTimeout(resolve, 20));
      response.write('\r');
    });
    await withServer(server, async (url) => {
      const stream = await damageEvents({ ...extra, url, timeout: 5000 });
      assert.deepEqual(stream.surface, { width: 800, height: 600 });
      stream.close();
      assert.deepEqual(await stream[Symbol.asyncIterator]().next(), { value: undefined, done: true });
    });
  });

  test(`${transport} damage events time out before ready and stay open after ready`, async () => {
    const silent = createServer((request, response) => {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
    });
    await withServer(silent, async (url) => {
      await assert.rejects(damageEvents({ ...extra, url, timeout: 150 }), { code: 'TIMEOUT', reason: 'timeout' });
    });
    const delayed = createServer((request, response) => {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.write(sseReady(640, 480));
      setTimeout(() => response.write(sseDamage({ sequence: 5, timestamp_us: 9, width: 640, height: 480, full: true, rects: [] })), 400);
    });
    await withServer(delayed, async (url) => {
      const stream = await damageEvents({ ...extra, url, timeout: 150 });
      const iterator = stream[Symbol.asyncIterator]();
      assert.deepEqual(await iterator.next(), {
        done: false,
        value: { sequence: 5, timestampUs: 9, width: 640, height: 480, full: true, rects: [] },
      });
      stream.close();
    });
  });

  test(`${transport} damage streams close the server connection on break and close`, async () => {
    const closed = [];
    const server = createServer((request, response) => {
      closed.push(new Promise(resolve => response.on('close', resolve)));
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.write(sseReady(1024, 768));
      response.write(sseDamage({ sequence: 1, timestamp_us: 1, width: 1024, height: 768, full: true, rects: [] }));
      response.write(sseDamage({ sequence: 2, timestamp_us: 2, width: 1024, height: 768, full: true, rects: [] }));
    });
    await withServer(server, async (url) => {
      const first = await damageEvents({ ...extra, url, timeout: 5000 });
      for await (const event of first) {
        assert.equal(event.sequence, 1);
        break;
      }
      await closed[0];
      const second = await damageEvents({ ...extra, url, timeout: 5000 });
      const iterator = second[Symbol.asyncIterator]();
      second.close();
      second.close();
      assert.deepEqual(await iterator.next(), { value: undefined, done: true });
      await closed[1];
    });
  });

  test(`${transport} damage streams reject iteration on unexpected disconnect`, async () => {
    let drop = () => {};
    let count = 0;
    const server = createServer((request, response) => {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.write(sseReady(800, 600));
      const mode = count++;
      drop = mode === 0 ? () => response.end() : () => response.socket.destroy();
    });
    await withServer(server, async (url) => {
      for (let round = 0; round < 2; round++) {
        const stream = await damageEvents({ ...extra, url, timeout: 5000 });
        const iterator = stream[Symbol.asyncIterator]();
        const pending = iterator.next();
        drop();
        await assert.rejects(pending, { code: 'DISCONNECTED', reason: 'disconnected' });
        await assert.rejects(iterator.next(), { code: 'DISCONNECTED', reason: 'disconnected' });
      }
    });
  });

  test(`${transport} damage events map HTTP and content-type failures`, async () => {
    const failures = [
      { status: 401, body: '{"error":"unauthorized"}', expected: { code: 'UNAUTHORIZED', reason: 'unauthorized' } },
      { status: 503, body: '{"error":"busy"}', expected: { code: 'BUSY', reason: 'busy', data: { httpStatus: 503 } } },
      { status: 302, body: '', headers: { location: 'http://127.0.0.1:1/events' }, expected: { code: 'HTTP_ERROR', reason: 'component_failed' } },
    ];
    for (const failure of failures) {
      const server = createServer((request, response) => {
        response.writeHead(failure.status, { 'content-type': 'application/json', ...(failure.headers ?? {}) });
        response.end(failure.body);
      });
      await withServer(server, async (url) => {
        await assert.rejects(damageEvents({ ...extra, url, timeout: 5000 }), failure.expected);
      });
    }
    const wrongType = createServer((request, response) => {
      response.writeHead(200, { 'content-type': 'application/json' });
      response.end('{"ok":true}');
    });
    await withServer(wrongType, async (url) => {
      await assert.rejects(damageEvents({ ...extra, url, timeout: 5000 }), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
    });
    const fakeStream = createServer((request, response) => {
      response.writeHead(200, { 'content-type': 'text/event-streaming' });
      response.end(sseReady(800, 600));
    });
    await withServer(fakeStream, async (url) => {
      await assert.rejects(damageEvents({ ...extra, url, timeout: 5000 }), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
    });
    const combined = createServer((request, response) => {
      response.setHeader('Content-Type', 'text/event-stream; charset=utf-8, text/html');
      response.end(sseReady(800, 600));
    });
    await withServer(combined, async (url) => {
      await assert.rejects(damageEvents({ ...extra, url, timeout: 5000 }), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
    });
  });

  test(`${transport} damage events parse fragmented error bodies and reject oversized ones`, async () => {
    const fragmented = createServer(async (request, response) => {
      response.writeHead(503, { 'content-type': 'application/json' });
      for (const byte of Buffer.from('{"error":"busy"}')) {
        response.write(Buffer.from([byte]));
        await new Promise(resolve => setTimeout(resolve, 1));
      }
      response.end();
    });
    await withServer(fragmented, async (url) => {
      await assert.rejects(damageEvents({ ...extra, url, timeout: 5000 }), { code: 'BUSY', reason: 'busy', data: { httpStatus: 503 } });
    });
    const resetBeforeReady = createServer((request, response) => {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.flushHeaders();
      setTimeout(() => { response.socket?.resetAndDestroy(); }, 10);
    });
    await withServer(resetBeforeReady, async (url) => {
      await assert.rejects(damageEvents({ ...extra, url, timeout: 5000 }), { code: 'DISCONNECTED', reason: 'disconnected' });
    });
    let closed;
    const oversized = createServer((request, response) => {
      response.on('error', () => {});
      closed = new Promise(resolve => response.on('close', resolve));
      response.writeHead(503, { 'content-type': 'application/json' });
      const chunk = Buffer.alloc(1024, 0x78);
      const limit = 8 * 1024 * 1024 + chunk.length * 2;
      let sent = 0;
      const pump = () => {
        try {
          while (sent < limit && !response.destroyed) {
            sent += chunk.length;
            if (!response.write(chunk)) { response.once('drain', pump); return; }
          }
          if (!response.destroyed) response.end();
        } catch {}
      };
      pump();
    });
    await withServer(oversized, async (url) => {
      await assert.rejects(damageEvents({ ...extra, url, timeout: 10000 }), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
      await closed;
    });
  });

  test(`${transport} damage events honor abort signals before and after ready`, async () => {
    await assert.rejects(damageEvents({ ...extra, url: 'http://127.0.0.1:1', signal: AbortSignal.abort(), timeout: 5000 }), { code: 'CANCELED', reason: 'canceled' });
    let reachedServer;
    const reached = new Promise(resolve => { reachedServer = resolve; });
    const pendingServer = createServer((request, response) => {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      reachedServer();
    });
    await withServer(pendingServer, async (url) => {
      const controller = new AbortController();
      const opening = damageEvents({ ...extra, url, signal: controller.signal, timeout: 5000 });
      await reached;
      controller.abort();
      await assert.rejects(opening, { code: 'CANCELED', reason: 'canceled' });
    });
    const readyServer = createServer((request, response) => {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.write(sseReady(800, 600));
    });
    await withServer(readyServer, async (url) => {
      const controller = new AbortController();
      const stream = await damageEvents({ ...extra, url, signal: controller.signal, timeout: 5000 });
      const iterator = stream[Symbol.asyncIterator]();
      const pending = iterator.next();
      controller.abort();
      await assert.rejects(pending, { code: 'CANCELED', reason: 'canceled' });
      await assert.rejects(iterator.next(), { code: 'CANCELED', reason: 'canceled' });
    });
  });
}

for (const [transport, extra] of sseTransports) {
  test(`${transport} damage events reject duplicate content-type headers`, async () => {
    const server = createServer((request, response) => {
      response.setHeader('Content-Type', ['text/event-stream; charset=utf-8', 'text/html']);
      response.end(sseReady(800, 600));
    });
    await withServer(server, async (url) => {
      await assert.rejects(damageEvents({ ...extra, url, timeout: 5000 }), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
    });
  });
}

test('damage events coalesce the queue tail when the local queue overflows', async () => {
  const server = createServer((request, response) => {
    response.writeHead(200, { 'content-type': 'text/event-stream' });
    const frames = Array.from({ length: 100 }, (_, index) => sseDamage({
      sequence: index + 1,
      timestamp_us: (index + 1) * 10,
      width: 800,
      height: 600,
      full: false,
      rects: [{ x: 0, y: 0, width: 10, height: 10 }],
    })).join('');
    response.write(sseReady(800, 600) + frames);
  });
  await withServer(server, async (url) => {
    const stream = await damageEvents({ url, timeout: 5000 });
    await new Promise(resolve => setTimeout(resolve, 50));
    const iterator = stream[Symbol.asyncIterator]();
    for (let sequence = 1; sequence <= 63; sequence++) {
      assert.deepEqual(await iterator.next(), {
        done: false,
        value: {
          sequence,
          timestampUs: sequence * 10,
          width: 800,
          height: 600,
          full: false,
          rects: [{ x: 0, y: 0, width: 10, height: 10 }],
        },
      });
    }
    assert.deepEqual(await iterator.next(), {
      done: false,
      value: { sequence: 100, timestampUs: 1000, width: 800, height: 600, full: true, rects: [] },
    });
    stream.close();
    assert.deepEqual(await iterator.next(), { value: undefined, done: true });
  });
});

test('damage events reject rects outside the surface, oversized lists, and mismatched full flags', async () => {
  const rect = { x: 0, y: 0, width: 10, height: 10 };
  const base = { sequence: 1, timestamp_us: 1, width: 800, height: 600 };
  const cases = [
    { ...base, full: false, rects: [{ x: 795, y: 0, width: 10, height: 10 }] },
    { ...base, full: false, rects: [{ x: 0, y: 595, width: 10, height: 10 }] },
    { ...base, full: false, rects: Array.from({ length: 65 }, () => rect) },
    { ...base, full: true, rects: [rect] },
    { ...base, full: false, rects: [] },
  ];
  for (const payload of cases) {
    const server = createServer((request, response) => {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.write(sseReady(800, 600));
      response.write(sseDamage(payload));
    });
    await withServer(server, async (url) => {
      const stream = await damageEvents({ url, timeout: 5000 });
      const iterator = stream[Symbol.asyncIterator]();
      await assert.rejects(iterator.next(), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
      stream.close();
    });
  }
});

test('damage events reject malformed ready and damage frames', async () => {
  const badReady = createServer((request, response) => {
    response.writeHead(200, { 'content-type': 'text/event-stream' });
    response.end('event: ready\ndata: {"width":0,"height":600}\n\n');
  });
  await withServer(badReady, async (url) => {
    await assert.rejects(damageEvents({ url, timeout: 5000 }), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
  });
  const wrongEvent = createServer((request, response) => {
    response.writeHead(200, { 'content-type': 'text/event-stream' });
    response.end(sseDamage({ sequence: 1, timestamp_us: 1, width: 800, height: 600, full: true, rects: [] }));
  });
  await withServer(wrongEvent, async (url) => {
    await assert.rejects(damageEvents({ url, timeout: 5000 }), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
  });
  const badDamage = createServer((request, response) => {
    response.writeHead(200, { 'content-type': 'text/event-stream' });
    response.write(sseReady(800, 600));
    response.write('event: damage\ndata: {"sequence":"1"}\n\n');
  });
  await withServer(badDamage, async (url) => {
    const stream = await damageEvents({ url, timeout: 5000 });
    const iterator = stream[Symbol.asyncIterator]();
    await assert.rejects(iterator.next(), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
    await assert.rejects(iterator.next(), { code: 'PROTOCOL_ERROR', reason: 'protocol_error' });
  });
});

test('client damageEvents opens streams and combines call abort signals', async () => {
  let count = 0;
  const server = createServer((request, response) => {
    response.writeHead(200, { 'content-type': 'text/event-stream' });
    response.write(sseReady(640, 480));
    if (count++ === 0) response.write(sseDamage({ sequence: 7, timestamp_us: 70, width: 640, height: 480, full: true, rects: [] }));
  });
  await withServer(server, async (url) => {
    const client = createClient({ url });
    const stream = await client.damageEvents();
    assert.deepEqual(stream.surface, { width: 640, height: 480 });
    const iterator = stream[Symbol.asyncIterator]();
    assert.deepEqual(await iterator.next(), {
      done: false,
      value: { sequence: 7, timestampUs: 70, width: 640, height: 480, full: true, rects: [] },
    });
    stream.close();
    const controller = new AbortController();
    const second = await client.damageEvents({ signal: controller.signal });
    const pending = second[Symbol.asyncIterator]().next();
    controller.abort();
    await assert.rejects(pending, { code: 'CANCELED', reason: 'canceled' });
  });
});

test('custom transport damage events send the Host header for connect', async () => {
  let headers;
  const server = createServer((request, response) => {
    headers = request.headers;
    response.writeHead(200, { 'content-type': 'text/event-stream' });
    response.write(sseReady(320, 240));
  });
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  try {
    const port = server.address().port;
    const stream = await damageEvents({ url: `http://localhost:${port}`, connect: '127.0.0.1', timeout: 5000 });
    assert.equal(headers.host, `localhost:${port}`);
    assert.equal(headers.accept, 'text/event-stream');
    assert.equal(headers.authorization, undefined);
    assert.deepEqual(stream.surface, { width: 320, height: 240 });
    stream.close();
  } finally {
    server.closeAllConnections();
    await new Promise(resolve => server.close(resolve));
  }
});

test('damage events drain queued frames before reporting remote disconnect', async () => {
  for (const [transport, extra] of sseTransports) {
    const server = createServer((request, response) => {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.write(sseReady(800, 600));
      response.write(sseDamage({ sequence: 1, timestamp_us: 10, width: 800, height: 600, full: false, rects: [{ x: 0, y: 0, width: 10, height: 10 }] }));
      response.end(sseDamage({ sequence: 2, timestamp_us: 20, width: 800, height: 600, full: true, rects: [] }));
    });
    await withServer(server, async (url) => {
      const stream = await damageEvents({ url, timeout: 5000, ...extra });
      await new Promise((resolve) => setTimeout(resolve, 30));
      const iterator = stream[Symbol.asyncIterator]();
      const first = await iterator.next();
      const second = await iterator.next();
      assert.equal(first.done, false, transport);
      assert.equal(first.value.sequence, 1, transport);
      assert.equal(second.done, false, transport);
      assert.equal(second.value.sequence, 2, transport);
      await assert.rejects(iterator.next(), { code: 'DISCONNECTED', reason: 'disconnected' });
    });
  }
});
