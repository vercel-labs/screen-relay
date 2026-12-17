import { request as httpRequest, type ClientRequest, type IncomingMessage } from 'node:http';
import { request as httpsRequest, type RequestOptions } from 'node:https';
import { RelayError, networkError, responseError } from '../protocol/index.js';
import { MAX_HTTP_RESPONSE_BYTES, plan, readBoundedBody, type Plan } from './transport.js';

const MAX_QUEUED_EVENTS = 64;
const MAX_DAMAGE_RECTS = 64;
const MAX_SSE_LINE_CHARS = 64 * 1024;
const MAX_SSE_DATA_CHARS = 64 * 1024;
const REDIRECT_REFUSAL = 'Server answered with a redirect; refusing to follow it';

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
  return contentType?.split(';', 1)[0]?.trim().toLowerCase() === 'text/event-stream';
}

function disconnectedResponse(): RelayError {
  return new RelayError('disconnected', 'The connection closed before the response completed.');
}

function readNodeErrorBody(status: number, response: IncomingMessage, sent: ClientRequest, link: DamageLink): void {
  const chunks: Buffer[] = [];
  let size = 0;
  let settled = false;
  const settle = (run: () => void) => {
    if (settled) return;
    settled = true;
    run();
  };
  response.on('data', (chunk: Buffer) => {
    if (settled) return;
    size += chunk.length;
    if (size > MAX_HTTP_RESPONSE_BYTES) {
      settle(() => {
        response.destroy();
        sent.destroy();
        link.fail(new RelayError('protocol_error', 'Response exceeds 8 MiB'));
      });
      return;
    }
    chunks.push(chunk);
  });
  response.once('end', () => settle(() => {
    let detail: { error?: string; index?: number } | null = null;
    try { detail = JSON.parse(Buffer.concat(chunks, size).toString('utf8')); } catch {}
    link.fail(responseError(status, detail));
  }));
  response.once('error', () => settle(() => link.fail(disconnectedResponse())));
  response.once('aborted', () => settle(() => link.ended()));
  response.once('close', () => { if (!response.complete) settle(() => link.ended()); });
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
  const sent = transport(options, (response) => {
    if (link.closed) {
      response.destroy();
      sent.destroy();
      return;
    }
    const status = response.statusCode ?? 0;
    if (status >= 300 && status < 400) {
      response.destroy();
      sent.destroy();
      link.fail(new RelayError('component_failed', REDIRECT_REFUSAL));
      return;
    }
    if (status < 200 || status >= 300) {
      readNodeErrorBody(status, response, sent, link);
      return;
    }
    if (!isEventStream(response.headers['content-type'])) {
      response.destroy();
      sent.destroy();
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
    sent.destroy();
    if (sent.socket) sent.socket.destroy();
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
      void response.body?.cancel().catch(() => {});
      controller.abort();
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
      link.fail(responseError(status, detail));
      return;
    }
    if (!isEventStream(response.headers.get('content-type') ?? undefined)) {
      void response.body?.cancel().catch(() => {});
      controller.abort();
      link.fail(new RelayError('protocol_error', 'Expected a text/event-stream response'));
      return;
    }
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
        if (link.closed) { void reader.cancel().catch(() => {}); break; }
      }
      if (link.closed) void reader.cancel().catch(() => {});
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
  private readonly timer: ReturnType<typeof setTimeout>;
  private surface: { width: number; height: number } | undefined;
  private readonly events: DamageEvent[] = [];
  private readonly readers: Pending<IteratorResult<DamageEvent>>[] = [];
  private readonly decoder = new TextDecoder('utf8');
  private lineBuffer = '';
  private eventType = '';
  private data = '';
  private skipNextLf = false;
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
    this.finish(new RelayError('disconnected', 'Damage event stream closed.'), true);
  }

  receive(chunk: Uint8Array): void {
    if (this.closed) return;
    this.feed(this.decoder.decode(chunk, { stream: true }));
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
    if (this.phase.name === 'open') {
      this.fail(new RelayError('disconnected', 'The connection closed.'));
      return;
    }
    this.fail(error instanceof RelayError ? error : networkError(error));
  }

  private read(): Promise<IteratorResult<DamageEvent>> {
    if (this.phase.name === 'closed') {
      return this.phase.clean ? Promise.resolve({ done: true, value: undefined }) : Promise.reject(this.phase.error);
    }
    const event = this.events.shift();
    if (event) return Promise.resolve({ done: false, value: event });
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

  private feed(text: string): void {
    if (!text || this.closed) return;
    let start = 0;
    for (let index = 0; index < text.length; index++) {
      const code = text.charCodeAt(index);
      if (this.skipNextLf) {
        this.skipNextLf = false;
        if (code === 10) {
          start = index + 1;
          continue;
        }
      }
      if (code === 13 || code === 10) {
        this.completeLine(text.slice(start, index));
        if (this.closed) return;
        this.skipNextLf = code === 13;
        start = index + 1;
      }
    }
    if (!this.closed && start < text.length) this.appendLine(text.slice(start));
  }

  private appendLine(fragment: string): boolean {
    if (!fragment) return true;
    if (this.lineBuffer.length + fragment.length > MAX_SSE_LINE_CHARS) {
      this.protocolFailure('SSE line exceeds 64 KiB.');
      return false;
    }
    this.lineBuffer += fragment;
    return true;
  }

  private completeLine(fragment: string): void {
    if (!this.appendLine(fragment)) return;
    const line = this.lineBuffer;
    this.lineBuffer = '';
    this.line(line);
  }

  private protocolFailure(message: string): void {
    this.clearParser();
    this.fail(new RelayError('protocol_error', message));
  }

  private clearParser(): void {
    this.lineBuffer = '';
    this.eventType = '';
    this.data = '';
    this.skipNextLf = false;
  }

  private line(text: string): void {
    if (this.closed) return;
    if (text === '') {
      this.dispatch();
      return;
    }
    if (text.startsWith(':')) return;
    const colon = text.indexOf(':');
    const field = colon === -1 ? text : text.slice(0, colon);
    let value = colon === -1 ? '' : text.slice(colon + 1);
    if (value.startsWith(' ')) value = value.slice(1);
    if (field === 'event') this.eventType = value;
    else if (field === 'data') {
      if (this.data.length + value.length + 1 > MAX_SSE_DATA_CHARS) {
        this.protocolFailure('SSE event data exceeds 64 KiB.');
        return;
      }
      this.data += `${value}\n`;
    }
  }

  private dispatch(): void {
    if (this.closed) return;
    const type = this.eventType;
    const data = this.data;
    this.eventType = '';
    this.data = '';
    if (!data) return;
    const payload = data.endsWith('\n') ? data.slice(0, -1) : data;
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
    this.events.length = 0;
    if (connecting) this.ready.reject(error);
    for (const reader of this.readers.splice(0)) {
      if (clean) reader.resolve({ done: true, value: undefined });
      else reader.reject(error);
    }
    this.abort();
  }
}

/** Opens the `/events` SSE stream and resolves with the stream after its ready frame. */
export async function openDamageEvents(endpoint: DamageEventEndpoint): Promise<DamageEventStream> {
  return DamageLink.open(endpoint);
}
