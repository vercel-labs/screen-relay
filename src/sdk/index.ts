import { writeFile } from 'node:fs/promises';
import { request as httpRequest } from 'node:http';
import { request as httpsRequest, type RequestOptions } from 'node:https';
import { plan, type Plan } from './transport.js';
import { AudioLink, MAX_RECORD_MS, decodeAudio, monoDurationMs, play, record, type AudioStream } from './audio.js';
import { openDamageEvents, type DamageEventStream } from './events.js';
import { watchFrames, type FrameTiming, type ScreenFrame } from './frames.js';
import { closeError, decodeMessage, openSocket } from './socket.js';
import {
  RelayError, networkError, responseError, baseUrl, integer, encodeInput, encodeInputBatch, comboEvents, textEvents,
  batches, MAX_CLIPBOARD_BYTES, MAX_INPUT_BATCH, MAX_INPUT_PENDING,
  type InputEvent,
} from '../protocol/index.js';

export { RelayError, ERROR_REASONS } from '../protocol/index.js';
export type { ErrorClass, ErrorReason, ErrorOptions, NextCommand } from '../protocol/index.js';
export type { AudioStream, PcmChunk } from './audio.js';
export type { DamageRect, DamageEvent, DamageEventStream } from './events.js';
export type { FrameReason, ScreenFrame } from './frames.js';
export type { InputEvent };
export type Input = InputEvent;
/** Screenshot image encoding: PNG by default, JPEG with optional quality. */
export type ScreenshotFormat = 'png' | 'jpeg';
/** Opt-in screenshot selection: downscale to `width`, encode as `format`, and set JPEG `quality`. */
export interface ScreenshotOptions {
  width?: number;
  format?: ScreenshotFormat;
  quality?: number;
}
/** Frame image settings and timing for `frames()`. The image is JPEG unless `format` is `png`. */
export interface FrameOptions extends ScreenshotOptions, Partial<FrameTiming> { signal?: AbortSignal }
/** Connection settings. `url` is the engine origin (default `http://127.0.0.1:8080`), `token` is the 64-character session token that remote hosts require, and `timeout` is in milliseconds (default 10000). `ca` trusts a CA bundle and still checks the URL host name; `certificate` pins one exact server certificate and skips the host name check. WebSocket sessions and the audio helpers reject `ca`, `certificate`, and `connect`. */
export interface ClientOptions { url?: string; token?: string; timeout?: number; ca?: string; certificate?: string; connect?: string; signal?: AbortSignal }
export type Options = ClientOptions;
/** Track selection for `connect()`. `audio: true` opens a PCM16 audio session; `viewOnly` makes it read-only. The SDK does not receive video, so `video` may only be `false`. */
export interface ConnectOptions extends ClientOptions { audio?: boolean; video?: boolean; viewOnly?: boolean }
export interface InputResult { events: number }
export type Status = Record<string, unknown>;
export type GrantScope = 'watch' | 'control' | 'owner';
export interface CreateGrantOptions { ttl?: number; label?: string }
export interface IssuedGrant {
  id: string;
  scope: GrantScope;
  ticket: string;
  ticket_expires_in: number;
  expires_in: number;
  token?: string;
  label?: string;
}
export interface GrantInfo {
  id: string;
  scope: GrantScope;
  expires_in: number;
  redeemed: boolean;
  label?: string;
}
export interface GrantsClient {
  /** Issues a scoped grant and its single-use redemption ticket. */
  create(scope: GrantScope, options?: CreateGrantOptions): Promise<IssuedGrant>;
  /** Lists active grants without exposing any secret values. */
  list(): Promise<GrantInfo[]>;
  /** Revokes one active grant by id and closes its live connections. */
  revoke(id: string): Promise<void>;
  /** Revokes all active grants and returns the number revoked. */
  revokeAll(): Promise<number>;
}
/** What the desktop can do with audio. `sample_rate` is 48000. */
export interface AudioInfo { output: boolean; microphone: boolean; mic_demand: boolean; loopback_mix: boolean; codecs: ('opus' | 'pcm-s16le')[]; sample_rate: number }
export interface Capabilities {
  version: number; backend: string; width: number; height: number; fps: number;
  input: { keyboard: boolean; pointer: boolean; buttons: boolean; wheel: boolean };
  screenshot: string; control: string; wayland: boolean; max_input_pending: number;
  input_endpoint: string; max_input_batch: number;
  cursor: boolean; audio: boolean; clipboard: boolean; resize: boolean; ime: boolean;
  encoder?: string; hardware_encoder?: boolean; encoder_state?: string; rtc?: boolean; ice_servers?: number; transfer_tier?: string;
  clipboard_endpoint?: string; max_clipboard_bytes?: number; audio_info?: AudioInfo;
  screenshot_formats?: ScreenshotFormat[]; events?: string;
}
/** Sends each call as its own request. Coordinates are fractions of the screen from 0 to 1, and `screenshot` resolves to PNG bytes unless options choose JPEG or a width. */
export interface Client {
  status(): Promise<Status>;
  capabilities(): Promise<Capabilities>;
  screenshot(options?: ScreenshotOptions): Promise<Uint8Array>;
  /** Opens the desktop damage event stream and resolves after its ready frame; call `close()` or break out of iteration to unsubscribe. */
  damageEvents(options?: { signal?: AbortSignal }): Promise<DamageEventStream>;
  /** Yields a screenshot at the start, after each settled screen change, and every `maxIdleMs` without one. Break out of iteration to stop, or abort `signal` to stop while waiting. */
  frames(options?: FrameOptions): AsyncGenerator<ScreenFrame, void, undefined>;
  click(x: number, y: number, options?: { button?: 'left' | 'middle' | 'right' }): Promise<InputResult>;
  move(x: number, y: number): Promise<InputResult>;
  scroll(x: number, y: number, options?: { dx?: number; dy?: number }): Promise<InputResult>;
  key(...combos: string[]): Promise<InputResult>;
  type(text: string): Promise<InputResult>;
  input(events: InputEvent[]): Promise<InputResult>;
  /** Reads the desktop clipboard as text; an empty string when it holds no text. */
  clipboard(): Promise<string>;
  /** Replaces the desktop clipboard with text of up to 256 KiB of UTF-8; an empty string clears it. */
  setClipboard(text: string): Promise<void>;
  /** Records desktop audio for 1 to 600000 ms over a read-only tap and resolves with a 48 kHz stereo 16-bit WAV; silence is written as zero samples. */
  recordAudio(options: { durationMs: number; signal?: AbortSignal }): Promise<Uint8Array>;
  /** Plays a 16-bit PCM WAV at 48 kHz, or raw mono 48 kHz PCM with `format: 'pcm-s16le'`, into the session microphone and resolves after it has played. It owns input while it runs. */
  injectAudio(data: Uint8Array, options?: { format?: 'wav' | 'pcm-s16le'; signal?: AbortSignal }): Promise<{ durationMs: number }>;
  /** Issues, lists, and revokes scoped viewer grants on a token-protected session. */
  grants: GrantsClient;
}
/** A control connection that owns input until `close()`, or until a viewer takes control, which rejects with `control_taken`. `input` sends one raw event. */
export interface Session {
  surface: { width: number; height: number };
  capabilities(): Promise<Capabilities>;
  status(): Promise<Status>;
  screenshot(path?: string, options?: ScreenshotOptions): Promise<Uint8Array>;
  input(event: InputEvent): Promise<void>;
  close(): void;
}
/** An audio session from `connect({ audio: true })`. Unless it is view-only, it owns input, so `input()` and `audio.write()` work side by side until `close()` or until a viewer takes control (`control_taken`). `input` resolves once the event is sent. */
export type AudioSession = Omit<Session, 'surface'> & { audio: AudioStream };

