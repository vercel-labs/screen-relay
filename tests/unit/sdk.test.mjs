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

function inputServer(capabilities = () => ({ body: { max_input_batch: 8 } })) {
  const requests = { capabilities: 0, lengths: [] };
  const server = createServer(async (request, response) => {
    response.setHeader('content-type', 'application/json');
    if (request.url === '/capabilities') {
      requests.capabilities += 1;
      const { status = 200, body } = await capabilities(requests);
      response.writeHead(status);
      return response.end(JSON.stringify(body));
    }
    const chunks = [];
    for await (const chunk of request) chunks.push(chunk);
    const body = Buffer.concat(chunks);
    requests.lengths.push(body.length);
    response.end(JSON.stringify({ applied: body.length / 16 }));
  });
  return { server, requests };
}

test('a client reads the batch limit once for concurrent and later input', async () => {
  const { server, requests } = inputServer();
  await withServer(server, async (url) => {
    const client = createClient({ url });
    assert.deepEqual(await Promise.all([client.click(0.25, 0.25), client.click(0.75, 0.75)]), [{ events: 2 }, { events: 2 }]);
    assert.deepEqual(await client.move(0.5, 0.5), { events: 1 });
    assert.deepEqual(requests, { capabilities: 1, lengths: [32, 32, 16] });
  });
});

test('a failed capabilities read is not cached for the next input', async () => {
  const { server, requests } = inputServer(state => state.capabilities === 1
    ? { status: 503, body: { error: 'busy' } }
    : { body: { max_input_batch: 8 } });
  await withServer(server, async (url) => {
    const client = createClient({ url });
    await assert.rejects(client.click(0.5, 0.5), { code: 'BUSY' });
    assert.deepEqual(await client.click(0.5, 0.5), { events: 2 });
    assert.deepEqual(requests, { capabilities: 2, lengths: [32] });
  });
});

test('a live capabilities read refreshes the batch size input uses', async () => {
  let limit = 8;
  const { server, requests } = inputServer(() => ({ body: { max_input_batch: limit } }));
  await withServer(server, async (url) => {
    const client = createClient({ url });
    assert.deepEqual(await client.input([{ type: 'releaseAll' }]), { events: 1 });
    limit = 2;
    assert.deepEqual(await client.capabilities(), { max_input_batch: 2 });
    assert.deepEqual(await client.input([{ type: 'releaseAll' }, { type: 'releaseAll' }, { type: 'releaseAll' }]), { events: 3 });
    assert.deepEqual(requests.lengths, [16, 32, 16]);
  });
});

test('a capabilities read that resolves late cannot replace a newer batch size', async () => {
  const gate = Promise.withResolvers();
  const firstRead = Promise.withResolvers();
  const { server, requests } = inputServer(async (state) => {
    if (state.capabilities === 1) { firstRead.resolve(); await gate.promise; return { body: { max_input_batch: 16 } }; }
    return { body: { max_input_batch: 32 } };
  });
  await withServer(server, async (url) => {
    const client = createClient({ url });
    const older = client.capabilities();
    await firstRead.promise;
    assert.deepEqual(await client.capabilities(), { max_input_batch: 32 });
    gate.resolve();
    assert.deepEqual(await older, { max_input_batch: 16 });
    assert.deepEqual(await client.input(Array.from({ length: 20 }, () => ({ type: 'releaseAll' }))), { events: 20 });
    assert.deepEqual(requests.lengths, [320]);
  });
});

test('waiting input uses the refreshed limit when its first capabilities read resolves late', async () => {
  const gate = Promise.withResolvers();
  const firstRead = Promise.withResolvers();
  const { server, requests } = inputServer(async ({ capabilities }) => {
    if (capabilities !== 1) return { body: { max_input_batch: 2 } };
    firstRead.resolve();
    await gate.promise;
    return { body: { max_input_batch: 8 } };
  });
  await withServer(server, async (url) => {
    const client = createClient({ url });
    const waiting = client.input(Array.from({ length: 3 }, () => ({ type: 'releaseAll' })));
    await firstRead.promise;
    try {
      assert.deepEqual(await client.capabilities(), { max_input_batch: 2 });
    } finally {
      gate.resolve();
      await waiting;
    }
    assert.deepEqual(requests.lengths, [32, 16]);
  });
});

