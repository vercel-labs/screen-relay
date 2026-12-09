import { RelayError } from './errors.js';
export { RelayError, ERROR_REASONS, networkError, responseError } from './errors.js';
export type { ErrorClass, ErrorReason, ErrorOptions, NextCommand } from './errors.js';

export const MAGIC = 0x4e534c31;
export const VERSION = 1;
export const HEADER_SIZE = 20;
export const INPUT_SIZE = 16;
export const MAX_INPUT_BATCH = 256;
export const MAX_INPUT_PENDING = 32;
export const MAX_WIDTH = 65535;
export const MAX_HEIGHT = 65535;
export const MAX_BYTES_IN_FLIGHT = 8388608;
export const MAX_CLIPBOARD_BYTES = 262144;
export const SUBPROTOCOL = 'nsl1';
/** Close code for a /control socket whose input a viewer took with /stream?take=1. */
export const CLOSE_TAKEN = 4001;
/** Close code for a /control socket refused because input is already owned. */
export const CLOSE_BUSY = 4003;
export const MESSAGE_TYPES = { frame: 1, ack: 2, input: 3, controlReady: 4, inputResponse: 5, cursor: 6, clipboard: 7, audio: 8, mic: 9, audioState: 10, trackMask: 11, auth: 12 } as const;
export const INPUT_TYPES = { keyDown: 1, keyUp: 2, pointerMove: 3, buttonDown: 4, buttonUp: 5, wheel: 6, releaseAll: 7, text: 8 } as const;
export const AUDIO_SAMPLE_RATE = 48000;
export const AUDIO_FLAG_PCM = 1;
export const AUDIO_STATE_OUTPUT = 1;
export const AUDIO_STATE_MIC = 2;
export const AUDIO_STATE_MIC_DEMAND = 4;
export const AUDIO_STATE_LOOPBACK_MIX = 8;
export const AUDIO_STATE_BG_CONTINUE = 16;
export const AUDIO_STATE_AEC = 32;
export const AUDIO_STATE_NS = 64;
export const AUDIO_STATE_AGC = 128;
export const TRACK_VIDEO = 1;
export const TRACK_AUDIO = 2;
export const TRACK_RELEASE_INPUT = 4;
export const MAX_MIC_BYTES = 3840;
const MAX_TYPE = MESSAGE_TYPES.trackMask;
const MAX_PAYLOAD = MAX_BYTES_IN_FLIGHT + 12;

export type InputEvent = (
  | { type: 'keyDown' | 'keyUp'; key: number }
  | { type: 'pointerMove'; x: number; y: number }
  | { type: 'buttonDown' | 'buttonUp'; button: 1 | 2 | 3; x: number; y: number }
  | { type: 'wheel'; axis: 'vertical' | 'horizontal'; delta: number; x: number; y: number }
  | { type: 'releaseAll' }
  | { type: 'text'; codepoint: number }
) & { buttons?: number; modifiers?: number };

export function integer(value: number, min: number, max: number, name: string): number {
  if (!Number.isInteger(value) || value < min || value > max) throw new RelayError('invalid_input', `Invalid ${name}`);
  return value;
}

export function coordinate(value: number, name: string): number {
  if (typeof value !== 'number' || !Number.isFinite(value) || value < 0 || value > 1) throw new RelayError('invalid_input', `Invalid ${name}`);
  return Math.round(value * 65535);
}

