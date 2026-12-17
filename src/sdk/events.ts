import { request as httpRequest, type IncomingMessage } from 'node:http';
import { request as httpsRequest, type RequestOptions } from 'node:https';
import { RelayError, networkError, responseError } from '../protocol/index.js';
import { BoundedBytes, MAX_HTTP_RESPONSE_BYTES, plan, readBoundedBody, type Plan } from './transport.js';

const MAX_QUEUED_EVENTS = 64;
const MAX_DAMAGE_RECTS = 64;
const MAX_SSE_LINE_BYTES = 64 * 1024;
const MAX_SSE_DATA_BYTES = 64 * 1024;
const REDIRECT_REFUSAL = 'Server answered with a redirect; refusing to follow it';
const EVENT_FIELD = Buffer.from('event');
const DATA_FIELD = Buffer.from('data');

/** One changed rectangle in desktop pixels. */
export interface DamageRect { x: number; y: number; width: number; height: number }

/** Metadata for one desktop damage event. */
export interface DamageEvent {
  sequence: number;
  timestampUs: number;
  width: number;
  height: number;
  full: boolean;
  rects: DamageRect[];
}

/** A live desktop damage event stream; call `close()` or break out of iteration to unsubscribe. */
export interface DamageEventStream extends AsyncIterable<DamageEvent> {
  surface: { width: number; height: number };
  close(): void;
}

/** The engine origin, credentials, and connection limits for a damage event stream. */
export interface DamageEventEndpoint {
  base: URL;
  timeout: number;
  signal?: AbortSignal;
  token?: string;
  ca?: string;
  certificate?: string;
  connect?: string;
}

type Phase = { name: 'connecting' } | { name: 'open' } | { name: 'closed'; error: RelayError; clean: boolean };
interface Pending<Value> { resolve: (value: Value) => void; reject: (error: RelayError) => void }

function nonNegativeInteger(value: unknown): value is number {
  return typeof value === 'number' && Number.isSafeInteger(value) && value >= 0;
}

function positiveInteger(value: unknown): value is number {
  return typeof value === 'number' && Number.isSafeInteger(value) && value > 0;
}

function isRect(value: unknown): value is DamageRect {
  if (!value || typeof value !== 'object' || Array.isArray(value)) return false;
  const rect = value as Record<string, unknown>;
  return nonNegativeInteger(rect.x) && nonNegativeInteger(rect.y) && positiveInteger(rect.width) && positiveInteger(rect.height);
}

function parseSurface(value: unknown): { width: number; height: number } | undefined {
  if (!value || typeof value !== 'object' || Array.isArray(value)) return undefined;
  const record = value as Record<string, unknown>;
  if (!positiveInteger(record.width) || !positiveInteger(record.height)) return undefined;
  return { width: record.width, height: record.height };
}

function parseDamageEvent(value: unknown): DamageEvent | undefined {
  if (!value || typeof value !== 'object' || Array.isArray(value)) return undefined;
  const record = value as Record<string, unknown>;
  if (!nonNegativeInteger(record.sequence) || !nonNegativeInteger(record.timestamp_us)) return undefined;
  if (!positiveInteger(record.width) || !positiveInteger(record.height)) return undefined;
  if (typeof record.full !== 'boolean') return undefined;
  if (!Array.isArray(record.rects) || record.rects.length > MAX_DAMAGE_RECTS) return undefined;
  if (record.full ? record.rects.length !== 0 : record.rects.length === 0) return undefined;
  const rects: DamageRect[] = [];
  for (const rect of record.rects) {
    if (!isRect(rect)) return undefined;
    if (rect.x + rect.width > record.width || rect.y + rect.height > record.height) return undefined;
    rects.push({ x: rect.x, y: rect.y, width: rect.width, height: rect.height });
  }
  return {
    sequence: record.sequence,
    timestampUs: record.timestamp_us,
    width: record.width,
    height: record.height,
    full: record.full,
    rects,
  };
}

function eventHeaders(endpoint: DamageEventEndpoint): Record<string, string> {
  const result: Record<string, string> = { Accept: 'text/event-stream' };
  if (endpoint.token) result.Authorization = `Bearer ${endpoint.token}`;
  if (endpoint.connect) result.Host = endpoint.base.host;
  return result;
}

function isEventStream(contentType: string | undefined): boolean {
  if (!contentType || contentType.includes(',')) return false;
  return contentType.split(';', 1)[0]?.trim().toLowerCase() === 'text/event-stream';
}

function singleContentType(rawHeaders: string[]): string | undefined {
  let found: string | undefined;
  for (let i = 0; i + 1 < rawHeaders.length; i += 2) {
    if (rawHeaders[i]?.toLowerCase() !== 'content-type') continue;
    if (found !== undefined) return undefined;
    found = rawHeaders[i + 1];
  }
  return found;
}

