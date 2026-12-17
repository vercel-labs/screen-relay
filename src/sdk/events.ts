import { request as httpRequest, type IncomingMessage } from 'node:http';
import { request as httpsRequest, type RequestOptions } from 'node:https';
import { RelayError, networkError, responseError } from '../protocol/index.js';
import { plan, type Plan } from './transport.js';

/** A changed rectangle in stream-surface pixel coordinates. */
export interface DamageRect { x: number; y: number; width: number; height: number }

/** A single frame-change notification emitted by `GET /events`. */
export interface DamageEvent {
  sequence: number;
  timestampUs: number;
  width: number;
  height: number;
  full: boolean;
  rects: DamageRect[];
}

/** An open desktop damage event stream; close it or break out of iteration to unsubscribe. */
export interface DamageEventStream extends AsyncIterable<DamageEvent> {
  surface: { width: number; height: number };
  close(): void;
}

/** Connection target for the SSE damage event stream. */
export interface DamageEventEndpoint {
  base: URL;
  token?: string;
  timeout: number;
  ca?: string;
  certificate?: string;
  connect?: string;
  signal?: AbortSignal;
}

const MAX_QUEUED_EVENTS = 64;
const MAX_WIRE_RECTS = 64;
const MAX_SSE_BYTES = 64 * 1024;
const MAX_ERROR_BYTES = 64 * 1024;

function isPositiveInt(v: unknown): v is number { return typeof v === 'number' && Number.isSafeInteger(v) && v > 0; }
function isNonNegativeInt(v: unknown): v is number { return typeof v === 'number' && Number.isSafeInteger(v) && v >= 0; }

function isEventStream(contentType: string | undefined): boolean {
  if (!contentType || contentType.includes(',')) return false;
  return contentType.split(';', 1)[0].trim().toLowerCase() === 'text/event-stream';
}

function singleContentType(rawHeaders: string[]): string | undefined {
  let found: string | undefined;
  for (let i = 0; i + 1 < rawHeaders.length; i += 2) {
    if (rawHeaders[i].toLowerCase() !== 'content-type') continue;
    if (found !== undefined) return undefined;
    found = rawHeaders[i + 1];
  }
  return found;
}

function eventHeaders(endpoint: DamageEventEndpoint, includeHost = false): Record<string, string> {
  const out: Record<string, string> = { Accept: 'text/event-stream', 'Cache-Control': 'no-cache' };
  if (endpoint.token) out.Authorization = `Bearer ${endpoint.token}`;
  if (includeHost && endpoint.connect) out.Host = endpoint.base.host;
  return out;
}

function eventResponseError(status: number, body: Buffer): RelayError {
  let detail: { error?: string; index?: number } | null = null;
  try { detail = JSON.parse(body.toString('utf8')); } catch {}
  if (status === 503 && detail?.error === 'busy') {
    return new RelayError('busy', 'Too many damage event subscribers.', { data: { httpStatus: status } });
  }
  return responseError(status, detail);
}

function parseReady(raw: string): { width: number; height: number } {
  let parsed: unknown;
  try { parsed = JSON.parse(raw); } catch { throw new RelayError('protocol_error', 'Invalid damage ready event.'); }
  const obj = parsed as { width?: unknown; height?: unknown };
  if (!obj || typeof obj !== 'object' || !isPositiveInt(obj.width) || !isPositiveInt(obj.height)) {
    throw new RelayError('protocol_error', 'Invalid damage ready event.');
  }
  return { width: obj.width, height: obj.height };
}

function parseDamage(raw: string): DamageEvent {
  let parsed: unknown;
  try { parsed = JSON.parse(raw); } catch { throw new RelayError('protocol_error', 'Invalid damage event.'); }
  const obj = parsed as Record<string, unknown>;
  if (!obj || typeof obj !== 'object' || !isPositiveInt(obj.sequence) || !isNonNegativeInt(obj.timestamp_us) ||
      !isPositiveInt(obj.width) || !isPositiveInt(obj.height) || typeof obj.full !== 'boolean' || !Array.isArray(obj.rects)) {
    throw new RelayError('protocol_error', 'Invalid damage event.');
  }
  if (obj.full ? obj.rects.length !== 0 : obj.rects.length === 0 || obj.rects.length > MAX_WIRE_RECTS) {
    throw new RelayError('protocol_error', 'Invalid damage event.');
  }
  const rects: DamageRect[] = [];
  for (const item of obj.rects) {
    const r = item as Record<string, unknown>;
    if (!r || typeof r !== 'object' || !isNonNegativeInt(r.x) || !isNonNegativeInt(r.y) ||
        !isPositiveInt(r.width) || !isPositiveInt(r.height) || r.x + r.width > obj.width || r.y + r.height > obj.height) {
      throw new RelayError('protocol_error', 'Invalid damage event.');
    }
    rects.push({ x: r.x, y: r.y, width: r.width, height: r.height });
  }
  return { sequence: obj.sequence, timestampUs: obj.timestamp_us, width: obj.width, height: obj.height, full: obj.full, rects };
}