export function encodeInputRecord(event: InputEvent): Uint8Array {
  if (!event || typeof event !== 'object' || !Object.hasOwn(INPUT_TYPES, event.type)) throw new RelayError('invalid_input', 'Unknown input type');
  const bytes = new Uint8Array(INPUT_SIZE);
  const view = new DataView(bytes.buffer);
  view.setUint8(0, INPUT_TYPES[event.type]);
  const buttons = integer(event.buttons ?? 0, 0, 31, 'buttons');
  const modifiers = integer(event.modifiers ?? 0, 0, 255, 'modifiers');
  if ((event.type === 'releaseAll' || event.type === 'text') && (buttons || modifiers)) throw new RelayError('invalid_input', 'Release and text events require zero masks');
  view.setUint16(12, buttons);
  view.setUint16(14, modifiers);
  if (event.type === 'pointerMove' || event.type === 'buttonDown' || event.type === 'buttonUp' || event.type === 'wheel') {
    view.setUint16(8, coordinate(event.x, 'x'));
    view.setUint16(10, coordinate(event.y, 'y'));
  }
  if (event.type === 'keyDown' || event.type === 'keyUp') view.setUint16(2, integer(event.key, 0, 231, 'key'));
  if (event.type === 'buttonDown' || event.type === 'buttonUp') view.setUint16(2, integer(event.button, 1, 3, 'button'));
  if (event.type === 'wheel') {
    if (event.axis !== 'vertical' && event.axis !== 'horizontal') throw new RelayError('invalid_input', 'Invalid wheel axis');
    const delta = integer(event.delta, -1200, 1200, 'wheel delta');
    if (delta % 120) throw new RelayError('invalid_input', 'Wheel delta must be a multiple of 120');
    view.setUint16(2, event.axis === 'horizontal' ? 1 : 0);
    view.setInt32(4, delta);
  }
  if (event.type === 'text') {
    const codepoint = integer(event.codepoint, 1, 0x10ffff, 'Unicode scalar');
    if (codepoint >= 0xd800 && codepoint <= 0xdfff) throw new RelayError('invalid_input', 'Invalid Unicode scalar');
    view.setInt32(4, codepoint);
    view.setUint16(8, 0);
    view.setUint16(10, 0);
  }
  return bytes;
}

export function encodeInputBatch(events: InputEvent[]): Uint8Array {
  if (!Array.isArray(events)) throw new RelayError('invalid_input', 'Input must be an array');
  integer(events.length, 1, MAX_INPUT_BATCH, 'input batch length');
  const bytes = new Uint8Array(events.length * INPUT_SIZE);
  for (let index = 0; index < events.length; index++) bytes.set(encodeInputRecord(events[index]), index * INPUT_SIZE);
  return bytes;
}

export function batches(groups: InputEvent[][], limit = MAX_INPUT_BATCH): InputEvent[][] {
  integer(limit, 1, MAX_INPUT_BATCH, 'input batch limit');
  const result: InputEvent[][] = [];
  let batch: InputEvent[] = [];
  for (const group of groups) {
    if (group.length > limit) throw new RelayError('invalid_input', `An input group has more than ${limit} events`);
    if (batch.length + group.length > limit) {
      result.push(batch);
      batch = [];
    }
    batch.push(...group);
  }
  if (batch.length) result.push(batch);
  return result;
}

function maxFlags(type: number): number {
  return type === MESSAGE_TYPES.frame || type === MESSAGE_TYPES.audio || type === MESSAGE_TYPES.mic ? 1 : 0;
}

export function header(type: number, generation: number, sequence: number, size: number, flags = 0): Uint8Array {
  integer(type, 1, MAX_TYPE, 'message type');
  integer(generation, 1, 0xffffffff, 'generation');
  integer(sequence, 0, 0xffffffff, 'sequence');
  integer(size, 0, MAX_PAYLOAD, 'payload length');
  integer(flags, 0, maxFlags(type), 'flags');
  const bytes = new Uint8Array(HEADER_SIZE + size);
  const view = new DataView(bytes.buffer);
  view.setUint32(0, MAGIC);
  view.setUint8(4, VERSION);
  view.setUint8(5, type);
  view.setUint16(6, flags);
  view.setUint32(8, generation);
  view.setUint32(12, sequence);
  view.setUint32(16, size);
  return bytes;
}

export function encodeInput(event: InputEvent, generation: number, sequence: number): Uint8Array {
  const bytes = header(MESSAGE_TYPES.input, generation, sequence, INPUT_SIZE);
  bytes.set(encodeInputRecord(event), HEADER_SIZE);
  return bytes;
}