function disconnectedResponse(): RelayError {
  return new RelayError('disconnected', 'The connection closed before the response completed.');
}

function eventResponseError(status: number, detail: { error?: string } | null): RelayError {
  if (status === 503 && detail?.error === 'busy') {
    return new RelayError('busy', 'Too many damage event subscribers.', { data: { httpStatus: status } });
  }
  return responseError(status, detail);
}

function readNodeErrorBody(status: number, response: IncomingMessage, link: DamageLink): void {
  const bytes = new BoundedBytes(MAX_HTTP_RESPONSE_BYTES);
  let settled = false;
  const settle = (run: () => void) => {
    if (settled) return;
    settled = true;
    run();
  };
  response.on('data', (chunk: Buffer) => {
    if (settled) return;
    if (!bytes.append(chunk)) {
      settle(() => {
        bytes.release();
        link.fail(new RelayError('protocol_error', 'Response exceeds 8 MiB'));
      });
    }
  });
  response.once('end', () => settle(() => {
    let detail: { error?: string; index?: number } | null = null;
    try { detail = JSON.parse(bytes.take().toString('utf8')); } catch {}
    link.fail(eventResponseError(status, detail));
  }));
  response.once('error', () => settle(() => {
    bytes.release();
    link.fail(disconnectedResponse());
  }));
  response.once('aborted', () => settle(() => {
    bytes.release();
    link.ended();
  }));
  response.once('close', () => {
    if (!response.complete) settle(() => {
      bytes.release();
      link.ended();
    });
  });
}

function connectNode(endpoint: DamageEventEndpoint, where: Extract<Plan, { kind: 'node' }>, link: DamageLink): void {
  const base = endpoint.base;
  const options: RequestOptions = {
    protocol: base.protocol,
    hostname: where.dial,
    port: Number(base.port || (base.protocol === 'https:' ? 443 : 80)),
    path: `${base.pathname === '/' ? '' : base.pathname}/events`,
    method: 'GET',
    headers: eventHeaders(endpoint),
    signal: endpoint.signal,
    agent: where.agent,
  };
  const transport = base.protocol === 'https:' ? httpsRequest : httpRequest;
  let activeResponse: IncomingMessage | undefined;
  const sent = transport(options, (response) => {
    activeResponse = response;
    if (link.closed) {
      response.destroy();
      sent.destroy();
      return;
    }
    const status = response.statusCode ?? 0;
    if (status >= 300 && status < 400) {
      link.fail(new RelayError('component_failed', REDIRECT_REFUSAL));
      return;
    }
    if (status < 200 || status >= 300) {
      readNodeErrorBody(status, response, link);
      return;
    }
    if (!isEventStream(singleContentType(response.rawHeaders))) {
      link.fail(new RelayError('protocol_error', 'Expected a text/event-stream response'));
      return;
    }
    link.markConnected();
    response.on('data', (chunk: Buffer) => link.receive(chunk));
    response.once('error', (error) => link.transportFailure(error));
    response.once('aborted', () => link.ended());
    response.once('end', () => link.ended());
    response.once('close', () => { if (!response.complete) link.ended(); });
  });
  link.setAbort(() => {
    if (activeResponse && !activeResponse.complete) {
      activeResponse.destroy();
    } else {
      sent.destroy();
      if (activeResponse) sent.socket?.destroy();
    }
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
      response = await fetch(new URL('/events', endpoint.base), {
        signal,
        redirect: 'manual',
        headers: eventHeaders(endpoint),
      });
    } catch (error) {
      link.transportFailure(error);
      return;
    }
    if (link.closed) {
      void response.body?.cancel().catch(() => {});
      return;
    }
    const status = response.status;
    if (status >= 300 && status < 400) {
      link.fail(new RelayError('component_failed', REDIRECT_REFUSAL));
      return;
    }
    if (status < 200 || status >= 300) {
      let data: Buffer;
      try { data = await readBoundedBody(response); }
      catch (error) {
        if (error instanceof RelayError) link.fail(error);
        else if (endpoint.signal?.aborted) link.fail(new RelayError('canceled', 'Damage event stream canceled.'));
        else link.fail(disconnectedResponse());
        return;
      }
      let detail: { error?: string; index?: number } | null = null;
      try { detail = JSON.parse(data.toString('utf8')); } catch {}
      link.fail(eventResponseError(status, detail));
      return;
    }
    if (!isEventStream(response.headers.get('content-type') ?? undefined)) {
      link.fail(new RelayError('protocol_error', 'Expected a text/event-stream response'));
      return;
    }
    link.markConnected();
    const body = response.body;
    if (!body) {
      link.ended();
      return;
    }
    const reader = body.getReader();
    try {
      for (;;) {
        const chunk = await reader.read();
        if (link.closed) break;
        if (chunk.done) { link.ended(); break; }
        link.receive(chunk.value);
        if (link.closed) break;
      }
    } catch (error) {
      link.transportFailure(error);
    } finally {
      try { reader.releaseLock(); } catch {}
    }
  } catch (error) {
    link.transportFailure(error);
  }
}

