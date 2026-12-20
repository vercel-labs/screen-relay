import {
  CLOSE_BUSY, CLOSE_TAKEN, HEADER_SIZE, HID_KEYS, MAGIC, MAX_BYTES_IN_FLIGHT, MESSAGE_TYPES, VERSION, encodeAck, encodeAudioMic, encodeAuth, encodeInput, encodeInputRecord,
  encodeTrackMask, h264Codec, isLoopback, parseMessage, socketTarget, streamPath, validToken, type InputEvent, type Message,
} from '../src/protocol/index.js';
import {
  audible, audioView, effectiveSettings, initialAudio, micOpen, micSending, reduceAudio,
  type AudioEffect, type AudioEvent, type AudioModel, type AudioSettings, type Codec, type MicConstraints, type TrackMask,
} from './audio-state.js';

declare const __RELAY_AUDIO_WORKLET__: string;

const keys = HID_KEYS;
const canvas = document.querySelector('#screen') as HTMLCanvasElement,
  ctx = canvas.getContext('2d', { alpha: false, desynchronized: true }) || canvas.getContext('2d')!,
  status = document.querySelector('#status')!;
const cursor = document.querySelector('#cursor') as HTMLCanvasElement, cursorContext = cursor.getContext('2d')!;
const video = document.querySelector('#video') as HTMLVideoElement;
const clipboardSink = document.querySelector('#clipboard-sink') as HTMLTextAreaElement | null;
/** How the link asked the viewer to connect: WebSocket first with a WebRTC upgrade when offered, the plain WebSocket stream, WebRTC with a fallback, or WebRTC only. */
type TransportMode = 'auto' | 'ws' | 'rtc' | 'rtc-only';
/** Progress of the background WebRTC upgrade that runs beside a live WebSocket stream. */
type RtcProbe = 'idle' | 'probing' | 'unavailable';
/** Where the connection stands, including the reason WebRTC handed the stream over to WebSocket. */
type TransportState =
  | { state: 'ws-connecting' }
  | { state: 'ws-live'; rtcProbe: RtcProbe }
  | { state: 'rtc-connecting'; fallback: boolean }
  | { state: 'rtc-live'; fallback: boolean }
  | { state: 'rtc-fallback-ws'; reason: string }
  | { state: 'rtc-failed'; reason: string };
/** Reads the transport the link asked for; anything missing or unknown means WebSocket first with a WebRTC upgrade. */
function parseTransport(value: string | null): TransportMode {
  return value === 'ws' || value === 'rtc' || value === 'rtc-only' ? value : 'auto';
}
const transportParam = new URLSearchParams(location.hash.slice(1)).get('transport');
const transportMode: TransportMode = parseTransport(transportParam);
/** True when the link is allowed WebRTC and a WebSocket fallback behind it. */
const rtcFallback = transportMode === 'rtc';
let transport: TransportState = { state: 'ws-connecting' };
/** The credential the link carries: an owner session, or a scoped watch or control grant. */
type Access = 'owner' | 'watch' | 'control';
interface EmbeddedStream {
  url: string;
  token?: string;
  scope: Access;
  onReady?: (replace: (token: string, scope: Access) => void) => void;
}
const embeddedStream = (window as any).__RELAY_EMBED__ as EmbeddedStream | undefined;
const SESSION_KEY = 'relay.session';
let accessToken = '', access: Access = 'owner', pendingJoin = '', startupError = '', redeeming = '', credentialGeneration = 0;
const trustedPage = Boolean(embeddedStream) || location.protocol === 'https:' || isLoopback(location.hostname);
function loadSession(): { token: string; scope: Access } | null {
  if (embeddedStream || !trustedPage) return null;
  try {
    const raw = (globalThis as any).sessionStorage?.getItem(SESSION_KEY);
    if (!raw) return null;
    const parsed = JSON.parse(raw);
    if (!parsed || !validToken(parsed.token)) return null;
    if (parsed.scope !== 'owner' && parsed.scope !== 'watch' && parsed.scope !== 'control') return null;
    return { token: parsed.token, scope: parsed.scope };
  } catch {
    return null;
  }
}
function saveSession(token: string, scope: Access) {
  if (embeddedStream || !trustedPage) return;
  try { (globalThis as any).sessionStorage?.setItem(SESSION_KEY, JSON.stringify({ token, scope })); } catch {}
}
function clearSession() {
  if (embeddedStream) return;
  try { (globalThis as any).sessionStorage?.removeItem(SESSION_KEY); } catch {}
}
/** Parses a pasted viewer URL, #join=/#token= fragment, or raw 64-character hex credential. */
function parseAccessScope(value: string | null): Access {
  return value === 'watch' ? 'watch' : value === 'control' ? 'control' : 'owner';
}
function parseCredentialInput(raw: string):
  | { kind: 'empty' | 'invalid' }
  | { kind: 'join'; secret: string }
  | { kind: 'token'; secret: string; scope: Access } {
  const value = raw.trim();
  if (!value) return { kind: 'empty' };
  if (validToken(value)) return { kind: 'token', secret: value, scope: 'owner' };
  let fragment = '';
  const hashIndex = value.indexOf('#');
  if (hashIndex >= 0) fragment = value.slice(hashIndex + 1);
  else if (value.startsWith('join=') || value.startsWith('token=')) fragment = value;
  if (fragment) {
    const params = new URLSearchParams(fragment);
    const join = params.get('join');
    if (join !== null) return validToken(join) ? { kind: 'join', secret: join } : { kind: 'invalid' };
    const token = params.get('token');
    if (token !== null) return validToken(token) ? { kind: 'token', secret: token, scope: parseAccessScope(params.get('scope')) } : { kind: 'invalid' };
  }
  return { kind: 'invalid' };
}
if (embeddedStream) {
  access = parseAccessScope(embeddedStream.scope);
  if (validToken(embeddedStream.token ?? '')) accessToken = embeddedStream.token!;
} else {
  const params = new URLSearchParams(location.hash.slice(1));
  const fragmentJoin = params.get('join');
  const fragmentToken = params.get('token');
  if (fragmentJoin !== null || fragmentToken !== null) {
    history.replaceState(null, '', location.pathname + location.search);
  }
  if (fragmentJoin !== null && validToken(fragmentJoin) && trustedPage) {
    clearSession();
    pendingJoin = fragmentJoin;
  } else if (fragmentJoin === null && fragmentToken !== null && validToken(fragmentToken) && trustedPage) {
    clearSession();
    access = parseAccessScope(params.get('scope'));
    accessToken = (document.querySelector('#access-token') as HTMLInputElement).value = fragmentToken;
    saveSession(fragmentToken, access);
  } else {
    const saved = loadSession();
    if (saved) {
      accessToken = saved.token;
      access = saved.scope;
    } else if (fragmentJoin !== null) {
      startupError = 'Use a valid viewer link over HTTPS or a localhost tunnel';
    }
  }
}
let cursorAvailable = false, cursorHotX = 0, cursorHotY = 0, pointerPosition: any;
/** A box in client coordinates: the canvas, or the video content inside its letterbox. */
type Box = { left: number; top: number; width: number; height: number };
let canvasBox: Box | undefined;
/** Measures the canvas box once per layout change and reuses it until the layout moves it, and never caches an empty box. */
function measureCanvasBox(): Box {
  if (canvasBox) return canvasBox;
  const box = canvas.getBoundingClientRect();
  if (box.width > 0 && box.height > 0) canvasBox = box;
  return box;
}
/** Forgets the measured canvas box after anything that can move or resize the canvas. */
function canvasMoved() {
  canvasBox = undefined;
}
/** Shows the surface carrying the stream, and forgets the canvas box measured for the layout that preceded it. */
function showSurface(surface: 'canvas' | 'video') {
  canvas.hidden = surface !== 'canvas';
  video.hidden = surface !== 'video';
  canvasMoved();
}
/** The box the stream is drawn in, with the stream size that fills it. */
function surfaceBox(): [Box, number, number] {
  return isRtcActive() ? videoRect() : [measureCanvasBox(), canvas.width, canvas.height];
}
/** Writes a style property only when it changed, so a pointer move that lands on the same spot does no style work. */
function setStyle(element: HTMLElement, property: 'cursor' | 'width' | 'height' | 'left' | 'top', value: string) {
  if (element.style[property] === value) return;
  element.style[property] = value;
}
/** Sizes and places the cursor layer over the box the stream is drawn in. */
function paintCursor(box: Box, w: number, h: number) {
  const pointer = cursorAvailable && ready ? 'none' : 'default';
  setStyle(canvas, 'cursor', isRtcActive() ? 'default' : pointer);
  setStyle(video, 'cursor', isRtcActive() ? pointer : 'default');
  const p = pointerPosition;
  cursor.hidden = !cursorAvailable || !ready || !p || p.pointerType === 'touch' || !(w > 0) || !(h > 0) ||
    p.clientX < box.left || p.clientX >= box.left + box.width || p.clientY < box.top || p.clientY >= box.top + box.height;
  if (cursor.hidden) return;
  const sx = box.width / w, sy = box.height / h;
  setStyle(cursor, 'width', `${cursor.width * sx}px`);
  setStyle(cursor, 'height', `${cursor.height * sy}px`);
  setStyle(cursor, 'left', `${p.clientX - cursorHotX * sx}px`);
  setStyle(cursor, 'top', `${p.clientY - cursorHotY * sy}px`);
}
/** Projects the remote cursor onto whichever surface shows the stream, so it lands on the same spot over WebRTC and on the canvas. */
function renderCursor() {
  paintCursor(...surfaceBox());
}
function receiveCursor({ generation: gen, width, height, hotX, hotY, pixels }: Extract<Message, { type: 'cursor' }>) {
  if (!gen || gen !== currentGeneration()) throw new Error('Invalid cursor envelope');
  cursorAvailable = width > 0;
  cursorHotX = hotX; cursorHotY = hotY;
  cursor.width = width || 1; cursor.height = height || 1;
  if (cursorAvailable) cursorContext.putImageData(new ImageData(pixels as Uint8ClampedArray<ArrayBuffer>, width, height), 0, 0);
  renderCursor();
}
const stats = ((window as any).nativeStats = {
  received: 0, drawn: 0, superseded: 0, holdMs: 0, bytes: 0, decodeerrors: 0, outstanding: 0, pendingBytes: 0, pendingHighWater: 0,
});
let reconnectMode: 'automatic' | 'grant-ended' = 'automatic';
let socket: WebSocket, decoder: VideoDecoder, retryTimer: any, deadline: any, frameHandle = 0, drawnThisFrame = false, transportBroken = false;
let pendingTimerSeq: number | undefined, pendingTimerGen: number | undefined;
let generation = 0, sequence = 0, lastTimestamp = -1, ready = false, retry = 0, epoch = 0, takeRequested = false;
let backlogSince: number | null = null, lastCatchUp = -Infinity;
/** How far back the smallest arrival-minus-capture offset is searched, in ms. */
const CLOCK_WINDOW_MS = 5000;
/** How far back arrival delays are measured to size the hold, in ms. */
const JITTER_WINDOW_MS = 2000;
/** Share of recent arrivals the hold must cover. */
const JITTER_QUANTILE = 0.95;
/** Longest hold in ms; a longer hold smooths more but delays what the user sees after typing. */
const MAX_HOLD_MS = 100;
/** Milliseconds the hold shrinks per millisecond that passes. */
const HOLD_DECAY = 0.05;
/** Change in the offset, in ms, that restarts the clock. */
const CLOCK_JUMP_MS = 500;
type Sample = { time: number; offset: number; late: number };
let samples: Sample[] = [], lows: Sample[] = [], holdMs = 0;
let lastPresentAt = -1, rafIntervalMs = 0, lastCaptureTimestamp = -1, captureIntervalMs = 0;
let buttons = 0, modifiers = 0, x = 0, y = 0, viewOnly = access === 'watch', capsLock = false,
  metaAsCtrl = stored('relay.metaCtrl') === null ? macos() : stored('relay.metaCtrl') === '1';
const pending = new Map(), decoded: any[] = [], held = new Set<number>(), latched = new Map<number, Element>();
const clamp = (value: number, low: number, high: number) => Math.max(low, Math.min(high, value));

const setStatus = (message: string) => setText(status, message);

function liveLabel() {
  return viewOnly ? 'Live · view only' : 'Live · you have control';
}
function macos(): boolean {
  const platform = (globalThis as any).navigator?.userAgentData?.platform || (globalThis as any).navigator?.platform || '';
  return platform === 'macOS' || platform === 'MacIntel';
}
const SWAP_META_CONTROL: Record<number, number> = { 224: 227, 227: 224, 228: 231, 231: 228 };
function mapKey(code: number): number {
  return metaAsCtrl ? SWAP_META_CONTROL[code] ?? code : code;
}

function setModifier(code: number, down: boolean) {
  if (code < 224 || code > 231) return;
  modifiers = down ? modifiers | 1 << (code - 224) : modifiers & ~(1 << (code - 224));
}
function syncCaps(event: KeyboardEvent) {
  if (viewOnly) return;
  const local = event.getModifierState('CapsLock');
  if (local === capsLock) return;
  if (sendInput({ type: 'keyDown', key: keys.CapsLock }) && sendInput({ type: 'keyUp', key: keys.CapsLock })) capsLock = local;
}
function clearLatched() {
  for (const button of latched.values()) button.setAttribute('aria-pressed', 'false');
  latched.clear();
}
function releaseLatched() {
  for (const code of latched.keys()) releaseKey(code);
  clearLatched();
}
const authHeaders = () => accessToken ? { Authorization: `Bearer ${accessToken}` } : {};
type ClipboardSync =
  | { state: 'idle' }
  | { state: 'awaiting-copy'; generation: number; result: Promise<boolean>; resolve: (changed: boolean) => void; timer: ReturnType<typeof setTimeout> }
  | { state: 'pulling'; id: number; manual: boolean }
  | { state: 'remote-pending-local'; remoteText: string | null; blurredSince: boolean };
type PasteState =
  | { state: 'idle' }
  | { state: 'capturing'; id: number; key: number; buttons: number; modifiers: number; synthesizedMod: number | null; revision: number; queue: InputEvent[]; timer: ReturnType<typeof setTimeout> }
  | { state: 'uploading'; id: number; key: number; buttons: number; modifiers: number; synthesizedMod: number | null; queue: InputEvent[] };
