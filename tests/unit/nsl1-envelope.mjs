export function nsl1Envelope(type, generation, sequence, payload, flags = 0) {
  const data = new ArrayBuffer(20 + payload.length);
  const bytes = Buffer.from(data);
  bytes.write('NSL1', 0, 'ascii');
  bytes[4] = 1;
  bytes[5] = type;
  bytes.writeUInt16BE(flags, 6);
  bytes.writeUInt32BE(generation, 8);
  bytes.writeUInt32BE(sequence, 12);
  bytes.writeUInt32BE(payload.length, 16);
  payload.copy(bytes, 20);
  return data;
}