class DamageLink {
  private phase: Phase = { name: 'connecting' };
  private headersReceived = false;
  private readonly timer: ReturnType<typeof setTimeout>;
  private surface: { width: number; height: number } | undefined;
  private readonly events: DamageEvent[] = [];
  private readonly readers: Pending<IteratorResult<DamageEvent>>[] = [];
  private readonly lineBytes = new BoundedBytes(MAX_SSE_LINE_BYTES);
  private readonly dataBytes = new BoundedBytes(MAX_SSE_DATA_BYTES);
  private eventType = '';
  private skipNextLf = false;
  private sawFirstLine = false;
  private abort: () => void = () => {};
  private readonly cancel = () => this.fail(new RelayError('canceled', 'Damage event stream canceled.'));

  private constructor(private readonly endpoint: DamageEventEndpoint, private readonly ready: Pending<void>) {
    this.timer = setTimeout(() => this.fail(new RelayError('timeout', 'The request timed out.')), endpoint.timeout);
    endpoint.signal?.addEventListener('abort', this.cancel, { once: true });
    if (endpoint.signal?.aborted) this.cancel();
  }

  static async open(endpoint: DamageEventEndpoint): Promise<DamageEventStream> {
    if (endpoint.signal?.aborted) throw new RelayError('canceled', 'Damage event stream canceled.');
    const transport = plan({ url: endpoint.base, ca: endpoint.ca, certificate: endpoint.certificate, connect: endpoint.connect, timeout: endpoint.timeout, signal: endpoint.signal });
    let link!: DamageLink;
    await new Promise<void>((resolve, reject) => {
      link = new DamageLink(endpoint, { resolve, reject });
      if (link.closed) return;
      try {
        if (transport.kind === 'node') connectNode(endpoint, transport, link);
        else void connectFetch(endpoint, link);
      } catch (error) {
        link.transportFailure(error);
      }
    });
    return link.stream();
  }

  get closed(): boolean { return this.phase.name === 'closed'; }

  setAbort(abort: () => void): void {
    if (this.closed) { abort(); return; }
    this.abort = abort;
  }

  stream(): DamageEventStream {
    const link = this;
    return {
      surface: { ...this.surface! },
      close: () => link.close(),
      [Symbol.asyncIterator]: () => ({
        next: () => link.read(),
        return: (): Promise<IteratorResult<DamageEvent>> => {
          link.close();
          return Promise.resolve({ done: true, value: undefined });
        },
      }),
    };
  }

  close(): void {
    this.events.length = 0;
    if (this.phase.name === 'closed') {
      this.phase = { name: 'closed', error: this.phase.error, clean: true };
      return;
    }
    this.finish(new RelayError('disconnected', 'Damage event stream closed.'), true);
  }

  receive(chunk: Uint8Array): void {
    if (!chunk.length || this.closed) return;
    let start = 0;
    for (let index = 0; index < chunk.length; index++) {
      const byte = chunk[index];
      if (this.skipNextLf) {
        this.skipNextLf = false;
        if (byte === 10) {
          start = index + 1;
          continue;
        }
      }
      if (byte === 13 || byte === 10) {
        this.completeLine(chunk.subarray(start, index));
        if (this.closed) return;
        this.skipNextLf = byte === 13;
        start = index + 1;
      }
    }
    if (!this.closed && start < chunk.length) this.appendLine(chunk.subarray(start));
  }

  markConnected(): void {
    this.headersReceived = true;
  }

  fail(error: RelayError): void {
    this.finish(error, false);
  }

  ended(): void {
    if (this.closed) return;
    if (this.endpoint.signal?.aborted) {
      this.fail(new RelayError('canceled', 'Damage event stream canceled.'));
      return;
    }
    const message = this.phase.name === 'connecting' ? 'The connection closed before the ready event.' : 'The connection closed.';
    this.fail(new RelayError('disconnected', message));
  }

  transportFailure(error: unknown): void {
    if (this.closed) return;
    if (this.endpoint.signal?.aborted) {
      this.fail(new RelayError('canceled', 'Damage event stream canceled.'));
      return;
    }
    if (this.headersReceived || this.phase.name === 'open') {
      const message = this.phase.name === 'connecting' ? 'The connection closed before the ready event.' : 'The connection closed.';
      this.fail(new RelayError('disconnected', message));
      return;
    }
    this.fail(error instanceof RelayError ? error : networkError(error));
  }