type ActivePaste = Exclude<PasteState, { state: 'idle' }>;
type CapturingPaste = Extract<PasteState, { state: 'capturing' }>;
let paste: PasteState = { state: 'idle' }, clipboardAvailable = false;
let focusingSink = false, pasteId = 0;
const MAX_PASTE_INPUT = 256;
const COPY_OBSERVATION_MS = 500;
const PASTE_CAPTURE_MS = 80;
const READ_TEXT_TIMEOUT_MS = 1000;
let clipboard: ClipboardSync = { state: 'idle' };
let lastSyncedText: string | null = null;
let lastHostText: string | null = null;
let clipboardEpoch = 0, clipboardRevision = 0, clipboardPullId = 0;
let hostWriteChain: Promise<void> = Promise.resolve();
let hostWriteToken = 0, completedHostWriteToken = 0;
function settleAwaitingCopy(changed: boolean) {
  if (clipboard.state !== 'awaiting-copy') return;
  clearTimeout(clipboard.timer);
  clipboard.resolve(changed);
  clipboard = { state: 'idle' };
}
/** True while this page may sync the host clipboard: the owner, and controlling rather than viewing. */
function clipboardSyncAllowed(): boolean {
  return access === 'owner' && !viewOnly;
}
/** True while a host clipboard write may run now; automatic writes also need focus and the Clipboard API. */
function clipboardWriteAllowed(manual: boolean): boolean {
  return clipboardSyncAllowed() && Boolean((globalThis as any).navigator?.clipboard?.writeText) && (manual || document.hasFocus());
}
/** Drops every queued or in-flight clipboard sync by advancing the epoch, so nothing from before a control or access change can replay. */
function resetClipboardSync() {
  clipboardEpoch++;
  settleAwaitingCopy(false);
  clipboard = { state: 'idle' };
}
function shouldUploadLocalPaste(localText: string): boolean {
  if (!localText) return false;
  switch (clipboard.state) {
    case 'idle':
    case 'awaiting-copy':
      return true;
    case 'pulling':
      return false;
    case 'remote-pending-local':
      return clipboard.blurredSince || (lastHostText !== null && localText !== lastHostText);
  }
}
async function readRemoteClipboard(): Promise<string | null> {
  const response = await fetch('/clipboard', { cache: 'no-store', redirect: 'error', headers: authHeaders(), signal: AbortSignal.timeout(5000) });
  const data = response.ok ? await response.json() : null;
  return typeof data?.text === 'string' ? data.text : null;
}
async function writeRemoteClipboard(local: string): Promise<boolean> {
  if (!clipboardSyncAllowed()) return false;
  const current = clipboardEpoch, previous = clipboard, pullId = clipboardPullId, revision = clipboardRevision;
  const text = local.replace(/\r\n/g, '\n');
  const response = await fetch('/clipboard', { method: 'POST', cache: 'no-store', redirect: 'error', headers: { ...authHeaders(), 'Content-Type': 'text/plain;charset=utf-8' }, body: text, signal: AbortSignal.timeout(5000) });
  if (!response.ok || current !== clipboardEpoch) return false;
  if (pullId === clipboardPullId && revision === clipboardRevision) {
    lastSyncedText = text;
    lastHostText = text;
    if (clipboard === previous && clipboard.state !== 'awaiting-copy') clipboard = { state: 'idle' };
  }
  return true;
}
function writeHostClipboard(text: string, manual = false): Promise<void> {
  const token = ++hostWriteToken, currentEpoch = clipboardEpoch, pending = clipboard;
  const write = async () => {
    if (currentEpoch !== clipboardEpoch || clipboard !== pending || !clipboardWriteAllowed(manual)) throw new Error('superseded');
    await navigator.clipboard.writeText(text);
  };
  const result = (token === completedHostWriteToken + 1 ? write() : hostWriteChain.then(write)).finally(() => {
    completedHostWriteToken = token;
  });
  hostWriteChain = result.catch(() => {});
  return result;
}
async function pullRemoteClipboard(manual = false): Promise<void> {
  if (!clipboardSyncAllowed()) return;
  settleAwaitingCopy(!manual);
  const pullId = ++clipboardPullId, currentEpoch = clipboardEpoch;
  clipboard = { state: 'pulling', id: pullId, manual };
  const isCurrent = () => currentEpoch === clipboardEpoch && clipboard.state === 'pulling' && clipboard.id === pullId;
  let text: string | null = null;
  try {
    text = await readRemoteClipboard();
    if (!isCurrent()) {
      if (manual) throw new Error('superseded');
      return;
    }
    if (!manual && !document.hasFocus()) {
      clipboard = { state: 'remote-pending-local', remoteText: text || null, blurredSince: true };
      return;
    }
    if (text === null) throw new Error('unavailable');
    if (!manual && (text === '' || text === lastSyncedText)) {
      clipboard = { state: 'idle' };
      return;
    }
    await writeHostClipboard(text, manual);
    if (!isCurrent()) {
      if (manual) throw new Error('superseded');
      return;
    }
    lastSyncedText = lastHostText = text;
    clipboard = { state: 'idle' };
  } catch (error) {
    if (isCurrent()) clipboard = { state: 'remote-pending-local', remoteText: text || null, blurredSince: !document.hasFocus() };
    throw error;
  }
}
function remoteClipboardChanged(gen: number) {
  const active = currentGeneration();
  if (!active || gen !== active || !clipboardSyncAllowed()) return;
  clipboardRevision++;
  settleAwaitingCopy(true);
  if (clipboardWriteAllowed(false)) pullRemoteClipboard().catch(() => {});
  else clipboard = { state: 'remote-pending-local', remoteText: null, blurredSince: !document.hasFocus() };
}
function retryPendingRemoteCopy() {
  if (clipboard.state !== 'remote-pending-local' || !clipboardWriteAllowed(false) || clipboard.blurredSince || !clipboard.remoteText) return;
  const pending = clipboard, text = clipboard.remoteText, currentEpoch = clipboardEpoch;
  writeHostClipboard(text).then(() => {
    if (currentEpoch !== clipboardEpoch || clipboard !== pending) return;
    lastSyncedText = lastHostText = text;
    clipboard = { state: 'idle' };
  }, () => {});
}
function expectRemoteCopy() {
  if (!clipboardSyncAllowed()) return;
  if (clipboard.state === 'awaiting-copy') {
    clearTimeout(clipboard.timer);
    const intent = clipboard, generation = ++intent.generation;
    intent.timer = setTimeout(() => {
      if (clipboard === intent && intent.generation === generation) settleAwaitingCopy(false);
    }, COPY_OBSERVATION_MS);
  } else if (clipboard.state === 'idle') {
    let resolve!: (changed: boolean) => void;
    const result = new Promise<boolean>((done) => { resolve = done; });
    clipboard = { state: 'awaiting-copy', generation: 1, result, resolve, timer: setTimeout(() => settleAwaitingCopy(false), COPY_OBSERVATION_MS) };
  }
}
function focusSink() {
  if (!clipboardSink) return;
  focusingSink = true;
  clipboardSink.value = '';
  clipboardSink.focus?.({ preventScroll: true });
  focusingSink = false;
}
function restoreCanvasFocus(focusCanvas = true) {
  if (!clipboardSink) return;
  clipboardSink.value = '';
  if (!focusCanvas || document.activeElement !== clipboardSink) return;
  focusingSink = true;
  (isRtcActive() ? video : canvas).focus?.({ preventScroll: true });
  focusingSink = false;
}
function finishPaste(current: ActivePaste, replay: boolean) {
  if (paste !== current) return;
  if (current.state === 'capturing') clearTimeout(current.timer);
  restoreCanvasFocus();
  paste = { state: 'idle' };
  if (!inputOpen() || viewOnly) return;
  if (replay) {
    const { key, buttons, modifiers, synthesizedMod } = current;
    const sendKey = (type: 'keyDown' | 'keyUp', code: number, mods = modifiers) => transmit({ type, key: code, buttons, modifiers: mods });
    if (synthesizedMod !== null) sendKey('keyDown', synthesizedMod);
    sendKey('keyDown', key);
    sendKey('keyUp', key);
    if (synthesizedMod !== null) sendKey('keyUp', synthesizedMod, modifiers & ~(1 << (synthesizedMod - 224)));
  }
  for (const record of current.queue) transmit(record);
  if (!replay) setStatus('Could not send the clipboard');
}
function isPasteShortcut(e: KeyboardEvent): boolean {
  return e.code === 'KeyV' && !e.altKey && (e.ctrlKey || e.metaKey);
}
function pasteModifierFor(e: KeyboardEvent): number {
  return mapKey(e.metaKey ? keys.MetaLeft : keys.ControlLeft);
}
function holdBackPaste(e: KeyboardEvent, key: number): boolean {
  if (!inputOpen() || viewOnly || !clipboardAvailable || paste.state !== 'idle' || !isPasteShortcut(e)) return false;
  syncCaps(e);
  const modCode = pasteModifierFor(e);
  const modHeld = held.has(modCode) || held.has(modCode + 4) || latched.has(modCode) || latched.has(modCode + 4);
  const synthesizedMod = modHeld ? null : modCode;
  const pasteModifiers = synthesizedMod === null ? modifiers : modifiers | (1 << (synthesizedMod - 224));
  focusSink();
  const capturing: CapturingPaste = {
    state: 'capturing', id: ++pasteId, key, buttons, modifiers: pasteModifiers, synthesizedMod, revision: clipboardRevision, queue: [],
    timer: setTimeout(() => fallbackCapturePaste(capturing), PASTE_CAPTURE_MS),
  };
  paste = capturing;
  releaseLatched();
  return true;
}
function beginPasteUpload({ id, key, buttons, modifiers, synthesizedMod, queue }: CapturingPaste) {
  return paste = { state: 'uploading', id, key, buttons, modifiers, synthesizedMod, queue };
}
async function fallbackCapturePaste(current: CapturingPaste) {
  if (paste !== current) return;
  restoreCanvasFocus();
  if (typeof navigator.clipboard?.readText !== 'function') {
    commitCapturedPaste(current, '', current.revision);
    return;
  }
  const uploading = beginPasteUpload(current);
  let timer: ReturnType<typeof setTimeout> | undefined, text = '';
  try {
    text = await Promise.race([
      navigator.clipboard.readText(),
      new Promise<string>((resolve) => { timer = setTimeout(() => resolve(''), READ_TEXT_TIMEOUT_MS); }),
    ]);
  } catch {
    text = '';
  } finally {
    clearTimeout(timer);
  }
  commitCapturedPaste(uploading, text || '', current.revision);
}
function commitCapturedPaste(current: ActivePaste, localText: string, revision: number) {
  if (paste !== current) return;
  const uploading = current.state === 'capturing' ? beginPasteUpload(current) : current;
  const intent = clipboard.state === 'awaiting-copy' ? clipboard : null;
  const proceed = () => {
    if (paste !== uploading) return;
    if (revision !== clipboardRevision || !shouldUploadLocalPaste(localText)) {
      finishPaste(uploading, true);
      return;
    }
    writeRemoteClipboard(localText).then((ok) => finishPaste(uploading, ok), () => finishPaste(uploading, false));
  };
  if (intent) intent.result.then((changed) => {
    if (paste !== uploading) return;
    if (changed) finishPaste(uploading, true);
    else proceed();
  });
  else proceed();
}
document.addEventListener('paste', (e) => {
  if (paste.state !== 'capturing') return;
  const current = paste;
  clearTimeout(current.timer);
  e.preventDefault();
  restoreCanvasFocus();
  const text = e.clipboardData?.getData('text/plain') ?? '';
  commitCapturedPaste(current, text, current.revision);
});

/** True while the transport carrying the stream can take input. */
function inputOpen(): boolean {
  return isRtcActive() ? channel?.readyState === 'open' : ready && socket?.readyState === WebSocket.OPEN;
}
/** Sends one input record, with its button and modifier masks set, on the transport carrying the stream. */
function transmit(record: InputEvent) {
  if (isRtcActive()) channel!.send(encodeInputRecord(record) as Uint8Array<ArrayBuffer>);
  else socket.send(encodeInput(record, generation, 0));
}
function sendInput(event: InputEvent): boolean {
  if (!inputOpen() || (viewOnly && event.type !== 'releaseAll')) return false;
  const record: InputEvent = { ...event, buttons, modifiers };
  if (paste.state === 'idle') transmit(record);
  else if (paste.queue.length < MAX_PASTE_INPUT) paste.queue.push(record);
  else { release(); setStatus('Paste cancelled · too much input queued'); return false; }
  return true;
}
function holdKey(code: number): boolean {
  setModifier(code, true);
  if (sendInput({ type: 'keyDown', key: code })) return true;
  setModifier(code, false);
  return false;
}
function releaseKey(code: number) {
  setModifier(code, false);
  sendInput({ type: 'keyUp', key: code });
}
function dropLatch(code: number): boolean {
  const button = latched.get(code);
  if (!button) return false;
  latched.delete(code);
  button.setAttribute('aria-pressed', 'false');
  releaseKey(code);
  return true;
}
function release() {
  if (paste.state === 'capturing') clearTimeout(paste.timer);
  restoreCanvasFocus(false);
  clipboardEpoch++;
  lastSyncedText = null;
  settleAwaitingCopy(false);
  if (clipboard.state === 'pulling') clipboard = { state: 'remote-pending-local', remoteText: null, blurredSince: true };
  else if (clipboard.state === 'remote-pending-local') clipboard = { ...clipboard, blurredSince: true };
  paste = { state: 'idle' };
  buttons = modifiers = 0;
  if (ready) sendInput({ type: 'releaseAll' });
  held.clear();
  clearLatched();
}
function reset() {
  release();
  ready = false;
  cursorAvailable = false;
  cursor.width = cursor.height = 1;
  renderCursor();
  clearDeadline();
  cancelAnimationFrame(frameHandle);
  frameHandle = 0;
  drawnThisFrame = false;
  backlogSince = null;
  lastCatchUp = -Infinity;
  samples = []; lows = []; holdMs = stats.holdMs = 0;
  lastPresentAt = -1; rafIntervalMs = 0;
  lastCaptureTimestamp = -1; captureIntervalMs = 0;
  pending.clear();
  for (const item of decoded) item.frame.close();
  decoded.length = 0;
  stats.outstanding = 0;
  stats.pendingBytes = 0;
  generation = 0;
  capsLock = false;
  sequence = 0;
  lastTimestamp = -1;
  if (decoder && decoder.state !== 'closed') decoder.close();
  decoder = undefined as any;
}
function fail(message: string) {
  stats.decodeerrors++;
  setStatus(message);
  const old = socket;
  reset();
  if (old && old.readyState < WebSocket.CLOSING) old.close();
}
/** Cancels the shared decode deadline and forgets the pending frame it watched. */
function clearDeadline() {
  pendingTimerSeq = undefined;
  pendingTimerGen = undefined;
  clearTimeout(deadline);
}
/**
 * Arms the decode deadline for the oldest pending frame while video is active. While video is suspended or resuming it
 * leaves the deadline alone, so a stale frame can neither end the stream nor cancel the resume watchdog. Frames that
 * leave the oldest pending frame in the same generation keep the timer it already has.
 */
function watchPending(current: number) {
  if (audio.video.state !== 'active') return;
  const oldest = pending.values().next().value as any;
  if (!oldest) {
    if (pendingTimerSeq !== undefined) clearDeadline();
    return;
  }
  if (pendingTimerSeq === oldest.seq && pendingTimerGen === generation) return;
  clearDeadline();
  pendingTimerSeq = oldest.seq;
  pendingTimerGen = generation;
  deadline = setTimeout(() => {
    if (current === epoch && audio.video.state === 'active') fail('Decoder timed out; reconnecting');
  }, Math.max(0, oldest.arrived + 5000 - performance.now()));
}
/**
 * Returns the smallest recent arrival-minus-capture offset, the base the frame is timed against, and sets the hold
 * to a high percentile of how much later frames arrive, capped at MAX_HOLD_MS. An offset jump above CLOCK_JUMP_MS
 * (idle desktop or a long outage) restarts the clock and the hold.
 */
