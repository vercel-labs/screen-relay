import assert from 'node:assert/strict';
import { randomBytes } from 'node:crypto';
import { writeFileSync } from 'node:fs';
import http from 'node:http';
import { createWebSocketClient } from './ws.mjs';

const [port, token, address = '127.0.0.2', adminPortText, tokenFile] = [process.argv[2], process.argv[3], process.argv[4], process.argv[5], process.argv[6]];
const portNumber = Number(port);
const adminPort = Number(adminPortText);
assert.ok(portNumber > 0 && adminPort > 0 && /^[0-9a-f]{64}$/.test(token ?? ''), 'usage: grants.mjs PORT OWNER_TOKEN ADDRESS ADMIN_PORT [TOKEN_FILE]');
const host = `127.0.0.1:${portNumber}`;
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
const connect = createWebSocketClient(address, portNumber, { retain: false });

/** Sends one HTTP request to the engine and resolves with its status and body. */
function request(method, path, credential, targetPort = portNumber, targetHost = address, hostHeader = host) {
  return new Promise((resolve, reject) => {
    const headers = { Host: hostHeader, 'Content-Length': 0, ...(credential ? { Authorization: `Bearer ${credential}` } : {}) };
    const req = http.request({ method, path, host: targetHost, port: targetPort, headers });
    req.on('response', (response) => {
      let body = '';
      response.on('data', (chunk) => { body += chunk; });
      response.on('end', () => resolve({ status: response.statusCode, body }));
    });
    req.on('error', reject);
    req.end();
  });
}

/** Reports whether the path opens with the credential, then closes it and lets the engine release its slot and input. */
async function opens(path, credential, origin) {
  const connection = await connect(path, credential, origin);
  if (!connection) return false;
  connection.close();
  await sleep(400);
  return true;
}

/** Resolves true when the connection closes within the limit. */
function closesWithin(connection, ms) {
  return Promise.race([connection.done.then(() => true), sleep(ms).then(() => false)]);
}

/** Creates a grant with the owner token and checks the response shape. */
async function grant(scope, ttl, label) {
  const params = [];
  if (ttl) params.push(`ttl=${ttl}`);
  if (label) params.push(`label=${encodeURIComponent(label)}`);
  const query = params.length ? `?${params.join('&')}` : '';
  const response = await request('POST', `/grants/${scope}${query}`, token);
  assert.equal(response.status, 200, response.body);
  const body = JSON.parse(response.body);
  if (scope === 'owner') {
    assert.equal(body.token, undefined);
  } else {
    assert.match(body.token, /^[0-9a-f]{64}$/);
    assert.notEqual(body.token, token);
  }
  assert.match(body.ticket, /^[0-9a-f]{64}$/);
  assert.notEqual(body.ticket, token);
  assert.ok(typeof body.id === 'string' && /^[A-Za-z0-9_-]+$/.test(body.id), `grant id ${body.id}`);
  assert.equal(body.scope, scope);
  const expectedTtl = ttl ?? (scope === 'owner' ? 43200 : 3600);
  assert.equal(body.expires_in, expectedTtl);
  assert.equal(body.ticket_expires_in, Math.min(expectedTtl, 600));
  return body;
}

const denied = (status) => status === 401 || status === 403;
const watchPath = '/stream?view=1';
const inputPaths = ['/stream', '/stream?take=1', '/control'];
const clipboardPaths = ['/stream?clipboard=1', '/stream?take=1&clipboard=1'];

assert.equal((await request('POST', '/grants/watch')).status, 401);
assert.equal((await request('POST', '/grants/control')).status, 401);
assert.ok(!(await opens(watchPath, '0'.repeat(64))), 'an unknown credential opened the stream');

const watch = await grant('watch');
const control = await grant('control', 600);
assert.notEqual(watch.id, control.id);
assert.notEqual(watch.token, control.token);

for (const credential of [watch, control]) {
  for (const [method, path] of [
    ['GET', '/capabilities'], ['GET', '/screenshot.png'], ['GET', '/metrics'], ['GET', '/clipboard'], ['POST', '/input'],
    ['POST', '/grants/watch'], ['POST', '/grants/control'], ['DELETE', `/grants/${credential.id}`],
  ]) {
    const response = await request(method, path, credential.token);
    assert.ok(denied(response.status), `${credential.scope} grant: ${method} ${path} returned ${response.status}`);
  }
}

assert.ok(await opens(watchPath, watch.token), 'the watch grant did not open the view-only stream');
for (const path of [...inputPaths, ...clipboardPaths]) {
  assert.ok(!(await opens(path, watch.token)), `the watch grant opened ${path}`);
}
for (const path of [...inputPaths, watchPath]) {
  assert.ok(await opens(path, control.token), `the control grant did not open ${path}`);
}
for (const path of clipboardPaths) {
  assert.ok(!(await opens(path, control.token)), `the control grant opened ${path}`);
  assert.ok(await opens(path, token), `the owner token did not open ${path}`);
}

