import { test } from 'node:test';
import assert from 'node:assert/strict';
import { connect, createClient } from '../../dist/sdk/index.js';
import { nsl1Envelope } from './nsl1-envelope.mjs';

const SAMPLE_RATE = 48000;
const STEREO_FRAME_BYTES = 4;
const MIC_FRAME_BYTES = 1920;

function state(bits, revision = 1, generation = 9) {
  return nsl1Envelope(10, generation, 0, Buffer.from([bits, revision >> 8, revision & 0xff]));
}

function audioPacket(sequence, timestampUs, pcm, generation = 9) {
  const timestamp = Buffer.alloc(8);
  timestamp.writeBigUInt64BE(BigInt(timestampUs));
  return nsl1Envelope(8, generation, sequence, Buffer.concat([timestamp, pcm]), 1);
}

function pcm(frames, value) {
  const bytes = Buffer.alloc(frames * STEREO_FRAME_BYTES);
  for (let frame = 0; frame < frames; frame++) bytes.writeInt16LE(value, frame * STEREO_FRAME_BYTES);
  return bytes;
}

function wav({ rate = SAMPLE_RATE, channels = 1, bits = 16, frames = 0, fill = () => 0 } = {}) {
  const block = channels * bits / 8;
  const data = Buffer.alloc(frames * block);
  if (bits === 16) {
    for (let frame = 0; frame < frames; frame++) {
      for (let channel = 0; channel < channels; channel++) data.writeInt16LE(fill(channel), frame * block + channel * 2);
    }
  }
  const bytes = Buffer.alloc(44 + data.length);
  bytes.write('RIFF', 0, 'ascii');
  bytes.writeUInt32LE(36 + data.length, 4);
  bytes.write('WAVE', 8, 'ascii');
  bytes.write('fmt ', 12, 'ascii');
  bytes.writeUInt32LE(16, 16);
  bytes.writeUInt16LE(1, 20);
  bytes.writeUInt16LE(channels, 22);
  bytes.writeUInt32LE(rate, 24);
  bytes.writeUInt32LE(rate * block, 28);
  bytes.writeUInt16LE(block, 32);
  bytes.writeUInt16LE(bits, 34);
  bytes.write('data', 36, 'ascii');
  bytes.writeUInt32LE(data.length, 40);
  data.copy(bytes, 44);
  return new Uint8Array(bytes);
}

class FakeSocket extends EventTarget {
  static CLOSING = 2;
  static config = { bits: 3 };

  constructor(url, protocols) {
    super();
    this.url = url;
    this.protocols = protocols;
    this.readyState = 1;
    this.bufferedAmount = 0;
    this.sent = [];
    FakeSocket.current = this;
    queueMicrotask(() => {
      if (this.readyState !== 1) return;
      const config = FakeSocket.config;
      if (config.closeCode !== undefined) return this.dispatchClose(config.closeCode);
      this.sendState(config.bits ?? 3);
      config.onOpen?.(this);
    });
  }

  sendState(bits, revision = 1) {
    this.dispatchMessage(state(bits, revision));
  }

  dispatchMessage(data) {
    this.dispatchEvent(new MessageEvent('message', { data }));
  }

  dispatchClose(code) {
    if (this.readyState === 3) return;
    this.readyState = 3;
    this.dispatchEvent(Object.assign(new Event('close'), { code }));
  }

  send(data) {
    const message = Buffer.from(data);
    this.sent.push(message);
    FakeSocket.config.onSend?.(this, message);
  }

  close() {
    if (this.readyState === 3) return;
    this.readyState = 3;
    this.dispatchEvent(new Event('close'));
  }
}

test('a view-only audio tap receives desktop PCM and rejects input', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  FakeSocket.config = { bits: 3 };
  try {
    const session = await connect({ audio: true, viewOnly: true });
    const socket = FakeSocket.current;
    assert.equal(socket.url.pathname, '/stream');
    assert.equal(socket.url.search, '?view=1&audio=pcm&video=0');
    assert.deepEqual(socket.protocols, ['nsl1']);
    await assert.rejects(session.input({ type: 'releaseAll' }), { reason: 'invalid_option' });
    await assert.rejects(session.audio.write(new Uint8Array(4)), { reason: 'invalid_option' });
    const chunk = pcm(960, 1000);
    socket.dispatchMessage(audioPacket(1, 123456, chunk));
    const output = session.audio.output[Symbol.asyncIterator]();
    const first = await output.next();
    assert.equal(first.done, false);
    assert.equal(first.value.timestampUs, 123456);
    assert.equal(first.value.sampleRate, 48000);
    assert.equal(first.value.channels, 2);
    assert.deepEqual(Buffer.from(first.value.data), chunk);
    session.close();
    const end = await output.next();
    assert.equal(end.done, true);
    assert.equal(end.value, undefined);
  } finally { globalThis.WebSocket = original; }
});