function target({ url = 'http://127.0.0.1:8080', timeout = 10000, token, ca, certificate, connect, signal }: ClientOptions) {
  if (ca && certificate) throw new RelayError('invalid_option', 'Pass ca or certificate, not both.');
  return {
    base: baseUrl(url, token), timeout: integer(timeout, 1, 2147483647, 'timeout'), token, ca, certificate, connect, signal,
    transport: undefined as Plan | undefined,
  };
}

type Server = ReturnType<typeof target>;

function transportPlan(server: Server): Plan {
  server.transport ??= plan({ url: server.base, ca: server.ca, certificate: server.certificate, connect: server.connect, timeout: server.timeout, signal: server.signal });
  return server.transport;
}

function headers(server: Server, body?: Uint8Array): Record<string, string> {
  const result: Record<string, string> = server.token ? { Authorization: `Bearer ${server.token}` } : {};
  if (body !== undefined) result['Content-Type'] = 'application/octet-stream';
  return result;
}

function decode<Result>(data: Buffer, binary: boolean): Result {
  if (binary) return data as Result;
  try { return JSON.parse(data.toString('utf8')) as Result; }
  catch { throw new RelayError('protocol_error', 'Invalid JSON response'); }
}

const MAX_RESPONSE_BYTES = 8 * 1024 * 1024;

