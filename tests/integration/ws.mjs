import { randomBytes } from 'node:crypto';
import http from 'node:http';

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

/** Builds the 20-byte NSL1 ACK for a frame, wrapped in a masked WebSocket binary frame. */
function ack(generation, sequence) {
  const message = Buffer.alloc(20);
  message.write('NSL1', 0, 'ascii');
  message[4] = 1;
  message[5] = 2;
  message.writeUInt32BE(generation, 8);
  message.writeUInt32BE(sequence, 12);
  return binaryFrame(message);
}

/**
 * Returns connect(path, credential, origin) for the engine at address and port; it resolves null when the engine refuses the upgrade.
 * Type 1 frames are acknowledged so only the engine's own decision closes a connection, `next()` yields queued NSL1 messages unless `retain` is false, and `done` settles when the socket closes.
 */
export function createWebSocketClient(address, port, { retain = true } = {}) {
  const host = `127.0.0.1:${port}`;
  return function connect(path, credential, origin) {
    return new Promise((resolve) => {
      const req = http.request({ path, host: address, port, headers: {
        Host: host, Connection: 'Upgrade', Upgrade: 'websocket', 'Sec-WebSocket-Version': '13',
        'Sec-WebSocket-Key': randomBytes(16).toString('base64'), 'Sec-WebSocket-Protocol': `nsl1, bearer.${credential}`,
        ...(origin ? { Origin: origin } : {}),
      } });
      req.on('upgrade', (response, socket, head) => {
        if (response.statusCode !== 101 || response.headers['sec-websocket-protocol'] !== 'nsl1') { socket.destroy(); resolve(null); return; }
        const received = [];
        let notify = () => {};
        const connection = {
          closed: false,
          closeCode: 0,
          received,
          send: (payload) => socket.write(binaryFrame(payload)),
          next: (ms) => new Promise((done) => {
            const timer = setTimeout(() => { notify = () => {}; done(null); }, ms);
            notify = () => {
              if (!received.length) return;
              clearTimeout(timer);
              notify = () => {};
              done(received.shift());
            };
            notify();
          }),
          close: () => socket.destroy(),
        };
        connection.done = new Promise((finish) => {
          const end = () => { connection.closed = true; finish(); };
          let buffer = Buffer.alloc(0);
          const read = (chunk) => {
            buffer = Buffer.concat([buffer, chunk]);
            while (buffer.length >= 2) {
              let length = buffer[1] & 127, offset = 2;
              if (length === 126) { if (buffer.length < 4) return; length = buffer.readUInt16BE(2); offset = 4; }
              else if (length === 127) { if (buffer.length < 10) return; length = Number(buffer.readBigUInt64BE(2)); offset = 10; }
              if (buffer.length < offset + length) return;
              const opcode = buffer[0] & 15, payload = buffer.subarray(offset, offset + length);
              if (opcode === 8) {
                if (payload.length >= 2) connection.closeCode = payload.readUInt16BE(0);
                socket.destroy();
                end();
                return;
              }
              if (opcode === 2 && payload.length >= 20 && payload.toString('ascii', 0, 4) === 'NSL1') {
                if (payload[5] === 1) socket.write(ack(payload.readUInt32BE(8), payload.readUInt32BE(12)));
                if (retain) { received.push(payload); notify(); }
              }
              buffer = buffer.subarray(offset + length);
            }
          };
          socket.on('data', read);
          socket.on('close', end);
          socket.on('error', end);
          read(head);
        });
        resolve(connection);
      });
      req.on('response', (response) => { response.resume(); resolve(null); });
      req.on('error', () => resolve(null));
      req.end();
    });
  };
}
