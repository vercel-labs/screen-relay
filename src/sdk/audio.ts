import { RelayError, networkError, encodeInput, encodeAudioMic, streamPath, type InputEvent, type Message } from '../protocol/index.js';
import { closeError, decodeMessage, openSocket, type SocketEndpoint } from './socket.js';

export const SAMPLE_RATE = 48000;
export const MAX_RECORD_MS = 600000;
const FRAME_MS = 20;
const MONO_BYTES_PER_MS = SAMPLE_RATE / 1000 * 2;
const MIC_FRAME_BYTES = MONO_BYTES_PER_MS * FRAME_MS;
const STEREO_FRAME_BYTES = 4;
const OUTPUT_QUEUE_CHUNKS = 50;
const PACING_LEAD_MS = 60;
const STREAMED_DATA_SIZE = 0xffffffff;
const CONVERT_HINT = 'Convert it to 16-bit PCM WAV at 48000 Hz, for example with ffmpeg -i input -ar 48000 -ac 1 -c:a pcm_s16le output.wav.';

/** One chunk of desktop audio: 48 kHz stereo s16le samples and the engine's capture time in microseconds. */
export interface PcmChunk { data: Uint8Array; timestampUs: number; sampleRate: 48000; channels: 2 }

/** Live PCM16 audio on a session: desktop output, microphone demand, and microphone input. */
export interface AudioStream {
  /** Desktop audio chunks; nothing arrives during silence. Ends after `close()`, throws the error that ended the session otherwise, and keeps about the last second when nobody reads it. Read it from one consumer. */
  readonly output: AsyncIterable<PcmChunk>;
  /** Whether a desktop app is recording from the session microphone. */
  readonly micDemanded: boolean;
  /** Calls `listener` each time microphone demand changes and returns a function that removes it. */
  onMicDemand(listener: (demanded: boolean) => void): () => void;
  /** Sends mono 48 kHz s16le PCM to the session microphone in 20 ms frames as soon as it is called, so callers pace live audio themselves. */
  write(pcm: Uint8Array): Promise<void>;
}

type Phase =
  | { name: 'connecting' }
  | { name: 'open' }
  | { name: 'closed'; error: RelayError; clean: boolean };

interface Pending<Value> { resolve: (value: Value) => void; reject: (error: RelayError) => void }
type AudioFlags = { output: boolean; microphone: boolean; micDemanded: boolean };
type AudioState = Extract<Message, { type: 'audioState' }>;
type AudioPacket = Extract<Message, { type: 'audio' }>;

function invalid(message: string, hint?: string): RelayError {
  return new RelayError('invalid_input', message, hint ? { hint } : {});
}

function micUnavailable(): RelayError {
  return new RelayError('audio_unavailable', 'The desktop has no session microphone.', { hint: 'Microphone input works on Linux sessions with audio.mic set to on-demand.' });
}

function outputUnavailable(): RelayError {
  return new RelayError('audio_unavailable', 'The desktop has no audio output.', { hint: 'Check audio.output in the host config, then run `screen-relay doctor` on the host.' });
}

/** One NSL1 PCM16 audio connection: a read-only tap, or the input-owning session that also carries input. */
export class AudioLink {
  private phase: Phase = { name: 'connecting' };
  private generation = 0;
  private sequence = 0;
  private flags: AudioFlags = { output: false, microphone: false, micDemanded: false };
  private readonly chunks: PcmChunk[] = [];
  private readonly readers: Pending<IteratorResult<PcmChunk>>[] = [];
  private readonly sleepers = new Set<(error: RelayError) => void>();
  private readonly observers = new Set<(previous: AudioFlags, next: AudioFlags) => void>();
  private readonly timer: ReturnType<typeof setTimeout>;
  private readonly cancel = () => this.finish(new RelayError('canceled', 'Audio connection canceled.'));