function disconnectedResponse(): RelayError {
  return new RelayError('disconnected', 'The connection closed before the response completed.');
}

/** Turns a completed response into its value, or the error its status and body describe. */
function finishResponse<Result>(status: number, data: Buffer, binary: boolean): Result {
  if (status < 200 || status >= 300) {
    let detail: { error?: string; index?: number } | null = null;
    try { detail = JSON.parse(data.toString('utf8')); } catch {}
    throw responseError(status, detail);
  }
  return decode<Result>(data, binary);
}

/** Reads a fetch response body while keeping it under the shared size cap. */
async function readResponseBody(response: Awaited<ReturnType<typeof fetch>>): Promise<Buffer> {
  const stream = response.body;
  if (!stream) return Buffer.alloc(0);
  const chunks: Uint8Array[] = [];
  let size = 0;
  const reader = stream.getReader();
  try {
    for (;;) {
      const chunk = await reader.read();
      if (chunk.done) break;
      size += chunk.value.length;
      if (size > MAX_RESPONSE_BYTES) {
        void reader.cancel().catch(() => {});
        throw new RelayError('protocol_error', 'Response exceeds 8 MiB');
      }
      chunks.push(chunk.value);
    }
  } finally { reader.releaseLock(); }
  return Buffer.concat(chunks, size);
}

function nodeRequest<Result>(server: Server, where: Extract<Plan, { kind: 'node' }>, path: string, binary: boolean, body?: Uint8Array, method?: 'GET' | 'POST' | 'DELETE'): Promise<Result> {
  const base = server.base;
  const requestHeaders = headers(server, body);
  if (body !== undefined) requestHeaders['Content-Length'] = String(body.length);
  if (server.connect) requestHeaders.Host = base.host;
  const options: RequestOptions = {
    protocol: base.protocol,
    hostname: where.dial,
    port: Number(base.port || (base.protocol === 'https:' ? 443 : 80)),
    path: `${base.pathname === '/' ? '' : base.pathname}${path}`,
    method: method ?? (body === undefined ? 'GET' : 'POST'),
    headers: requestHeaders,
    timeout: server.timeout,
    signal: server.signal,
    agent: where.agent,
  };
  return new Promise((resolve, reject) => {
    let settled = false;
    let timer: ReturnType<typeof setTimeout> | undefined;
    const settle = (run: () => void) => {
      if (settled) return;
      settled = true;
      if (timer) clearTimeout(timer);
      run();
    };
    const fail = (error: unknown) => settle(() => {
      if (server.signal?.aborted) reject(new RelayError('canceled', 'Request canceled.'));
      else if (error instanceof RelayError) reject(error);
      else reject(networkError(error));
    });
    const incomplete = () => fail(disconnectedResponse());
    const transport = base.protocol === 'https:' ? httpsRequest : httpRequest;
    const sent = transport(options, (response) => {
      const chunks: Buffer[] = [];
      let size = 0;
      response.on('data', (chunk: Buffer) => {
        if (settled) return;
        size += chunk.length;
        if (size > MAX_RESPONSE_BYTES) {
          settle(() => reject(new RelayError('protocol_error', 'Response exceeds 8 MiB')));
          sent.destroy();
          return;
        }
        chunks.push(chunk);
      });
      response.once('error', incomplete);
      response.once('aborted', incomplete);
      response.once('close', () => { if (!response.complete) incomplete(); });
      response.once('end', () => settle(() => {
        const status = response.statusCode ?? 0;
        if (status >= 300 && status < 400) return reject(new RelayError('component_failed', 'Server answered with a redirect; refusing to follow it'));
        try { resolve(finishResponse<Result>(status, Buffer.concat(chunks, size), binary)); }
        catch (error) { reject(error); }
      }));
    });
    const timeout = () => {
      fail(new RelayError('timeout', 'The request timed out.'));
      sent.destroy();
    };
    timer = setTimeout(timeout, server.timeout);
    sent.once('timeout', timeout);
    sent.once('error', fail);
    if (body !== undefined) sent.write(Buffer.from(body));
    sent.end();
  });
}