function observeArrival(timestamp: number, arrivedMs: number): number {
  const offset = arrivedMs - timestamp / 1000, last = samples.at(-1);
  if (last && Math.abs(offset - last.offset) > CLOCK_JUMP_MS) { samples = []; lows = []; holdMs = 0; }
  if (timestamp > 0 && lastCaptureTimestamp > 0) {
    const captureDt = (timestamp - lastCaptureTimestamp) / 1000;
    if (captureDt > 0.5 && captureDt <= 100) {
      captureIntervalMs = captureIntervalMs ? captureIntervalMs * 0.8 + captureDt * 0.2 : captureDt;
    }
  }
  if (timestamp > 0) lastCaptureTimestamp = timestamp;
  const previous = samples.at(-1)?.time ?? arrivedMs, sample = { time: arrivedMs, offset, late: 0 };
  samples.push(sample);
  while (lows.length && lows[lows.length - 1].offset >= offset) lows.pop();
  lows.push(sample);
  while (samples[0].time < arrivedMs - CLOCK_WINDOW_MS) {
    if (lows[0] === samples[0]) lows.shift();
    samples.shift();
  }
  const base = lows[0].offset, recent: number[] = [];
  sample.late = offset - base;
  for (let i = samples.length - 1; i >= 0 && samples[i].time >= arrivedMs - JITTER_WINDOW_MS; i--) recent.push(samples[i].late);
  recent.sort((a, b) => a - b);
  const target = Math.min(MAX_HOLD_MS, recent[Math.floor(JITTER_QUANTILE * (recent.length - 1))]);
  holdMs = target >= holdMs ? target : Math.max(target, holdMs - (arrivedMs - previous) * HOLD_DECAY);
  stats.holdMs = holdMs;
  return base;
}
/** A frame is due once its capture time on the clock it arrived under, plus the current hold, has passed; 1e-6 ms absorbs float rounding. */
function isDue(item: any, now: number): boolean {
  return item.timestamp / 1000 + item.base + holdMs <= now + 1e-6;
}
function dueCount(now: number): number {
  let count = 0;
  while (count < decoded.length && isDue(decoded[count], now)) count++;
  return count;
}
function schedulePresent() {
  if (!frameHandle) frameHandle = requestAnimationFrame(present);
}
function ackFrame(item: any): boolean {
  try {
    if (socket?.readyState !== WebSocket.OPEN) throw new Error('Connection closed before ACK');
    socket.send(encodeAck(item.gen, item.seq, performance.now() - item.arrived));
    return true;
  } catch (error: any) {
    fail(`ACK failed: ${error.message}`);
    return false;
  }
}
function retireDecoded() {
  if (transportBroken || socket?.readyState !== WebSocket.OPEN) return;
  for (const item of decoded) if (!ackFrame(item)) break;
}
function draw(item: any): boolean {
  try {
    if (item.gen !== generation) throw new Error('Stale decoded frame');
    ctx.drawImage(item.frame, 0, 0, canvas.width, canvas.height);
  } catch (error: any) {
    item.frame.close();
    fail(`Draw failed: ${error.message}`);
    return false;
  }
  item.frame.close();
  stats.drawn++;
  const wasReady = ready;
  ready = true;
  if (!wasReady) renderCursor();
  retry = 0;
  setStatus(liveLabel());
  drawnThisFrame = true;
  return ackFrame(item);
}
type Phase = 'idle' | 'backlog' | 'catchUp' | 'overrun';
/**
 * Decides what the presenter does this refresh: nothing, wait out a backlog, drop one frame, or drop down to two.
 * `draws` is 1 when this refresh will draw a frame, so a queue of three that the draw brings to two is idle.
 */
function presenterPhase(due: number, draws: number, backlogMs: number, sinceCatchUpMs: number, headOverstayMs: number): Phase {
  if (due <= 2) return 'idle';
  if (due > 12 || headOverstayMs > 200) return 'overrun';
  if (due - draws <= 2) return 'idle';
  return backlogMs < 500 || sinceCatchUpMs < 250 ? 'backlog' : 'catchUp';
}
function trimDecoded(now: number, draws = 0): boolean {
  let due = dueCount(now);
  const phase = presenterPhase(
    due, draws, now - (backlogSince ?? now), now - lastCatchUp, decoded.length ? now - decoded[0].arrived - holdMs : 0,
  );
  if (phase === 'idle') {
    backlogSince = null;
    return true;
  }
  backlogSince ??= now;
  if (phase === 'backlog') return true;
  do {
    const dropped = decoded.shift();
    dropped.frame.close();
    stats.superseded++;
    due--;
    if (!ackFrame(dropped)) return false;
  } while (phase === 'overrun' && due > 2);
  if (due <= 2) backlogSince = null;
  if (phase === 'catchUp') lastCatchUp = now;
  return true;
}
function presentDecoded(item: any): boolean {
  const now = performance.now(), immediate = !decoded.length && !drawnThisFrame && !oversampled();
  decoded.push(item);
  if (!trimDecoded(now)) return false;
  if (immediate && isDue(decoded[0], now) && !draw(decoded.shift())) return false;
  schedulePresent();
  return true;
}
/** True when stream capture cadence exceeds the browser's measured display refresh rate. */
function oversampled(): boolean {
  return rafIntervalMs > 0 && captureIntervalMs > 0 && captureIntervalMs < rafIntervalMs * 0.85;
}
function present() {
  frameHandle = 0;
  drawnThisFrame = false;
  const now = performance.now();
  if (lastPresentAt >= 0) {
    const rafDt = now - lastPresentAt;
    if (rafDt >= 3 && rafDt <= 50) {
      rafIntervalMs = rafIntervalMs ? rafIntervalMs * 0.8 + rafDt * 0.2 : rafDt;
    }
  }
  lastPresentAt = now;
  if (oversampled()) {
    let due = dueCount(now);
    while (due > 1) {
      const dropped = decoded.shift();
      dropped.frame.close();
      stats.superseded++;
      due--;
      if (!ackFrame(dropped)) return;
    }
    backlogSince = null;
  } else if (!trimDecoded(now, 1)) return;
  let drew = false;
  if (decoded.length && isDue(decoded[0], now)) {
    if (!draw(decoded.shift())) return;
    drew = true;
  }
  if (drew || decoded.length) schedulePresent();
}
/** Fields `__relayRtcStats` copies from the inbound-rtp video report. */
const RTC_STAT_FIELDS = ['framesDecoded', 'framesDropped', 'framesReceived', 'packetsLost', 'nackCount', 'pliCount', 'jitter', 'totalDecodeTime',
  'frameWidth', 'frameHeight', 'framesPerSecond', 'jitterBufferDelay', 'jitterBufferEmittedCount'];
/** How long a live WebRTC link may stay disconnected before the viewer gives up on it, in ms. */
const RTC_GRACE_MS = 4000;
let pc: RTCPeerConnection | undefined, channel: RTCDataChannel | undefined, eventsChannel: RTCDataChannel | undefined,
  rtcSession: string | undefined, rtcGraceTimer: any;
/** Inbound bytes and decoded frames at the last HUD sample, and the peer connection a sample is in flight for. */
let rtcReceived: number | undefined, rtcDecoded: number | undefined, rtcSamplingPeer: RTCPeerConnection | undefined, videoFrameHandle = 0, rtcWidth = 0, rtcHeight = 0;
/** What the engine reports about WebRTC: whether it is available, and the STUN and TURN servers it wants used. */
type RtcConfig = { enabled: boolean; iceServers?: RTCIceServer[] };
/** How long the background WebRTC upgrade may take before the viewer keeps the WebSocket stream, in ms. */
const RTC_PROBE_TIMEOUT_MS = 8000;
/** How often a frame is acknowledged on an events channel that cannot wait for a presented video frame, in ms. */
const RTC_ACK_INTERVAL_MS = 16;
/** The latest frame the engine reported on an RTC events channel, waiting for an acknowledgement. */
type FrameMark = { generation: number; sequence: number; arrived: number };
/** One WebRTC events channel: the frame marks, cursor images, and clipboard notices the engine pushes beside the media. */
type RtcEvents = {
  channel: RTCDataChannel; live: boolean; generation: number; cursor?: Extract<Message, { type: 'cursor' }>;
  clipboard: boolean; mark?: FrameMark; scheduled: boolean; audioState?: Extract<Message, { type: 'audioState' }>;
};
/** A background WebRTC attempt that runs beside the WebSocket stream until its video is ready to take over. */
type RtcProbeSession = {
  pc?: RTCPeerConnection; input?: RTCDataChannel; events?: RtcEvents; audioTransceiver?: RTCRtpTransceiver; session?: string; timer: any;
  connected: boolean; presenting: boolean; attached: boolean; done: boolean;
};
let liveEvents: RtcEvents | undefined, probe: RtcProbeSession | undefined;
/** Set once the page tried the background upgrade, so a flaky engine is not probed again on every reconnect. */
let probeAttempted = false;
/** True once the engine's capabilities say it serves WebRTC. */
let rtcOffered = false;
/** Set once WebRTC handed the stream to WebSocket, so later reconnects never try WebRTC again. */
let fellBackToWs = false;
let fellBackToReason = '';
/** Why the last background upgrade ended, for the transport snapshot. */
let probeNote = '';

/** True while the browser draws and sends input over WebRTC rather than the WebSocket stream. */
function isRtcActive(): boolean {
  return transport.state === 'rtc-connecting' || transport.state === 'rtc-live';
}
/** The stream generation in use, which belongs to the RTC session once WebRTC carries the stream and to the WebSocket stream before that. */
function currentGeneration(): number {
  if (isRtcActive() && liveEvents) return liveEvents.generation || (audio.link === 'rtc' ? audio.host?.generation ?? 0 : 0);
  return generation || (audio.link === 'ws' ? audio.host?.generation ?? 0 : 0);
}
/** Reads the engine's WebRTC settings, or null when it does not serve them. */
async function rtcConfig(): Promise<RtcConfig | null> {
  const response = await fetch('/rtc/config', {
    cache: 'no-store', redirect: 'error', headers: authHeaders(), signal: AbortSignal.timeout(5000),
  });
  return response.ok ? await response.json() : null;
}
/** Reads the 20-byte frame metadata the engine sends on the events channel, which carries no frame payload. */
function parseFrameMark(data: ArrayBuffer): { generation: number; sequence: number } | null {
  if (data.byteLength !== HEADER_SIZE) return null;
  const view = new DataView(data);
  const generation = view.getUint32(8), sequence = view.getUint32(12);
  if (view.getUint32(0) !== MAGIC || view.getUint8(4) !== VERSION || view.getUint8(5) !== MESSAGE_TYPES.frame ||
      view.getUint32(16) !== 0 || !generation || !sequence) return null;
  return { generation, sequence };
}
/** Sends the pending frame acknowledgement on its events channel, with how long the viewer held the frame. */
function flushRtcAck(events: RtcEvents) {
  const mark = events.mark;
  if (!mark || events.channel.readyState !== 'open') return;
  try {
    events.channel.send(encodeAck(mark.generation, mark.sequence, performance.now() - mark.arrived) as Uint8Array<ArrayBuffer>);
  } catch (error) {}
}
/** Schedules one acknowledgement per presented frame, or one every RTC_ACK_INTERVAL_MS while the video cannot report presented frames. */
function scheduleRtcAck(events: RtcEvents) {
  if (events.scheduled) return;
  events.scheduled = true;
  if (events.live && !video.hidden && typeof (video as any).requestVideoFrameCallback === 'function') {
    (video as any).requestVideoFrameCallback(() => { events.scheduled = false; flushRtcAck(events); });
    return;
  }
  setTimeout(() => { events.scheduled = false; flushRtcAck(events); }, RTC_ACK_INTERVAL_MS);
}
/** Reads one message from an events channel, holding cursor and clipboard notices back until the session carries the stream. */
function receiveEvents(events: RtcEvents, data: ArrayBuffer) {
  const mark = parseFrameMark(data);
  if (mark) {
    events.generation = mark.generation;
    events.mark = { ...mark, arrived: performance.now() };
    scheduleRtcAck(events);
    if (events.live && audio.video.state === 'resuming') {
      dispatchAudio({ type: 'video-resumed' });
      setStatus(`${liveLabel()} · WebRTC`);
    }
    return;
  }
  let message: Message;
  try { message = parseMessage(data); } catch (error) { return; }
  if (message.type === 'audioState') {
    if (!events.generation) events.generation = message.generation;
    if (events.live) receiveAudioMessage(message, 'rtc');
    else events.audioState = message;
    return;
  }
  if (message.type === 'cursor') {
    if (!events.live) { events.cursor = message; return; }
    try { receiveCursor(message); } catch (error) {}
    return;
  }
  if (message.type !== 'clipboard') return;
  if (!events.live) { events.clipboard = true; return; }
  remoteClipboardChanged(message.generation);
}
/**
 * Builds a receive-only video peer connection with the engine's ICE servers and its channels for input and events. When the
 * viewer takes audio it also negotiates one Opus transceiver up front, `sendrecv` while controlling and `recvonly` when view
 * only, so the microphone later switches with `replaceTrack` and never renegotiates.
 */