for (const { timing, maxBatch } of [
  { timing: 'before', maxBatch: 1 },
  { timing: 'same-turn', maxBatch: 1 },
  { timing: 'same-turn', maxBatch: 2 },
]) {
  test(`an abort ${timing === 'before' ? 'before the call' : 'in the same turn'} cancels a warm client (max_input_batch ${maxBatch})`, async () => {
    const abort = new AbortController();
    const { server, requests } = inputServer(() => ({ body: { max_input_batch: maxBatch } }));
    await withServer(server, async (url) => {
      const client = createClient({ url, signal: abort.signal });
      assert.deepEqual(await client.input([{ type: 'releaseAll' }]), { events: 1 });
      if (timing === 'before') abort.abort();
      const pending = client.click(0.5, 0.5);
      if (timing === 'same-turn') abort.abort();
      await assert.rejects(pending, { reason: 'canceled', data: undefined });
      assert.deepEqual(requests, { capabilities: 1, lengths: [16] });
    });
  });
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

const outcome = operation => operation().catch(error => error);

test('fetch and custom transports agree on status and error handling', async () => {
  const original = globalThis.fetch;
  try {
    for (const [status, body] of [[200, '{"max_input_batch":4}'], [409, '{"error":"busy","applied":2}'], [500, 'not json']]) {
      globalThis.fetch = async () => new Response(body, { status });
      const throughFetch = await outcome(() => capabilities());
      await withServer(createServer((request, response) => response.writeHead(status, { 'content-type': 'application/json' }).end(body)), async (url) => {
        assert.deepEqual(await outcome(() => capabilities({ url, connect: '127.0.0.1' })), throughFetch);
      });
    }
  } finally { globalThis.fetch = original; }
});

test('the custom transport refuses a redirect instead of following it', async () => {
  for (const status of [302, 304]) {
    await withServer(createServer((request, response) => response.writeHead(status, { 'content-type': 'application/json' }).end()), async (url) => {
      await assert.rejects(capabilities({ url, connect: '127.0.0.1' }), {
        code: 'HTTP_ERROR', reason: 'component_failed', message: /refusing to follow it/,
      });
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

async function withHttpServer(handler, run) {
  const server = createServer(handler);
  server.listen(0, '127.0.0.1');
  await once(server, 'listening');
  try {
    return await run(`http://127.0.0.1:${server.address().port}`, server);
  } finally {
    server.close();
    server.closeAllConnections?.();
    await once(server, 'close');
  }
}

test('screenshots pass width, format, and quality query options and validate inputs', async () => {
  const seen = [];
  const body = Buffer.from([0xff, 0xd8, 0xff, 0xe0, 0x11, 0x22, 0x33]);
  await withHttpServer((request, response) => {
    seen.push(request.url);
    response.writeHead(200, { 'content-type': 'application/octet-stream' });
    response.end(body);
  }, async (url) => {
    const client = createClient({ url });
    assert.deepEqual(Buffer.from(await screenshot({ url })), body);
    assert.deepEqual(Buffer.from(await screenshot({ url, width: 1024, format: 'jpeg', quality: 55 })), body);
    assert.deepEqual(Buffer.from(await client.screenshot({ width: 800, format: 'png' })), body);
    assert.deepEqual(seen, ['/screenshot.png', '/screenshot?width=1024&format=jpeg&quality=55', '/screenshot?width=800&format=png']);
    for (const bad of [{ width: 0 }, { width: 16385 }, { format: 'webp' }, { quality: 55 }, { format: 'png', quality: 55 }, { format: 'jpeg', quality: 101 }]) {
      await assert.rejects(client.screenshot(bad), { reason: 'invalid_option' });
    }
  });
});

test('damage events parse ready, damage, keepalive, resize, and close cleanly on break', async () => {
  let closedByClient = false;
  let authHeader = '';
  let hostHeader = '';
  let sendSecond;
  await withHttpServer((request, response) => {
    authHeader = request.headers.authorization ?? '';
    hostHeader = request.headers.host ?? '';
    response.on('close', () => { closedByClient = true; });
    response.writeHead(200, { 'content-type': 'text/event-stream; charset=utf-8' });
    response.write('\uFEFF: keepalive\r\nevent: ready\r\ndata: {"width":1280,"height":720}\r\n\r\n');
    sendSecond = () => {
      response.write('event: damage\ndata: {"sequence":1,"timestamp_us":100,"width":1280,"height":720,"full":false,"rects":[{"x":1,"y":2,"width":3,"height":4}]}\n\n');
      response.write('event: damage\ndata: {"sequence":2,"timestamp_us":200,"width":800,"height":600,"full":true,"rects":[]}\n\n');
    };
  }, async (url, server) => {
    const stream = await damageEvents({ url, token: 'a'.repeat(64) });
    assert.equal(authHeader, `Bearer ${'a'.repeat(64)}`);
    assert.deepEqual(stream.surface, { width: 1280, height: 720 });
    sendSecond();
    const received = [];
    for await (const ev of stream) {
      received.push(ev);
      if (received.length === 2) break;
    }
    assert.deepEqual(received, [
      { sequence: 1, timestampUs: 100, width: 1280, height: 720, full: false, rects: [{ x: 1, y: 2, width: 3, height: 4 }] },
      { sequence: 2, timestampUs: 200, width: 800, height: 600, full: true, rects: [] },
    ]);
    assert.deepEqual(stream.surface, { width: 800, height: 600 });
    await new Promise(r => setTimeout(r, 30));
    assert.equal(closedByClient, true);

    const custom = await damageEvents({ url: `http://localhost:${server.address().port}`, connect: '127.0.0.1' });
    assert.equal(hostHeader, `localhost:${server.address().port}`);
    custom.close();
  });
});

test('damage events coalesce overflow to full and drain queued events before remote disconnect', async () => {
  await withHttpServer((request, response) => {
    response.writeHead(200, { 'content-type': 'text/event-stream' });
    response.write('event: ready\ndata: {"width":640,"height":360}\n\n');
    for (let i = 1; i <= 70; i++) {
      response.write(`event: damage\ndata: {"sequence":${i},"timestamp_us":${i * 10},"width":640,"height":360,"full":false,"rects":[{"x":1,"y":1,"width":2,"height":2}]}\n\n`);
    }
    response.end();
  }, async (url) => {
    const stream = await damageEvents({ url });
    await new Promise(r => setTimeout(r, 40));
    const events = [];
    await assert.rejects(async () => {
      for await (const ev of stream) events.push(ev);
    }, { reason: 'disconnected' });
    assert.equal(events.length, 64);
    assert.equal(events[0].sequence, 1);
    assert.equal(events[63].sequence, 70);
    assert.equal(events[63].full, true);
    assert.deepEqual(events[63].rects, []);
  });
});

test('damage events map HTTP status, protocol, redirect, reset, timeout, and abort errors', async () => {
  let mode = 'busy';
  await withHttpServer((request, response) => {
    if (mode === 'busy') {
      response.writeHead(503, { 'content-type': 'application/json' });
      response.end(JSON.stringify({ error: 'busy' }));
    } else if (mode === 'auth') {
      response.writeHead(401, { 'content-type': 'application/json' });
      response.end(JSON.stringify({ error: 'unauthorized' }));
    } else if (mode === 'redirect') {
      response.writeHead(302, { location: '/other' });
      response.end();
    } else if (mode === 'dup-ct') {
      response.writeHead(200, [['content-type', 'text/event-stream'], ['content-type', 'text/plain']]);
      response.end('event: ready\ndata: {"width":640,"height":360}\n\n');
    } else if (mode === 'bad-rect') {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.end('event: ready\ndata: {"width":10,"height":10}\n\nevent: damage\ndata: {"sequence":1,"timestamp_us":1,"width":10,"height":10,"full":false,"rects":[{"x":9,"y":0,"width":2,"height":1}]}\n\n');
    } else if (mode === 'oversized') {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.end(`event: ready\ndata: ${'x'.repeat(70000)}\n\n`);
    } else if (mode === 'reset') {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.flushHeaders();
      setTimeout(() => response.socket?.destroy(), 10);
    } else if (mode === 'stall') {
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      response.flushHeaders();
    }
  }, async (url, server) => {
    const port = server.address().port;
    const targets = [{ url }, { url: `http://localhost:${port}`, connect: '127.0.0.1' }];
    for (const target of targets) {
      mode = 'busy';
      await assert.rejects(damageEvents(target), err => err.reason === 'busy' && err.data?.httpStatus === 503);
      mode = 'auth';
      await assert.rejects(damageEvents(target), { reason: 'unauthorized' });
      mode = 'redirect';
      await assert.rejects(damageEvents(target), { reason: 'component_failed' });
      mode = 'dup-ct';
      await assert.rejects(damageEvents(target), { reason: 'protocol_error' });
      mode = 'oversized';
      await assert.rejects(damageEvents(target), { reason: 'protocol_error' });
      mode = 'reset';
      await assert.rejects(damageEvents(target), { reason: 'disconnected' });
      mode = 'stall';
      await assert.rejects(damageEvents({ ...target, timeout: 60 }), { reason: 'timeout' });
      const ac = new AbortController();
      setTimeout(() => ac.abort(), 15);
      await assert.rejects(damageEvents({ ...target, signal: ac.signal, timeout: 5000 }), { reason: 'canceled' });
    }
    mode = 'bad-rect';
    const stream = await damageEvents({ url });
    await assert.rejects(async () => { for await (const _ of stream) {} }, { reason: 'protocol_error' });
  });
});

const rect = (x, y, width, height) => ({ x, y, width, height });
const wait = ms => new Promise(resolve => setTimeout(resolve, ms));

/** Runs a scripted 100 by 100 engine whose `damage` sends one event and whose `onShot` can take over a screenshot response. */
async function withFrameEngine(run) {
  const engine = { shots: [], sequence: 0, onShot: undefined };
  await withHttpServer((request, response) => {
    if (request.url === '/events') {
      engine.events = response;
      response.on('close', () => { engine.unsubscribed = true; });
      response.writeHead(200, { 'content-type': 'text/event-stream' });
      return response.write('event: ready\ndata: {"width":100,"height":100}\n\n');
    }
    engine.shots.push({ url: request.url, at: performance.now() });
    if (engine.onShot?.(response)) return;
    response.end(`shot ${engine.shots.length}`);
  }, async (url) => {
    engine.damage = (rects, { full = false, size = 100 } = {}) => engine.events.write(`event: damage\ndata: ${JSON.stringify({
      sequence: ++engine.sequence, timestamp_us: 1, width: size, height: size, full, rects })}\n\n`);
    await run(engine, createClient({ url }));
  });
}

test('frames send the first view, settled changes counted once, resizes, and idle frames', async () => {
  await withFrameEngine(async (engine, client) => {
    const frames = client.frames({ minChangedPct: 3, debounceMs: 40, maxWaitMs: 1000, maxIdleMs: 400, width: 50, quality: 60 });
    const first = (await frames.next()).value;
    assert.equal(engine.shots[0].url, '/screenshot?width=50&format=jpeg&quality=60');
    assert.equal(Buffer.from(first.image).toString(), 'shot 1');
    assert.deepEqual({ ...first, image: undefined }, { image: undefined, reason: 'initial', changedPct: 100, rects: [rect(0, 0, 100, 100)], width: 100, height: 100, sequence: 0 });

    const changed = frames.next();
    engine.damage([rect(0, 0, 20, 10)]);
    engine.damage([rect(0, 0, 20, 10)]);
    await wait(100);
    assert.equal(engine.shots.length, 1, 'repeated damage to one small area stays below the threshold');
    const crossedAt = performance.now();
    engine.damage([rect(10, 0, 20, 10)]);
    const change = (await changed).value;
    assert.equal(change.reason, 'change');
    assert.equal(change.changedPct, 3);
    assert.deepEqual(change.rects, [rect(0, 0, 20, 10), rect(20, 0, 10, 10)]);
    assert.equal(change.sequence, 3);
    assert.ok(engine.shots[1].at - crossedAt >= 38, 'the change settles for debounceMs first');

    engine.damage([], { full: true, size: 200 });
    const resized = (await frames.next()).value;
    assert.deepEqual([resized.reason, resized.changedPct, resized.width, resized.rects], ['change', 100, 200, [rect(0, 0, 200, 200)]]);

    engine.damage([rect(0, 0, 1, 1)], { size: 200 });
    const idle = (await frames.next()).value;
    assert.deepEqual([idle.reason, idle.rects], ['idle', [rect(0, 0, 1, 1)]]);
    assert.ok(engine.shots[3].at - engine.shots[2].at >= 395);
    await frames.return();
    await wait(30);
    assert.equal(engine.unsubscribed, true);
  });
});

test('frames cap constant motion at maxWaitMs, keep damage from a capture, and stay current for slow readers', async () => {
  await withFrameEngine(async (engine, client) => {
    const frames = client.frames({ debounceMs: 60, maxWaitMs: 200, maxIdleMs: 5000 });
    await frames.next();
    const startedAt = performance.now();
    const motion = setInterval(() => engine.damage([rect(0, 0, 10, 10)]), 10);
    const moving = (await frames.next()).value;
    clearInterval(motion);
    assert.equal(moving.reason, 'change');
    const waited = engine.shots[1].at - startedAt;
    assert.ok(waited >= 195 && waited < 400, `constant motion was captured after ${waited} ms`);

    engine.damage([rect(0, 0, 10, 10)]);
    engine.onShot = (response) => {
      engine.onShot = undefined;
      engine.damage([rect(50, 50, 10, 10)]);
      setTimeout(() => response.end('during'), 40);
      return true;
    };
    const during = (await frames.next()).value;
    assert.deepEqual(during.rects, [rect(0, 0, 10, 10)]);
    assert.deepEqual((await frames.next()).value.rects, [rect(50, 50, 10, 10)]);

    const taken = engine.shots.length;
    for (let i = 0; i < 90; i++) {
      engine.damage([rect(i, 0, 1, 10)]);
      if (i % 30 === 29) await wait(50);
    }
    assert.equal(engine.shots.length, taken, 'nothing is captured until the caller asks');
    const latest = (await frames.next()).value;
    assert.equal(latest.changedPct, 9);
    assert.equal(latest.sequence, engine.sequence);
    assert.equal(engine.shots.length, taken + 1);

    engine.damage([], { full: true });
    let refusals = 2;
    engine.onShot = (response) => {
      if (!refusals--) return false;
      response.writeHead(503).end('{"error":"busy"}');
      return true;
    };
    assert.equal((await frames.next()).value.changedPct, 100);
    assert.equal(engine.shots.length, taken + 4);

    engine.onShot = undefined;
    const size = 1024;
    const bands = Array.from({ length: 256 }, (_, i) => rect(i * 4, 0, 2, size));
    engine.damage([], { full: true, size });
    await frames.next();
    const sentAt = performance.now();
    for (let i = 0; i < 256; i += 64) engine.damage(bands.slice(i, i + 64), { size });
    engine.damage(Array.from({ length: 64 }, (_, i) => rect(0, i * 8, size, 4)), { size });
    assert.equal((await frames.next()).value.rects.length, 1);
    assert.ok(performance.now() - sentAt < 1500, 'crossing bands do not stall the client');
    await frames.return();
  });
});

test('frames report abort, disconnects, capture failures, and invalid options', async () => {
  await withFrameEngine(async (engine, client) => {
    const controller = new AbortController();
    const aborted = client.frames({ signal: controller.signal });
    await aborted.next();
    const waiting = aborted.next();
    controller.abort();
    await assert.rejects(waiting, { reason: 'canceled' });

    const dropped = client.frames();
    await dropped.next();
    engine.events.end();
    await assert.rejects(dropped.next(), { reason: 'disconnected' });

    engine.unsubscribed = false;
    engine.onShot = response => response.writeHead(503).end('{"error":"screenshot_unavailable"}');
    await assert.rejects(client.frames().next(), { reason: 'component_failed' });
    await wait(30);
    assert.equal(engine.unsubscribed, true);

    for (const minChangedPct of [-1, 101, NaN, '1']) assert.throws(() => client.frames({ minChangedPct }), { reason: 'invalid_option' });
    for (const timing of [{ debounceMs: -1 }, { maxWaitMs: 1.5 }, { maxIdleMs: 0 }]) assert.throws(() => client.frames(timing), { reason: 'invalid_input' });
    assert.throws(() => client.frames({ format: 'png', quality: 50 }), { reason: 'invalid_option' });
  });
});