async function request<Result>(
  server: Server, path: string, binary = false, body?: Uint8Array, method?: 'GET' | 'POST' | 'DELETE',
): Promise<Result> {
  if (server.signal?.aborted) throw new RelayError('canceled', 'Request canceled.');
  const transport = transportPlan(server);
  if (transport.kind === 'node') return nodeRequest<Result>(server, transport, path, binary, body, method);
  const controller = new AbortController();
  let timer: ReturnType<typeof setTimeout> | undefined;
  const deadline = new Promise<never>((_, reject) => {
    timer = setTimeout(() => { controller.abort(); reject(new RelayError('timeout', 'The request timed out.')); }, server.timeout);
  });
  const fail = (error: unknown, fallback: (error: unknown) => RelayError): never => {
    if (server.signal?.aborted) throw new RelayError('canceled', 'Request canceled.');
    if (controller.signal.aborted) throw new RelayError('timeout', 'The request timed out.');
    if (error instanceof RelayError) throw error;
    throw fallback(error);
  };
  const operation = (async () => {
    const response = await fetch(new URL(path, server.base), {
      signal: server.signal ? AbortSignal.any([controller.signal, server.signal]) : controller.signal,
      redirect: 'error', headers: headers(server, body),
      method: method ?? (body === undefined ? 'GET' : 'POST'), body: body === undefined ? undefined : Buffer.from(body),
    }).catch(error => fail(error, networkError));
    if (response.ok && binary && !response.body) throw new RelayError('protocol_error', 'Missing screenshot body');
    const data = await readResponseBody(response).catch(error => fail(error, disconnectedResponse));
    return finishResponse<Result>(response.status, data, binary);
  })();
  try { return await Promise.race([operation, deadline]); } finally { clearTimeout(timer); }
}

export async function capabilities(options: ClientOptions = {}): Promise<Capabilities> {
  return request(target(options), '/capabilities');
}

export async function status(options: ClientOptions = {}): Promise<Status> {
  return request(target(options), '/metrics');
}

/** Builds the `/screenshot` request target for the given options, keeping the bare PNG path when none are set. */
function screenshotPath(options: ScreenshotOptions = {}): string {
  const { width, format, quality } = options ?? {};
  if (width === undefined && format === undefined && quality === undefined) return '/screenshot.png';
  const params = new URLSearchParams();
  if (width !== undefined) {
    if (!Number.isInteger(width) || width < 1 || width > 16384) throw new RelayError('invalid_option', 'width must be an integer between 1 and 16384.');
    params.set('width', String(width));
  }
  if (format !== undefined) {
    if (format !== 'png' && format !== 'jpeg') throw new RelayError('invalid_option', 'format must be "png" or "jpeg".');
    params.set('format', format);
  }
  if (quality !== undefined) {
    if (format !== 'jpeg') throw new RelayError('invalid_option', 'quality is only supported when format is "jpeg".');
    if (!Number.isInteger(quality) || quality < 1 || quality > 100) throw new RelayError('invalid_option', 'quality must be an integer between 1 and 100.');
    params.set('quality', String(quality));
  }
  return `/screenshot?${params.toString()}`;
}