function createPeer(config: RtcConfig, live: boolean): { peer: RTCPeerConnection; input: RTCDataChannel; events: RtcEvents; audioTransceiver?: RTCRtpTransceiver } {
  const peer = new RTCPeerConnection({ iceServers: config.iceServers ?? [] });
  const transceiver = peer.addTransceiver('video', { direction: 'recvonly' });
  const codecs = RTCRtpReceiver.getCapabilities?.('video')?.codecs;
  if (codecs && transceiver.setCodecPreferences) {
    const rank = (codec: RTCRtpCodec) => codec.mimeType.toLowerCase() !== 'video/h264' || !/packetization-mode=1/.test(codec.sdpFmtpLine ?? '') ? 2
      : /profile-level-id=42e01f/i.test(codec.sdpFmtpLine ?? '') ? 0 : 1;
    transceiver.setCodecPreferences([...codecs].sort((a, b) => rank(a) - rank(b)));
  }
  const receiver = transceiver.receiver as RTCRtpReceiver & { jitterBufferTarget?: number | null; playoutDelayHint?: number };
  if ('jitterBufferTarget' in receiver) receiver.jitterBufferTarget = 0;
  if ('playoutDelayHint' in receiver) receiver.playoutDelayHint = 0;
  const input = peer.createDataChannel('input', { ordered: true });
  input.binaryType = 'arraybuffer';
  const events: RtcEvents = { channel: peer.createDataChannel('events', { ordered: true }), live, generation: 0, clipboard: false, scheduled: false };
  events.channel.binaryType = 'arraybuffer';
  events.channel.onmessage = (e: MessageEvent) => { if (e.data instanceof ArrayBuffer) receiveEvents(events, e.data); };
  const audioTransceiver = streamAudio() ? peer.addTransceiver('audio', { direction: viewOnly ? 'recvonly' : 'sendrecv' }) : undefined;
  return { peer, input, events, audioTransceiver };
}
/** Asks for stereo Opus without in-band FEC on every Opus payload type in an offer, adding the fmtp line where one is missing. */
function opusOffer(sdp: string): string {
  const types = new Set([...sdp.matchAll(/^a=rtpmap:(\d+) opus\/48000\/2\r?$/gim)].map((match) => match[1]));
  if (!types.size) return sdp;
  const tuned = new Set<string>();
  const lines = sdp.split('\r\n').map((line) => {
    const fmtp = /^a=fmtp:(\d+) (.*)$/.exec(line);
    if (!fmtp || !types.has(fmtp[1])) return line;
    tuned.add(fmtp[1]);
    const params = fmtp[2].split(';').map((param) => param.trim()).filter((param) => param && !/^(useinbandfec|stereo)=/i.test(param));
    return `a=fmtp:${fmtp[1]} ${[...params, 'stereo=1'].join(';')}`;
  });
  return lines.flatMap((line) => {
    const rtpmap = /^a=rtpmap:(\d+) opus\/48000\/2$/i.exec(line);
    return rtpmap && !tuned.has(rtpmap[1]) ? [line, `a=fmtp:${rtpmap[1]} stereo=1`] : [line];
  }).join('\r\n');
}
/** Exchanges one non-trickle offer for the engine's answer and returns the URL of the session it created. */
async function negotiate(peer: RTCPeerConnection): Promise<string> {
  const offer = await peer.createOffer();
  await peer.setLocalDescription({ type: offer.type, sdp: opusOffer(offer.sdp ?? '') });
  await new Promise<void>((done) => {
    if (peer.iceGatheringState === 'complete') { done(); return; }
    const timer = setTimeout(done, 2000);
    peer.addEventListener('icegatheringstatechange', () => {
      if (peer.iceGatheringState !== 'complete') return;
      clearTimeout(timer);
      done();
    });
  });
  const answer = await fetch(viewOnly ? '/rtc?view=1' : '/rtc', {
    method: 'POST', cache: 'no-store', redirect: 'error', body: peer.localDescription!.sdp,
    headers: { 'content-type': 'application/sdp', ...authHeaders() }, signal: AbortSignal.timeout(10000),
  });
  if (!answer.ok) throw new Error((await answer.json().catch(() => null))?.error ?? `HTTP ${answer.status}`);
  const locationHeader = answer.headers.get('location');
  const session = locationHeader ? new URL(locationHeader, location.href).href : '/rtc/session';
  try {
    await peer.setRemoteDescription({ type: 'answer', sdp: await answer.text() });
  } catch (error) {
    void deleteRtc(session);
    throw error;
  }
  return session;
}
/** Watches the active peer connection, keeping the transport state honest and ending the session when it drops. */
function bindRtcSession(peer: RTCPeerConnection, fallback: boolean, owner: number) {
  peer.onconnectionstatechange = () => {
    if (owner !== epoch || pc !== peer) return;
    const state = peer.connectionState;
    if (state === 'connected') {
      clearTimeout(rtcGraceTimer);
      transport = { state: 'rtc-live', fallback };
      return;
    }
    if (state === 'failed') { failRtc(`connection ${state}`, fallback); return; }
    if (state !== 'disconnected') return;
    if (!ready) { failRtc(`connection ${state}`, fallback); return; }
    clearTimeout(rtcGraceTimer);
    rtcGraceTimer = setTimeout(() => {
      if (owner === epoch && pc === peer && peer.connectionState !== 'connected') failRtc(`connection ${peer.connectionState}`, fallback);
    }, RTC_GRACE_MS);
  };
}
/** Returns the displayed video content box inside its letterbox, with the stream width and height. */
function videoRect(): [{ left: number; top: number; width: number; height: number }, number, number] {
  const box = video.getBoundingClientRect(), w = video.videoWidth, h = video.videoHeight;
  const scale = w && h ? Math.min(box.width / w, box.height / h) : 0;
  return [{ left: box.left + (box.width - w * scale) / 2, top: box.top + (box.height - h * scale) / 2, width: w * scale, height: h * scale }, w, h];
}
/** True when the browser reports presented video frames, which is the drawn FPS the HUD shows over WebRTC. */
function presentsFrames(): boolean {
  return typeof (video as any).requestVideoFrameCallback === 'function';
}
/** Counts one presented video frame per composite and re-arms until WebRTC stops carrying the stream. */
function countPresentedFrames() {
  if (videoFrameHandle || video.hidden || !isRtcActive() || !presentsFrames()) return;
  videoFrameHandle = (video as any).requestVideoFrameCallback(() => {
    videoFrameHandle = 0;
    if (video.hidden || !isRtcActive()) return;
    stats.drawn++;
    countPresentedFrames();
  });
}
/** Cancels the presented-frame counter when the peer connection goes away. */
function stopPresentedFrames() {
  if (videoFrameHandle) (video as any).cancelVideoFrameCallback?.(videoFrameHandle);
  videoFrameHandle = 0;
}
/** Adds the bytes and frames the peer connection received since the last sample to the HUD counters. */
async function sampleRtc() {
  const peer = pc;
  if (!peer || rtcSamplingPeer === peer) return;
  rtcSamplingPeer = peer;
  try {
    const reports = await peer.getStats();
    if (pc !== peer) return;
    let received: number | undefined, decoded: number | undefined;
    reports.forEach((report: any) => {
      if (report.type !== 'inbound-rtp' || (report.kind ?? report.mediaType) !== 'video' || report.isRemote) return;
      if (Number.isFinite(report.bytesReceived)) received = report.bytesReceived;
      if (Number.isFinite(report.framesDecoded)) decoded = report.framesDecoded;
      if (report.frameWidth > 0 && report.frameHeight > 0) { rtcWidth = report.frameWidth; rtcHeight = report.frameHeight; }
    });
    if (received !== undefined) {
      if (rtcReceived !== undefined && received >= rtcReceived) stats.bytes += received - rtcReceived;
      rtcReceived = received;
    }
    if (!presentsFrames() && !video.paused && decoded !== undefined) {
      if (rtcDecoded !== undefined && decoded >= rtcDecoded) stats.drawn += decoded - rtcDecoded;
      rtcDecoded = decoded;
    }
  } catch (error) {
  } finally {
    if (rtcSamplingPeer === peer) rtcSamplingPeer = undefined;
  }
}
/** Ends the session on the engine so it stops encoding for a peer connection the viewer has dropped. */
function deleteRtc(session: string): Promise<void> {
  return fetch(session, { method: 'DELETE', cache: 'no-store', redirect: 'error', keepalive: true, headers: authHeaders() }).then(() => {}, () => {});
}
/** Closes the peer connection, detaches the video element, and resolves once the engine ends the session. */
function endRtc(): Promise<void> | undefined {
  clearTimeout(rtcGraceTimer);
  const peer = pc;
  pc = undefined;
  channel = undefined;
  eventsChannel = undefined;
  liveEvents = undefined;
  peer?.close();
  stopPresentedFrames();
  rtcReceived = rtcDecoded = undefined;
  rtcSamplingPeer = undefined;
  rtcWidth = rtcHeight = 0;
  const session = rtcSession;
  rtcSession = undefined;
  video.srcObject = null;
  rtcAudioTransceiver = undefined;
  if (peer) detachRtcAudio(peer);
  return session ? deleteRtc(session) : undefined;
}
/** Continues the stream over WebSocket after WebRTC failed, once the engine has ended the old session. */
function fallbackToWs(reason: string) {
  if (fellBackToWs) return;
  fellBackToWs = true;
  fellBackToReason = reason;
  const owner = ++epoch;
  transport = { state: 'rtc-fallback-ws', reason };
  dispatchAudio({ type: 'link', link: 'fallback' });
  const pendingDelete = endRtc();
  if (!pendingDelete) {
    reset();
    connectWs();
    return;
  }
  let done = false;
  const finish = () => {
    if (done || owner !== epoch) return;
    done = true;
    clearTimeout(guard);
    reset();
    connectWs();
  };
  const guard = setTimeout(finish, 1000);
  pendingDelete.then(finish);
}
/** Reports a WebRTC failure: hands over to WebSocket when the session allows it, otherwise shows the reason. */
function failRtc(reason: string, fallback = rtcFallback) {
  if (fallback) {
    fallbackToWs(reason);
    return;
  }
  epoch++;
  endRtc();
  showSurface('canvas');
  transport = { state: 'rtc-failed', reason };
  dispatchAudio({ type: 'link', link: 'closed' });
  setStatus(`WebRTC failed: ${reason}`);
}
/** Opens the WebRTC path: the engine's ICE servers, a non-trickle offer, and input over the `input` data channel. */
function connectRtc() {
  if (reconnectMode === 'grant-ended') return;
  clearTimeout(retryTimer);
  abandonProbe('the viewer connected WebRTC directly');
  epoch++;
  const current = epoch;
  endRtc();
  reset();
  showSurface('video');
  transport = { state: 'rtc-connecting', fallback: rtcFallback };
  dispatchAudio({ type: 'link', link: 'closed' });
  setStatus('Connecting… · WebRTC');
  loadCapabilities();
  connectWhenAudioReady(current, () => void openRtc(current));
}
async function openRtc(current: number) {
  try {
    const config = await rtcConfig();
    if (current !== epoch) return;
    if (!config?.enabled) throw new Error('the engine does not offer WebRTC');
    const { peer, input, events, audioTransceiver } = createPeer(config, true);
    pc = peer;
    channel = input;
    eventsChannel = events.channel;
    liveEvents = events;
    rtcAudioTransceiver = audioTransceiver;
    routeMic();
    peer.ontrack = (e) => {
      if (current !== epoch) return;
      if (e.track.kind === 'audio') attachRtcAudio(peer, e.track);
      else video.srcObject = e.streams[0] ?? new MediaStream([e.track]);
    };
    bindRtcSession(peer, rtcFallback, current);
    const session = await negotiate(peer);
    if (current !== epoch) { deleteRtc(session); return; }
    rtcSession = session;
  } catch (error: any) {
    if (current !== epoch) return;
    failRtc(error.message);
  }
}
/** True when this page could still upgrade its live WebSocket stream to WebRTC. */
function canProbeRtc(): boolean {
  return transportMode === 'auto' && !probeAttempted && !fellBackToWs;
}
function maybeProbeRtc() {
  if (!canProbeRtc() || !rtcOffered || probe || audio.video.state !== 'active') return;
  if (transport.state !== 'ws-live' || transport.rtcProbe !== 'idle') return;
  probeRtcUpgrade();
}
/** Closes a background probe and leaves the live WebSocket stream exactly as it was. */
function abandonProbe(reason: string) {
  const attempt = probe;
  if (!attempt) return;
  probe = undefined;
  attempt.done = true;
  probeNote = reason;
  clearTimeout(attempt.timer);
  if (attempt.pc) {
    attempt.pc.onconnectionstatechange = null;
    attempt.pc.close();
  }
  if (attempt.session) deleteRtc(attempt.session);
  if (attempt.attached && !pc) video.srcObject = null;
  if (attempt.pc) detachRtcAudio(attempt.pc);
  if (transport.state === 'ws-live') transport = { state: 'ws-live', rtcProbe: 'unavailable' };
}
/** Takes the stream over to WebRTC once the probe is connected and its video is actually playing, leaving the canvas untouched until then. */
function tryCutOver(attempt: RtcProbeSession) {
  const events = attempt.events;
  if (probe !== attempt || attempt.done || !attempt.connected || !attempt.presenting || !attempt.pc || !events || !attempt.session) return;
  attempt.done = true;
  probe = undefined;
  probeNote = '';
  clearTimeout(attempt.timer);
  retireDecoded();
  reset();
  epoch++;
  clearTimeout(retryTimer);
  const ws = socket;
  socket = undefined as any;
  if (ws && ws.readyState < WebSocket.CLOSING) ws.close();
  pc = attempt.pc;
  channel = attempt.input;
  eventsChannel = events.channel;
  liveEvents = events;
  events.live = true;
  rtcSession = attempt.session;
  rtcAudioTransceiver = attempt.audioTransceiver;
  generation = events.generation;
  ready = true;
  showSurface('video');
  transport = { state: 'rtc-live', fallback: true };
  if (events.audioState) receiveAudioMessage(events.audioState, 'rtc');
  else dispatchAudio({ type: 'link', link: 'rtc' });
  crossFadeToRtc();
  countPresentedFrames();
  void sampleRtc();
  bindRtcSession(attempt.pc, true, epoch);
  setStatus(`${liveLabel()} · WebRTC`);
  if (events.cursor) {
    try { receiveCursor(events.cursor); } catch (error) { renderCursor(); }
  } else {
    renderCursor();
  }
  if (events.clipboard) remoteClipboardChanged(events.generation);
}
/** Attempts a WebRTC session beside the live WebSocket stream, taking over only once its video plays. */
async function probeRtcUpgrade() {
  if (!canProbeRtc() || probe || !rtcOffered) return;
  if (transport.state !== 'ws-live' || transport.rtcProbe !== 'idle') return;
  probeAttempted = true;
  transport = { state: 'ws-live', rtcProbe: 'probing' };
  const current = epoch;
  const attempt: RtcProbeSession = { timer: undefined, connected: false, presenting: false, attached: false, done: false };
  probe = attempt;
  attempt.timer = setTimeout(() => { if (probe === attempt) abandonProbe('timed out'); }, RTC_PROBE_TIMEOUT_MS);
  try {
    const config = await rtcConfig();
    if (probe !== attempt) return;
    if (current !== epoch) { abandonProbe('the stream reconnected'); return; }
    if (!config?.enabled) { abandonProbe('the engine does not offer WebRTC'); return; }
    const { peer, input, events, audioTransceiver } = createPeer(config, false);
    attempt.pc = peer;
    attempt.input = input;
    attempt.events = events;
    attempt.audioTransceiver = audioTransceiver;
    routeMic();
    peer.ontrack = (e) => {
      if (probe !== attempt) return;
      if (e.track.kind === 'audio') { attachRtcAudio(peer, e.track); return; }
      attempt.attached = true;
      video.srcObject = e.streams[0] ?? new MediaStream([e.track]);
    };
    peer.onconnectionstatechange = () => {
      if (probe !== attempt) return;
      if (peer.connectionState === 'connected') attempt.connected = true;
      if (peer.connectionState === 'failed') { abandonProbe(`connection ${peer.connectionState}`); return; }
      tryCutOver(attempt);
    };
    const session = await negotiate(peer);
    if (probe !== attempt) { deleteRtc(session); return; }
    attempt.session = session;
    tryCutOver(attempt);
  } catch (error: any) {
    if (probe === attempt) abandonProbe(error.message);
  }
}
video.addEventListener('playing', () => {
  const attempt = probe;
  if (attempt) {
    attempt.presenting = true;
    tryCutOver(attempt);
    return;
  }
  if (!isRtcActive()) return;
  ready = true;
  transport = { state: 'rtc-live', fallback: rtcFallback };
  countPresentedFrames();
  void sampleRtc();
  setStatus(`${liveLabel()} · WebRTC`);
});
window.addEventListener('pagehide', () => {
  abandonProbe('the page went away');
  endRtc();
});
/** Snapshot of the peer connection, its video stats, and the selected candidate pair, for seeing which transport carries the stream. */
async function rtcStatsSnapshot() {
  const result: Record<string, unknown> = { connectionState: pc?.connectionState ?? 'closed', transportState: transport.state, transportMode, transport, probe: probeNote || null };
  const reports = await pc?.getStats();
  reports?.forEach((report: any) => {
    if (report.type === 'inbound-rtp' && report.kind === 'video') {
      for (const field of RTC_STAT_FIELDS) result[field] = report[field];
      result.mimeType = reports.get(report.codecId)?.mimeType;
    }
    if (report.type === 'candidate-pair' && (report.selected || (report.nominated && report.state === 'succeeded'))) {
      result.currentRoundTripTime = report.currentRoundTripTime;
      result.localCandidateType = reports.get(report.localCandidateId)?.candidateType;
      result.remoteCandidateType = reports.get(report.remoteCandidateId)?.candidateType;
    }
  });
  return result;
}
(window as any).__relayRtcStats = rtcStatsSnapshot;
const OPUS_DECODER = { codec: 'opus', sampleRate: 48000, numberOfChannels: 2 };
const OPUS_ENCODER = { codec: 'opus', sampleRate: 48000, numberOfChannels: 1, opus: { format: 'opus', frameDuration: 20000 } };
const CROSS_FADE_MS = 15;
const AUTOPLAY_CHECK_MS = 300;
const MIC_QUEUE_FRAMES = 6;
const MIC_ENCODE_QUEUE_LIMIT = 3;
const VIDEO_RESUME_MS = 5000;
const audioElement = document.querySelector('#audio') as HTMLAudioElement;
const audioPill = document.querySelector('#audio-pill') as HTMLButtonElement, micPill = document.querySelector('#mic-pill') as HTMLButtonElement;
const micIndicator = document.querySelector('#mic-indicator') as HTMLElement, micIndicatorLabel = document.querySelector('#mic-indicator-label') as HTMLElement;
const audioMute = document.querySelector('#audio-mute') as HTMLButtonElement, audioVolume = document.querySelector('#audio-volume') as HTMLInputElement;
const audioReason = document.querySelector('#audio-reason') as HTMLElement, audioBackground = document.querySelector('#audio-background') as HTMLInputElement;
const micStatus = document.querySelector('#mic-status') as HTMLElement, micReason = document.querySelector('#mic-reason') as HTMLElement;
const micMute = document.querySelector('#mic-mute') as HTMLButtonElement, micBlock = document.querySelector('#mic-block') as HTMLButtonElement;
const micDevice = document.querySelector('#mic-device') as HTMLSelectElement;
const micProcessing = [
  [document.querySelector('#mic-aec') as HTMLInputElement, 'echoCancellation'],
  [document.querySelector('#mic-ns') as HTMLInputElement, 'noiseSuppression'],
  [document.querySelector('#mic-agc') as HTMLInputElement, 'autoGainControl'],
] as const;
let audioCodec: Codec | undefined = typeof AudioContext === 'function' && typeof AudioWorkletNode === 'function' ? undefined : 'none';
let micFormat: 'opus' | 'pcm' = 'pcm';
const audioSupport = audioCodec === undefined ? probeAudio() : undefined;
let pendingAudioConnection: { epoch: number; open: () => void } | undefined;
let audio: AudioModel = newAudioModel();
/** Picks Opus when WebCodecs decodes raw Opus, PCM16 otherwise, and Opus for the microphone when WebCodecs encodes it. */
async function probeAudio() {
  const check = (codec: any, config: object) => codec?.isConfigSupported
    ? codec.isConfigSupported(config).then((result: any) => result?.supported === true ? 'yes' : 'no', () => 'no')
    : Promise.resolve('no');
  const [output, input] = await Promise.all([check((globalThis as any).AudioDecoder, OPUS_DECODER), check((globalThis as any).AudioEncoder, OPUS_ENCODER)]);
  micFormat = input === 'yes' ? 'opus' : 'pcm';
  audioCodec = output === 'yes' ? 'opus' : 'pcm';
  audio = newAudioModel(audio);
  renderAudio();
}
/** Builds the audio model for this page, keeping the permission and settings an earlier model already learned. */
function newAudioModel(previous?: AudioModel): AudioModel {
  return initialAudio({
    codec: audioCodec ?? 'pcm', page: isLoopback(location.hostname) ? 'loopback' : 'remote', input: viewOnly ? 'viewing' : 'controlling',
    permission: previous?.permission, settings: previous?.settings ?? storedAudioSettings(),
  });
}
/** The `audio` query value for the stream, or nothing when this browser cannot play WebSocket audio. */
function streamAudio(): 'opus' | 'pcm' | undefined {
  return audioCodec === 'opus' || audioCodec === 'pcm' ? audioCodec : undefined;
}
function storedAudioSettings(): Partial<AudioSettings> {
  const settings: Partial<AudioSettings> = {};
  const volume = stored('relay.audio.volume');
  if (volume !== null && Number.isFinite(Number(volume))) settings.volume = clamp(Number(volume), 0, 1);
  const device = stored('relay.audio.device');
  if (device) settings.deviceId = device;
  const background = stored('relay.audio.background');
  if (background === 'continue' || background === 'pause') settings.background = background;
  for (const [key, name] of [['echoCancellation', 'aec'], ['noiseSuppression', 'ns'], ['autoGainControl', 'agc']] as const) {
    const value = stored(`relay.audio.${name}`);
    if (value === 'on' || value === 'off') settings[key] = value;
  }
  return settings;
}
function storeAudioSettings(settings: AudioSettings) {
  store('relay.audio.volume', String(settings.volume));
  store('relay.audio.device', settings.deviceId);
  store('relay.audio.background', settings.background);
  store('relay.audio.aec', settings.echoCancellation);
  store('relay.audio.ns', settings.noiseSuppression);
  store('relay.audio.agc', settings.autoGainControl);
}
/** Runs one event through the audio reducer, redraws the audio surfaces, and carries out the effects it asks for. */
function dispatchAudio(event: AudioEvent) {
  const result = reduceAudio(audio, event);
  audio = result.model;
  renderAudio();
  for (const effect of result.effects) runAudioEffect(effect);
}
function runAudioEffect(effect: AudioEffect) {
  switch (effect.type) {
    case 'open-mic': openMic(effect.requestId, effect.constraints); return;
    case 'stop-mic': stopMic(effect.requestId); return;
    case 'start-grace': setTimeout(() => dispatchAudio({ type: 'mic-grace-expired', requestId: effect.requestId }), effect.ms); return;
    case 'start-output': startOutput(); return;
    case 'track-mask': sendTrackMask(effect.mask); return;
    case 'release-input': release(); return;
    case 'teardown': pauseHidden(); return;
    case 'reconnect': retry = 0; connect(); return;
  }
}
function changeAudioSettings(settings: Partial<Omit<AudioSettings, 'output' | 'mic'>>) {
  dispatchAudio({ type: 'settings', settings });
  storeAudioSettings(audio.settings);
}
/** The page's audio graph: idle, loading its worklet, ready to play, or failed until the next attempt. */
type AudioGraphState =
  | { kind: 'idle' }
  | { kind: 'loading'; context: AudioContext; gain: GainNode; target: number; ready: Promise<AudioWorkletNode> }
  | { kind: 'ready'; context: AudioContext; gain: GainNode; target: number; playout: AudioWorkletNode }
  | { kind: 'failed' };