async function readBoundedError(response: Response): Promise<Buffer> {
  const reader = response.body?.getReader();
  if (!reader) return Buffer.alloc(0);
  const chunks: Uint8Array[] = [];
  let size = 0;
  try {
    for (;;) {
      const chunk = await reader.read();
      if (chunk.done) break;
      size += chunk.value.length;
      if (size > MAX_ERROR_BYTES) {
        void reader.cancel().catch(() => {});
        throw new RelayError('protocol_error', 'Error response exceeds 64 KiB.');
      }
      chunks.push(chunk.value);
    }
  } finally { reader.releaseLock(); }
  return Buffer.concat(chunks, size);
}

class DamageLink {
  private phase: 'connecting' | 'open' | 'closed' = 'connecting';
  private cleanClose = false;
  private endError: RelayError = new RelayError('disconnected', 'The damage event stream closed.');
  private headersReceived = false;
  private abortFn: () => void = () => {};
  private readonly timer: ReturnType<typeof setTimeout>;
  private readonly onSignal = () => this.fail(new RelayError('canceled', 'Damage event stream canceled.'));
  private readyResolve!: (surface: { width: number; height: number }) => void;
  private readyReject!: (error: RelayError) => void;
  readonly ready: Promise<{ width: number; height: number }>;

  private surface: { width: number; height: number } = { width: 0, height: 0 };
  private readonly events: DamageEvent[] = [];
  private readonly readers: Array<{ resolve: (r: IteratorResult<DamageEvent>) => void; reject: (e: RelayError) => void }> = [];

  private lineChunks: Buffer[] = [];
  private lineBytes = 0;
  private eventType = '';
  private dataLines: string[] = [];
  private dataBytes = 0;
  private hasData = false;
  private firstChunk = true;
  private skipNextLf = false;

  constructor(private readonly endpoint: DamageEventEndpoint) {
    this.ready = new Promise((resolve, reject) => { this.readyResolve = resolve; this.readyReject = reject; });
    this.timer = setTimeout(() => this.fail(new RelayError('timeout', 'Timed out waiting for damage stream ready event.')), endpoint.timeout);
    endpoint.signal?.addEventListener('abort', this.onSignal, { once: true });
  }

  get closed(): boolean { return this.phase === 'closed'; }
  setAbort(fn: () => void): void { if (this.closed) fn(); else this.abortFn = fn; }
  markConnected(): void { this.headersReceived = true; }
  close(): void { this.finish(new RelayError('disconnected', 'The damage event stream closed.'), true); }
  fail(error: RelayError): void { this.finish(error, false); }

  ended(): void {
    if (this.closed) return;
    if (this.endpoint.signal?.aborted) { this.fail(new RelayError('canceled', 'Damage event stream canceled.')); return; }
    this.fail(new RelayError('disconnected', this.phase === 'connecting' ? 'The connection closed before the ready event.' : 'The connection closed.'));
  }

  transportFailure(error: unknown): void {
    if (this.closed) return;
    if (this.endpoint.signal?.aborted) { this.fail(new RelayError('canceled', 'Damage event stream canceled.')); return; }
    if (this.headersReceived || this.phase === 'open') { this.ended(); return; }
    this.fail(error instanceof RelayError ? error : networkError(error));
  }

  receive(chunk: Uint8Array): void {
    if (this.closed || chunk.length === 0) return;
    let buf = Buffer.from(chunk.buffer, chunk.byteOffset, chunk.byteLength);
    if (this.firstChunk) {
      this.firstChunk = false;
      if (buf.length >= 3 && buf[0] === 0xef && buf[1] === 0xbb && buf[2] === 0xbf) buf = buf.subarray(3);
    }
    let start = 0;
    if (this.skipNextLf) {
      this.skipNextLf = false;
      if (buf.length > 0 && buf[0] === 10) start = 1;
    }
    for (let i = start; i < buf.length; i++) {
      const b = buf[i];
      if (b === 10 || b === 13) {
        if (!this.appendLine(buf.subarray(start, i))) return;
        this.processLine(Buffer.concat(this.lineChunks, this.lineBytes).toString('utf8'));
        this.lineChunks = [];
        this.lineBytes = 0;
        if (this.closed) return;
        if (b === 13 && i + 1 < buf.length && buf[i + 1] === 10) i++;
        else if (b === 13 && i + 1 === buf.length) this.skipNextLf = true;
        start = i + 1;
      }
    }
    if (!this.closed && start < buf.length) this.appendLine(buf.subarray(start));
  }