/** Builds an ACK carrying how long the frame waited inside the viewer, in microseconds, saturating at 2^32 - 1. Without a wait it is the 20-byte ACK that engines before the wait field require. */
export function encodeAck(generation: number, sequence: number, viewerWaitMs?: number): Uint8Array {
  if (viewerWaitMs === undefined) return header(MESSAGE_TYPES.ack, generation, sequence, 0);
  const bytes = header(MESSAGE_TYPES.ack, generation, sequence, 4);
  const micros = Number.isFinite(viewerWaitMs) ? Math.min(0xffffffff, Math.max(0, Math.round(viewerWaitMs * 1000))) : 0;
  new DataView(bytes.buffer).setUint32(HEADER_SIZE, micros);
  return bytes;
}

/** Builds a type 9 mic packet from Opus or PCM16 little-endian mono audio, rejecting empty or oversized payloads. */
export function encodeAudioMic(data: Uint8Array, generation: number, sequence: number, pcm = false): Uint8Array {
  if (!(data instanceof Uint8Array) || data.byteLength < 1 || data.byteLength > MAX_MIC_BYTES) throw new RelayError('invalid_input', 'Invalid mic audio');
  if (pcm && data.byteLength % 2) throw new RelayError('invalid_input', 'PCM mic audio must be an even number of bytes');
  const bytes = header(MESSAGE_TYPES.mic, generation, sequence, data.byteLength, pcm ? AUDIO_FLAG_PCM : 0);
  bytes.set(data, HEADER_SIZE);
  return bytes;
}

/** Builds a type 11 track mask telling the engine which tracks a client wants and whether it releases input. */
export type TrackMask = { video: boolean; audio: boolean; releaseInput?: boolean };

export function encodeTrackMask(mask: TrackMask, generation: number): Uint8Array {
  if (!mask || typeof mask !== 'object' || typeof mask.video !== 'boolean' || typeof mask.audio !== 'boolean' ||
      (mask.releaseInput !== undefined && typeof mask.releaseInput !== 'boolean')) throw new RelayError('invalid_input', 'Invalid track mask');
  const bytes = header(MESSAGE_TYPES.trackMask, generation, 0, 1);
  new DataView(bytes.buffer).setUint8(HEADER_SIZE, (mask.video ? TRACK_VIDEO : 0) | (mask.audio ? TRACK_AUDIO : 0) | (mask.releaseInput ? TRACK_RELEASE_INPUT : 0));
  return bytes;
}

export interface Header { type: number; flags: number; generation: number; sequence: number; payloadLength: number }

export function parseHeader(bytes: Uint8Array | ArrayBuffer): Header {
  const data = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
  if (data.byteLength < HEADER_SIZE || data.byteLength > HEADER_SIZE + MAX_PAYLOAD) throw new RelayError('protocol_error', 'Invalid message length');
  const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  const type = view.getUint8(5), flags = view.getUint16(6), generation = view.getUint32(8);
  if (view.getUint32(0) !== MAGIC || view.getUint8(4) !== VERSION || type < 1 || type > MAX_TYPE ||
      flags > maxFlags(type) ||
      !generation || view.getUint32(16) !== data.byteLength - HEADER_SIZE) {
    throw new RelayError('protocol_error', 'Invalid message envelope');
  }
  return { type, flags, generation, sequence: view.getUint32(12), payloadLength: view.getUint32(16) };
}

