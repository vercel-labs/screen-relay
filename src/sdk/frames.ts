import { RelayError } from '../protocol/index.js';
import type { DamageEvent, DamageEventStream, DamageRect } from './events.js';

/** Why a frame was sent: the first view, a settled change, or `maxIdleMs` passing without one. */
export type FrameReason = 'initial' | 'change' | 'idle';

/** A screenshot and the changes since the previous frame. `width`, `height`, and `rects` are in desktop pixels, even when `image` is scaled down. */
export interface ScreenFrame {
  image: Uint8Array;
  reason: FrameReason;
  changedPct: number;
  rects: DamageRect[];
  width: number;
  height: number;
  sequence: number;
}

/** When to send a frame. */
export interface FrameTiming { minChangedPct: number; debounceMs: number; maxWaitMs: number; maxIdleMs: number }

type State =
  | { phase: 'capturing'; reason: FrameReason; change: Change }
  | { phase: 'watching' }
  | { phase: 'settling' }
  | { phase: 'closed'; error: unknown };

const MAX_RECTS = 256;
const BUSY_RETRY_MS = 50;

/** Returns the parts of `rect` that `cover` does not overlap. */
function uncovered(rect: DamageRect, cover: DamageRect): DamageRect[] {
  const right = rect.x + rect.width, bottom = rect.y + rect.height;
  const x0 = Math.max(rect.x, cover.x), y0 = Math.max(rect.y, cover.y);
  const x1 = Math.min(right, cover.x + cover.width), y1 = Math.min(bottom, cover.y + cover.height);
  if (x0 >= x1 || y0 >= y1) return [rect];
  return [
    { x: rect.x, y: rect.y, width: rect.width, height: y0 - rect.y },
    { x: rect.x, y: y1, width: rect.width, height: bottom - y1 },
    { x: rect.x, y: y0, width: x0 - rect.x, height: y1 - y0 },
    { x: x1, y: y0, width: right - x1, height: y1 - y0 },
  ].filter(part => part.width > 0 && part.height > 0);
}

/** Returns the smallest rectangle that contains every one of `rects`. */
function bounds(rects: DamageRect[]): DamageRect {
  const x = Math.min(...rects.map(rect => rect.x)), y = Math.min(...rects.map(rect => rect.y));
  const right = Math.max(...rects.map(rect => rect.x + rect.width)), bottom = Math.max(...rects.map(rect => rect.y + rect.height));
  return { x, y, width: right - x, height: bottom - y };
}

/** The screen area changed since a frame, held as rectangles that never overlap so that no pixel counts twice. */
class Change {
  rects: DamageRect[] = [];
  reachedAt?: number;
  lastAt = 0;

  constructor(readonly width: number, readonly height: number, public sequence = 0) {}

  get pct(): number {
    return this.rects.reduce((area, rect) => area + rect.width * rect.height, 0) / (this.width * this.height) * 100;
  }

  fill(): this {
    this.rects = [{ x: 0, y: 0, width: this.width, height: this.height }];
    return this;
  }

  /** Adds each rectangle's new area, and falls back to one bounding box above `MAX_RECTS`. */
  add(rects: DamageRect[]): void {
    for (const rect of rects) {
      let parts = [rect];
      for (const known of this.rects) parts = parts.flatMap(part => uncovered(part, known));
      this.rects.push(...parts);
      if (this.rects.length > MAX_RECTS) this.rects = [bounds(this.rects)];
    }
  }
}

/** Decides when the next frame is due. `watching` waits for enough change or `maxIdleMs`, `settling` waits for the change to stop or `maxWaitMs`, `capturing` counts new damage toward the next frame, and `closed` is final. */
class FrameGate {
  private state: State;
  private unsent: Change;
  private frameAt = 0;
  private wake: () => void = () => {};