  private constructor(private readonly socket: WebSocket, readonly viewOnly: boolean, private readonly signal: AbortSignal | undefined, timeout: number, private readonly ready: Pending<void>) {
    this.timer = setTimeout(() => this.finish(new RelayError('timeout', 'Audio connection timed out')), timeout);
    signal?.addEventListener('abort', this.cancel, { once: true });
    socket.addEventListener('error', () => this.finish(this.phase.name === 'connecting'
      ? new RelayError('unreachable', 'The connection failed.')
      : new RelayError('disconnected', 'Audio connection failed')));
    socket.addEventListener('close', ({ code, reason }) => this.finish(closeError(code, 'Audio', reason)));
    socket.addEventListener('message', ({ data }) => this.receive(data));
  }

  /** Opens `/stream?view=1&audio=pcm&video=0` when `viewOnly`, else `/stream?audio=pcm&video=0`, and resolves after the first audio state message. */
  static async open(endpoint: SocketEndpoint, viewOnly: boolean): Promise<AudioLink> {
    const socket = openSocket(endpoint, streamPath(viewOnly ? { view: true, audio: 'pcm', video: false } : { audio: 'pcm', video: false }), 'Audio');
    let link!: AudioLink;
    await new Promise<void>((resolve, reject) => { link = new AudioLink(socket, viewOnly, endpoint.signal, endpoint.timeout, { resolve, reject }); });
    return link;
  }

  get state(): AudioFlags { return { ...this.flags }; }

  get ended(): RelayError | undefined { return this.phase.name === 'closed' ? this.phase.error : undefined; }

  /** The public view of this connection. */
  stream(): AudioStream {
    const link = this;
    return {
      get output() { return link.output(); },
      get micDemanded() { return link.flags.micDemanded; },
      onMicDemand: (listener) => link.onMicDemand(listener),
      write: (pcm) => link.write(pcm),
    };
  }

  output(): AsyncIterable<PcmChunk> {
    return { [Symbol.asyncIterator]: () => ({ next: () => this.read() }) };
  }

  onMicDemand(listener: (demanded: boolean) => void): () => void {
    if (typeof listener !== 'function') throw invalid('The microphone demand listener must be a function');
    return this.observe((previous, next) => { if (previous.micDemanded !== next.micDemanded) listener(next.micDemanded); });
  }

  /** Calls `observer` with the previous and new state on every audio state message and returns a function that removes it. */
  observe(observer: (previous: AudioFlags, next: AudioFlags) => void): () => void {
    this.observers.add(observer);
    return () => { this.observers.delete(observer); };
  }

  /** Ends the connection with `error`, which pending and later reads and writes reject with. */
  end(error: RelayError): void {
    this.finish(error);
  }

  async write(pcm: Uint8Array): Promise<void> {
    this.writable();
    if (!(pcm instanceof Uint8Array) || pcm.length % 2) throw invalid('Microphone audio must be mono 48 kHz 16-bit PCM with an even byte length');
    if (!this.flags.microphone) throw micUnavailable();
    for (let offset = 0; offset < pcm.length; offset += MIC_FRAME_BYTES) {
      this.sequence = this.sequence % 0xffffffff + 1;
      this.send(encodeAudioMic(pcm.subarray(offset, offset + MIC_FRAME_BYTES), this.generation, this.sequence, true));
    }
  }

  async input(event: InputEvent): Promise<void> {
    this.writable();
    this.send(encodeInput(event, this.generation, 0));
  }

  /** Waits `ms` milliseconds, rejecting early with the error that ends the connection. */
  sleep(ms: number): Promise<void> {
    if (this.phase.name === 'closed') return Promise.reject(this.phase.error);
    return new Promise((resolve, reject) => {
      const stop = (error: RelayError) => { clearTimeout(timer); reject(error); };
      const timer = setTimeout(() => { this.sleepers.delete(stop); resolve(); }, ms);
      this.sleepers.add(stop);
    });
  }