export type Message =
  | { type: 'frame'; generation: number; sequence: number; keyframe: boolean; width: number; height: number; timestamp: number; data: Uint8Array }
  | { type: 'cursor'; generation: number; width: number; height: number; hotX: number; hotY: number; pixels: Uint8ClampedArray }
  | { type: 'controlReady'; generation: number; width: number; height: number }
  | { type: 'inputResponse'; generation: number; sequence: number; status: number }
  | { type: 'clipboard'; generation: number }
  | { type: 'audio'; generation: number; sequence: number; format: 'opus' | 'pcm-s16le'; timestamp: number; data: Uint8Array }
  | { type: 'audioState'; generation: number; output: boolean; microphone: boolean; micDemanded: boolean; loopbackMix: boolean;
      backgroundContinue: boolean; echoCancellation: boolean; noiseSuppression: boolean; autoGainControl: boolean; revision: number };

/** Validates and decodes one server message; throws a protocol_error RelayError for anything malformed or client-bound. */
export function parseMessage(bytes: Uint8Array | ArrayBuffer): Message {
  const data = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
  const { type, flags, generation, sequence, payloadLength: size } = parseHeader(data);
  const view = new DataView(data.buffer, data.byteOffset + HEADER_SIZE, size);
  const invalid = (what: string) => new RelayError('protocol_error', `Invalid ${what}`);
  if (type === MESSAGE_TYPES.frame) {
    if (size < 13 || !sequence) throw invalid('frame header');
    const width = view.getUint16(0), height = view.getUint16(2), timestamp = view.getBigUint64(4);
    if (!width || !height || timestamp > BigInt(Number.MAX_SAFE_INTEGER)) throw invalid('frame header');
    return { type: 'frame', generation, sequence, keyframe: flags === 1, width, height, timestamp: Number(timestamp), data: data.subarray(HEADER_SIZE + 12) };
  }
  if (type === MESSAGE_TYPES.cursor) {
    if (size < 8 || sequence) throw invalid('cursor envelope');
    const width = view.getUint16(0), height = view.getUint16(2), hotX = view.getUint16(4), hotY = view.getUint16(6);
    if (width > 256 || height > 256 || size !== 8 + width * height * 4 ||
        (width && height ? hotX >= width || hotY >= height : width || height || hotX || hotY)) throw invalid('cursor image');
    return { type: 'cursor', generation, width, height, hotX, hotY, pixels: new Uint8ClampedArray(data.buffer, data.byteOffset + HEADER_SIZE + 8, size - 8) };
  }
  if (type === MESSAGE_TYPES.controlReady) {
    if (size !== 4 || sequence || !view.getUint16(0) || !view.getUint16(2)) throw invalid('ready message');
    return { type: 'controlReady', generation, width: view.getUint16(0), height: view.getUint16(2) };
  }
  if (type === MESSAGE_TYPES.inputResponse) {
    if (size !== 1 || !sequence || view.getUint8(0) > 2) throw invalid('input response');
    return { type: 'inputResponse', generation, sequence, status: view.getUint8(0) };
  }
  if (type === MESSAGE_TYPES.clipboard) {
    if (size || sequence) throw invalid('clipboard notice');
    return { type: 'clipboard', generation };
  }
  if (type === MESSAGE_TYPES.audio) {
    if (size <= 8 || !sequence || (flags === AUDIO_FLAG_PCM && (size - 8) % 4)) throw invalid('audio message');
    const timestamp = view.getBigUint64(0);
    if (timestamp > BigInt(Number.MAX_SAFE_INTEGER)) throw invalid('audio message');
    return { type: 'audio', generation, sequence, format: flags === AUDIO_FLAG_PCM ? 'pcm-s16le' : 'opus',
      timestamp: Number(timestamp), data: data.subarray(HEADER_SIZE + 8) };
  }
  if (type === MESSAGE_TYPES.audioState) {
    if (size !== 3 || sequence) throw invalid('audio state');
    const state = view.getUint8(0);
    return { type: 'audioState', generation, output: (state & AUDIO_STATE_OUTPUT) !== 0, microphone: (state & AUDIO_STATE_MIC) !== 0,
      micDemanded: (state & AUDIO_STATE_MIC_DEMAND) !== 0, loopbackMix: (state & AUDIO_STATE_LOOPBACK_MIX) !== 0,
      backgroundContinue: (state & AUDIO_STATE_BG_CONTINUE) !== 0, echoCancellation: (state & AUDIO_STATE_AEC) !== 0,
      noiseSuppression: (state & AUDIO_STATE_NS) !== 0, autoGainControl: (state & AUDIO_STATE_AGC) !== 0, revision: view.getUint16(1) };
  }
  throw invalid('message type');
}