const hostClaim = await connect('/stream', token);
assert.ok(hostClaim, 'host /stream did not claim input');
assert.equal(await connect('/stream?take=1', control.token), null, 'control grant took input from host stream');
assert.deepEqual(connect.lastClose, { code: 4003, reason: 'busy' });
hostClaim.close();
await sleep(400);

const hostControl = await connect('/control', token);
assert.ok(hostControl, 'host /control did not claim input');
assert.equal(await connect('/stream?take=1', control.token), null, 'control grant took input from host control');
assert.deepEqual(connect.lastClose, { code: 4003, reason: 'busy' });
hostControl.close();
await sleep(400);

const owner = await connect(watchPath, token);
const watching = await connect(watchPath, watch.token);
const driving = await connect('/control', control.token);
assert.ok(owner && watching && driving, 'owner, watch, and control connections did not open together');
await sleep(500);
assert.ok(!owner.closed && !watching.closed && !driving.closed, 'a connection closed before any grant was revoked');

assert.equal((await request('DELETE', `/grants/${watch.id}`, token)).status, 200);
assert.ok(await closesWithin(watching, 2000), 'revoking the watch grant left its connection open');
assert.ok(!owner.closed, 'revoking a grant closed the owner connection');
assert.ok(!driving.closed, 'revoking the watch grant closed the control grant connection');
assert.ok(!(await opens(watchPath, watch.token)), 'a revoked watch grant reconnected');

assert.equal((await request('DELETE', `/grants/${control.id}`, token)).status, 200);
assert.ok(await closesWithin(driving, 2000), 'revoking the control grant left its connection open');
assert.ok(!(await opens('/control', control.token)), 'a revoked control grant reconnected');
assert.ok(!owner.closed, 'revoking a grant closed the owner connection');

const brief = await grant('watch', 2);
const started = Date.now();
const expiring = await connect(watchPath, brief.token);
assert.ok(expiring, 'a new two-second grant did not open');
await sleep(800);
assert.ok(!expiring.closed, 'a two-second grant closed in under a second');
assert.ok(await closesWithin(expiring, 5000), 'an expired grant left its connection open');
assert.ok(Date.now() - started >= 1500, 'a two-second grant closed early');
assert.ok(!(await opens(watchPath, brief.token)), 'an expired grant reconnected');

assert.ok(!owner.closed, 'grant expiry closed the owner connection');

// A grant connects from any page origin, null included, because MCP App hosts
// frame viewers on opaque or per-load origins. The session token keeps the check.
const anywhere = await grant('watch');
for (const origin of ['null', 'https://untrusted.example.test', 'https://abc123.claudemcpcontent.com']) {
  assert.ok(await opens(watchPath, anywhere.token, origin), `the grant did not open from Origin ${origin}`);
}
for (const origin of ['null', 'https://untrusted.example.test']) {
  assert.ok(!(await opens(watchPath, token, origin)), `the session token opened from Origin ${origin}`);
}
assert.ok(await opens(watchPath, token, 'https://app.example.test'), 'the session token did not open from an allowed origin');

for (const scope of ['watch', 'control', 'owner']) {
  for (const fragment of [`ttl=${'0'.repeat(125)}1`, `label=${'a'.repeat(125)}`]) {
    const response = await request('POST', `/grants/${scope}?${fragment}`, token);
    assert.equal(response.status, 400, `${scope}: oversized query ${fragment}`);
    assert.equal(JSON.parse(response.body).error, 'invalid_query');
  }
}
assert.equal((await request('POST', '/grants/watch?connections=1', token)).status, 400);
assert.equal((await request('POST', '/grants/watch?label=bad/name', token)).status, 400);

const ownerGrant = await grant('owner', 7200, 'laptop');
assert.equal((await request('POST', '/redeem', '0'.repeat(64))).status, 401);
const redeemRes = await request('POST', '/redeem', ownerGrant.ticket);
assert.equal(redeemRes.status, 200, redeemRes.body);
const redeemed = JSON.parse(redeemRes.body);
assert.equal(redeemed.id, ownerGrant.id);
assert.equal(redeemed.scope, 'owner');
assert.match(redeemed.token, /^[0-9a-f]{64}$/);
assert.notEqual(redeemed.token, token);
assert.notEqual(redeemed.token, ownerGrant.ticket);
assert.equal((await request('POST', '/redeem', ownerGrant.ticket)).status, 401);