  /** Resolves once the socket has handed every queued byte to the network. */
  async drained(): Promise<void> {
    while (this.socket.bufferedAmount > 0) await this.sleep(10);
  }

  close(): void {
    this.finish(new RelayError('disconnected', 'Audio connection closed'), true);
  }

  private writable(): void {
    if (this.phase.name === 'closed') throw this.phase.error;
    if (this.viewOnly) throw new RelayError('invalid_option', 'This audio session is view-only.', { hint: 'Connect without viewOnly to send input or microphone audio.' });
  }

  private send(bytes: Uint8Array): void {
    try { this.socket.send(bytes as Uint8Array<ArrayBuffer>); }
    catch (error) {
      this.finish(new RelayError('disconnected', 'Audio connection failed'));
      throw networkError(error);
    }
  }

  private read(): Promise<IteratorResult<PcmChunk>> {
    const chunk = this.chunks.shift();
    if (chunk) return Promise.resolve({ done: false, value: chunk });
    if (this.phase.name === 'closed') return this.phase.clean ? Promise.resolve({ done: true, value: undefined }) : Promise.reject(this.phase.error);
    return new Promise((resolve, reject) => { this.readers.push({ resolve, reject }); });
  }

  private receive(data: unknown): void {
    if (this.phase.name === 'closed') return;
    let message: Message;
    try {
      message = decodeMessage(data);
    } catch (error) {
      this.finish(new RelayError('protocol_error', error instanceof Error ? error.message : String(error)));
      return;
    }
    if (message.type === 'audioState') this.update(message);
    else if (message.type === 'audio' && this.phase.name === 'open') this.push(message);
  }

  private update(state: AudioState): void {
    const previous = this.flags;
    this.flags = { output: state.output, microphone: state.microphone, micDemanded: state.micDemanded };
    if (this.phase.name === 'connecting') {
      this.generation = state.generation;
      this.phase = { name: 'open' };
      clearTimeout(this.timer);
      this.ready.resolve();
    }
    for (const observer of [...this.observers]) observer(previous, this.flags);
  }

  private push(packet: AudioPacket): void {
    if (packet.format !== 'pcm-s16le') {
      this.finish(new RelayError('protocol_error', 'Expected PCM audio'));
      return;
    }
    const chunk: PcmChunk = { data: packet.data, timestampUs: packet.timestamp, sampleRate: SAMPLE_RATE, channels: 2 };
    const reader = this.readers.shift();
    if (reader) {
      reader.resolve({ done: false, value: chunk });
      return;
    }
    this.chunks.push(chunk);
    if (this.chunks.length > OUTPUT_QUEUE_CHUNKS) this.chunks.shift();
  }

  private finish(error: RelayError, clean = false): void {
    if (this.phase.name === 'closed') return;
    const connecting = this.phase.name === 'connecting';
    this.phase = { name: 'closed', error, clean };
    clearTimeout(this.timer);
    this.signal?.removeEventListener('abort', this.cancel);
    if (connecting) this.ready.reject(error);
    for (const reader of this.readers.splice(0)) {
      if (clean) reader.resolve({ done: true, value: undefined });
      else reader.reject(error);
    }
    for (const stop of this.sleepers) stop(error);
    this.sleepers.clear();
    if (this.socket.readyState < WebSocket.CLOSING) this.socket.close();
  }
}