test('an audio session sends input and microphone frames concurrently', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  FakeSocket.config = { bits: 3 };
  try {
    const session = await connect({ audio: true });
    const socket = FakeSocket.current;
    assert.equal(socket.url.pathname, '/stream');
    assert.equal(socket.url.search, '?audio=pcm&video=0');
    const microphone = new Uint8Array(MIC_FRAME_BYTES * 2 + 100);
    await Promise.all([
      session.input({ type: 'releaseAll' }),
      session.audio.write(microphone),
      session.input({ type: 'pointerMove', x: 0.5, y: 0.5 }),
    ]);
    assert.deepEqual(socket.sent.map(message => message[5]), [3, 9, 9, 9, 3]);
    const inputs = socket.sent.filter(message => message[5] === 3);
    for (const message of inputs) {
      assert.equal(message.readUInt32BE(8), 9);
      assert.equal(message.readUInt32BE(12), 0);
      assert.equal(message.length - 20, 16);
    }
    assert.equal(inputs[0][20], 7);
    assert.equal(inputs[1][20], 3);
    assert.equal(inputs[1].readUInt16BE(28), 32768);
    assert.equal(inputs[1].readUInt16BE(30), 32768);
    const mic = socket.sent.filter(message => message[5] === 9);
    assert.deepEqual(mic.map(message => message.readUInt16BE(6)), [1, 1, 1]);
    assert.deepEqual(mic.map(message => message.readUInt32BE(8)), [9, 9, 9]);
    assert.deepEqual(mic.map(message => message.readUInt32BE(12)), [1, 2, 3]);
    assert.deepEqual(mic.map(message => message.length - 20), [1920, 1920, 100]);
    assert.deepEqual(Buffer.concat(mic.map(message => message.subarray(20))), Buffer.from(microphone));
    session.close();
  } finally { globalThis.WebSocket = original; }
});

test('microphone demand follows audio state changes until unsubscribed', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  FakeSocket.config = { bits: 3 };
  try {
    const session = await connect({ audio: true });
    const calls = [];
    const unsubscribe = session.audio.onMicDemand((demanded) => calls.push(demanded));
    assert.equal(session.audio.micDemanded, false);
    FakeSocket.current.sendState(7, 1);
    assert.equal(session.audio.micDemanded, true);
    assert.deepEqual(calls, [true]);
    unsubscribe();
    FakeSocket.current.sendState(3, 2);
    assert.equal(session.audio.micDemanded, false);
    assert.deepEqual(calls, [true]);
    session.close();
  } finally { globalThis.WebSocket = original; }
});

test('audio close codes map to busy and control_taken', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  FakeSocket.config = { closeCode: 4003 };
  try {
    await assert.rejects(connect({ audio: true }), { reason: 'busy' });
    FakeSocket.config = { bits: 3 };
    const session = await connect({ audio: true });
    const output = session.audio.output[Symbol.asyncIterator]();
    const pending = output.next();
    FakeSocket.current.dispatchClose(4001);
    await assert.rejects(pending, { reason: 'control_taken' });
    await assert.rejects(session.audio.write(new Uint8Array(4)), { reason: 'control_taken' });
    await assert.rejects(session.input({ type: 'releaseAll' }), { reason: 'control_taken' });
  } finally { globalThis.WebSocket = original; }
});

test('microphone writes need the microphone bit and even byte lengths', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  FakeSocket.config = { bits: 1 };
  try {
    const session = await connect({ audio: true });
    await assert.rejects(session.audio.write(new Uint8Array(4)), { reason: 'audio_unavailable' });
    FakeSocket.current.sendState(3, 2);
    await assert.rejects(session.audio.write(new Uint8Array(3)), { reason: 'invalid_input' });
    session.close();
  } finally { globalThis.WebSocket = original; }
});

test('audio connection options are validated before connecting', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  try {
    await assert.rejects(connect({ audio: true, video: true }), { reason: 'invalid_option' });
    await assert.rejects(connect({ viewOnly: true }), { reason: 'invalid_option' });
    await assert.rejects(connect({ audio: true, ca: 'ca.pem' }), { reason: 'invalid_option' });
  } finally { globalThis.WebSocket = original; }
});