/** Returns the `avc1.PPCCLL` codec string from the SPS in an H.264 Annex B keyframe. */
export function h264Codec(bytes: Uint8Array): string {
  for (let i = 0; i + 7 < bytes.length; i++) {
    let n = 0;
    if (bytes[i] === 0 && bytes[i + 1] === 0 && bytes[i + 2] === 1) n = i + 3;
    else if (bytes[i] === 0 && bytes[i + 1] === 0 && bytes[i + 2] === 0 && bytes[i + 3] === 1) n = i + 4;
    if (n && n + 3 < bytes.length && (bytes[n] & 31) === 7) {
      return `avc1.${[bytes[n + 1], bytes[n + 2], bytes[n + 3]].map((v) => v.toString(16).padStart(2, '0')).join('')}`;
    }
  }
  throw new RelayError('protocol_error', 'Keyframe is missing SPS');
}

export interface SocketTarget { socket: 'watch' | 'stream' | 'take' | 'control'; clipboard: boolean; audio: 'opus' | 'pcm' | null; video: boolean }

/** Parses `/control` or `/stream` with canonical query flags, returning null for unknown, repeated, reordered, or conflicting flags. */
export function parseSocketTarget(path: string): SocketTarget | null {
  if (path === '/control') return { socket: 'control', clipboard: false, audio: null, video: true };
  if (path === '/stream') return { socket: 'stream', clipboard: false, audio: null, video: true };
  if (typeof path !== 'string' || !path.startsWith('/stream?')) return null;
  const flags = path.slice('/stream?'.length);
  if (!flags) return null;
  const ranks: Record<string, number> = { 'view=1': 0, 'take=1': 1, 'clipboard=1': 2, 'audio=1': 3, 'audio=pcm': 3, 'video=0': 4 };
  const seen = new Set<string>();
  let last = -1;
  for (const flag of flags.split('&')) {
    if (!Object.hasOwn(ranks, flag) || ranks[flag] <= last) return null;
    last = ranks[flag];
    seen.add(flag);
  }
  const view = seen.has('view=1'), take = seen.has('take=1'), clipboard = seen.has('clipboard=1'), video = !seen.has('video=0');
  const audio: 'opus' | 'pcm' | null = seen.has('audio=pcm') ? 'pcm' : seen.has('audio=1') ? 'opus' : null;
  if ((view && take) || (view && clipboard) || (!video && !audio)) return null;
  return { socket: view ? 'watch' : take ? 'take' : 'stream', clipboard, audio, video };
}

/** Builds a canonical `/stream` request target, rejecting options the engine cannot accept. */
export function streamPath(options: { view?: boolean; take?: boolean; clipboard?: boolean; audio?: 'opus' | 'pcm'; video?: boolean } = {}): string {
  if (typeof options !== 'object' || options === null) throw new RelayError('invalid_input', 'Invalid stream options');
  const { view, take, clipboard, audio, video } = options;
  for (const [name, value] of [['view', view], ['take', take], ['clipboard', clipboard], ['video', video]] as const) {
    if (value !== undefined && typeof value !== 'boolean') throw new RelayError('invalid_input', `Invalid stream option ${name}`);
  }
  if (audio !== undefined && audio !== 'opus' && audio !== 'pcm') throw new RelayError('invalid_input', 'Invalid stream audio');
  if (view && take) throw new RelayError('invalid_input', 'View and take cannot be combined');
  if (view && clipboard) throw new RelayError('invalid_input', 'View and clipboard cannot be combined');
  if (video === false && audio === undefined) throw new RelayError('invalid_input', 'Audio is required when video is disabled');
  const flags: string[] = [];
  if (view) flags.push('view=1');
  if (take) flags.push('take=1');
  if (clipboard) flags.push('clipboard=1');
  if (audio !== undefined) flags.push(audio === 'opus' ? 'audio=1' : 'audio=pcm');
  if (video === false) flags.push('video=0');
  return flags.length ? `/stream?${flags.join('&')}` : '/stream';
}