  constructor(private readonly timing: FrameTiming, surface: { width: number; height: number }) {
    this.unsent = new Change(surface.width, surface.height);
    this.state = { phase: 'capturing', reason: 'initial', change: new Change(surface.width, surface.height).fill() };
  }

  /** Records damage and moves `watching` to `settling` once enough of the screen has changed. */
  damage(event: DamageEvent): void {
    const now = performance.now();
    const resized = event.width !== this.unsent.width || event.height !== this.unsent.height;
    if (resized) this.unsent = new Change(event.width, event.height);
    if (event.full || resized) this.unsent.fill();
    else this.unsent.add(event.rects);
    this.unsent.sequence = event.sequence;
    this.unsent.lastAt = now;
    if (this.unsent.pct >= this.timing.minChangedPct) this.unsent.reachedAt ??= now;
    if (this.state.phase === 'watching') this.watch();
    this.wake();
  }

  close(error: unknown): void {
    if (this.state.phase === 'closed') return;
    this.state = { phase: 'closed', error };
    this.wake();
  }

  /** Waits until a frame is due, enters `capturing`, and returns what the frame covers. */
  async due(): Promise<{ reason: FrameReason; change: Change }> {
    for (;;) {
      if (this.state.phase === 'closed') throw this.state.error;
      if (this.state.phase === 'capturing') return this.state;
      const wait = this.deadline(this.state.phase) - performance.now();
      if (wait <= 0) {
        this.state = { phase: 'capturing', reason: this.state.phase === 'settling' ? 'change' : 'idle', change: this.unsent };
        this.unsent = new Change(this.unsent.width, this.unsent.height, this.unsent.sequence);
        return this.state;
      }
      await new Promise<void>(resolve => {
        const timer = setTimeout(resolve, wait);
        this.wake = () => { clearTimeout(timer); resolve(); };
      });
    }
  }

  /** Leaves `capturing` once the frame's image has arrived. */
  captured(): void {
    if (this.state.phase === 'closed') throw this.state.error;
    this.frameAt = performance.now();
    this.watch();
  }

  private watch(): void {
    this.state = { phase: this.unsent.reachedAt === undefined ? 'watching' : 'settling' };
  }

  private deadline(phase: 'watching' | 'settling'): number {
    const { debounceMs, maxWaitMs, maxIdleMs } = this.timing;
    if (phase === 'watching') return this.frameAt + maxIdleMs;
    return Math.min(this.unsent.lastAt + debounceMs, this.unsent.reachedAt! + maxWaitMs);
  }
}

/** Takes a screenshot, retrying for up to `timeout` milliseconds while another client's screenshot is running. */
async function captureWhenFree(capture: () => Promise<Uint8Array>, timeout: number): Promise<Uint8Array> {
  const giveUpAt = performance.now() + timeout;
  for (;;) {
    try { return await capture(); }
    catch (error) {
      if (!(error instanceof RelayError) || error.reason !== 'busy' || performance.now() >= giveUpAt) throw error;
    }
    await new Promise(resolve => setTimeout(resolve, BUSY_RETRY_MS));
  }
}

/** Yields a frame at the start, after each settled change, and every `maxIdleMs` without one. Damage is tracked between reads, and each image is taken when the caller asks for it. */
export async function* watchFrames(
  open: () => Promise<DamageEventStream>, capture: () => Promise<Uint8Array>, timing: FrameTiming, timeout: number,
): AsyncGenerator<ScreenFrame, void, undefined> {
  const events = await open();
  const gate = new FrameGate(timing, events.surface);
  void (async () => {
    for await (const event of events) gate.damage(event);
    throw new RelayError('disconnected', 'The damage event stream closed.');
  })().catch(error => gate.close(error));
  try {
    for (;;) {
      const { reason, change } = await gate.due();
      const image = await captureWhenFree(capture, timeout);
      gate.captured();
      yield { image, reason, changedPct: change.pct, rects: change.rects, width: change.width, height: change.height, sequence: change.sequence };
    }
  } finally { events.close(); }
}