test('injectAudio rejects compressed, mislabeled, and malformed audio', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  try {
    const client = createClient();
    await assert.rejects(client.injectAudio(new Uint8Array([0x49, 0x44, 0x33, 4, 0, 0, 0, 0])), { reason: 'invalid_input', message: /MP3 audio is not supported/ });
    await assert.rejects(client.injectAudio(new Uint8Array([0x4f, 0x67, 0x67, 0x53, 0, 0, 0, 0])), { reason: 'invalid_input' });
    await assert.rejects(client.injectAudio(new Uint8Array([1, 2, 3, 4])), { reason: 'invalid_input' });
    await assert.rejects(client.injectAudio(wav({ rate: 44100, frames: 1 })), { reason: 'invalid_input', message: /44100 Hz/ });
    await assert.rejects(client.injectAudio(wav({ bits: 8, frames: 1 })), { reason: 'invalid_input' });
    await assert.rejects(client.injectAudio(wav({ channels: 2, frames: 1 }), { format: 'pcm-s16le' }), { reason: 'invalid_input' });
    await assert.rejects(client.injectAudio(new Uint8Array([1, 2, 3]), { format: 'pcm-s16le' }), { reason: 'invalid_input' });
  } finally { globalThis.WebSocket = original; }
});

test('injectAudio mixes a stereo WAV down to mono frames and closes the session', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  FakeSocket.config = { bits: 3 };
  try {
    const client = createClient();
    const result = await client.injectAudio(wav({ channels: 2, frames: 1920, fill: (channel) => channel === 0 ? 1000 : 3000 }));
    assert.deepEqual(result, { durationMs: 40 });
    const socket = FakeSocket.current;
    const mic = socket.sent.filter(message => message[5] === 9);
    assert.deepEqual(mic.map(message => message.readUInt16BE(6)), [1, 1]);
    assert.deepEqual(mic.map(message => message.readUInt32BE(12)), [1, 2]);
    const samples = Buffer.concat(mic.map(message => message.subarray(20)));
    assert.equal(samples.length, 1920 * 2);
    for (let offset = 0; offset < samples.length; offset += 2) assert.equal(samples.readInt16LE(offset), 2000);
    assert.equal(socket.readyState, 3);
  } finally { globalThis.WebSocket = original; }
});

test('injectAudio plays raw PCM and reports audio_unavailable without a microphone', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  FakeSocket.config = { bits: 3 };
  try {
    const client = createClient();
    const raw = Buffer.alloc(1920 * 2);
    for (let offset = 0; offset < raw.length; offset += 2) raw.writeInt16LE(2000, offset);
    const result = await client.injectAudio(new Uint8Array(raw), { format: 'pcm-s16le' });
    assert.deepEqual(result, { durationMs: 40 });
    const socket = FakeSocket.current;
    const samples = Buffer.concat(socket.sent.filter(message => message[5] === 9).map(message => message.subarray(20)));
    assert.deepEqual(samples, raw);
    assert.equal(socket.readyState, 3);
    FakeSocket.config = { bits: 1 };
    await assert.rejects(client.injectAudio(new Uint8Array(raw), { format: 'pcm-s16le' }), { reason: 'audio_unavailable' });
    assert.equal(FakeSocket.current.readyState, 3);
  } finally { globalThis.WebSocket = original; }
});

test('injectAudio keeps at most the pacing lead queued after an event-loop stall', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  const stallMs = 300;
  const sentAt = [];
  let resumedAt = 0;
  FakeSocket.config = {
    bits: 3,
    onSend: (_, message) => {
      if (message[5] !== 9) return;
      sentAt.push(performance.now());
      if (sentAt.length !== 5) return;
      resumedAt = performance.now() + stallMs;
      while (performance.now() < resumedAt);
    },
  };
  try {
    const started = performance.now();
    const result = await createClient().injectAudio(new Uint8Array(MIC_FRAME_BYTES * 30), { format: 'pcm-s16le' });
    const elapsed = performance.now() - started;
    assert.deepEqual(result, { durationMs: 600 });
    assert.equal(sentAt.length, 30);
    const burst = sentAt.slice(5).filter((time) => time - resumedAt < 10).length;
    assert.ok(burst <= 3, `sent ${burst} frames at once after the stall`);
    assert.ok(elapsed >= 600 + stallMs - 100, `finished after ${Math.round(elapsed)} ms`);
  } finally { globalThis.WebSocket = original; }
});

