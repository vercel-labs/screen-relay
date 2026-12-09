declare const sampleRate: number;
declare function registerProcessor(name: string, processorCtor: new (options?: any) => AudioWorkletProcessor): void;
declare class AudioWorkletProcessor {
  readonly port: MessagePort;
  constructor(options?: any);
}

export const PLAYOUT_TARGET_MS = 60;
export const PLAYOUT_CAP_MS = 150;
export const RAMP_MS = 2.5;

/** Bounded stereo ring that buffers playout frames and fades in and out without clicks. */
export class PlayoutRing {
  private readonly channels: [Float32Array, Float32Array];
  private readonly capacity: number;
  private readonly target: number;
  private readonly ramp: number;
  private readIndex = 0;
  private writeIndex = 0;
  private count = 0;
  private currentLevel: 'buffering' | 'playing' = 'buffering';
  private gain = 0;
  private underrunCount = 0;
  private droppedCount = 0;

  constructor(rate: number) {
    this.capacity = Math.round(rate * PLAYOUT_CAP_MS / 1000);
    this.target = Math.round(rate * PLAYOUT_TARGET_MS / 1000);
    this.ramp = Math.max(1, Math.round(rate * RAMP_MS / 1000));
    this.channels = [new Float32Array(this.capacity), new Float32Array(this.capacity)];
  }

  get level(): 'buffering' | 'playing' {
    return this.currentLevel;
  }

  get buffered(): number {
    return this.count;
  }

  get underruns(): number {
    return this.underrunCount;
  }

  get dropped(): number {
    return this.droppedCount;
  }

  push(left: Float32Array, right: Float32Array): void {
    let offset = 0;
    let length = Math.min(left.length, right.length);
    if (this.count + length > this.capacity) {
      const drop = this.count + length - this.target;
      const fromStored = Math.min(drop, this.count);
      this.readIndex = (this.readIndex + fromStored) % this.capacity;
      this.count -= fromStored;
      const fromChunk = Math.min(drop - fromStored, length);
      offset = fromChunk;
      length -= fromChunk;
      this.droppedCount += fromStored + fromChunk;
    }
    for (let i = 0; i < length; i += 1) {
      const slot = (this.writeIndex + i) % this.capacity;
      this.channels[0][slot] = left[offset + i];
      this.channels[1][slot] = right[offset + i];
    }
    this.writeIndex = (this.writeIndex + length) % this.capacity;
    this.count += length;
  }

  pull(left: Float32Array, right: Float32Array): void {
    const frames = Math.min(left.length, right.length);
    if (this.currentLevel === 'buffering') {
      if (this.count < this.target) {
        left.fill(0, 0, frames);
        right.fill(0, 0, frames);
        return;
      }
      this.currentLevel = 'playing';
      this.gain = 0;
    }
    const available = this.count;
    const copied = Math.min(frames, available);
    for (let i = 0; i < copied; i += 1) {
      const slot = (this.readIndex + i) % this.capacity;
      left[i] = this.channels[0][slot] * this.gain;
      right[i] = this.channels[1][slot] * this.gain;
      this.gain = Math.min(1, this.gain + 1 / this.ramp);
    }
    this.readIndex = (this.readIndex + copied) % this.capacity;
    this.count -= copied;
    if (available < frames) {
      const fade = Math.min(copied, this.ramp);
      for (let i = 0; i < fade; i += 1) {
        const factor = (fade - i - 1) / fade;
        left[copied - fade + i] *= factor;
        right[copied - fade + i] *= factor;
      }
      left.fill(0, copied, frames);
      right.fill(0, copied, frames);
      this.underrunCount += 1;
      this.currentLevel = 'buffering';
      this.gain = 0;
    }
  }

  flush(): void {
    this.readIndex = 0;
    this.writeIndex = 0;
    this.count = 0;
    this.currentLevel = 'buffering';
    this.gain = 0;
  }
}

/** Downmixes multichannel input to mono and emits fixed-size frames. */
export class MicChunker {
  private readonly frame: Float32Array;
  private filled = 0;

  constructor(private readonly frameSize: number) {
    this.frame = new Float32Array(frameSize);
  }

  push(channels: Float32Array[]): Float32Array[] {
    const frames: Float32Array[] = [];
    if (!channels.length) return frames;
    let length = channels[0].length;
    for (let channel = 1; channel < channels.length; channel += 1) length = Math.min(length, channels[channel].length);
    const scale = 1 / channels.length;
    let offset = 0;
    while (offset < length) {
      const take = Math.min(length - offset, this.frameSize - this.filled);
      for (let i = 0; i < take; i += 1) {
        let sum = 0;
        for (let channel = 0; channel < channels.length; channel += 1) sum += channels[channel][offset + i];
        this.frame[this.filled + i] = sum * scale;
      }
      this.filled += take;
      offset += take;
      if (this.filled === this.frameSize) {
        frames.push(this.frame.slice());
        this.filled = 0;
      }
    }
    return frames;
  }
}

type PlayoutMessage =
  | { type: 'frame'; left: Float32Array; right: Float32Array }
  | { type: 'flush' };

class RelayPlayoutProcessor extends AudioWorkletProcessor {
  private readonly ring: PlayoutRing;
  private scratch = new Float32Array(128);
  private lastLevel: 'buffering' | 'playing';

  constructor() {
    super();
    this.ring = new PlayoutRing(sampleRate);
    this.lastLevel = this.ring.level;
    this.port.onmessage = (event: MessageEvent<PlayoutMessage>) => {
      const message = event.data;
      if (message.type === 'frame') this.ring.push(message.left, message.right);
      else if (message.type === 'flush') this.ring.flush();
    };
  }

  process(_inputs: Float32Array[][], outputs: Float32Array[][]): boolean {
    const output = outputs[0];
    if (output && output.length) {
      const left = output[0];
      let right = output[1];
      if (!right) {
        if (this.scratch.length < left.length) this.scratch = new Float32Array(left.length);
        right = this.scratch.subarray(0, left.length);
      }
      this.ring.pull(left, right);
    }
    if (this.ring.level !== this.lastLevel) {
      this.lastLevel = this.ring.level;
      this.port.postMessage({
        type: 'level',
        level: this.ring.level,
        underruns: this.ring.underruns,
        dropped: this.ring.dropped,
        bufferedMs: (this.ring.buffered / sampleRate) * 1000,
      });
    }
    return true;
  }
}

class RelayCaptureProcessor extends AudioWorkletProcessor {
  private readonly chunker = new MicChunker(Math.round(sampleRate / 50));

  process(inputs: Float32Array[][]): boolean {
    const input = inputs[0];
    if (input && input.length) {
      for (const samples of this.chunker.push(input)) this.port.postMessage({ type: 'mic', samples }, [samples.buffer]);
    }
    return true;
  }
}

registerProcessor('relay-playout', RelayPlayoutProcessor);
registerProcessor('relay-capture', RelayCaptureProcessor);