  private appendLine(slice: Buffer): boolean {
    if (slice.length === 0) return true;
    this.lineBytes += slice.length;
    if (this.lineBytes > MAX_SSE_BYTES) {
      this.fail(new RelayError('protocol_error', 'SSE event line exceeds 64 KiB.'));
      return false;
    }
    this.lineChunks.push(Buffer.from(slice));
    return true;
  }

  private processLine(line: string): void {
    if (line.length === 0) { this.dispatchEvent(); return; }
    if (line.startsWith(':')) return;
    const colon = line.indexOf(':');
    const field = colon === -1 ? line : line.slice(0, colon);
    let value = colon === -1 ? '' : line.slice(colon + 1);
    if (value.startsWith(' ')) value = value.slice(1);
    if (field === 'event') {
      this.eventType = value;
    } else if (field === 'data') {
      this.dataBytes += Buffer.byteLength(value) + (this.hasData ? 1 : 0);
      if (this.dataBytes > MAX_SSE_BYTES) {
        this.fail(new RelayError('protocol_error', 'SSE event payload exceeds 64 KiB.'));
        return;
      }
      this.dataLines.push(value);
      this.hasData = true;
    }
  }

  private dispatchEvent(): void {
    const type = this.eventType || 'message';
    const hasData = this.hasData;
    const payload = this.dataLines.join('\n');
    this.eventType = '';
    this.dataLines = [];
    this.dataBytes = 0;
    this.hasData = false;
    if (!hasData) return;
    try {
      if (type === 'ready') {
        const next = parseReady(payload);
        this.surface = next;
        if (this.phase === 'connecting') {
          clearTimeout(this.timer);
          this.phase = 'open';
          this.readyResolve(next);
        }
        return;
      }
      if (type === 'damage') {
        if (this.phase === 'connecting') throw new RelayError('protocol_error', 'Received damage event before ready.');
        const event = parseDamage(payload);
        this.surface = { width: event.width, height: event.height };
        this.push(event);
      }
    } catch (error) {
      this.fail(error instanceof RelayError ? error : new RelayError('protocol_error', 'Invalid SSE event.'));
    }
  }

  private push(event: DamageEvent): void {
    const reader = this.readers.shift();
    if (reader) { reader.resolve({ done: false, value: event }); return; }
    if (this.events.length >= MAX_QUEUED_EVENTS) {
      this.events[this.events.length - 1] = {
        sequence: event.sequence, timestampUs: event.timestampUs,
        width: event.width, height: event.height, full: true, rects: [],
      };
      return;
    }
    this.events.push(event);
  }

  private read(): Promise<IteratorResult<DamageEvent>> {
    const next = this.events.shift();
    if (next) return Promise.resolve({ done: false, value: next });
    if (this.closed) {
      return this.cleanClose ? Promise.resolve({ done: true, value: undefined }) : Promise.reject(this.endError);
    }
    return new Promise((resolve, reject) => { this.readers.push({ resolve, reject }); });
  }

  private finish(error: RelayError, clean: boolean): void {
    if (this.closed) return;
    const wasConnecting = this.phase === 'connecting';
    this.phase = 'closed';
    this.cleanClose = clean;
    this.endError = error;
    clearTimeout(this.timer);
    this.endpoint.signal?.removeEventListener('abort', this.onSignal);
    const abort = this.abortFn;
    this.abortFn = () => {};
    this.lineChunks = [];
    this.lineBytes = 0;
    this.dataLines = [];
    this.dataBytes = 0;
    if (clean || wasConnecting) this.events.length = 0;
    if (wasConnecting) this.readyReject(error);
    while (this.readers.length) {
      const r = this.readers.shift()!;
      if (clean) r.resolve({ done: true, value: undefined }); else r.reject(error);
    }
    abort();
  }

  stream(): DamageEventStream {
    const link = this;
    return {
      get surface() { return link.surface; },
      close() { link.close(); },
      [Symbol.asyncIterator](): AsyncIterator<DamageEvent> {
        return {
          next() { return link.read(); },
          return() { link.close(); return Promise.resolve({ done: true, value: undefined }); },
        };
      },
    };
  }
}