test('recordAudio rejects when output goes away mid-recording, while a live session keeps working', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  FakeSocket.config = {
    bits: 1,
    onOpen: (socket) => {
      socket.dispatchMessage(audioPacket(1, 1_000_000, pcm(960, 1000)));
      setTimeout(() => socket.sendState(0, 2), 30);
    },
  };
  try {
    const started = performance.now();
    await assert.rejects(createClient().recordAudio({ durationMs: 2000 }), { reason: 'audio_unavailable' });
    assert.ok(performance.now() - started < 1000);
    assert.equal(FakeSocket.current.readyState, 3);
    FakeSocket.config = { bits: 3 };
    const session = await connect({ audio: true });
    const socket = FakeSocket.current;
    socket.sendState(2, 2);
    await session.audio.write(new Uint8Array(4));
    await session.input({ type: 'releaseAll' });
    assert.equal(socket.readyState, 1);
    assert.deepEqual(socket.sent.map(message => message[5]), [9, 3]);
    session.close();
  } finally { globalThis.WebSocket = original; }
});

test('injectAudio rejects truncated WAV data and partial sample frames, and accepts a streamed WAV', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  FakeSocket.config = { bits: 3 };
  const resize = (bytes, length, declared = length - 44) => {
    const copy = new Uint8Array(length);
    copy.set(bytes.subarray(0, Math.min(length, bytes.length)));
    new DataView(copy.buffer).setUint32(40, declared, true);
    return copy;
  };
  try {
    const client = createClient();
    const mono = wav({ frames: 100 });
    await assert.rejects(client.injectAudio(resize(mono, mono.length, 400)), { reason: 'invalid_input', message: /truncated/ });
    await assert.rejects(client.injectAudio(resize(wav({ channels: 2, frames: 2 }), 44 + 6)), { reason: 'invalid_input', message: /partway/ });
    await assert.rejects(client.injectAudio(resize(wav({ frames: 2 }), 44 + 5)), { reason: 'invalid_input', message: /partway/ });
    const streamed = resize(wav({ frames: 1920, fill: () => 500 }), 44 + 1920 * 2, 0xffffffff);
    assert.deepEqual(await client.injectAudio(streamed), { durationMs: 40 });
  } finally { globalThis.WebSocket = original; }
});

test('recordAudio places PCM chunks by capture time and writes a stereo WAV', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  FakeSocket.config = {
    bits: 1,
    onOpen: (socket) => {
      socket.dispatchMessage(audioPacket(1, 1_000_000, pcm(960, 1000)));
      socket.dispatchMessage(audioPacket(2, 1_060_000, pcm(960, -1000)));
    },
  };
  try {
    const wavBytes = await createClient().recordAudio({ durationMs: 150 });
    assert.equal(String.fromCharCode(...wavBytes.subarray(0, 4)), 'RIFF');
    assert.equal(String.fromCharCode(...wavBytes.subarray(8, 12)), 'WAVE');
    const view = new DataView(wavBytes.buffer, wavBytes.byteOffset, wavBytes.byteLength);
    assert.equal(view.getUint16(20, true), 1);
    assert.equal(view.getUint16(22, true), 2);
    assert.equal(view.getUint32(24, true), 48000);
    assert.equal(view.getUint16(34, true), 16);
    assert.equal(view.getUint32(40, true), 150 * 48 * 4);
    assert.equal(wavBytes.length, 44 + 150 * 48 * 4);
    const frames = view.getUint32(40, true) / STEREO_FRAME_BYTES;
    const sample = (frame) => view.getInt16(44 + frame * STEREO_FRAME_BYTES, true);
    let first = 0;
    while (first < frames && sample(first) === 0) first++;
    assert.ok(first < frames);
    assert.equal(sample(first), 1000);
    let second = first + 960;
    while (second < frames && sample(second) === 0) second++;
    assert.equal(second, first + 2880);
    assert.equal(sample(second), -1000);
    for (let frame = first + 960; frame < first + 2880; frame++) assert.equal(sample(frame), 0);
  } finally { globalThis.WebSocket = original; }
});

test('recordAudio validates its duration and requires desktop audio output', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  try {
    const client = createClient();
    await assert.rejects(client.recordAudio({ durationMs: 0 }), { reason: 'invalid_input' });
    await assert.rejects(client.recordAudio({ durationMs: 600001 }), { reason: 'invalid_input' });
    FakeSocket.config = { bits: 2 };
    await assert.rejects(client.recordAudio({ durationMs: 50 }), { reason: 'audio_unavailable' });
    assert.equal(FakeSocket.current.readyState, 3);
  } finally { globalThis.WebSocket = original; }
});

test('recordAudio stops with canceled when its signal aborts', async () => {
  const original = globalThis.WebSocket; globalThis.WebSocket = FakeSocket;
  FakeSocket.config = { bits: 1 };
  try {
    const controller = new AbortController();
    const recording = createClient().recordAudio({ durationMs: 1000, signal: controller.signal });
    setTimeout(() => controller.abort(), 20);
    await assert.rejects(recording, { reason: 'canceled' });
    assert.equal(FakeSocket.current.readyState, 3);
  } finally { globalThis.WebSocket = original; }
});
