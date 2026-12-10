import assert from 'node:assert/strict';
import { randomBytes } from 'node:crypto';
import { request } from 'node:http';

const [port, token, address = '127.0.0.2'] = [Number(process.argv[2]), process.argv[3], process.argv[4]];
const host = `127.0.0.1:${port}`;
const publicOrigin = 'https://desktop.example.test';
const embedded = 'https://app.example.test';
const localEmbedded = 'http://localhost:8081';

/** Wraps one client-to-server binary NSL1 payload in a masked WebSocket binary frame. */
function binaryFrame(message) {
  const mask = randomBytes(4);
  const masked = Buffer.from(message);
  for (let index = 0; index < masked.length; index++) masked[index] ^= mask[index % 4];
  const header = masked.length < 126
    ? Buffer.from([0x82, 0x80 | masked.length])
    : Buffer.from([0x82, 0xfe, masked.length >> 8, masked.length & 0xff]);
  return Buffer.concat([header, mask, masked]);
}

/** Builds the 52-byte NSL1 type 12 authentication message, wrapped in a masked WebSocket binary frame. */
function encodeAuth(hex) {
  const message = Buffer.alloc(52);
  message.write('NSL1', 0, 'ascii');
  message[4] = 1;
  message[5] = 12;
  message.writeUInt32BE(32, 16);
  Buffer.from(hex, 'hex').copy(message, 20);
  return binaryFrame(message);
}

function probe({ origin, hostHeader = 'desktop.example.test', websocket = false, authenticated = true }) {
  return new Promise((resolve, reject) => {
    const headers = { Host: hostHeader, ...(origin === undefined ? {} : { Origin: origin }) };
    if (websocket) {
      Object.assign(headers, { Connection: 'Upgrade', Upgrade: 'websocket', 'Sec-WebSocket-Version': '13',
        'Sec-WebSocket-Key': randomBytes(16).toString('base64'), 'Sec-WebSocket-Protocol': 'nsl1' });
    } else if (authenticated) headers.Authorization = `Bearer ${token}`;
    const req = request({ host: address, port, path: websocket ? '/stream?view=1' : '/capabilities', headers });
    req.setTimeout(3000, () => req.destroy(new Error('Origin probe timed out')));
    req.on('response', (response) => { response.resume(); resolve(response.statusCode); });
    req.on('upgrade', (response, socket, head) => {
      if (response.statusCode !== 101) { socket.destroy(); resolve(response.statusCode); return; }
      let settled = false;
      const settle = (status) => {
        if (settled) return;
        settled = true;
        clearTimeout(timer);
        if (status !== 101) socket.destroy();
        resolve(status);
      };
      const timer = setTimeout(() => settle(0), 3000);
      let buffer = Buffer.alloc(0);
      const read = (chunk) => {
        buffer = Buffer.concat([buffer, chunk]);
        while (buffer.length >= 2) {
          let length = buffer[1] & 127, offset = 2;
          if (length === 126) { if (buffer.length < 4) return; length = buffer.readUInt16BE(2); offset = 4; }
          else if (length === 127) { if (buffer.length < 10) return; length = Number(buffer.readBigUInt64BE(2)); offset = 10; }
          if (buffer.length < offset + length) return;
          const opcode = buffer[0] & 15, payload = buffer.subarray(offset, offset + length);
          buffer = buffer.subarray(offset + length);
          if (opcode === 8) { settle(0); return; }
          if (opcode === 2 && payload.length >= 20 && payload.toString('ascii', 0, 4) === 'NSL1') { settle(101); return; }
        }
      };
      socket.on('data', read);
      socket.on('error', () => settle(0));
      socket.on('close', () => settle(0));
      if (authenticated) socket.write(encodeAuth(token));
      read(head);
    });
    req.on('error', (error) => {
      if (websocket && error.code === 'ECONNRESET') resolve(0);
      else reject(error);
    });
    req.end();
  });
}
for (const origin of [undefined, publicOrigin, embedded, localEmbedded]) assert.equal(await probe({ origin }), 200);
assert.equal(await probe({ origin: publicOrigin, authenticated: false }), 401);
assert.equal(await probe({ origin: publicOrigin, hostHeader: "Desktop.Example.test:443" }), 200);
assert.equal(await probe({ origin: publicOrigin, hostHeader: "desktop.example.test:8443" }), 403);
assert.equal(await probe({ origin: `http://${host}`, hostHeader: host }), 200);
assert.equal(await probe({ origin: `http://127.0.0.1:${port + 1}`, hostHeader: host }), 403);
for (const origin of ['null', '*', 'http://desktop.example.test', 'https://app.example.test:8443',
  'https://untrusted.example.test', 'https://app.example.test.untrusted.example', `http://${host}`,
  'http://localhost:8082', 'http://127.0.0.1:8081']) {
  assert.equal(await probe({ origin }), 403, origin);
}
assert.equal(await probe({ origin: publicOrigin, hostHeader: 'untrusted.example.test' }), 403);
for (const origin of [undefined, publicOrigin, embedded, localEmbedded]) assert.equal(await probe({ origin, websocket: true }), 101);
for (const origin of ['null', 'https://untrusted.example.test', `http://${host}`, 'http://localhost:8082']) {
  assert.notEqual(await probe({ origin, websocket: true }), 101, origin);
}
console.log('Origins: HTTP and WebSocket allow only the configured origins, including loopback HTTP pages; origin-less clients stay authenticated');