function connectNode(endpoint: DamageEventEndpoint, where: Extract<Plan, { kind: 'node' }>, link: DamageLink): void {
  const base = endpoint.base;
  const options: RequestOptions = {
    protocol: base.protocol,
    hostname: where.dial,
    port: Number(base.port || (base.protocol === 'https:' ? 443 : 80)),
    path: `${base.pathname === '/' ? '' : base.pathname}/events`,
    method: 'GET',
    headers: eventHeaders(endpoint, true),
    agent: where.agent,
  };
  let activeResponse: IncomingMessage | undefined;
  const transport = base.protocol === 'https:' ? httpsRequest : httpRequest;
  const sent = transport(options, (response) => {
    activeResponse = response;
    if (link.closed) { response.destroy(); sent.destroy(); return; }
    link.markConnected();
    const status = response.statusCode ?? 0;
    if (status >= 300 && status < 400) {
      link.fail(new RelayError('component_failed', 'Server answered with a redirect; refusing to follow it'));
      return;
    }
    if (status < 200 || status >= 300) {
      const chunks: Buffer[] = [];
      let size = 0;
      const incomplete = () => link.fail(new RelayError('disconnected', 'The connection closed before the response completed.'));
      response.on('data', (c: Buffer) => {
        if (link.closed) return;
        size += c.length;
        if (size > MAX_ERROR_BYTES) { link.fail(new RelayError('protocol_error', 'Error response exceeds 64 KiB.')); return; }
        chunks.push(c);
      });
      response.once('error', incomplete);
      response.once('aborted', incomplete);
      response.once('close', () => { if (!response.complete) incomplete(); });
      response.once('end', () => { if (!link.closed) link.fail(eventResponseError(status, Buffer.concat(chunks, size))); });
      return;
    }
    if (!isEventStream(singleContentType(response.rawHeaders))) {
      link.fail(new RelayError('protocol_error', 'Expected a text/event-stream response'));
      return;
    }
    response.on('data', (chunk: Buffer) => link.receive(chunk));
    response.once('error', (error) => link.transportFailure(error));
    response.once('aborted', () => link.ended());
    response.once('end', () => link.ended());
    response.once('close', () => { if (!response.complete) link.ended(); });
  });
  link.setAbort(() => {
    if (activeResponse && !activeResponse.complete) activeResponse.destroy();
    else { sent.destroy(); if (activeResponse) sent.socket?.destroy(); }
  });
  sent.once('error', (error) => link.transportFailure(error));
  sent.end();
}

async function connectFetch(endpoint: DamageEventEndpoint, link: DamageLink): Promise<void> {
  const controller = new AbortController();
  link.setAbort(() => controller.abort());
  const signal = endpoint.signal ? AbortSignal.any([controller.signal, endpoint.signal]) : controller.signal;
  try {
    let response: Response;
    try {
      response = await fetch(new URL('/events', endpoint.base), { signal, redirect: 'manual', headers: eventHeaders(endpoint) });
    } catch (error) { link.transportFailure(error); return; }
    if (link.closed) { void response.body?.cancel().catch(() => {}); return; }
    const status = response.status;
    if (status >= 300 && status < 400) {
      void response.body?.cancel().catch(() => {});
      link.fail(new RelayError('component_failed', 'Server answered with a redirect; refusing to follow it'));
      return;
    }
    if (status < 200 || status >= 300) {
      let data: Buffer;
      try { data = await readBoundedError(response); }
      catch (error) {
        if (error instanceof RelayError) link.fail(error);
        else if (endpoint.signal?.aborted) link.fail(new RelayError('canceled', 'Damage event stream canceled.'));
        else link.fail(new RelayError('disconnected', 'The connection closed before the response completed.'));
        return;
      }
      link.fail(eventResponseError(status, data));
      return;
    }
    if (!isEventStream(response.headers.get('content-type') ?? undefined)) {
      void response.body?.cancel().catch(() => {});
      link.fail(new RelayError('protocol_error', 'Expected a text/event-stream response'));
      return;
    }
    link.markConnected();
    const reader = response.body?.getReader();
    if (!reader) { link.ended(); return; }
    try {
      for (;;) {
        const chunk = await reader.read();
        if (link.closed) break;
        if (chunk.done) { link.ended(); break; }
        link.receive(chunk.value);
      }
    } catch (error) { link.transportFailure(error); }
    finally { try { reader.releaseLock(); } catch {} }
  } catch (error) { link.transportFailure(error); }
}

/** Opens `GET /events` and resolves once the server emits the initial `ready` frame. */
export async function openDamageEvents(endpoint: DamageEventEndpoint): Promise<DamageEventStream> {
  if (endpoint.signal?.aborted) throw new RelayError('canceled', 'Damage event stream canceled.');
  const where = plan({
    url: endpoint.base, timeout: endpoint.timeout,
    ca: endpoint.ca, certificate: endpoint.certificate, connect: endpoint.connect, signal: endpoint.signal,
  });
  const link = new DamageLink(endpoint);
  if (where.kind === 'node') connectNode(endpoint, where, link);
  else void connectFetch(endpoint, link);
  await link.ready;
  return link.stream();
}