async function saveScreenshot(server: Server, options: ScreenshotOptions, path?: string): Promise<Uint8Array> {
  const bytes = await request<Uint8Array>(server, screenshotPath(options), true);
  if (path !== undefined) {
    try { await writeFile(path, bytes); }
    catch (error) { throw new RelayError('io_error', `Screenshot write failed: ${error instanceof Error ? error.message : String(error)}`); }
  }
  return bytes;
}

export async function screenshot(options: ClientOptions & ScreenshotOptions = {}, path?: string): Promise<Uint8Array> {
  return saveScreenshot(target(options), options, path);
}

/** Opens the desktop damage event stream and resolves after its ready frame. */
export async function damageEvents(options: ClientOptions = {}): Promise<DamageEventStream> {
  return openDamageEvents(target(options));
}

export function createClient(options: ClientOptions = {}): Client {
  const server = target(options);
  let cachedBatchLimit: Promise<number> | undefined;
  let cacheEpoch = 0;
  let nextEpoch = 0;
  /** Returns the cached limit if a newer request already stored one. Otherwise validates and stores this request's limit. */
  const storeBatchLimit = (epoch: number, capabilities: Capabilities): Promise<number> => {
    if (epoch < cacheEpoch && cachedBatchLimit) return cachedBatchLimit;
    const limit = integer(capabilities.max_input_batch, 1, MAX_INPUT_BATCH, 'max_input_batch');
    cacheEpoch = epoch;
    cachedBatchLimit = Promise.resolve(limit);
    return cachedBatchLimit;
  };
  /** The engine's batch limit, read once per client and retried by the next call when the read fails. */
  const batchLimit = (): Promise<number> => {
    if (!cachedBatchLimit) {
      const epoch = ++nextEpoch;
      const pending = request<Capabilities>(server, '/capabilities').then(live => storeBatchLimit(epoch, live));
      cachedBatchLimit = pending;
      void pending.catch(() => { if (cachedBatchLimit === pending) cachedBatchLimit = undefined; });
    }
    return cachedBatchLimit;
  };
  const send = async (groups: InputEvent[][]): Promise<InputResult> => {
    if (!groups.length) return { events: 0 };
    if (server.signal?.aborted) throw new RelayError('canceled', 'Request canceled.');
    const limit = await batchLimit();
    if (server.signal?.aborted) throw new RelayError('canceled', 'Request canceled.');
    const payloads = batches(groups, limit).map(events => ({ count: events.length, body: encodeInputBatch(events) }));
    let events = 0;
    for (const payload of payloads) {
      let result: { applied: number };
      try { result = await request<{ applied: number }>(server, '/input', false, payload.body); }
      catch (error) {
        if (error instanceof RelayError) {
          const partial = Math.min(payload.count, typeof error.data?.applied === 'number'
            ? error.data.applied
            : typeof error.data?.index === 'number' ? error.data.index : 0);
          const applied = events + partial;
          Object.assign(error, { applied, data: { ...error.data, applied } });
        }
        throw error;
      }
      if (!result || result.applied !== payload.count) throw new RelayError('protocol_error', 'Invalid input result');
      events += result.applied;
    }
    return { events };
  };
  return {
    async capabilities() {
      const epoch = ++nextEpoch;
      const live = await request<Capabilities>(server, '/capabilities');
      try { storeBatchLimit(epoch, live); } catch {}
      return live;
    },
    status: () => request(server, '/metrics'),
    async screenshot(screenshotOptions) {
      return request(server, screenshotPath(screenshotOptions), true);
    },
    async damageEvents(options) {
      return openDamageEvents(withSignal(server, options?.signal));
    },
    frames({ minChangedPct = 0.01, debounceMs = 80, maxWaitMs = 250, maxIdleMs = 5000, signal, format = 'jpeg', width, quality } = {}) {
      if (typeof minChangedPct !== 'number' || !(minChangedPct >= 0 && minChangedPct <= 100)) {
        throw new RelayError('invalid_option', 'minChangedPct must be a number between 0 and 100.');
      }
      const timing = {
        minChangedPct,
        debounceMs: integer(debounceMs, 0, 60000, 'debounceMs'),
        maxWaitMs: integer(maxWaitMs, 0, 60000, 'maxWaitMs'),
        maxIdleMs: integer(maxIdleMs, 1, 2147483647, 'maxIdleMs'),
      };
      const path = screenshotPath({ format, width, quality });
      const source = withSignal(server, signal);
      return watchFrames(() => openDamageEvents(source), () => request<Uint8Array>(source, path, true), timing, server.timeout);
    },
    async click(x, y, { button = 'left' } = {}) {
      const buttons = { left: 1, middle: 2, right: 3 } as const;
      if (!Object.hasOwn(buttons, button)) throw new RelayError('invalid_input', 'Invalid button');
      const code = buttons[button];
      return send([[{ type: 'buttonDown', button: code, x, y }, { type: 'buttonUp', button: code, x, y }]]);
    },
    async move(x, y) { return send([[{ type: 'pointerMove', x, y }]]); },
    async scroll(x, y, { dx = 0, dy = 0 } = {}) {
      integer(dx, -Number.MAX_SAFE_INTEGER, Number.MAX_SAFE_INTEGER, 'dx');
      integer(dy, -Number.MAX_SAFE_INTEGER, Number.MAX_SAFE_INTEGER, 'dy');
      if (!dx && !dy) throw new RelayError('invalid_input', 'Nothing to scroll');
      integer(1 + Math.ceil(Math.abs(dx) / 10) + Math.ceil(Math.abs(dy) / 10), 1, MAX_INPUT_BATCH, 'scroll event count');
      const events: InputEvent[] = [{ type: 'pointerMove', x, y }];
      for (const [axis, notches] of [['vertical', dy], ['horizontal', dx]] as const) {
        let remaining = notches;
        while (remaining) {
          const step = Math.max(-10, Math.min(10, remaining));
          events.push({ type: 'wheel', axis, delta: step * 120, x, y });
          remaining -= step;
        }
      }
      return send([events]);
    },
    async key(...combos) {
      if (!combos.length) throw new RelayError('invalid_input', 'At least one key combo is required');
      return send(combos.map(comboEvents));
    },
    async type(text) { return send(textEvents(text).map(event => [event])); },
    async input(events) {
      if (!Array.isArray(events) || !events.length) throw new RelayError('invalid_input', 'Input must be a nonempty array');
      return send(events.map(event => [event]));
    },
    async clipboard() {
      const result = await request<{ text: unknown }>(server, '/clipboard');
      if (typeof result?.text !== 'string') throw new RelayError('protocol_error', 'Invalid clipboard result');
      return result.text;
    },
    async setClipboard(text) {
      if (typeof text !== 'string' || text.includes('\0')) throw new RelayError('invalid_input', 'Clipboard text must be a string without NUL characters');
      const body = new TextEncoder().encode(text);
      if (body.length > MAX_CLIPBOARD_BYTES) throw new RelayError('invalid_input', `Clipboard text exceeds ${MAX_CLIPBOARD_BYTES / 1024} KiB`);
      const result = await request<{ length: unknown }>(server, '/clipboard', false, body);
      if (result?.length !== body.length) throw new RelayError('protocol_error', 'Invalid clipboard result');
    },
    async recordAudio(options) {
      const durationMs = integer(options?.durationMs as number, 1, MAX_RECORD_MS, 'durationMs');
      const link = await AudioLink.open(withSignal(server, options.signal), true);
      try { return await record(link, durationMs); } finally { link.close(); }
    },
    async injectAudio(data, { format, signal } = {}) {
      const pcm = decodeAudio(data, format);
      const link = await AudioLink.open(withSignal(server, signal), false);
      try { await play(link, pcm); } finally { link.close(); }
      return { durationMs: monoDurationMs(pcm) };
    },
    grants: {
      async create(scope, options = {}) {
        if (scope !== 'watch' && scope !== 'control' && scope !== 'owner') {
          throw new RelayError('invalid_input', `Invalid grant scope "${String(scope)}"`);
        }
        const query = new URLSearchParams();
        if (options.ttl !== undefined) {
          const maxTtl = scope === 'owner' ? 43200 : 3600;
          query.set('ttl', String(integer(options.ttl, 1, maxTtl, 'ttl')));
        }
        if (options.label !== undefined) {
          if (typeof options.label !== 'string' || !/^[A-Za-z0-9._-]{1,32}$/.test(options.label)) {
            throw new RelayError('invalid_input', 'Grant label must be 1 to 32 letters, digits, ".", "_", or "-"');
          }
          query.set('label', options.label);
        }
        const suffix = query.size ? `?${query.toString()}` : '';
        const issued = await request<IssuedGrant>(server, `/grants/${scope}${suffix}`, false, undefined, 'POST');
        if (!issued || typeof issued.id !== 'string' || typeof issued.ticket !== 'string') {
          throw new RelayError('protocol_error', 'Invalid grant response');
        }
        return issued;
      },
      async list() {
        const result = await request<{ grants?: unknown }>(server, '/grants', false, undefined, 'GET');
        if (!result || !Array.isArray(result.grants)) throw new RelayError('protocol_error', 'Invalid grants list response');
        return result.grants as GrantInfo[];
      },
      async revoke(id) {
        if (typeof id !== 'string' || !/^[1-9]\d*$/.test(id)) throw new RelayError('invalid_input', 'Invalid grant id');
        await request(server, `/grants/${id}`, false, undefined, 'DELETE');
      },
      async revokeAll() {
        const result = await request<{ revoked?: unknown }>(server, '/grants', false, undefined, 'DELETE');
        if (!result || typeof result.revoked !== 'number') throw new RelayError('protocol_error', 'Invalid revoke-all response');
        return result.revoked;
      },
    },
  };
}