/** Returns the WebSocket URL and subprotocols for a valid `/stream` or `/control` request target on an engine origin. */
export function socketTarget(origin: URL, path: string): { url: URL; protocols: string[] } {
  if (parseSocketTarget(path) === null) throw new RelayError('invalid_input', 'Invalid socket path');
  const url = new URL(path, origin);
  url.protocol = origin.protocol === 'https:' ? 'wss:' : 'ws:';
  return { url, protocols: [SUBPROTOCOL] };
}

/** Builds the 52-byte type 12 authentication message a client sends as the first binary message on an authenticated socket. */
export function encodeAuth(token: string): Uint8Array {
  if (!validToken(token)) throw new RelayError('invalid_input', 'Invalid token');
  const bytes = new Uint8Array(HEADER_SIZE + 32);
  const view = new DataView(bytes.buffer);
  view.setUint32(0, MAGIC);
  view.setUint8(4, VERSION);
  view.setUint8(5, MESSAGE_TYPES.auth);
  view.setUint32(16, 32);
  for (let index = 0; index < 32; index++) bytes[HEADER_SIZE + index] = parseInt(token.slice(index * 2, index * 2 + 2), 16);
  return bytes;
}

export const HID_KEYS: Record<string, number> = {};
function assignKeys(first: number, names: string[]): void {
  names.forEach((name, index) => { HID_KEYS[name] = first + index; });
}
assignKeys(4, Array.from({ length: 26 }, (_, index) => `Key${String.fromCharCode(65 + index)}`));
assignKeys(30, 'Digit1 Digit2 Digit3 Digit4 Digit5 Digit6 Digit7 Digit8 Digit9 Digit0'.split(' '));
assignKeys(40, 'Enter Escape Backspace Tab Space Minus Equal BracketLeft BracketRight Backslash'.split(' '));
assignKeys(51, 'Semicolon Quote Backquote Comma Period Slash CapsLock'.split(' '));
assignKeys(58, Array.from({ length: 12 }, (_, index) => `F${index + 1}`));
assignKeys(70, 'PrintScreen ScrollLock Pause Insert Home PageUp Delete End PageDown ArrowRight ArrowLeft ArrowDown ArrowUp NumLock'.split(' '));
assignKeys(84, 'NumpadDivide NumpadMultiply NumpadSubtract NumpadAdd NumpadEnter Numpad1 Numpad2 Numpad3 Numpad4 Numpad5 Numpad6 Numpad7 Numpad8 Numpad9 Numpad0 NumpadDecimal'.split(' '));
HID_KEYS.IntlBackslash = 100;
HID_KEYS.ContextMenu = 101;
assignKeys(104, Array.from({ length: 12 }, (_, index) => `F${index + 13}`));
assignKeys(224, 'ControlLeft ShiftLeft AltLeft MetaLeft ControlRight ShiftRight AltRight MetaRight'.split(' '));
Object.freeze(HID_KEYS);

export const MODIFIERS: Readonly<Record<string, number>> = Object.freeze({ ctrl: 224, control: 224, shift: 225, alt: 226, super: 227, meta: 227, cmd: 227, win: 227 });
export const NAMED_KEYS: Readonly<Record<string, number>> = Object.freeze({
  ...Object.fromEntries(Object.entries(HID_KEYS).filter(([name]) => !name.startsWith('Key') && !name.startsWith('Digit')).map(([name, code]) => [name.toLowerCase(), code])),
  return: 40, esc: 41, right: 79, left: 80, down: 81, up: 82, menu: 101,
});
const characters = "abcdefghijklmnopqrstuvwxyz1234567890";
const punctuation = "-=[]\\";
const punctuationTail = ";'`,./";
const shifted = '!@#$%^&*()_+{}|:"~<>?';
const unshifted = "1234567890-=[]\\;'`,./";