/** Records `durationMs` of desktop audio from a read-only link into a 48 kHz stereo 16-bit WAV, placing chunks by capture time so silence becomes zero samples. Rejects with `audio_unavailable` if output stops being available while it records. */
export async function record(link: AudioLink, durationMs: number): Promise<Uint8Array> {
  if (!link.state.output) throw outputUnavailable();
  const pcm = new Uint8Array(Math.round(durationMs * SAMPLE_RATE / 1000) * STEREO_FRAME_BYTES);
  const start = performance.now();
  const stop = setTimeout(() => link.close(), durationMs);
  const unwatch = link.observe((_, next) => { if (!next.output) link.end(outputUnavailable()); });
  let anchorUs: number | undefined;
  try {
    for await (const chunk of link.output()) {
      const lengthUs = chunk.data.length / STEREO_FRAME_BYTES / SAMPLE_RATE * 1e6;
      anchorUs ??= Math.max(0, (performance.now() - start) * 1000 - lengthUs) - chunk.timestampUs;
      const at = Math.round((chunk.timestampUs + anchorUs) * SAMPLE_RATE / 1e6) * STEREO_FRAME_BYTES;
      const skip = Math.max(0, -at);
      if (skip >= chunk.data.length || at >= pcm.length) continue;
      const target = Math.max(0, at);
      pcm.set(chunk.data.subarray(skip, skip + pcm.length - target), target);
    }
  } finally {
    clearTimeout(stop);
    unwatch();
  }
  return wavFile(pcm);
}

/** Plays mono 48 kHz s16le PCM into the session microphone in real time, keeping at most about 60 ms queued ahead even after the event loop stalls, then waits until it has played. */
export async function play(link: AudioLink, pcm: Uint8Array): Promise<void> {
  if (!link.state.microphone) throw micUnavailable();
  let playedUntil = performance.now();
  for (let offset = 0; offset < pcm.length; offset += MIC_FRAME_BYTES) {
    const frame = pcm.subarray(offset, offset + MIC_FRAME_BYTES);
    const frameMs = frame.length / MONO_BYTES_PER_MS;
    const wait = playedUntil + frameMs - PACING_LEAD_MS - performance.now();
    if (wait > 0) await link.sleep(wait);
    playedUntil = Math.max(playedUntil, performance.now()) + frameMs;
    await link.write(frame);
  }
  const remaining = playedUntil - performance.now();
  if (remaining > 0) await link.sleep(remaining);
  await link.drained();
}

/** Returns the duration of mono 48 kHz s16le PCM in milliseconds. */
export function monoDurationMs(pcm: Uint8Array): number {
  return Math.round(pcm.length / MONO_BYTES_PER_MS);
}

function ascii(bytes: Uint8Array, offset: number, length: number): string {
  return offset + length <= bytes.length ? String.fromCharCode(...bytes.subarray(offset, offset + length)) : '';
}

const COMPRESSED: [string, (bytes: Uint8Array) => boolean][] = [
  ['MP3', (bytes) => ascii(bytes, 0, 3) === 'ID3' || (bytes[0] === 0xff && (bytes[1] & 0xe0) === 0xe0)],
  ['Ogg', (bytes) => ascii(bytes, 0, 4) === 'OggS'],
  ['FLAC', (bytes) => ascii(bytes, 0, 4) === 'fLaC'],
  ['MP4 or M4A', (bytes) => ascii(bytes, 4, 4) === 'ftyp'],
];

function samples(pcm: Uint8Array): Uint8Array {
  if (!pcm.length) throw invalid('The audio has no samples');
  if (pcm.length % 2) throw invalid('Raw PCM must be 16-bit samples with an even byte length');
  return pcm;
}