function withSignal(server: Server, signal?: AbortSignal): Server {
  if (!signal) return server;
  return { ...server, signal: server.signal ? AbortSignal.any([server.signal, signal]) : signal };
}

/** Opens a session. Without `audio: true` it is the input-only control session; with it, a PCM16 audio session that also owns input unless `viewOnly` is set. */
export function connect(options?: ConnectOptions & { audio?: false }): Promise<Session>;
export function connect(options: ConnectOptions & { audio: true }): Promise<AudioSession>;
export function connect(options?: ConnectOptions): Promise<Session | AudioSession>;
export async function connect(options: ConnectOptions = {}): Promise<Session | AudioSession> {
  const { audio, video, viewOnly, ...rest } = options;
  if (video === true) throw new RelayError('invalid_option', 'The Node SDK does not receive video; leave video unset or false.');
  if (viewOnly && !audio) throw new RelayError('invalid_option', 'viewOnly requires audio: true.');
  return audio ? audioSession(rest, Boolean(viewOnly)) : controlSession(rest);
}

function sessionBase(server: Server, getEnded: () => RelayError | undefined): Pick<Session, 'capabilities' | 'status' | 'screenshot'> {
  return {
    capabilities: () => request(server, '/capabilities'),
    status: () => request(server, '/metrics'),
    async screenshot(path, screenshotOptions) {
      const ended = getEnded();
      if (ended) throw ended;
      return saveScreenshot(server, screenshotOptions ?? {}, path);
    },
  };
}