  private read(): Promise<IteratorResult<DamageEvent>> {
    const event = this.events.shift();
    if (event) return Promise.resolve({ done: false, value: event });
    if (this.phase.name === 'closed') {
      return this.phase.clean ? Promise.resolve({ done: true, value: undefined }) : Promise.reject(this.phase.error);
    }
    return new Promise((resolve, reject) => { this.readers.push({ resolve, reject }); });
  }

  private push(event: DamageEvent): void {
    const reader = this.readers.shift();
    if (reader) {
      reader.resolve({ done: false, value: event });
      return;
    }
    if (this.events.length >= MAX_QUEUED_EVENTS) {
      this.events[this.events.length - 1] = {
        sequence: event.sequence,
        timestampUs: event.timestampUs,
        width: event.width,
        height: event.height,
        full: true,
        rects: [],
      };
      return;
    }
    this.events.push(event);
  }

  private appendLine(fragment: Uint8Array): boolean {
    if (!this.lineBytes.append(fragment)) {
      this.fail(new RelayError('protocol_error', 'SSE line exceeds 64 KiB.'));
      return false;
    }
    return true;
  }

  private completeLine(fragment: Uint8Array): void {
    if (!this.appendLine(fragment)) return;
    let line = this.lineBytes.view();
    if (!this.sawFirstLine) {
      this.sawFirstLine = true;
      if (line.length >= 3 && line[0] === 0xef && line[1] === 0xbb && line[2] === 0xbf) line = line.subarray(3);
    }
    if (line.length === 0) {
      this.lineBytes.clear();
      this.dispatch();
      return;
    }
    if (line[0] === 0x3a) {
      this.lineBytes.clear();
      return;
    }
    const colon = line.indexOf(0x3a);
    const field = colon === -1 ? line : line.subarray(0, colon);
    let value = colon === -1 ? line.subarray(0, 0) : line.subarray(colon + 1);
    if (value.length > 0 && value[0] === 0x20) value = value.subarray(1);
    if (field.equals(EVENT_FIELD)) this.eventType = value.toString('utf8');
    else if (field.equals(DATA_FIELD)) {
      if (!this.dataBytes.append(value) || !this.dataBytes.appendByte(0x0a)) {
        this.lineBytes.clear();
        this.fail(new RelayError('protocol_error', 'SSE event data exceeds 64 KiB.'));
        return;
      }
    }
    this.lineBytes.clear();
  }

  private clearParser(): void {
    this.lineBytes.release();
    this.dataBytes.release();
    this.eventType = '';
    this.skipNextLf = false;
    this.sawFirstLine = false;
  }

  private dispatch(): void {
    if (this.closed) return;
    const type = this.eventType;
    this.eventType = '';
    if (this.dataBytes.length === 0) return;
    const raw = this.dataBytes.view();
    const payload = (raw[raw.length - 1] === 0x0a ? raw.subarray(0, raw.length - 1) : raw).toString('utf8');
    this.dataBytes.clear();
    if (this.phase.name === 'connecting') {
      if (type !== 'ready') {
        this.fail(new RelayError('protocol_error', 'Expected a ready event.'));
        return;
      }
      this.readyFrame(payload);
      return;
    }
    if (type === 'damage') this.damageFrame(payload);
  }

  private readyFrame(payload: string): void {
    let parsed: unknown;
    try { parsed = JSON.parse(payload); }
    catch { this.fail(new RelayError('protocol_error', 'Invalid ready event.')); return; }
    const surface = parseSurface(parsed);
    if (!surface) {
      this.fail(new RelayError('protocol_error', 'Invalid ready event.'));
      return;
    }
    this.surface = surface;
    this.phase = { name: 'open' };
    clearTimeout(this.timer);
    this.ready.resolve();
  }

  private damageFrame(payload: string): void {
    let parsed: unknown;
    try { parsed = JSON.parse(payload); }
    catch { this.fail(new RelayError('protocol_error', 'Invalid damage event.')); return; }
    const event = parseDamageEvent(parsed);
    if (!event) {
      this.fail(new RelayError('protocol_error', 'Invalid damage event.'));
      return;
    }
    this.push(event);
  }

  private finish(error: RelayError, clean: boolean): void {
    if (this.closed) return;
    const connecting = this.phase.name === 'connecting';
    this.phase = { name: 'closed', error, clean };
    clearTimeout(this.timer);
    this.endpoint.signal?.removeEventListener('abort', this.cancel);
    this.clearParser();
    if (clean || connecting) this.events.length = 0;
    if (connecting) this.ready.reject(error);
    for (const reader of this.readers.splice(0)) {
      if (clean) reader.resolve({ done: true, value: undefined });
      else reader.reject(error);
    }
    const abort = this.abort;
    this.abort = () => {};
    abort();
  }
}

/** Opens the `/events` SSE stream and resolves with the stream after its ready frame. */
export async function openDamageEvents(endpoint: DamageEventEndpoint): Promise<DamageEventStream> {
  return DamageLink.open(endpoint);
}