/** A graph that exists: loading its worklet, or ready to play. */
type LiveGraph = Extract<AudioGraphState, { kind: 'loading' | 'ready' }>;
let audioGraph: AudioGraphState = { kind: 'idle' }, opusDecoder: AudioDecoder | undefined;
/** The graph in use, or undefined before output starts and while a failed graph waits for the next attempt. */
function activeGraph(): LiveGraph | undefined {
  return audioGraph.kind === 'loading' || audioGraph.kind === 'ready' ? audioGraph : undefined;
}
/** The playout node once the worklet has loaded. */
function playoutNode(): AudioWorkletNode | undefined {
  return audioGraph.kind === 'ready' ? audioGraph.playout : undefined;
}
/** Creates the audio context and starts loading the playout worklet, and starts a fresh one after a worklet failure. */
function ensureGraph(): LiveGraph | undefined {
  const current = activeGraph();
  if (current) return current;
  try {
    const context = new AudioContext({ sampleRate: 48000, latencyHint: 'interactive' });
    const gain = context.createGain();
    gain.gain.value = 0;
    gain.connect(context.destination);
    context.onstatechange = () => {
      if (context.state === 'running' && audio.autoplay !== 'allowed') dispatchAudio({ type: 'autoplay', autoplay: 'allowed' });
    };
    const loading: LiveGraph = { kind: 'loading', context, gain, target: 0, ready: loadPlayout(context, gain) };
    audioGraph = loading;
    loading.ready.then((playout) => {
      if (audioGraph !== loading) return;
      playout.port.onmessage = (e: MessageEvent) => {
        if (e.data?.type !== 'level' || audioGraph.kind !== 'ready' || audioGraph.playout !== playout) return;
        dispatchAudio({ type: 'playout', level: e.data.level });
      };
      audioGraph = { kind: 'ready', context, gain, target: loading.target, playout };
      renderAudio();
    }, () => failGraph(loading));
    renderAudio();
    return loading;
  } catch (error: any) {
    const reason = error?.message || 'no audio context';
    audioGraph = { kind: 'failed' };
    dispatchAudio({ type: 'output-failed', reason });
    return undefined;
  }
}
/** Closes the context of a graph whose worklet never loaded, so the next attempt starts on a clean one. */
function failGraph(graph: LiveGraph) {
  if (audioGraph !== graph) return;
  const reason = 'the audio worklet did not load';
  audioGraph = { kind: 'failed' };
  void graph.context.close().catch(() => {});
  dispatchAudio({ type: 'output-failed', reason });
}
/** Loads the inlined worklet module from a Blob URL and connects the playout ring to the output gain, or rejects. */
async function loadPlayout(context: AudioContext, gain: GainNode): Promise<AudioWorkletNode> {
  const url = URL.createObjectURL(new Blob([__RELAY_AUDIO_WORKLET__], { type: 'text/javascript' }));
  try {
    await context.audioWorklet.addModule(url);
    const node = new AudioWorkletNode(context, 'relay-playout', { numberOfInputs: 0, numberOfOutputs: 1, outputChannelCount: [2] });
    node.connect(gain);
    return node;
  } finally {
    URL.revokeObjectURL(url);
  }
}
/** Resumes the audio context and any WebRTC audio, and reports autoplay as blocked if the context stays suspended. */
function startOutput() {
  const current = ensureGraph();
  if (!current) return;
  if (current.context.state !== 'running') {
    current.context.resume().catch(() => {});
    setTimeout(() => {
      if (activeGraph()?.context === current.context && current.context.state !== 'running' && audible(audio)) dispatchAudio({ type: 'autoplay', autoplay: 'blocked' });
    }, AUTOPLAY_CHECK_MS);
  }
  playRtcAudio();
}
/** Ramps the playout gain to a new value over CROSS_FADE_MS, so mute, volume, and cutover never click. */
function rampGain(current: LiveGraph, value: number) {
  if (current.target === value) return;
  current.target = value;
  const param = current.gain.gain, now = current.context.currentTime;
  param.cancelScheduledValues(now);
  param.setValueAtTime(param.value, now);
  param.linearRampToValueAtTime(value, now + CROSS_FADE_MS / 1000);
}
/** Handles one audio message from either transport, so an audio failure fails audio output and never reaches the video path. */
function receiveAudioMessage(message: Extract<Message, { type: 'audio' | 'audioState' }>, link: 'ws' | 'rtc') {
  try {
    if (message.type === 'audioState') receiveAudioState(message, link);
    else receiveAudio(message);
  } catch (error: any) {
    failAudio(error?.message || String(error));
  }
}
/** Closes the Opus decoder, empties the playout ring, and reports the output failure to the reducer without touching video or the socket. */
function failAudio(reason: string) {
  try {
    clearAudioStream('close-first');
    dispatchAudio({ type: 'output-failed', reason });
  } catch (error) {}
}
/** Plays one desktop audio packet from the WebSocket stream through the worklet ring, unless output is silent or WebRTC carries audio. */
function receiveAudio(message: Extract<Message, { type: 'audio' }>) {
  if (!audible(audio) || isRtcActive() || !playoutNode()) return;
  if (message.format === 'pcm-s16le') {
    const frames = message.data.byteLength >> 2, view = new DataView(message.data.buffer, message.data.byteOffset, frames * 4);
    const left = new Float32Array(frames), right = new Float32Array(frames);
    for (let i = 0; i < frames; i++) {
      left[i] = view.getInt16(i * 4, true) / 32768;
      right[i] = view.getInt16(i * 4 + 2, true) / 32768;
    }
    postPlayout(left, right);
    return;
  }
  if (!opusDecoder || opusDecoder.state === 'closed') opusDecoder = createOpusDecoder();
  opusDecoder.decode(new EncodedAudioChunk({ type: 'key', timestamp: message.timestamp, data: message.data }));
}
function createOpusDecoder(): AudioDecoder {
  const decoder: AudioDecoder = new AudioDecoder({
    output(data: AudioData) {
      try {
        if (decoder !== opusDecoder) return;
        const left = new Float32Array(data.numberOfFrames), right = new Float32Array(data.numberOfFrames);
        data.copyTo(left, { planeIndex: 0, format: 'f32-planar' });
        if (data.numberOfChannels > 1) data.copyTo(right, { planeIndex: 1, format: 'f32-planar' });
        else right.set(left);
        postPlayout(left, right);
      } finally {
        data.close();
      }
    },
    error(error: DOMException) {
      if (opusDecoder === decoder) failAudio(error?.message || 'the Opus decoder failed');
    },
  });
  decoder.configure(OPUS_DECODER);
  return decoder;
}
function postPlayout(left: Float32Array, right: Float32Array) {
  playoutNode()?.port.postMessage({ type: 'frame', left, right }, [left.buffer, right.buffer]);
}
function flushPlayout() {
  playoutNode()?.port.postMessage({ type: 'flush' });
}
function clearAudioStream(order: 'close-first' | 'flush-first') {
  if (order === 'flush-first') flushPlayout();
  const decoder = opusDecoder;
  if (order === 'close-first') opusDecoder = undefined;
  if (decoder && decoder.state !== 'closed') decoder.close();
  if (order === 'close-first') flushPlayout();
  else opusDecoder = undefined;
}
/** Empties the playout ring and the Opus decoder when a WebSocket stream ends, so no stale audio carries into the next one. */
function resetAudioStream() {
  clearAudioStream('flush-first');
  micSequence = 0;
}
/** Applies a type 10 snapshot from the WebSocket stream or the WebRTC events channel. */
function receiveAudioState(message: Extract<Message, { type: 'audioState' }>, link: 'ws' | 'rtc') {
  if (audio.host?.generation !== message.generation) micSequence = 0;
  const { type, ...snapshot } = message;
  dispatchAudio({ type: 'host', link, ...snapshot });
}
/** Tells the engine which tracks this viewer wants, on the transport that carries the stream. */
function sendTrackMask(mask: TrackMask) {
  const host = audio.host;
  if (!host) return;
  try {
    if (isRtcActive()) {
      if (eventsChannel?.readyState === 'open') eventsChannel.send(encodeTrackMask(mask, liveEvents?.generation || host.generation) as Uint8Array<ArrayBuffer>);
    } else if (socket?.readyState === WebSocket.OPEN) {
      socket.send(encodeTrackMask(mask, host.generation) as Uint8Array<ArrayBuffer>);
      watchVideoResume(mask);
    }
  } catch (error) {}
}
/** Stops the first-frame and decode deadlines while video is suspended, and gives resumed video VIDEO_RESUME_MS to deliver its keyframe. */
function watchVideoResume(mask: TrackMask) {
  clearDeadline();
  if (!mask.video) return;
  const owner = epoch;
  deadline = setTimeout(() => {
    if (owner === epoch && audio.video.state === 'resuming') fail('Video did not resume; reconnecting');
  }, VIDEO_RESUME_MS);
}
const micTracks = new Map<number, MediaStreamTrack>();
/** The worklet capture graph and Opus encoder that send the live microphone over the WebSocket stream. */
type MicCapture = { track: MediaStreamTrack; source?: MediaStreamAudioSourceNode; node?: AudioWorkletNode; encoder?: AudioEncoder; timestamp: number };
let micCapture: MicCapture | undefined, micSequence = 0;
const senderTracks = new WeakMap<RTCRtpSender, MediaStreamTrack | null>();
function openMic(requestId: number, constraints: MicConstraints) {
  const devices = (globalThis as any).navigator?.mediaDevices;
  if (!devices?.getUserMedia) {
    dispatchAudio({ type: 'mic-error', requestId, reason: 'this browser cannot open a microphone here' });
    return;
  }
  let request: Promise<MediaStream>;
  try {
    request = devices.getUserMedia({ audio: constraints, video: false });
  } catch (error: any) {
    dispatchAudio({ type: 'mic-error', requestId, reason: error?.message || String(error) });
    return;
  }
  request.then((stream: MediaStream) => {
    const [track] = stream.getAudioTracks();
    for (const other of stream.getTracks()) if (other !== track) other.stop();
    if (!track) {
      dispatchAudio({ type: 'mic-error', requestId, reason: 'no microphone track' });
      return;
    }
    micTracks.set(requestId, track);
    track.addEventListener('ended', () => dispatchAudio({ type: 'mic-ended', requestId }));
    dispatchAudio({ type: 'mic-opened', requestId });
    refreshDevices();
  }, (error: any) => {
    const denied = error?.name === 'NotAllowedError' || error?.name === 'SecurityError';
    dispatchAudio(denied ? { type: 'mic-denied', requestId } : { type: 'mic-error', requestId, reason: error?.message || String(error) });
  });
}
function stopMic(requestId: number) {
  const track = micTracks.get(requestId);
  micTracks.delete(requestId);
  if (micCapture && micCapture.track === track) stopCapture();
  track?.stop();
  routeMic();
}
/** The microphone track the reducer says is reaching the host right now, if any. */
function sendingTrack(): MediaStreamTrack | null {
  const mic = audio.mic;
  return mic.state === 'live' && mic.link === 'attached' ? micTracks.get(mic.requestId) ?? null : null;
}
/** Sends the live microphone over the WebSocket worklet capture or the WebRTC sender, including a probe that has not taken over yet. */
function routeMic() {
  const track = sendingTrack(), wsTrack = track && !isRtcActive() ? track : null;
  if (micCapture && micCapture.track !== wsTrack) stopCapture();
  if (wsTrack && !micCapture) startCapture(wsTrack);
  syncSender(rtcAudioTransceiver, track);
  syncSender(probe?.audioTransceiver, track);
}
function syncSender(transceiver: RTCRtpTransceiver | undefined, track: MediaStreamTrack | null) {
  const sender = transceiver?.sender;
  if (!sender || transceiver!.direction !== 'sendrecv' || (senderTracks.get(sender) ?? null) === track) return;
  senderTracks.set(sender, track);
  sender.replaceTrack(track).catch(() => {});
}
function startCapture(track: MediaStreamTrack) {
  const current = ensureGraph();
  if (!current) return;
  const capture: MicCapture = { track, timestamp: 0 };
  micCapture = capture;
  const loaded = current.kind === 'loading' ? current.ready : Promise.resolve(current.playout);
  loaded.then(() => {
    if (micCapture !== capture) return;
    try {
      capture.source = new MediaStreamAudioSourceNode(current.context, { mediaStream: new MediaStream([track]) });
      capture.node = new AudioWorkletNode(current.context, 'relay-capture', { numberOfInputs: 1, numberOfOutputs: 1 });
      capture.node.port.onmessage = (e: MessageEvent) => { if (micCapture === capture && e.data?.type === 'mic') sendMic(capture, e.data.samples); };
      capture.source.connect(capture.node);
      capture.node.connect(current.context.destination);
      if (micFormat === 'opus') capture.encoder = createMicEncoder();
    } catch (error) {
      if (micCapture === capture) stopCapture();
    }
  }, () => {});
}
function createMicEncoder(): AudioEncoder | undefined {
  try {
    const encoder: AudioEncoder = new AudioEncoder({
      output(chunk: EncodedAudioChunk) {
        const bytes = new Uint8Array(chunk.byteLength);
        chunk.copyTo(bytes);
        sendMicPacket(bytes, 'opus');
      },
      error() {
        if (micCapture?.encoder === encoder) micCapture.encoder = undefined;
      },
    });
    encoder.configure(OPUS_ENCODER as AudioEncoderConfig);
    return encoder;
  } catch (error) {
    return undefined;
  }
}
function stopCapture() {
  const capture = micCapture;
  micCapture = undefined;
  if (!capture) return;
  if (capture.node) capture.node.port.onmessage = null;
  capture.source?.disconnect();
  capture.node?.disconnect();
  if (capture.encoder && capture.encoder.state !== 'closed') capture.encoder.close();
}
/** Encodes one 20 ms mono capture frame as Opus, or sends it as PCM16 when this browser cannot encode Opus. */
function sendMic(capture: MicCapture, samples: Float32Array) {
  if (!micSending(audio) || isRtcActive()) return;
  const encoder = capture.encoder;
  if (!encoder) {
    const bytes = new Uint8Array(samples.length * 2), view = new DataView(bytes.buffer);
    for (let i = 0; i < samples.length; i++) view.setInt16(i * 2, Math.round(clamp(samples[i], -1, 1) * 32767), true);
    sendMicPacket(bytes, 'pcm');
    return;
  }
  if (encoder.encodeQueueSize >= MIC_ENCODE_QUEUE_LIMIT) return;
  try {
    const data = new AudioData({ format: 'f32-planar', sampleRate: 48000, numberOfFrames: samples.length, numberOfChannels: 1, timestamp: capture.timestamp, data: samples as Float32Array<ArrayBuffer> });
    capture.timestamp += Math.round(samples.length * 1e6 / 48000);
    encoder.encode(data);
    data.close();
  } catch (error) {
    capture.encoder = undefined;
    if (encoder.state !== 'closed') encoder.close();
  }
}
/**
 * Sends one type 9 frame, dropping it once the socket holds more than MIC_QUEUE_FRAMES packets of this size unsent
 * (120 ms of 20 ms frames at any Opus bitrate or as PCM16), so a slow uplink drops stale microphone audio instead of queueing it.
 */