async function audioSession(options: ClientOptions, viewOnly: boolean): Promise<AudioSession> {
  const server = target(options);
  const link = await AudioLink.open(server, viewOnly);
  return {
    audio: link.stream(),
    ...sessionBase(server, () => link.ended),
    input: (event) => link.input(event),
    close: () => link.close(),
  };
}

async function controlSession(options: ClientOptions): Promise<Session> {
  const server = target(options);
  const socket = openSocket(server, '/control', 'Control');
  let generation = 0, sequence = 0, closed = false, ready = false, ended: RelayError | undefined;
  const pending = new Map<number, { resolve: () => void; reject: (error: RelayError) => void; timer: ReturnType<typeof setTimeout> }>();
  let resolveReady!: (surface: Session['surface']) => void;
  let rejectReady!: (error: RelayError) => void;
  const initial = new Promise<Session['surface']>((resolve, reject) => { resolveReady = resolve; rejectReady = reject; });
  const finish = (error: RelayError) => {
    if (closed) return;
    closed = true;
    ended = error;
    server.signal?.removeEventListener('abort', cancel);
    if (!ready) rejectReady(error);
    for (const item of pending.values()) { clearTimeout(item.timer); item.reject(error); }
    pending.clear();
    if (socket.readyState < WebSocket.CLOSING) socket.close();
  };
  const cancel = () => finish(new RelayError('canceled', 'Control connection canceled.'));
  server.signal?.addEventListener('abort', cancel, { once: true });
  socket.addEventListener('error', () => finish(new RelayError('unreachable', 'The connection failed.')));
  socket.addEventListener('close', ({ code, reason }) => finish(closeError(code, 'Control', reason)));
  socket.addEventListener('message', ({ data }) => {
    try {
      const message = decodeMessage(data);
      if (!ready) {
        if (message.type !== 'controlReady') throw new Error('Invalid ready message');
        generation = message.generation;
        ready = true;
        resolveReady({ width: message.width, height: message.height });
        return;
      }
      if (message.type !== 'inputResponse' || message.generation !== generation || !pending.has(message.sequence)) throw new Error('Invalid input response');
      const item = pending.get(message.sequence)!;
      pending.delete(message.sequence);
      clearTimeout(item.timer);
      if (message.status) item.reject(new RelayError(message.status === 1 ? 'invalid_input' : 'unsupported_input', 'Input rejected by server'));
      else item.resolve();
    } catch (error) { finish(new RelayError('protocol_error', error instanceof Error ? error.message : String(error))); }
  });
  const timer = setTimeout(() => finish(new RelayError('timeout', 'Control connection timed out')), server.timeout);
  let surface: Session['surface'];
  try { surface = await initial; } finally { clearTimeout(timer); }
  return {
    surface,
    ...sessionBase(server, () => ended),
    input(event) {
      if (closed) return Promise.reject(ended!);
      if (pending.size >= MAX_INPUT_PENDING) return Promise.reject(new RelayError('busy', 'Too many pending input requests'));
      if (sequence === 0xffffffff) return Promise.reject(new RelayError('protocol_error', 'Input sequence exhausted; reconnect'));
      let message: Uint8Array;
      try { message = encodeInput(event, generation, sequence + 1); } catch (error) { return Promise.reject(error); }
      sequence++;
      return new Promise<void>((resolve, reject) => {
        const requestSequence = sequence;
        const timer = setTimeout(() => {
          pending.delete(requestSequence);
          reject(new RelayError('timeout', 'Input acknowledgement timed out'));
          finish(new RelayError('disconnected', 'Control connection timed out'));
        }, server.timeout);
        pending.set(requestSequence, { resolve, reject, timer });
        try { socket.send(Buffer.from(message)); }
        catch (error) {
          clearTimeout(timer);
          pending.delete(requestSequence);
          reject(networkError(error));
          finish(new RelayError('disconnected', 'Control connection failed'));
        }
      });
    },
    close() { finish(new RelayError('disconnected', 'Control connection closed')); },
  };
}