assert.equal((await request('GET', '/capabilities', redeemed.token)).status, 200);
assert.equal((await request('GET', '/grants', redeemed.token)).status, 401);
assert.equal((await request('POST', '/grants/watch', redeemed.token)).status, 401);
assert.equal((await request('DELETE', `/grants/${ownerGrant.id}`, redeemed.token)).status, 401);
assert.equal((await request('POST', '/token', token)).status, 404);
assert.ok(await opens('/stream?take=1&clipboard=1', redeemed.token, 'https://app.example.test'), 'redeemed owner grant did not open clipboard stream');
assert.ok(!(await opens(watchPath, redeemed.token, 'null')), 'owner grant bypassed origin check');
assert.ok(!(await opens(watchPath, redeemed.token, 'https://untrusted.example.test')), 'owner grant opened from untrusted origin');

const listRes = await request('GET', '/grants', token);
assert.equal(listRes.status, 200, listRes.body);
const listed = JSON.parse(listRes.body);
assert.ok(Array.isArray(listed.grants) && listed.grants.some((g) => g.id === ownerGrant.id && g.scope === 'owner' && g.label === 'laptop' && g.redeemed === true && !('token' in g) && !('ticket' in g)));

const ownerSession = await connect(watchPath, redeemed.token, 'https://app.example.test');
assert.ok(ownerSession, 'redeemed owner grant did not connect');
const clearRes = await request('DELETE', '/grants', token);
assert.equal(clearRes.status, 200, clearRes.body);
assert.ok(JSON.parse(clearRes.body).revoked >= 1);
assert.ok(await closesWithin(ownerSession, 2000), 'DELETE /grants did not close active grant');
assert.equal(JSON.parse((await request('GET', '/grants', token)).body).grants.length, 0);

const stale = await grant('watch', 1);
await sleep(1100);
const staleRes = await request('DELETE', '/grants', token);
assert.equal(staleRes.status, 200, staleRes.body);
assert.equal(JSON.parse(staleRes.body).revoked, 0);
assert.equal(JSON.parse((await request('GET', '/grants', token)).body).grants.length, 0);

const adminHost = `127.0.0.1:${adminPort}`;
assert.equal((await request('GET', '/grants', token, adminPort, '127.0.0.1', adminHost)).status, 200);
assert.equal((await request('GET', '/screenshot.png', token, adminPort, '127.0.0.1', adminHost)).status, 404);
assert.equal((await request('POST', '/token', token)).status, 404);
if (tokenFile) {
  const kept = await grant('watch');
  const keptSession = await connect(watchPath, kept.token);
  assert.ok(keptSession, 'kept grant did not connect');
  const retiring = await grant('owner');
  const staleOwner = await grant('owner', 1);
  await sleep(1100);

  const rotatedToken = randomBytes(32).toString('hex');
  writeFileSync(tokenFile, `${rotatedToken}\n`, { mode: 0o600 });
  const rotRes = await request('POST', '/token', token, adminPort, '127.0.0.1', adminHost);
  assert.equal(rotRes.status, 200, rotRes.body);
  assert.deepEqual(JSON.parse(rotRes.body), { rotated: true, revoked_grants: 1 });
  assert.ok(await closesWithin(owner, 2000), 'POST /token left the host-token socket open');
  assert.equal(owner.closeCode, 1008, 'POST /token close code');
  assert.ok(!keptSession.closed, 'default rotation closed a non-owner grant');
  assert.equal((await request('GET', '/capabilities', token)).status, 401);
  assert.equal((await request('GET', '/capabilities', rotatedToken)).status, 200);
  const afterRotate = JSON.parse((await request('GET', '/grants', rotatedToken)).body).grants;
  assert.deepEqual(afterRotate.map((g) => g.id), [kept.id]);
  assert.ok(!afterRotate.some((g) => g.id === retiring.id || g.id === staleOwner.id));

  writeFileSync(tokenFile, `${token}\n`, { mode: 0o600 });
  const restoreRes = await request('POST', '/token?revoke_grants=1', rotatedToken, adminPort, '127.0.0.1', adminHost);
  assert.equal(restoreRes.status, 200, restoreRes.body);
  assert.deepEqual(JSON.parse(restoreRes.body), { rotated: true, revoked_grants: 1 });
  assert.ok(await closesWithin(keptSession, 2000), 'POST /token?revoke_grants=1 left the grant connection open');
  assert.equal(keptSession.closeCode, 1008, 'POST /token?revoke_grants=1 close code');
  assert.equal(JSON.parse((await request('GET', '/grants', token)).body).grants.length, 0);
}

assert.equal((await request('GET', '/capabilities', token)).status, 200);
owner.close();
console.log('Grants: scopes, tickets, owner sessions, list, revoke-all, origin isolation, and admin vhost rotation verified');
process.exit(0);