export function comboEvents(spec: string): InputEvent[] {
  if (typeof spec !== 'string' || !spec) throw new RelayError('invalid_input', 'Invalid key combo');
  const split = spec === '+' || spec.endsWith('++') ? spec.length - 2 : spec.lastIndexOf('+');
  if (split === 0 && spec !== '+') throw new RelayError('invalid_input', `Invalid key combo "${spec}"`);
  const held = split > 0 ? spec.slice(0, split).split('+') : [];
  const key = spec === '+' || spec.endsWith('++') ? '+' : spec.slice(split + 1);
  const modifiers: number[] = [];
  for (const name of held) {
    if (!Object.hasOwn(MODIFIERS, name.toLowerCase())) throw new RelayError('invalid_input', `Invalid key combo "${spec}"`);
    const code = MODIFIERS[name.toLowerCase()];
    if (!modifiers.includes(code)) modifiers.push(code);
  }
  const lower = key.toLowerCase();
  let code = Object.hasOwn(NAMED_KEYS, lower) ? NAMED_KEYS[lower] : Object.hasOwn(MODIFIERS, lower) ? MODIFIERS[lower] : undefined;
  if (code === undefined && key.length === 1) {
    const shiftedIndex = shifted.indexOf(key);
    const plain = shiftedIndex >= 0 ? unshifted[shiftedIndex] : lower;
    const index = characters.indexOf(plain);
    if (index >= 0) code = index + 4;
    else if (punctuation.includes(plain)) code = punctuation.indexOf(plain) + 45;
    else if (punctuationTail.includes(plain)) code = punctuationTail.indexOf(plain) + 51;
    else code = ({ '\n': 40, '\t': 43, ' ': 44 } as Record<string, number>)[plain];
    if ((shiftedIndex >= 0 || /[A-Z]/.test(key)) && !modifiers.includes(225)) modifiers.push(225);
  }
  if (code === undefined || !key) throw new RelayError('invalid_input', `Unknown key "${key}"`);
  const keys = [...modifiers.filter(modifier => modifier !== code), code];
  return [...keys.map(key => ({ type: 'keyDown' as const, key })), ...keys.reverse().map(key => ({ type: 'keyUp' as const, key }))];
}

export function textEvents(text: string): InputEvent[] {
  if (typeof text !== 'string') throw new RelayError('invalid_input', 'Text must be a string');
  return Array.from(text, character => {
    const codepoint = character.codePointAt(0)!;
    if (!codepoint || (codepoint >= 0xd800 && codepoint <= 0xdfff)) throw new RelayError('invalid_input', 'Invalid Unicode scalar');
    return { type: 'text', codepoint };
  });
}

export function isLoopback(hostname: string): boolean {
  return hostname === 'localhost' || hostname === '127.0.0.1';
}

export function validToken(token: unknown): token is string {
  return typeof token === 'string' && /^[0-9a-f]{64}$/.test(token);
}

export function baseUrl(url: string, token?: string): URL {
  let parsed: URL;
  try { parsed = new URL(url); } catch { throw new RelayError('invalid_input', 'Invalid server URL'); }
  const local = isLoopback(parsed.hostname);
  if (!['http:', 'https:'].includes(parsed.protocol) || (!local && parsed.protocol !== 'https:') ||
      parsed.username || parsed.password || parsed.pathname !== '/' || parsed.search || parsed.hash) {
    throw new RelayError('invalid_input', 'Server URL must be an HTTPS origin or loopback HTTP origin');
  }
  if ((token !== undefined && !validToken(token)) || (!local && !token)) throw new RelayError('invalid_input', 'Remote connections require a 64-character hexadecimal token');
  return parsed;
}