function parseWav(data: Uint8Array): Uint8Array {
  const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  let format: { tag: number; channels: number; rate: number; bits: number } | undefined;
  let body: Uint8Array | undefined;
  for (let offset = 12; offset + 8 <= data.length && !(format && body);) {
    const id = ascii(data, offset, 4), size = view.getUint32(offset + 4, true), start = offset + 8;
    if (id === 'fmt ') {
      if (size < 16 || start + size > data.length) throw invalid('The WAV file has a malformed fmt chunk');
      const tag = view.getUint16(start, true);
      format = { tag: tag === 0xfffe && size >= 26 ? view.getUint16(start + 24, true) : tag, channels: view.getUint16(start + 2, true), rate: view.getUint32(start + 4, true), bits: view.getUint16(start + 14, true) };
    } else if (id === 'data') {
      const streamed = size === STREAMED_DATA_SIZE;
      if (!streamed && start + size > data.length) throw invalid('The WAV file is truncated: its data chunk runs past the end of the file');
      body = data.subarray(start, streamed ? data.length : start + size);
      if (streamed) break;
    }
    offset = start + size + (size & 1);
  }
  if (!format) throw invalid('The WAV file has no fmt chunk');
  if (!body) throw invalid('The WAV file has no data chunk');
  if (format.tag !== 1 || format.bits !== 16) throw invalid('WAV audio must be 16-bit PCM', CONVERT_HINT);
  if (format.rate !== SAMPLE_RATE) throw invalid(`WAV audio must be 48000 Hz; this file is ${format.rate} Hz`, CONVERT_HINT);
  if (format.channels !== 1 && format.channels !== 2) throw invalid('WAV audio must be mono or stereo', CONVERT_HINT);
  if (body.length % (format.channels * 2)) throw invalid('The WAV data ends partway through a sample frame');
  if (format.channels === 1) return samples(body);
  const frames = body.length / 4;
  const input = new DataView(body.buffer, body.byteOffset, body.length);
  const mono = new Uint8Array(frames * 2);
  const output = new DataView(mono.buffer);
  for (let frame = 0; frame < frames; frame++) output.setInt16(frame * 2, (input.getInt16(frame * 4, true) + input.getInt16(frame * 4 + 2, true)) >> 1, true);
  return samples(mono);
}

/** Converts WAV or raw PCM into mono 48 kHz s16le for the session microphone. WAV is detected from its RIFF/WAVE header; raw PCM needs `format: 'pcm-s16le'`. */
export function decodeAudio(data: Uint8Array, format?: 'wav' | 'pcm-s16le'): Uint8Array {
  if (!(data instanceof Uint8Array)) throw invalid('Audio data must be a Uint8Array');
  if (format !== undefined && format !== 'wav' && format !== 'pcm-s16le') throw invalid("The audio format must be 'wav' or 'pcm-s16le'");
  const wav = ascii(data, 0, 4) === 'RIFF' && ascii(data, 8, 4) === 'WAVE';
  if (format === 'pcm-s16le') {
    if (wav) throw invalid('The data is a WAV file, not raw PCM', 'Use the wav format, or leave the format unset.');
    return samples(data);
  }
  if (wav) return parseWav(data);
  if (format === 'wav') throw invalid('The data is not a WAV file', CONVERT_HINT);
  const kind = COMPRESSED.find(([, test]) => test(data))?.[0];
  throw invalid(kind ? `${kind} audio is not supported` : 'Unrecognized audio data', `${CONVERT_HINT} Raw mono 48 kHz PCM needs the pcm-s16le format.`);
}

/** Wraps 48 kHz stereo s16le samples in a WAV header. */
export function wavFile(pcm: Uint8Array): Uint8Array {
  const bytes = new Uint8Array(44 + pcm.length);
  const view = new DataView(bytes.buffer);
  const text = (offset: number, value: string) => { for (let index = 0; index < 4; index++) bytes[offset + index] = value.charCodeAt(index); };
  text(0, 'RIFF');
  view.setUint32(4, 36 + pcm.length, true);
  text(8, 'WAVE');
  text(12, 'fmt ');
  view.setUint32(16, 16, true);
  view.setUint16(20, 1, true);
  view.setUint16(22, 2, true);
  view.setUint32(24, SAMPLE_RATE, true);
  view.setUint32(28, SAMPLE_RATE * STEREO_FRAME_BYTES, true);
  view.setUint16(32, STEREO_FRAME_BYTES, true);
  view.setUint16(34, 16, true);
  text(36, 'data');
  view.setUint32(40, pcm.length, true);
  bytes.set(pcm, 44);
  return bytes;
}