function sendMicPacket(bytes: Uint8Array, format: 'opus' | 'pcm') {
  const host = audio.host;
  if (!host || !micSending(audio) || isRtcActive() || socket?.readyState !== WebSocket.OPEN) return;
  const sequence = micSequence >= 0xffffffff ? 1 : micSequence + 1;
  const packet = encodeAudioMic(bytes, host.generation, sequence, format === 'pcm');
  if (socket.bufferedAmount > packet.byteLength * MIC_QUEUE_FRAMES) return;
  micSequence = sequence;
  try {
    socket.send(packet as Uint8Array<ArrayBuffer>);
  } catch (error) {}
}
let rtcAudioTransceiver: RTCRtpTransceiver | undefined, rtcAudioPeer: RTCPeerConnection | undefined;
let rtcFade = 1;
function attachRtcAudio(peer: RTCPeerConnection, track: MediaStreamTrack) {
  rtcAudioPeer = peer;
  audioElement.srcObject = new MediaStream([track]);
  renderAudio();
  playRtcAudio();
}
function detachRtcAudio(peer: RTCPeerConnection) {
  if (rtcAudioPeer !== peer) return;
  rtcAudioPeer = undefined;
  audioElement.srcObject = null;
}
function playRtcAudio() {
  if (!audioElement.srcObject || typeof audioElement.play !== 'function') return;
  audioElement.play().catch((error: any) => {
    if (error?.name === 'NotAllowedError' && audible(audio)) dispatchAudio({ type: 'autoplay', autoplay: 'blocked' });
  });
}
/** Fades WebRTC audio in over CROSS_FADE_MS while the playout gain fades WebSocket audio out, then empties the ring. */
function crossFadeToRtc() {
  rtcFade = 0;
  renderAudio();
  for (let step = 1; step <= 3; step++) {
    setTimeout(() => {
      rtcFade = step / 3;
      audioElement.volume = clamp(audio.settings.volume * rtcFade, 0, 1);
    }, CROSS_FADE_MS * step / 3);
  }
  setTimeout(() => { if (isRtcActive()) flushPlayout(); }, CROSS_FADE_MS * 2);
}
audioElement.addEventListener('playing', () => {
  if (isRtcActive() && audible(audio)) dispatchAudio({ type: 'playout', level: 'playing' });
});
audioElement.addEventListener('pause', () => {
  if (isRtcActive() && audible(audio)) playRtcAudio();
});
function setText(element: Element, text: string) {
  if (element.textContent !== text) element.textContent = text;
}
/** Projects the audio model onto the playout gain, the `<audio>` element, the microphone routing, and every audio control. */
function renderAudio() {
  const view = audioView(audio), settings = effectiveSettings(audio), volume = audio.settings.volume;
  const graph = activeGraph();
  if (graph) rampGain(graph, audible(audio) && !isRtcActive() ? volume : 0);
  audioElement.muted = !(audible(audio) && isRtcActive());
  audioElement.volume = clamp(volume * rtcFade, 0, 1);
  audioPill.hidden = view.output.pill === 'none';
  setText(audioPill, view.output.pill === 'unmute' ? 'Unmute desktop audio' : 'Turn on audio');
  micPill.hidden = view.mic.pill === 'none';
  setText(micPill, view.mic.pill === 'retry' ? 'Retry microphone' : 'Allow microphone');
  micIndicator.hidden = view.mic.indicator === 'none';
  micIndicator.setAttribute('data-state', view.mic.indicator);
  setText(micIndicatorLabel, view.mic.indicator === 'muted' ? 'Mic muted' : 'Mic live');
  const outputDisabled = view.output.controls === 'disabled', micDisabled = view.mic.controls === 'disabled';
  audioMute.disabled = outputDisabled;
  audioMute.setAttribute('aria-pressed', String(view.output.muted === 'muted'));
  setText(audioMute, view.output.muted === 'muted' ? 'Unmute' : 'Mute');
  audioVolume.disabled = outputDisabled;
  audioVolume.value = String(Math.round(volume * 100));
  setText(audioReason, view.output.reason);
  audioBackground.checked = settings.background === 'continue';
  setText(micStatus, view.mic.label);
  setText(micReason, view.mic.reason);
  micMute.disabled = micDisabled || !micOpen(audio);
  micMute.setAttribute('aria-pressed', String(view.mic.mute === 'unmute'));
  setText(micMute, view.mic.mute === 'unmute' ? 'Unmute mic' : 'Mute mic');
  micBlock.disabled = micDisabled;
  micBlock.setAttribute('aria-pressed', String(view.mic.block === 'unblock'));
  setText(micBlock, view.mic.block === 'unblock' ? 'Unblock mic' : 'Block mic');
  micDevice.disabled = micDisabled;
  micDevice.value = audio.settings.deviceId;
  for (const [input, key] of micProcessing) {
    input.checked = settings[key];
    input.disabled = micDisabled;
  }
  routeMic();
}
/** Lists the microphones this browser offers, with labels once a microphone permission was granted. */
function refreshDevices() {
  const devices = (globalThis as any).navigator?.mediaDevices;
  devices?.enumerateDevices?.().then((list: MediaDeviceInfo[]) => {
    const options = [new Option('Default microphone', '')];
    list.filter((device) => device.kind === 'audioinput' && device.deviceId && device.deviceId !== 'default')
      .forEach((device, index) => options.push(new Option(device.label || `Microphone ${index + 1}`, device.deviceId)));
    micDevice.replaceChildren(...options);
    micDevice.value = audio.settings.deviceId;
  }, () => {});
}
/** Follows the browser's microphone permission so an allowed page opens the microphone on demand without asking again. */
function watchMicPermission() {
  const permissions = (globalThis as any).navigator?.permissions;
  permissions?.query?.({ name: 'microphone' }).then((status: PermissionStatus) => {
    const apply = () => dispatchAudio({ type: 'permission', permission: status.state === 'granted' ? 'granted' : status.state === 'denied' ? 'denied' : 'prompt' });
    apply();
    status.onchange = apply;
  }, () => {});
}
/** Tears down active WebSocket, WebRTC, and background probe transports and cancels pending reconnect timers. */
function stopStream(reason: string) {
  release();
  epoch++;
  retireDecoded();
  if (socket) socket.close();
  abandonProbe(reason);
  endRtc();
  reset();
  clearTimeout(retryTimer);
  clearTimeout(deadline);
  resetAudioStream();
  dispatchAudio({ type: 'link', link: 'closed' });
}
/** Closes the stream while the tab is hidden, the behavior for a tab with no audio worth keeping. */
function pauseHidden() {
  stopStream('the page was hidden');
  if (reconnectMode === 'automatic') setStatus('Paused while hidden');
}
(window as any).__relayAudio = () => ({ model: audio, worklet: audioGraph.kind });
function connectWhenAudioReady(owner: number, open: () => void) {
  if (audioCodec === undefined) pendingAudioConnection = { epoch: owner, open };
  else open();
}
/** Connects with the transport the link asked for, opening the WebSocket stream at once in auto mode. */
function connect() {
  if ((transportMode === 'rtc' || transportMode === 'rtc-only') && !fellBackToWs) {
    connectRtc();
    return;
  }
  connectWs();
}
function connectWs() {
  endRtc();
  showSurface('canvas');
  if (reconnectMode === 'grant-ended') return;
  reconnectMode = 'automatic';
  clearTimeout(retryTimer);
  abandonProbe('the WebSocket stream restarted');
  epoch++;
  const current = epoch;
  if (socket && socket.readyState < WebSocket.CLOSING) {
    release();
    retireDecoded();
    socket.close();
  }
  reset();
  resetAudioStream();
  dispatchAudio({ type: 'link', link: 'closed' });
  transport = fellBackToWs ? { state: 'rtc-fallback-ws', reason: fellBackToReason } : { state: 'ws-connecting' };
  setStatus('Connecting…');
  connectWhenAudioReady(current, () => openWs(current));
}
function openWs(current: number) {
  const withVideo = audio.video.state === 'active' || !streamAudio();
  if (withVideo && (!('VideoDecoder' in window) || !('EncodedVideoChunk' in window))) {
    setStatus('WebCodecs unavailable in this browser');
    return;
  }
  const sync = access === 'owner';
  const path = streamPath({
    view: viewOnly, take: !viewOnly && takeRequested, clipboard: !viewOnly && sync, audio: streamAudio(), video: withVideo ? undefined : false,
  });
  takeRequested = false;
  const target = socketTarget(new URL(embeddedStream?.url ?? `${location.protocol}//${location.host}`), path);
  socket = new WebSocket(target.url, target.protocols);
  transportBroken = false;
  loadCapabilities();
  const ws = socket;
  ws.binaryType = 'arraybuffer';
  let opened = false, admitted = false;
  const markAdmitted = () => {
    if (admitted) return;
    admitted = true;
    if (!fellBackToWs) {
      transport = { state: 'ws-live', rtcProbe: canProbeRtc() ? 'idle' : 'unavailable' };
      maybeProbeRtc();
    }
  };
  ws.onopen = () => {
    if (accessToken) ws.send(encodeAuth(accessToken));
    opened = true;
    if (current !== epoch) return;
    if (!accessToken) markAdmitted();
    if (audio.video.state !== 'active') {
      setStatus(audioView(audio).status ?? 'Waiting for frame…');
      return;
    }
    setStatus('Waiting for frame…');
    deadline = setTimeout(() => {
      if (current === epoch) fail('First frame timed out; reconnecting');
    }, 5000);
  };
  ws.onmessage = (e: MessageEvent) => {
    if (current !== epoch || ws.readyState !== WebSocket.OPEN) return;
    try {
      if (!(e.data instanceof ArrayBuffer)) throw new Error('Invalid frame length');
      const message = parseMessage(e.data);
      markAdmitted();
      if (message.type === 'cursor') { receiveCursor(message); return; }
      if (message.type === 'clipboard') { remoteClipboardChanged(message.generation); return; }
      if (message.type === 'audioState' || message.type === 'audio') { receiveAudioMessage(message, 'ws'); return; }
      if (message.type !== 'frame') throw new Error('Invalid frame header');
      const { generation: gen, sequence: seq, keyframe, width, height, timestamp, data } = message;
      if (keyframe && audio.video.state === 'resuming') dispatchAudio({ type: 'video-resumed' });
      if (generation && gen < generation) throw new Error('Stale generation');
      if (gen !== generation) {
        reset();
        generation = gen;
        if (!keyframe || seq !== 1) {
          throw new Error('Generation must start with a keyframe');
        }
      }
      if (
        seq !== sequence + 1 || timestamp <= lastTimestamp ||
        pending.size >= 360 || stats.pendingBytes + data.byteLength > MAX_BYTES_IN_FLIGHT
      ) throw new Error('Unexpected frame sequence or queue limit');
      sequence = seq;
      lastTimestamp = timestamp;
      stats.received++;
      stats.bytes += data.byteLength;
      const arrived = performance.now();
      pending.set(timestamp, { gen, seq, bytes: data.byteLength, arrived, timestamp, base: observeArrival(timestamp, arrived) });
      stats.outstanding = pending.size;
      stats.pendingBytes += data.byteLength;
      stats.pendingHighWater = Math.max(stats.pendingHighWater, pending.size);
      watchPending(current);
      if (!decoder) {
        if (canvas.width !== width || canvas.height !== height) {
          canvas.width = width; canvas.height = height;
          canvas.style.setProperty('--w', String(width)); canvas.style.setProperty('--h', String(height));
          syncSize();
        }
        const config = { codec: h264Codec(data), codedWidth: width, codedHeight: height, optimizeForLatency: true };
        const instance = new VideoDecoder({
          output(frame: VideoFrame) {
            let retained = false;
            try {
              if (current !== epoch || decoder !== instance) return;
              const item = pending.get(frame.timestamp);
              if (!item || item.gen !== generation) {
                throw new Error('Unexpected decoded frame');
              }
              retained = true;
              pending.delete(frame.timestamp);
              stats.pendingBytes -= item.bytes;
              stats.outstanding = pending.size;
              item.frame = frame;
              if (!presentDecoded(item)) return;
              watchPending(current);
            } catch (error: any) {
              fail(`Draw failed: ${error.message}`);
            } finally {
              if (!retained) frame.close();
            }
          },
          error(error: Error) {
            if (current === epoch && decoder === instance) fail(`Decode failed: ${error.message}`);
          },
        } as any);
        decoder = instance;
        decoder.configure(config);
      }
      decoder.decode(
        new EncodedVideoChunk({ type: keyframe ? 'key' : 'delta', timestamp, data }),
      );
    } catch (error: any) {
      if (current === epoch) fail(error.message);
    }
  };
  ws.onerror = () => {
    if (current !== epoch || !(opened || ready)) return;
    transportBroken = true;
    setStatus('Connection error');
  };
  ws.onclose = (e: CloseEvent) => {
    if (current !== epoch) return;
    reset();
    resetAudioStream();
    dispatchAudio({ type: 'link', link: 'closed' });
    if (e.code === 1008 && (e.reason === 'grant ended' || e.reason === 'unauthorized' || e.reason === 'forbidden' || e.reason === 'token rotated')) {
      clearSession();
      reconnectMode = 'grant-ended';
      setStatus(e.reason === 'grant ended' ? 'Viewer link expired or was revoked' : e.reason === 'forbidden' ? 'Origin or scope forbidden' : 'Access token rejected');
      if (!embeddedStream && (access === 'owner' || e.reason !== 'forbidden')) {
        setExpanded(true);
        showPanel('connection', true);
      }
      return;
    }
    if (e.code === CLOSE_TAKEN || e.code === CLOSE_BUSY) retry = 0;
    if ((!opened || e.code === CLOSE_TAKEN || e.code === CLOSE_BUSY) && !viewOnly) {
      viewOnly = true;
      resetClipboardSync();
      applyControl();
      if (e.code === CLOSE_BUSY) {
        setStatus('Control busy · connecting view-only');
        connect();
        return;
      }
    }
    if (document.hidden && audio.video.state !== 'suspended') {
      setStatus('Paused while hidden');
      return;
    }
    if (retry >= 5) {
      setStatus(status.textContent + ' · reconnect manually');
      return;
    }
    const delay = Math.min(1000 * 2 ** retry++, 8000);
    if (e.code === CLOSE_TAKEN) setStatus('Control changed · reconnecting view-only');
    setStatus(status.textContent + ` · retrying in ${delay / 1000}s`);
    retryTimer = setTimeout(connect, delay);
    checkAccess(current);
  };
}
function position(e: MouseEvent) {
  pointerPosition = { clientX: e.clientX, clientY: e.clientY, pointerType: (e as PointerEvent).pointerType };
  const [box, w, h] = surfaceBox();
  paintCursor(box, w, h);
  if (box.width <= 0 || box.height <= 0) return;
  const px = clamp(Math.floor((e.clientX - box.left) * w / box.width), 0, w - 1);
  const py = clamp(Math.floor((e.clientY - box.top) * h / box.height), 0, h - 1);
  x = px / (w - 1);
  y = py / (h - 1);
}
function handleKeyDown(e: KeyboardEvent) {
  if (!isPasteShortcut(e)) retryPendingRemoteCopy();
  const code = mapKey(keys[e.code]);
  if (!code) return;
  if (paste.state !== 'idle' && e.repeat && e.code === 'KeyV' && (e.ctrlKey || e.metaKey)) { e.preventDefault(); return; }
  if (!e.repeat && holdBackPaste(e, code)) return;
  e.preventDefault();
  syncCaps(e);
  if (e.code === 'CapsLock') return;
  if (e.repeat || held.has(code)) return;
  if (!holdKey(code)) return;
  if (clipboardAvailable && !e.altKey && (e.ctrlKey || e.metaKey) && (e.code === 'KeyC' || e.code === 'KeyX')) {
    expectRemoteCopy();
  }
  held.add(code);
  if (code < 224) releaseLatched();
}
function handleKeyUp(e: KeyboardEvent) {
  const code = mapKey(keys[e.code]);
  if (!code) return;
  e.preventDefault();
  syncCaps(e);
  if (e.code === 'CapsLock') return;
  if (!held.delete(code)) return;
  if (!dropLatch(code)) releaseKey(code);
}
if (clipboardSink) {
  clipboardSink.addEventListener('keydown', handleKeyDown);
  clipboardSink.addEventListener('keyup', handleKeyUp);
  clipboardSink.addEventListener('blur', (e) => {
    if (focusingSink || document.activeElement === canvas || document.activeElement === video || e.relatedTarget === canvas || e.relatedTarget === video) return;
    release();
  });
}
const buttonMap: Record<number, 1 | 2 | 3> = { 0: 1, 1: 2, 2: 3 };
const WHEEL_LINES_PER_NOTCH = 3;
const WHEEL_PIXELS_PER_NOTCH = 100;
const wheelRemainder = [0, 0];
/** Wheel notches in one event. WebKit and Blink report 120 per notch in wheelDelta however many pixels the platform gives a notch (about 4 on macOS), so that value wins; Firefox reports only deltas, in lines, pages or pixels. */
function wheelNotches(e: WheelEvent, axis: 0 | 1): number {
  const legacy = axis ? (e as WheelEvent & { wheelDeltaX?: number }).wheelDeltaX : (e as WheelEvent & { wheelDeltaY?: number }).wheelDeltaY;
  if (typeof legacy === 'number' && legacy !== 0) return -legacy / 120;
  const delta = axis ? e.deltaX : e.deltaY;
  if (e.deltaMode === 1) return delta / WHEEL_LINES_PER_NOTCH;
  if (e.deltaMode === 2) return delta;
  return delta / WHEEL_PIXELS_PER_NOTCH;
}
/** Focuses whichever surface currently shows the stream, so keyboard input keeps reaching the desktop. */
function focusSurface() {
  (isRtcActive() ? video : canvas).focus();
}
/** Binds pointer, keyboard, wheel, focus, and blur input on one surface, so the canvas and the video both drive the desktop. */
function bindSurface(surface: HTMLElement) {
  surface.addEventListener('keydown', handleKeyDown);
  surface.addEventListener('keyup', handleKeyUp);
  surface.addEventListener('pointermove', (e) => {
    position(e);
    sendInput({ type: 'pointerMove', x, y });
  });
  surface.addEventListener('pointerleave', () => { pointerPosition = null; renderCursor(); });
  surface.addEventListener('pointerdown', (e) => {
    const button = buttonMap[e.button];
    if (!button) return;
    e.preventDefault();
    showPanel(null);
    surface.focus();
    retryPendingRemoteCopy();
    position(e);
    buttons |= 1 << (button - 1);
    surface.setPointerCapture(e.pointerId);
    sendInput({ type: 'buttonDown', button, x, y });
  });
  surface.addEventListener('pointerup', (e) => {
    const button = buttonMap[e.button];
    if (!button) return;
    e.preventDefault();
    position(e);
    buttons &= ~(1 << (button - 1));
    sendInput({ type: 'buttonUp', button, x, y });
    if (!buttons && surface.hasPointerCapture(e.pointerId)) {
      surface.releasePointerCapture(e.pointerId);
    }
  });
  surface.addEventListener('pointercancel', release);
  surface.addEventListener('lostpointercapture', () => {
    if (buttons) release();
  });
  surface.addEventListener('contextmenu', (e) => e.preventDefault());
  surface.addEventListener('wheel', (e) => {
    e.preventDefault();
    position(e);
    for (const axis of [0, 1] as const) {
      if (!(axis ? e.deltaX : e.deltaY)) continue;
      const notches = wheelNotches(e, axis);
      if (Math.sign(notches) !== Math.sign(wheelRemainder[axis])) wheelRemainder[axis] = 0;
      wheelRemainder[axis] += notches;
      const whole = Math.trunc(wheelRemainder[axis]);
      if (!whole) continue;
      wheelRemainder[axis] -= whole;
      sendInput({ type: 'wheel', axis: axis ? 'horizontal' : 'vertical', delta: clamp(whole * 120, -1200, 1200), x, y });
    }
  }, { passive: false });
  surface.addEventListener('blur', () => {
    if (focusingSink || (clipboardSink && document.activeElement === clipboardSink)) return;
    release();
  });
  surface.addEventListener('focus', renderCursor);
}
bindSurface(canvas);
bindSurface(video);
new ResizeObserver(() => { canvasMoved(); renderCursor(); }).observe(canvas);
window.addEventListener('scroll', () => { canvasMoved(); renderCursor(); }, { capture: true, passive: true });
window.addEventListener('blur', () => { release(); pointerPosition = null; renderCursor(); });
const METRICS_UNAVAILABLE = 'Cgroup CPU (one core): unavailable · Cgroup RAM: unavailable';
let hudTimer: any, hudGeneration = 0, metricsRequest: AbortController | null, configuredFps = 0, activeEncoder = '', activeTransferTier: string | number | null = null;
/** Names the transport carrying the stream, so the HUD shows when the background upgrade took over. */
function transportLabel(): string {
  return isRtcActive() ? 'WebRTC' : 'WS';
}
function hudText(fps: number, mbps: number, metrics: string) {
  const live = isRtcActive();
  const width = live ? video.videoWidth || rtcWidth || canvas.width : canvas.width;
  const height = live ? video.videoHeight || rtcHeight || canvas.height : canvas.height;
  const encoder = [activeEncoder, activeTransferTier === null ? '' : `tier ${activeTransferTier}`].filter(Boolean).join(' · ');
  const stream = `Stream ${width}x${height}${configuredFps ? ` @ ${configuredFps} fps` : ''}${encoder ? ` · ${encoder}` : ''} · ${transportLabel()}`;
  return `${stream} · Drawn FPS: ${fps.toFixed(1)} · Stream Mbps: ${mbps.toFixed(2)} · ${metrics}`;
}
function loadCapabilities() {
  if (access !== 'owner') return;
  fetch('/capabilities', { cache: 'no-store', redirect: 'error', headers: authHeaders() })
    .then((response) => (response.ok ? response.json() : null))
    .then((data) => {
      if (Number.isFinite(data?.fps) && data.fps > 0) configuredFps = data.fps;
      if (typeof data?.encoder === 'string') activeEncoder = data.encoder;
      if (typeof data?.transfer_tier === 'string' || typeof data?.transfer_tier === 'number') activeTransferTier = data.transfer_tier;
      clipboardAvailable = data?.clipboard === true;
      rtcOffered = data?.rtc === true;
      applyControl();
      maybeProbeRtc();
    })
    .catch(() => {});
}
function startHud() {
  clearInterval(hudTimer);
  const gen = ++hudGeneration;
  let previousTime = performance.now(),
    previousDrawn = stats.drawn,
    previousBytes = stats.bytes,
    previousCpu: number | undefined,
    previousCpuTime = 0,
    metrics = METRICS_UNAVAILABLE;
  hudTimer = setInterval(async () => {
    if (isRtcActive()) {
      await sampleRtc();
      if (gen !== hudGeneration || document.hidden) return;
    }
    const now = performance.now(), seconds = Math.max((now - previousTime) / 1000, 0.001);
    const fps = (stats.drawn - previousDrawn) / seconds;
    const mbps = (stats.bytes - previousBytes) * 8 / seconds / 1_000_000;
    document.querySelector('#hud')!.textContent = hudText(fps, mbps, metrics);
    previousTime = now;
    previousDrawn = stats.drawn;
    previousBytes = stats.bytes;
    if (access === 'owner' && !metricsRequest && !document.querySelector('#stats')!.hidden) {
      const controller = metricsRequest = new AbortController();
      const timer = setTimeout(() => controller.abort(), 2000);
      fetch('/metrics', { cache: 'no-store', signal: controller.signal, redirect: 'error', headers: authHeaders() })
        .then((response) => {
          if (!response.ok) throw new Error('Metrics unavailable');
          return response.json();
        })
        .then((data) => {
          const time = performance.now();
          if (![data.usage_usec, data.memory_current, data.inactive_file].every((n) => Number.isFinite(n) && n >= 0)) {
            throw new Error('Invalid metrics');
          }
          const cpu = previousCpu !== undefined && data.usage_usec >= previousCpu && time > previousCpuTime
            ? `${((data.usage_usec - previousCpu) / ((time - previousCpuTime) * 1000) * 100).toFixed(1)}%`
            : 'unavailable';
          const ram = (Math.max(0, data.memory_current - data.inactive_file) / 1048576).toFixed(1);
          metrics = `Cgroup CPU (one core): ${cpu} · Cgroup RAM: ${ram} MiB`;
          previousCpu = data.usage_usec;
          previousCpuTime = time;
        })
        .catch(() => {
          metrics = METRICS_UNAVAILABLE;
          previousCpu = undefined;
        })
        .finally(() => {
          clearTimeout(timer);
          if (metricsRequest === controller) metricsRequest = null;
        });
    }
  }, 1000);
}
document.addEventListener('visibilitychange', () => {
  if (document.hidden) {
    hudGeneration++;
    clearInterval(hudTimer);
    metricsRequest?.abort();
    metricsRequest = null;
    document.querySelector('#hud')!.textContent = hudText(0, 0, METRICS_UNAVAILABLE);
    dispatchAudio({ type: 'hidden' });
    if (audio.video.state !== 'suspended') return;
    clearDeadline();
    abandonProbe('the page was hidden');
    setStatus(audioView(audio).status!);
  } else {
    startHud();
    dispatchAudio({ type: 'visible' });
    if (audio.video.state === 'resuming') setStatus(audioView(audio).status!);
  }
});
function checkAccess(current: number) {
  if (access !== 'owner') return;
  fetch('/capabilities', { cache: 'no-store', redirect: 'error', headers: authHeaders() })
    .then((response) => {
      if (response.status !== 401 || current !== epoch) return;
      clearSession();
      clearTimeout(retryTimer);
      setStatus(accessToken ? 'Access token rejected' : 'Access token required');
      setExpanded(true);
      showPanel('connection', true);
      (document.querySelector('#access-token') as HTMLInputElement).focus();
    })
    .catch(() => {});
}
function stored(key: string): string | null {
  try {
    return localStorage.getItem(key);
  } catch (error) {
    return null;
  }
}
function store(key: string, value: string) {
  try {
    localStorage.setItem(key, value);
  } catch (error) {}
}
const scaleButtons: Record<string, Element> = {
  fit: document.querySelector('[data-scale="fit"]')!,
  actual: document.querySelector('[data-scale="actual"]')!,
  sharp: document.querySelector('[data-scale="sharp"]')!,
};
let scaleMode = stored('relay.scale') === 'actual' ? 'actual' : 'fit', sharpPixels = stored('relay.sharp') === '1', dprQuery: MediaQueryList | undefined;
function syncSize() {
  canvasMoved();
  if (scaleMode !== 'actual') {
    canvas.style.width = canvas.style.height = '';
    return;
  }
  const ratio = window.devicePixelRatio || 1;
  canvas.style.width = `${canvas.width / ratio}px`;
  canvas.style.height = `${canvas.height / ratio}px`;
}
function applyScale() {
  document.body.classList.toggle('actual', scaleMode === 'actual');
  canvas.style.imageRendering = sharpPixels ? 'pixelated' : '';
  scaleButtons.fit.setAttribute('aria-pressed', String(scaleMode === 'fit'));
  scaleButtons.actual.setAttribute('aria-pressed', String(scaleMode === 'actual'));
  scaleButtons.sharp.setAttribute('aria-pressed', String(sharpPixels));
  syncSize();
  renderCursor();
}
function setScale(mode: string) {
  scaleMode = mode === 'actual' ? 'actual' : 'fit';
  store('relay.scale', scaleMode);
  applyScale();
}
function toggleSharp() {
  sharpPixels = !sharpPixels;
  store('relay.sharp', sharpPixels ? '1' : '0');
  applyScale();
}
function watchDpr() {
  syncSize();
  dprQuery?.removeEventListener?.('change', watchDpr);
  dprQuery = window.matchMedia?.(`(resolution: ${window.devicePixelRatio || 1}dppx)`);
  dprQuery?.addEventListener?.('change', watchDpr);
}
window.addEventListener('resize', watchDpr);
const metaButton = document.querySelector('#meta-ctrl')!;
function applyMeta() {
  metaButton.setAttribute('aria-pressed', String(metaAsCtrl));
}
function toggleMeta() {
  release();
  metaAsCtrl = !metaAsCtrl;
  store('relay.metaCtrl', metaAsCtrl ? '1' : '0');
  applyMeta();
}
const toolbar = document.querySelector('#toolbar')!,
  toggle = document.querySelector('#toolbar-toggle')!,
  actions = document.querySelector('#toolbar-actions')!,
  dot = document.querySelector('#dot')!,
  panels: Record<string, HTMLElement> = { keys: document.querySelector('#keys-panel')!, connection: document.querySelector('#connection-panel') as HTMLElement };
