import { readFileSync, writeFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { createClient, RelayError, type Client } from '../sdk/index.js';
import { MAX_RECORD_MS, SAMPLE_RATE } from '../sdk/audio.js';
import { MAX_INPUT_BATCH, isLoopback, validToken } from '../protocol/index.js';
import { DEFAULT_PORT } from './host/common.js';
import { connectHost } from './host/supervisor.js';
import { alive, readSession } from './host/state.js';
import { count, duration, emit, Failure, formatRemoteStatus, nextFor, nextStep, quote, receipt, row, sessionCommand, size, writeText } from './output.js';

type Args = Record<string, any> & { command: string; json: boolean; name: string };

interface Target { url: string; publicUrl?: string; token?: string; certificate?: string; connect?: string; timeout: number; signal?: AbortSignal; explicit: boolean }

const PNG = Buffer.from([137, 80, 78, 71, 13, 10, 26, 10]);

function detail(error: unknown): string {
  return error instanceof Error ? error.message : String(error);
}

function invalidUrl(url: string): Failure {
  let safe = url;
  try {
    const parsed = new URL(url);
    parsed.username = '';
    parsed.password = '';
    parsed.search = '';
    parsed.hash = '';
    safe = parsed.toString();
  } catch {
    safe = url.match(/^[A-Za-z][A-Za-z\d+.-]*:/)?.[0] ?? '';
  }
  return new Failure('invalid_input', `Invalid server URL: ${safe}`, 'Pass --url https://desktop.example.com or --url http://127.0.0.1:8080.',
    {}, { label: 'Use an HTTPS origin or a local address' });
}

function checkUrl(url: string, token?: string): string {
  let parsed: URL;
  try { parsed = new URL(url); } catch { throw invalidUrl(url); }
  const local = isLoopback(parsed.hostname);
  if (!['http:', 'https:'].includes(parsed.protocol) || (!local && parsed.protocol !== 'https:') ||
      parsed.username || parsed.password || !['', '/'].includes(parsed.pathname) || parsed.search || parsed.hash) {
    throw invalidUrl(url);
  }
  if ((token !== undefined && !validToken(token)) || (!local && !token)) {
    throw new Failure('invalid_input', 'Remote servers need a 64-character lowercase hex token', 'Pass --token-file FILE or set SCREEN_RELAY_TOKEN_FILE.');
  }
  return url.replace(/\/$/, '');
}

/** Resolves the engine a client command talks to from flags, the environment, or the local session. */
export function resolveTarget(args: Args): Target {
  let url: string | undefined = typeof args.url === 'string' && args.url ? args.url : undefined;
  if (!url && process.env.SCREEN_RELAY_URL) url = process.env.SCREEN_RELAY_URL;
  const explicit = Boolean(url);
  let tokenFile = typeof args['token-file'] === 'string' ? args['token-file'] : process.env.SCREEN_RELAY_TOKEN_FILE;
  let certificate: string | undefined, connect: string | undefined, publicUrl: string | undefined;
  if (!url) {
    const session = readSession(String(args.name));
    if (session?.state === 'ready' && alive(session.supervisor)) {
      url = String(session.localUrl);
      publicUrl = typeof session.url === 'string' ? session.url.replace(/\/$/, '') : undefined;
      certificate = session.tlsCert ?? undefined;
      connect = connectHost(session.bind) ?? undefined;
      tokenFile = tokenFile || session.tokenFile;
    } else if (!session && args.name === 'default' && args.nameExplicit === false) {
      url = `http://127.0.0.1:${DEFAULT_PORT}`;
    } else {
      throw new Failure('not_running', `No running session named "${args.name}"`,
        `Start it with \`${sessionCommand('up -d', args.name)}\`, or pass --url.`, {}, { next: nextFor(sessionCommand('up -d', args.name)), label: 'Start a session' });
    }
  }
  let token: string | undefined;
  if (tokenFile) {
    try { token = readFileSync(tokenFile, 'utf8').trim(); }
    catch (error) { throw new Failure('invalid_input', `Cannot read token file: ${detail(error)}`, 'Check --token-file.'); }
  }
  const normalized = checkUrl(url, token);
  return { url: normalized, publicUrl: publicUrl ?? normalized, token, certificate, connect, timeout: Number(args.timeout ?? 10), signal: args.signal, explicit };
}

const RECOVERY: Partial<Record<string, string>> = {
  busy: 'Close the other viewer or client, then retry.',
  unauthorized: 'Pass the token with --token-file FILE or set SCREEN_RELAY_TOKEN_FILE.',
  forbidden: 'Use the --public origin, or a loopback page whose origin matches the address it connects to. A browser page on another origin needs --allow-origin on `screen-relay up`.',
  unsupported_input: 'Use screen-relay type for layout-neutral text.',
  disconnected: 'Retry the command.',
  clipboard_unavailable: 'Run screen-relay status --json and check capabilities.clipboard.',
  audio_unavailable: 'Run screen-relay status and check Audio output and Microphone.',
};

/** Turns an SDK error into the CLI failure shape the documented commands and exit codes use. */
export function clientFailure(error: unknown, target: Target): Failure {
  if (error instanceof Failure) return error;
  if (error instanceof RelayError) {
    const host = new URL(target.url).host;
    if (error.reason === 'timeout') {
      return new Failure('timeout', `Couldn't reach ${host}. The request timed out.`, 'Raise --timeout, or check the engine.', {}, remoteRecovery(target));
    }
    if (error.reason === 'unreachable') {
      return new Failure('unreachable', `Couldn't reach ${host}. ${error.message}`, 'Check the address.', {}, remoteRecovery(target));
    }
    const applied = (error as RelayError & { applied?: number }).applied;
    return new Failure(error.reason, error.message, error.hint ?? RECOVERY[error.reason] ?? '', { ...error.data, ...(applied === undefined ? {} : { applied }) }, { next: error.next, status: error.status, label: error.label });
  }
  return new Failure('internal', detail(error));
}

function remoteRecovery(target: Target): { next?: ReturnType<typeof nextFor>; label: string } {
  return target.explicit
    ? { next: nextFor(`screen-relay status --url ${quote(target.url)}`), label: 'Check the remote session' }
    : { next: nextFor('screen-relay up -d'), label: 'Start a session' };
}

function open(target: Target): Client {
  return createClient({ url: target.url, token: target.token, certificate: target.certificate, connect: target.connect, timeout: target.timeout * 1000, signal: target.signal });
}

async function withClient<Result>(args: Args, action: (client: Client) => Promise<Result>, target = resolveTarget(args)): Promise<Result> {
  try { return await action(open(target)); }
  catch (error) { throw clientFailure(error, target); }
}

/** Reads all of stdin as a stream so piped input can finish writing. */
async function readStdin(): Promise<Buffer> {
  const chunks: Buffer[] = [];
  for await (const chunk of process.stdin) chunks.push(chunk as Buffer);
  return Buffer.concat(chunks);
}

async function textArgument(args: Args, value: unknown): Promise<string> {
  if (Boolean(args.stdin) === (value !== undefined)) throw new Failure('invalid_input', 'Give the argument or --stdin, not both or neither');
  if (!args.stdin) return String(value);
  return (await readStdin()).toString('utf8');
}

function number(value: string): string {
  return String(Number(value));
}

function finish(args: Args, events: number, what: string, target: Target): number {
  emit(args, { input: { events }, outcome: 'sent' },
    [receipt('Sent', count(events, 'event'), args), row('Target', target.url), row('Action', what),
      nextStep('Check the screen', `${sessionCommand('screenshot', args.name)}${args.url ? ` --url ${args.url}` : ''}${args['token-file'] ? ` --token-file '${String(args['token-file']).replaceAll("'", "'\\''")}'` : ''}`, args)].join('\n'), {});
  return 0;
}

/** Reads the frame size from a complete JPEG with a valid SOF header, scan header, and EOI marker. */
function jpegDimensions(data: Uint8Array): { width: number; height: number } | undefined {
  if (data.length < 4 || data[0] !== 0xff || data[1] !== 0xd8) return undefined;
  const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
  let offset = 2;
  let dimensions: { width: number; height: number } | undefined;
  let sofMarker = 0;
  let frameComponents: Set<number> | undefined;
  const dqt = new Set<number>();
  const dht = new Set<number>();
  while (offset < data.length) {
    if (data[offset] !== 0xff) return undefined;
    while (offset < data.length && data[offset] === 0xff) offset++;
    if (offset >= data.length) return undefined;
    const marker = data[offset++];
    if (marker === 0xd9) break;
    if (marker === 0x00 || marker === 0xd8) return undefined;
    if (marker === 0x01 || (marker >= 0xd0 && marker <= 0xd7)) continue;
    if (offset + 2 > data.length) return undefined;
    const segmentLength = view.getUint16(offset, false);
    if (segmentLength < 2 || offset + segmentLength > data.length) return undefined;
    const segmentEnd = offset + segmentLength;
    if (marker === 0xdb) {
      let pos = offset + 2;
      if (pos >= segmentEnd) return undefined;
      while (pos < segmentEnd) {
        const pq = data[pos] >> 4, tq = data[pos] & 0x0f;
        const step = 1 + (pq === 0 ? 64 : 128);
        if (pq > 1 || tq > 3 || pos + step > segmentEnd) return undefined;
        for (let i = 0; i < 64; i++) {
          const quant = pq === 0 ? data[pos + 1 + i] : view.getUint16(pos + 1 + i * 2, false);
          if (quant === 0) return undefined;
        }
        dqt.add(tq);
        pos += step;
      }
    } else if (marker === 0xc4) {
      let pos = offset + 2;
      if (pos >= segmentEnd) return undefined;
      while (pos < segmentEnd) {
        if (pos + 17 > segmentEnd) return undefined;
        const tc = data[pos] >> 4, th = data[pos] & 0x0f;
        if (tc > 1 || th > 3) return undefined;
        let symbols = 0;
        let codes = 0;
        for (let k = 0; k < 16; k++) {
          const count = data[pos + 1 + k];
          symbols += count;
          codes = (codes << 1) + count;
          if (codes > (1 << (k + 1))) return undefined;
        }
        if (symbols === 0 || symbols > 256 || pos + 17 + symbols > segmentEnd) return undefined;
        dht.add((tc << 4) | th);
        pos += 17 + symbols;
      }
    } else if (marker === 0xc0 || marker === 0xc1 || marker === 0xc2) {
      if (segmentLength < 11) return undefined;
      const precision = data[offset + 2];
      if (marker === 0xc0 ? precision !== 8 : precision !== 8 && precision !== 12) return undefined;
      const components = data[offset + 7];
      if (components < 1 || segmentLength !== 8 + 3 * components) return undefined;
      const ids = new Set<number>();
      for (let i = 0; i < components; i++) {
        const id = data[offset + 8 + i * 3];
        const sampling = data[offset + 9 + i * 3];
        const h = sampling >> 4, v = sampling & 0x0f;
        const tq = data[offset + 10 + i * 3];
        if (h < 1 || h > 4 || v < 1 || v > 4 || tq > 3 || !dqt.has(tq)) return undefined;
        ids.add(id);
      }
      if (ids.size !== components) return undefined;
      const height = view.getUint16(offset + 3, false), width = view.getUint16(offset + 5, false);
      if (!width || !height) return undefined;
      dimensions = { width, height };
      sofMarker = marker;
      frameComponents = ids;
    } else if (marker === 0xda) {
      if (!dimensions || !frameComponents || segmentLength < 6) return undefined;
      const scanComponents = data[offset + 2];
      if (scanComponents < 1 || scanComponents > frameComponents.size || segmentLength !== 6 + 2 * scanComponents) return undefined;
      const ss = data[offset + 3 + scanComponents * 2];
      const se = data[offset + 4 + scanComponents * 2];
      const ahAl = data[offset + 5 + scanComponents * 2];
      if (sofMarker !== 0xc2 && (ss !== 0 || se !== 63 || ahAl !== 0)) return undefined;
      const selectors = new Set<number>();
      for (let i = 0; i < scanComponents; i++) {
        const selector = data[offset + 3 + i * 2];
        const tables = data[offset + 4 + i * 2];
        const td = tables >> 4, ta = tables & 0x0f;
        if (!frameComponents.has(selector) || selectors.has(selector) || td > 3 || ta > 3) return undefined;
        if ((ss === 0 && !dht.has(td)) || (se > 0 && !dht.has(0x10 | ta))) return undefined;
        selectors.add(selector);
      }
      let scan = segmentEnd;
      let hasEntropy = false;
      while (scan < data.length) {
        if (data[scan] !== 0xff) { hasEntropy = true; scan++; continue; }
        if (scan + 1 >= data.length) return undefined;
        const next = data[scan + 1];
        if (next === 0x00) { hasEntropy = true; scan += 2; continue; }
        while (scan < data.length && data[scan] === 0xff) scan++;
        if (scan >= data.length) return undefined;
        const endMarker = data[scan++];
        if (endMarker >= 0xd0 && endMarker <= 0xd7) continue;
        if (endMarker === 0xd9) return hasEntropy && scan === data.length ? dimensions : undefined;
        return undefined;
      }
      return undefined;
    }
    offset = segmentEnd;
  }
  return undefined;
}

export async function cmdScreenshot(args: Args): Promise<number> {
  if (args.json && args.file === '-') throw new Failure('invalid_input', '--json cannot be combined with binary image output on stdout', 'Run `screen-relay screenshot --help`.');
  const data = await withClient(args, (client) => client.screenshot({ width: args.width, format: args.format, quality: args.quality }));
  let width: number, height: number;
  if (args.format === 'jpeg') {
    const dimensions = jpegDimensions(data);
    if (!dimensions) throw new Failure('internal', 'Engine did not return a JPEG', 'Run `screen-relay doctor`.');
    ({ width, height } = dimensions);
  } else {
    if (data.length < 24 || !Buffer.from(data.buffer, data.byteOffset, 8).equals(PNG)) throw new Failure('internal', 'Engine did not return a PNG', 'Run `screen-relay doctor`.');
    const view = new DataView(data.buffer, data.byteOffset, data.byteLength);
    width = view.getUint32(16);
    height = view.getUint32(20);
  }
  if (args.file === '-') {
    process.stdout.write(data);
    return 0;
  }
  try { writeFileSync(String(args.file), data); }
  catch (error) { throw new Failure('invalid_input', `Cannot write ${args.file}: ${detail(error)}`, 'Check the path.'); }
  const path = resolve(String(args.file));
  emit(args, { screenshot: { path, bytes: data.length, width, height }, outcome: 'saved' },
    [receipt('Saved', path, args), row('Resolution', `${width}x${height}`), row('Size', size(data.length))].join('\n'), { identifier: path });
  return 0;
}

export async function cmdClick(args: Args): Promise<number> {
  const target = resolveTarget(args);
  const button = String(args.button) as 'left' | 'middle' | 'right';
  const events = await withClient(args, (client) => client.click(Number(args.x), Number(args.y), { button }), target);
  return finish(args, events.events, `Clicked ${button} at ${number(args.x)},${number(args.y)}`, target);
}

export async function cmdMove(args: Args): Promise<number> {
  const target = resolveTarget(args);
  const events = await withClient(args, (client) => client.move(Number(args.x), Number(args.y)), target);
  return finish(args, events.events, `Moved to ${number(args.x)},${number(args.y)}`, target);
}

export async function cmdScroll(args: Args): Promise<number> {
  const dx = Number(args.dx ?? 0), dy = Number(args.dy ?? 0);
  if (!dx && !dy) throw new Failure('invalid_input', 'Nothing to scroll', 'Pass --dy N (positive scrolls down) and/or --dx N.');
  const target = resolveTarget(args);
  const events = await withClient(args, (client) => client.scroll(Number(args.x), Number(args.y), { dx, dy }), target);
  return finish(args, events.events, `Scrolled dx=${dx} dy=${dy}`, target);
}

export async function cmdKey(args: Args): Promise<number> {
  const combos = (Array.isArray(args.combos) ? args.combos : [args.combos]).map(String);
  const target = resolveTarget(args);
  const events = await withClient(args, (client) => client.key(...combos), target);
  return finish(args, events.events, `Pressed ${combos.join(' ')}`, target);
}

export async function cmdType(args: Args): Promise<number> {
  const text = await textArgument(args, args.text);
  const target = resolveTarget(args);
  const events = await withClient(args, (client) => client.type(text), target);
  return finish(args, events.events, `Typed ${count(Array.from(text).length, 'character')}`, target);
}

export async function cmdInput(args: Args): Promise<number> {
  let events: unknown;
  try { events = JSON.parse(await textArgument(args, args.events)); }
  catch (error) {
    if (error instanceof Failure) throw error;
    throw new Failure('invalid_input', `Invalid JSON: ${detail(error)}`, 'Pass a JSON array of SDK input events.');
  }
  if (!Array.isArray(events) || !events.length || events.length > MAX_INPUT_BATCH) {
    throw new Failure('invalid_input', `Input must be a JSON array of 1 to ${MAX_INPUT_BATCH} events`,
      'Example: [{"type":"keyDown","key":4},{"type":"keyUp","key":4}]');
  }
  const target = resolveTarget(args);
  const result = await withClient(args, (client) => client.input(events as never), target);
  return finish(args, result.events, 'Sent input', target);
}

export async function cmdClipboard(args: Args): Promise<number> {
  const target = resolveTarget(args);
  if (args.action === 'get') {
    const text = await withClient(args, (client) => client.clipboard(), target);
    if (args.json) emit(args, { clipboard: { text, bytes: Buffer.byteLength(text) } }, '');
    else writeText(text);
    return 0;
  }
  const text = await textArgument(args, args.text);
  await withClient(args, (client) => client.setClipboard(text), target);
  const bytes = Buffer.byteLength(text);
  emit(args, { clipboard: { bytes }, outcome: 'set' },
    [receipt(bytes ? 'Set' : 'Cleared', 'clipboard', args), row('Target', target.url), row('Size', size(bytes))].join('\n'), {});
  return 0;
}

export function parseDuration(value: unknown): number | undefined {
  const match = typeof value === 'string' ? /^(\d+(?:\.\d+)?)(ms|s|m)?$/.exec(value) : null;
  if (!match) return undefined;
  const ms = Number(match[1]) * (match[2] === 'ms' ? 1 : match[2] === 'm' ? 60000 : 1000);
  if (!Number.isFinite(ms) || ms < 1 || ms > MAX_RECORD_MS) return undefined;
  return Math.round(ms);
}

export async function cmdAudio(args: Args): Promise<number> {
  const target = resolveTarget(args);
  if (target.certificate || target.connect) {
    throw new Failure('invalid_option', 'Audio commands cannot reach a session started with --tls-cert or a non-loopback --bind',
      'Pass --url with a loopback HTTP origin, or an HTTPS origin whose certificate this machine trusts.');
  }
  const file = String(args.file);
  if (args.action === 'record') {
    const durationMs = parseDuration(args.duration)!;
    const wav = await withClient(args, (client) => client.recordAudio({ durationMs, signal: args.signal }), target);
    if (file === '-') {
      process.stdout.write(wav);
      return 0;
    }
    try { writeFileSync(file, wav); }
    catch (error) { throw new Failure('invalid_input', `Cannot write ${file}: ${detail(error)}`, 'Check the path.'); }
    const path = resolve(file);
    emit(args, { audio: { path, bytes: wav.length, durationMs, sampleRate: SAMPLE_RATE, channels: 2 }, outcome: 'recorded' },
      [receipt('Recorded', path, args), row('Duration', duration(durationMs / 1000), args), row('Size', size(wav.length))].join('\n'), { identifier: path });
    return 0;
  }
  let data: Uint8Array;
  try {
    data = file === '-' ? await readStdin() : readFileSync(file);
  } catch (error) { throw new Failure('invalid_input', `Cannot read ${file}: ${detail(error)}`, 'Check the path.'); }
  const format = args.format === 'wav' || args.format === 'pcm-s16le' ? args.format : file.toLowerCase().endsWith('.wav') ? 'wav' : undefined;
  const result = await withClient(args, (client) => client.injectAudio(data, { format, signal: args.signal }), target);
  emit(args, { audio: { durationMs: result.durationMs, format: format ?? 'wav' }, outcome: 'injected' },
    [receipt('Injected', duration(result.durationMs / 1000), args), row('Target', target.url)].join('\n'), {});
  return 0;
}

export function parseTtl(value: unknown, maxSeconds: number): number | undefined {
  const match = typeof value === 'string' ? /^(\d+)(s|m|h)?$/.exec(value) : null;
  if (!match) return undefined;
  const seconds = Number(match[1]) * (match[2] === 'h' ? 3600 : match[2] === 'm' ? 60 : 1);
  if (!Number.isSafeInteger(seconds) || seconds < 1 || seconds > maxSeconds) return undefined;
  return seconds;
}

function requireTokenTarget(target: Target): void {
  if (target.token) return;
  throw new Failure('invalid_option', 'This session has no token; viewer links require a token-protected session',
    `Open ${target.publicUrl ?? target.url} directly, or start the session with --public or --bind.`);
}

async function issueViewerLink(args: Args, scope: 'owner' | 'watch' | 'control', maxTtl: number, defaultTtl?: number): Promise<number> {
  const target = resolveTarget(args);
  requireTokenTarget(target);
  const ttl = args.ttl !== undefined ? parseTtl(args.ttl, maxTtl) : defaultTtl;
  if (args.ttl !== undefined && ttl === undefined) {
    throw new Failure('invalid_input', `TTL must be between 1s and ${maxTtl}s`, 'Examples: 10m, 1h, 600s.');
  }
  const label = typeof args.label === 'string' && args.label ? args.label : undefined;
  const issued = await withClient(args, (client) => client.grants.create(scope, { ttl, label }), target);
  const viewer = `${target.publicUrl ?? target.url}/#join=${issued.ticket}`;
  const lines = [
    receipt('Created', `${issued.scope} link #${issued.id}`, args),
    row('Viewer', viewer, args),
    row('Scope', issued.scope, args),
    ...(issued.label ? [row('Label', issued.label, args)] : []),
    row('Open within', duration(issued.ticket_expires_in), args),
    row('Session TTL', duration(issued.expires_in), args),
    nextStep('Revoke it', sessionCommand(`revoke ${issued.id}`, args.name), args),
  ];
  emit(args, { grant: { id: issued.id, scope: issued.scope, ...(issued.label ? { label: issued.label } : {}), viewer, ticket_expires_in: issued.ticket_expires_in, expires_in: issued.expires_in }, outcome: 'created' },
    lines.join('\n'), { identifier: viewer });
  return 0;
}

export async function cmdLink(args: Args): Promise<number> {
  return issueViewerLink(args, 'owner', 43200);
}

export async function cmdShare(args: Args): Promise<number> {
  return issueViewerLink(args, args.control ? 'control' : 'watch', 3600, 600);
}

export async function cmdGrants(args: Args): Promise<number> {
  const target = resolveTarget(args);
  requireTokenTarget(target);
  const grants = await withClient(args, (client) => client.grants.list(), target);
  const lines = grants.length
    ? grants.map((item) => [
      `#${item.id}`, item.scope, item.label ? `(${item.label})` : '',
      item.redeemed ? 'redeemed' : 'pending',
      `expires in ${duration(item.expires_in)}`,
    ].filter(Boolean).join('  '))
    : ['No active grants.'];
  emit(args, { grants }, lines.join('\n'));
  return 0;
}

export async function cmdRevoke(args: Args): Promise<number> {
  const target = resolveTarget(args);
  requireTokenTarget(target);
  if (args.all) {
    const revoked = await withClient(args, (client) => client.grants.revokeAll(), target);
    emit(args, { revoked, outcome: 'revoked' },
      [receipt('Revoked', count(revoked, 'grant'), args), row('Target', target.publicUrl ?? target.url, args)].join('\n'), {});
    return 0;
  }
  const id = String(args.id ?? '');
  await withClient(args, (client) => client.grants.revoke(id), target);
  emit(args, { grant: { id }, outcome: 'revoked' },
    [receipt('Revoked', `grant #${id}`, args), row('Target', target.publicUrl ?? target.url, args)].join('\n'), { identifier: id });
  return 0;
}

export async function cmdRemoteStatus(args: Args): Promise<number> {
  const target = resolveTarget(args);
  const client = open(target);
  let capabilities: Awaited<ReturnType<Client['capabilities']>>, metrics: Awaited<ReturnType<Client['status']>>;
  try {
    [capabilities, metrics] = await Promise.all([client.capabilities(), client.status()]);
  } catch (error) { throw clientFailure(error, target); }
  emit(args, { session: { url: target.url, state: 'ready', capabilities, metrics } },
    args.json ? '' : formatRemoteStatus(target.url, capabilities, metrics, args));
  return 0;
}