panels.scale = document.querySelector('#scale-panel') as HTMLElement;
panels.clipboard = document.querySelector('#clipboard-panel') as HTMLElement;
panels.audio = document.querySelector('#audio-panel') as HTMLElement;
function showPanel(name: string | null, open = panels[name!]?.hidden) {
  for (const [key, panel] of Object.entries(panels)) {
    panel.hidden = !(key === name && open);
    toolbar.querySelector(`[data-action="${key}"]`)!.setAttribute('aria-expanded', String(!panel.hidden));
  }
}
function setExpanded(open: boolean) {
  actions.hidden = !open;
  toolbar.classList.toggle('open', open);
  toggle.setAttribute('aria-expanded', String(open));
  if (!open) showPanel(null);
}
function applyControl() {
  const button = actions.querySelector('[data-action="control"]') as HTMLElement;
  button.hidden = access === 'watch';
  const label = viewOnly ? 'Take control' : 'Release control';
  button.setAttribute('aria-pressed', String(!viewOnly));
  button.setAttribute('aria-label', label);
  button.setAttribute('title', label);
  const clipboard = actions.querySelector('[data-action="clipboard"]') as HTMLElement;
  clipboard.hidden = viewOnly || !clipboardAvailable || !navigator.clipboard;
  if (clipboard.hidden && !panels.clipboard.hidden) showPanel(null);
  const input = viewOnly ? 'viewing' : 'controlling';
  if (audio.input !== input) dispatchAudio({ type: 'input', input });
}
function setViewOnly(next: boolean) {
  if (reconnectMode === 'grant-ended' || viewOnly === next || (access === 'watch' && !next)) return;
  release();
  viewOnly = next;
  takeRequested = !next;
  resetClipboardSync();
  applyControl();
  connect();
}
function syncStatus() {
  const text = status.textContent ?? '';
  dot.className = 'dot' + (text.startsWith('Live') ? ' live' : /^(Connecting|Waiting|Paused)/.test(text) ? '' : ' error');
  toggle.setAttribute('title', text);
  toggle.setAttribute('aria-label', `Viewer controls: ${text}`);
}
new MutationObserver(syncStatus).observe(status, { childList: true, characterData: true, subtree: true });
syncStatus();
toggle.addEventListener('click', () => setExpanded(actions.hidden));
/** Downloads a canvas as a PNG named with the local time. */
function saveScreenshot(source: HTMLCanvasElement) {
  source.toBlob((blob) => {
    if (!blob) return;
    const link = document.createElement('a');
    link.href = URL.createObjectURL(blob);
    link.download = `desktop-${new Date().toISOString().replace(/[:.]/g, '-')}.png`;
    link.click();
    setTimeout(() => URL.revokeObjectURL(link.href), 1000);
  }, 'image/png');
}
/** Saves a screenshot of the WebRTC stream, which never lands on the screen canvas. */
function saveRtcScreenshot() {
  const frame = document.createElement('canvas');
  frame.width = video.videoWidth;
  frame.height = video.videoHeight;
  frame.getContext('2d')!.drawImage(video, 0, 0);
  saveScreenshot(frame);
}
const toolbarActions: Record<string, (button: Element) => void> = {
  fullscreen: () => (document.fullscreenElement ? document.exitFullscreen() : document.documentElement.requestFullscreen())
    .catch(() => {}),
  scale: () => showPanel('scale'),
  clipboard: () => showPanel('clipboard'),
  keys: () => showPanel('keys'),
  audio: () => showPanel('audio'),
  connection: () => showPanel('connection'),
  screenshot: () => (isRtcActive() && video.videoWidth ? saveRtcScreenshot() : saveScreenshot(canvas)),
  control: () => setViewOnly(!viewOnly),
  stats: (button) => {
    const panel = document.querySelector('#stats')!;
    panel.hidden = !panel.hidden;
    button.setAttribute('aria-pressed', String(!panel.hidden));
  },
};
actions.addEventListener('click', (e) => {
  const button = (e.target as Element).closest('[data-action]');
  if (button) toolbarActions[(button as HTMLElement).dataset.action!](button);
});
document.addEventListener('fullscreenchange', () => {
  const fullscreen = Boolean(document.fullscreenElement);
  toolbar.querySelector('[data-action="fullscreen"]')!.setAttribute('aria-pressed', String(fullscreen));
  const keyboard = (navigator as Navigator & { keyboard?: { lock(codes: string[]): Promise<void>; unlock(): void } }).keyboard;
  if (fullscreen) keyboard?.lock(['Escape']).catch(() => {});
  else keyboard?.unlock();
  canvasMoved();
  renderCursor();
});
panels.clipboard.addEventListener('click', (e) => {
  const button = (e.target as Element).closest('[data-clipboard]') as HTMLElement | null;
  if (!button) return;
  if (!clipboardSyncAllowed()) return;
  const pull = button.dataset.clipboard === 'pull';
  const current = clipboardEpoch;
  if (!pull) settleAwaitingCopy(false);
  const done = pull ? pullRemoteClipboard(true) : navigator.clipboard.readText().then(async (text) => {
    if (current === clipboardEpoch && !await writeRemoteClipboard(text)) throw new Error('rejected');
  });
  done.then(
    () => { if (current === clipboardEpoch) showPanel(null); },
    () => { if (current === clipboardEpoch) setStatus(pull ? 'Could not copy the remote clipboard' : 'Could not send the clipboard'); },
  );
  focusSurface();
});
panels.scale.addEventListener('click', (e) => {
  const button = (e.target as Element).closest('[data-scale]');
  if (!button) return;
  if ((button as HTMLElement).dataset.scale === 'sharp') toggleSharp();
  else setScale((button as HTMLElement).dataset.scale!);
});
function keepCanvasFocus(e: Event) {
  if ((e.target as Element).closest('[data-hold]') || (e.target as Element).closest('[data-keys]') || (e.target as Element).closest('#meta-ctrl')) e.preventDefault();
}
panels.keys.addEventListener('pointerdown', keepCanvasFocus);
panels.keys.addEventListener('mousedown', keepCanvasFocus);
panels.keys.addEventListener('click', (e) => {
  if ((e.target as Element).closest('#meta-ctrl')) {
    toggleMeta();
    focusSurface();
    return;
  }
  const hold = (e.target as Element).closest('[data-hold]');
  if (hold) {
    const code = keys[(hold as HTMLElement).dataset.hold!];
    if (!dropLatch(code) && holdKey(code)) {
      latched.set(code, hold);
      hold.setAttribute('aria-pressed', 'true');
    }
    focusSurface();
    return;
  }
  const button = (e.target as Element).closest('[data-keys]');
  if (!button) return;
  const codes = (button as HTMLElement).dataset.keys!.split('+').map((name) => keys[name]);
  const pressed: number[] = [];
  for (const code of codes) if (!latched.has(code) && holdKey(code)) pressed.push(code);
  for (const code of pressed.reverse()) releaseKey(code);
  if (codes.some((code) => code < 224)) releaseLatched();
  showPanel(null);
  focusSurface();
});
function replaceAccess(value: string, next: Access) {
  redeeming = '';
  credentialGeneration++;
  stopStream('switching credentials');
  clipboardAvailable = false;
  accessToken = value;
  access = next;
  viewOnly = next === 'watch';
  takeRequested = false;
  resetClipboardSync();
  reconnectMode = 'automatic';
  retry = 0;
  dispatchAudio({ type: 'session-reset' });
  applyControl();
  if (document.hidden && !embeddedStream) {
    setStatus('Paused while hidden');
    return;
  }
  connect();
}
async function redeemJoin(ticket: string) {
  redeeming = ticket;
  const attempt = ++credentialGeneration;
  clearSession();
  stopStream('redeeming join link');
  accessToken = '';
  clipboardAvailable = false;
  reconnectMode = 'grant-ended';
  setStatus('Opening viewer link…');
  try {
    const response = await fetch('/redeem', {
      method: 'POST', cache: 'no-store', redirect: 'error',
      headers: { Authorization: `Bearer ${ticket}` },
    });
    if (attempt !== credentialGeneration) return;
    if (!response.ok) throw new Error('Viewer link expired or already used');
    const body = await response.json();
    const scope = body?.scope;
    if (!validToken(body?.token ?? '') || (scope !== 'owner' && scope !== 'watch' && scope !== 'control')) {
      throw new Error('Viewer link response was invalid');
    }
    if (attempt !== credentialGeneration) return;
    saveSession(body.token, scope);
    replaceAccess(body.token, scope);
  } catch (error: any) {
    if (attempt !== credentialGeneration) return;
    redeeming = '';
    clearSession();
    reconnectMode = 'grant-ended';
    setStatus(error?.message || 'Viewer link expired or already used');
    if (!embeddedStream) {
      setExpanded(true);
      showPanel('connection', true);
    }
  }
}
embeddedStream?.onReady?.(replaceAccess);
panels.connection.addEventListener('submit', (e) => {
  e.preventDefault();
  const input = document.querySelector('#access-token') as HTMLInputElement;
  const parsed = parseCredentialInput(input.value);
  if (parsed.kind === 'invalid' || (parsed.kind !== 'empty' && !trustedPage)) {
    setStatus('Paste a viewer link or 64-character token over HTTPS or a localhost tunnel');
    return;
  }
  input.value = '';
  if (parsed.kind === 'join') {
    if (redeeming === parsed.secret) return;
    void redeemJoin(parsed.secret);
    return;
  }
  if (parsed.kind === 'empty') {
    if (redeeming) return;
    clearSession();
    replaceAccess('', 'owner');
    return;
  }
  saveSession(parsed.secret, parsed.scope);
  replaceAccess(parsed.secret, parsed.scope);
});
audioMute.addEventListener('click', () => dispatchAudio({ type: 'output', choice: audioView(audio).output.muted === 'muted' ? 'on' : 'muted' }));
audioVolume.addEventListener('input', () => changeAudioSettings({ volume: Number(audioVolume.value) / 100 }));
audioBackground.addEventListener('change', () => changeAudioSettings({ background: audioBackground.checked ? 'continue' : 'pause' }));
micMute.addEventListener('click', () => dispatchAudio({ type: audio.mic.state === 'muted' ? 'mic-unmute' : 'mic-mute' }));
micBlock.addEventListener('click', () => dispatchAudio({ type: audio.mic.state === 'blocked' && audio.mic.by === 'user' ? 'mic-unblock' : 'mic-block' }));
micDevice.addEventListener('change', () => changeAudioSettings({ deviceId: micDevice.value }));
for (const [input, key] of micProcessing) input.addEventListener('change', () => changeAudioSettings({ [key]: input.checked ? 'on' : 'off' } as Partial<Omit<AudioSettings, 'output' | 'mic'>>));
audioPill.addEventListener('click', () => {
  if (audioView(audio).output.pill === 'unmute') dispatchAudio({ type: 'output', choice: 'on' });
  focusSurface();
});
micPill.addEventListener('click', () => {
  dispatchAudio({ type: audio.mic.state === 'failed' ? 'mic-retry' : 'mic-allow' });
  focusSurface();
});
for (const name of ['pointerdown', 'keydown']) {
  window.addEventListener(name, () => { if (audio.autoplay !== 'allowed') dispatchAudio({ type: 'gesture' }); }, true);
}
(globalThis as any).navigator?.mediaDevices?.addEventListener?.('devicechange', refreshDevices);
watchMicPermission();
if (!document.hidden) startHud();
applyScale();
applyMeta();
applyControl();
watchDpr();
renderAudio();
if (pendingJoin) {
  void redeemJoin(pendingJoin);
} else if (startupError) {
  reconnectMode = 'grant-ended';
  setStatus(startupError);
  setExpanded(true);
  showPanel('connection', true);
} else {
  connectWhenAudioReady(epoch, connect);
}
audioSupport?.then(() => {
  const connection = pendingAudioConnection;
  pendingAudioConnection = undefined;
  if (connection?.epoch === epoch) connection.open();
});

export { socket, capsLock, connect, reset, setScale, setViewOnly, toggleSharp, watchDpr, toggleMeta, replaceAccess };
