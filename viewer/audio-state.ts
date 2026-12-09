export type Codec = 'opus' | 'pcm' | 'none';
export type Page = 'loopback' | 'remote';
export type InputRole = 'controlling' | 'viewing';
export type Link = 'none' | 'ws' | 'rtc' | 'fallback';
export type Permission = 'granted' | 'prompt' | 'denied';
export type Autoplay = 'unknown' | 'allowed' | 'blocked';
export type Override = 'host' | 'on' | 'off';
export type BackgroundOverride = 'host' | 'continue' | 'pause';
export type OutputChoice = 'auto' | 'on' | 'muted';
export type HostAudio = {
  generation: number; revision: number; output: boolean; microphone: boolean; micDemanded: boolean; loopbackMix: boolean;
  backgroundContinue: boolean; echoCancellation: boolean; noiseSuppression: boolean; autoGainControl: boolean;
};
export type AudioSettings = {
  output: OutputChoice; volume: number; deviceId: string; mic: 'on' | 'muted' | 'blocked';
  background: BackgroundOverride; echoCancellation: Override; noiseSuppression: Override; autoGainControl: Override;
};
export type Unavailable = 'connecting' | 'unsupported' | 'host';
export type AudioOutState =
  | { state: 'unavailable'; reason: Unavailable }
  | { state: 'off'; cause: 'user' | 'loopback' }
  | { state: 'locked' }
  | { state: 'buffering' }
  | { state: 'playing' }
  | { state: 'failed'; reason: string };
export type MicLink = 'attached' | 'grace';
export type MicState =
  | { state: 'unavailable'; reason: Unavailable }
  | { state: 'blocked'; by: 'user' | 'permission' }
  | { state: 'idle' }
  | { state: 'permission-needed' }
  | { state: 'opening'; requestId: number }
  | { state: 'live'; requestId: number; link: MicLink }
  | { state: 'muted'; requestId: number; link: MicLink }
  | { state: 'failed'; reason: string };
export type VideoState = { state: 'active' } | { state: 'suspended'; input: 'released' | 'kept' } | { state: 'resuming' };
export type AudioModel = {
  codec: Codec; page: Page; input: InputRole; link: Link; permission: Permission; micAuthorized: boolean; autoplay: Autoplay;
  host: HostAudio | null; settings: AudioSettings; out: AudioOutState; mic: MicState; video: VideoState; nextRequestId: number;
};
export type TrackMask = { video: boolean; audio: boolean; releaseInput: boolean };
export type MicConstraints = {
  deviceId?: { exact: string }; channelCount: 1; sampleRate: 48000;
  echoCancellation: boolean; noiseSuppression: boolean; autoGainControl: boolean;
};
export type AudioEvent =
  | ({ type: 'host'; link: 'ws' | 'rtc' } & HostAudio)
  | { type: 'link'; link: 'closed' | 'fallback' | 'rtc' }
  | { type: 'input'; input: InputRole }
  | { type: 'permission'; permission: Permission }
  | { type: 'autoplay'; autoplay: 'allowed' | 'blocked' }
  | { type: 'gesture' }
  | { type: 'playout'; level: 'buffering' | 'playing' }
  | { type: 'output-failed'; reason: string }
  | { type: 'output'; choice: 'on' | 'muted' }
  | { type: 'settings'; settings: Partial<Omit<AudioSettings, 'output' | 'mic'>> }
  | { type: 'mic-allow' } | { type: 'mic-retry' }
  | { type: 'mic-opened'; requestId: number }
  | { type: 'mic-denied'; requestId: number }
  | { type: 'mic-error'; requestId: number; reason: string }
  | { type: 'mic-mute' } | { type: 'mic-unmute' } | { type: 'mic-block' } | { type: 'mic-unblock' }
  | { type: 'mic-grace-expired'; requestId: number }
  | { type: 'mic-ended'; requestId: number }
  | { type: 'session-reset' }
  | { type: 'hidden' } | { type: 'visible' } | { type: 'video-resumed' };
export type AudioEffect =
  | { type: 'open-mic'; requestId: number; constraints: MicConstraints }
  | { type: 'stop-mic'; requestId: number }
  | { type: 'start-grace'; requestId: number; ms: number }
  | { type: 'start-output' }
  | { type: 'track-mask'; mask: TrackMask }
  | { type: 'release-input' }
  | { type: 'teardown' }
  | { type: 'reconnect' };
export type AudioView = {
  output: { reason: string; controls: 'enabled' | 'disabled'; muted: 'muted' | 'unmuted'; pill: 'none' | 'unlock' | 'unmute' };
  mic: { label: string; reason: string; controls: 'enabled' | 'disabled'; indicator: 'none' | 'live' | 'muted'; pill: 'none' | 'allow' | 'retry';
    mute: 'mute' | 'unmute'; block: 'block' | 'unblock' };
  status: string | null;
};

export const MIC_GRACE_MS = 2000;

const MIC_SETTING_KEYS = ['deviceId', 'echoCancellation', 'noiseSuppression', 'autoGainControl'] as const;

const BASE_SETTINGS: AudioSettings = {
  output: 'auto', volume: 1, deviceId: '', mic: 'on', background: 'host', echoCancellation: 'host', noiseSuppression: 'host', autoGainControl: 'host',
};

/** Builds the starting model and settles it once without emitting effects. */
export function initialAudio(init: { codec: Codec; page: Page; input: InputRole; permission?: Permission; settings?: Partial<AudioSettings> }): AudioModel {
  const model: AudioModel = {
    codec: init.codec, page: init.page, input: init.input, link: 'none', permission: init.permission ?? 'prompt', micAuthorized: false, autoplay: 'unknown',
    host: null, settings: { ...BASE_SETTINGS, ...init.settings }, out: { state: 'unavailable', reason: 'connecting' },
    mic: { state: 'unavailable', reason: 'connecting' }, video: { state: 'active' }, nextRequestId: 1,
  };
  return settle(model, model.out).model;
}

/** Applies one event, settles the result, and returns the new model with the effects to run. */
export function reduceAudio(model: AudioModel, event: AudioEvent): { model: AudioModel; effects: AudioEffect[] } {
  const effects: AudioEffect[] = [];
  const applied = applyEvent(model, event, effects);
  if (applied === null) return { model, effects: [] };
  const settled = settle(applied, model.out);
  return { model: settled.model, effects: [...effects, ...settled.effects] };
}

/** Resolves the host-owned background and processing bits against the viewer overrides. */
export function effectiveSettings(model: AudioModel): { background: 'continue' | 'pause'; echoCancellation: boolean; noiseSuppression: boolean; autoGainControl: boolean } {
  const host = model.host;
  const background = model.settings.background !== 'host' ? model.settings.background : host === null || host.backgroundContinue ? 'continue' : 'pause';
  return {
    background,
    echoCancellation: resolveOverride(model.settings.echoCancellation, host?.echoCancellation),
    noiseSuppression: resolveOverride(model.settings.noiseSuppression, host?.noiseSuppression),
    autoGainControl: resolveOverride(model.settings.autoGainControl, host?.autoGainControl),
  };
}

/** Builds the `getUserMedia` constraints for the current device and processing settings. */
export function micConstraints(model: AudioModel): MicConstraints {
  const settings = effectiveSettings(model);
  const constraints: MicConstraints = {
    channelCount: 1, sampleRate: 48000, echoCancellation: settings.echoCancellation, noiseSuppression: settings.noiseSuppression, autoGainControl: settings.autoGainControl,
  };
  if (model.settings.deviceId !== '') constraints.deviceId = { exact: model.settings.deviceId };
  return constraints;
}

/** True while output is meant to make sound, buffering included. */
export function audible(model: AudioModel): boolean {
  return model.out.state === 'buffering' || model.out.state === 'playing';
}

/** True while a microphone track is open on either link. */
export function micOpen(model: AudioModel): boolean {
  return isOpen(model.mic);
}

/** True while microphone samples are actually reaching the host. */
export function micSending(model: AudioModel): boolean {
  return model.mic.state === 'live' && model.mic.link === 'attached';
}

function isOpen(mic: MicState): mic is Extract<MicState, { state: 'live' | 'muted' }> {
  return mic.state === 'live' || mic.state === 'muted';
}

function stopIfOpen(mic: MicState, effects: AudioEffect[]): void {
  if (isOpen(mic)) effects.push({ type: 'stop-mic', requestId: mic.requestId });
}

function stop(mic: MicState, next: MicState, effects: AudioEffect[]): MicState {
  stopIfOpen(mic, effects);
  return next;
}

/** Describes the output, microphone, and status surfaces for the current model. */
export function audioView(model: AudioModel): AudioView {
  const status = model.video.state === 'suspended' ? 'Video paused while hidden · audio continues' : model.video.state === 'resuming' ? 'Resuming video…' : null;
  return { output: outputView(model.out), mic: micView(model), status };
}

function resolveOverride(override: Override, host: boolean | undefined): boolean {
  if (override === 'on') return true;
  if (override === 'off') return false;
  return host ?? true;
}

function controlling(model: AudioModel): boolean {
  return model.input === 'controlling' && !(model.video.state === 'suspended' && model.video.input === 'released');
}

function wanted(model: AudioModel): boolean {
  return model.host !== null && model.host.microphone && model.host.micDemanded && controlling(model);
}

function trackMask(video: boolean, releaseInput = false): AudioEffect {
  return { type: 'track-mask', mask: { video, audio: true, releaseInput } };
}

function settle(model: AudioModel, previous: AudioOutState): { model: AudioModel; effects: AudioEffect[] } {
  const effects: AudioEffect[] = [];
  const out = settleOut(model);
  if (out.state === 'buffering' && previous.state !== 'buffering' && previous.state !== 'playing') effects.push({ type: 'start-output' });
  const base: AudioModel = { ...model, out };
  let nextRequestId = model.nextRequestId;
  const allocate = () => nextRequestId++;
  let video = base.video;
  let mic = settleMic({ ...base, video }, base.mic, allocate, effects);
  if (video.state === 'suspended' && video.input === 'kept' && mic.state !== 'live') {
    video = { state: 'suspended', input: 'released' };
    if (base.host !== null) effects.push(trackMask(false, true));
    mic = settleMic({ ...base, video }, mic, allocate, effects);
  }
  return { model: { ...base, mic, video, nextRequestId }, effects };
}

function settleMic(model: AudioModel, mic: MicState, allocate: () => number, effects: AudioEffect[]): MicState {
  let current = mic;
  for (let pass = 0; pass < 4; pass++) {
    const next = stepMic(model, current, allocate, effects);
    if (next === current) break;
    current = next;
  }
  return current;
}

function settleOut(model: AudioModel): AudioOutState {
  if (model.codec === 'none') return { state: 'unavailable', reason: 'unsupported' };
  const host = model.host;
  if (host === null) return { state: 'unavailable', reason: 'connecting' };
  if (!host.output) return { state: 'unavailable', reason: 'host' };
  if (model.out.state === 'failed') return model.out;
  if (model.settings.output === 'muted') return { state: 'off', cause: 'user' };
  if (model.settings.output === 'auto' && host.loopbackMix && model.page === 'loopback') return { state: 'off', cause: 'loopback' };
  if (model.autoplay === 'blocked') return { state: 'locked' };
  return model.out.state === 'playing' ? { state: 'playing' } : { state: 'buffering' };
}

function stepMic(model: AudioModel, mic: MicState, allocate: () => number, effects: AudioEffect[]): MicState {
  const host = model.host;
  if (model.codec === 'none') {
    if (mic.state === 'unavailable' && mic.reason === 'unsupported') return mic;
    return stop(mic, { state: 'unavailable', reason: 'unsupported' }, effects);
  }
  if (model.settings.mic === 'blocked') {
    if (mic.state === 'blocked' && mic.by === 'user') return mic;
    return stop(mic, { state: 'blocked', by: 'user' }, effects);
  }
  if (isOpen(mic) && mic.link === 'grace') {
    if (!controlling(model)) return stop(mic, { state: 'idle' }, effects);
    if (host === null) return mic;
    if (!host.microphone) return stop(mic, { state: 'unavailable', reason: 'host' }, effects);
    if (wanted(model)) return { ...mic, link: 'attached' };
    return stop(mic, { state: 'idle' }, effects);
  }
  if (host === null) {
    if (mic.state === 'blocked' || (mic.state === 'unavailable' && mic.reason === 'connecting')) return mic;
    return stop(mic, { state: 'unavailable', reason: 'connecting' }, effects);
  }
  if (!host.microphone) {
    if (mic.state === 'unavailable' && mic.reason === 'host') return mic;
    return stop(mic, { state: 'unavailable', reason: 'host' }, effects);
  }
  if (mic.state === 'unavailable') return { state: 'idle' };
  if (mic.state === 'idle') {
    if (!wanted(model)) return mic;
    if (model.permission === 'denied') return { state: 'blocked', by: 'permission' };
    if (model.micAuthorized && model.permission === 'granted') return openMic(model, allocate(), effects);
    return { state: 'permission-needed' };
  }
  if (mic.state === 'permission-needed') {
    if (!wanted(model)) return { state: 'idle' };
    if (model.permission === 'denied') return { state: 'blocked', by: 'permission' };
    if (model.micAuthorized && model.permission === 'granted') return openMic(model, allocate(), effects);
    return mic;
  }
  if (mic.state === 'opening') return wanted(model) ? mic : { state: 'idle' };
  if (isOpen(mic)) {
    if (wanted(model)) return mic;
    return stop(mic, { state: 'idle' }, effects);
  }
  if (mic.state === 'blocked' && mic.by === 'permission' && model.permission !== 'denied') return { state: 'idle' };
  if (mic.state === 'failed' && !wanted(model)) return { state: 'idle' };
  return mic;
}

function openMic(model: AudioModel, requestId: number, effects: AudioEffect[]): MicState {
  effects.push({ type: 'open-mic', requestId, constraints: micConstraints(model) });
  return { state: 'opening', requestId };
}

function requestMic(model: AudioModel, effects: AudioEffect[]): AudioModel {
  const requestId = model.nextRequestId;
  return { ...model, mic: openMic(model, requestId, effects), nextRequestId: requestId + 1 };
}

function applyEvent(model: AudioModel, event: AudioEvent, effects: AudioEffect[]): AudioModel | null {
  switch (event.type) {
    case 'host': {
      const { type, link, ...host } = event;
      const fresh = model.host === null || model.host.generation !== host.generation;
      let out = model.out;
      if (out.state === 'failed' && fresh) out = { state: 'buffering' };
      if (fresh && model.video.state === 'suspended') effects.push(trackMask(false, model.video.input === 'released'));
      if (fresh && model.video.state === 'resuming') effects.push(trackMask(true));
      return { ...model, host, link, out };
    }
    case 'link': {
      if (event.link === 'closed') {
        if (model.link === 'fallback') return null;
        return { ...model, host: null, link: 'none' };
      }
      if (event.link === 'rtc') return { ...model, link: 'rtc' };
      let mic = model.mic;
      if (isOpen(mic) && mic.link === 'attached') {
        effects.push({ type: 'start-grace', requestId: mic.requestId, ms: MIC_GRACE_MS });
        mic = { ...mic, link: 'grace' };
      } else if (mic.state === 'opening' || mic.state === 'permission-needed') mic = { state: 'idle' };
      return { ...model, host: null, link: 'fallback', mic };
    }
    case 'input':
      return { ...model, input: event.input };
    case 'permission':
      return { ...model, permission: event.permission };
    case 'autoplay':
      return { ...model, autoplay: event.autoplay };
    case 'gesture':
      return { ...model, autoplay: 'allowed' };
    case 'playout':
      return model.out.state === 'buffering' || model.out.state === 'playing' ? { ...model, out: { state: event.level } } : model;
    case 'output-failed':
      return { ...model, out: { state: 'failed', reason: event.reason } };
    case 'output': {
      const settings = { ...model.settings, output: event.choice };
      const out: AudioOutState = model.out.state === 'failed' && event.choice === 'on' ? { state: 'buffering' } : model.out;
      return { ...model, settings, out };
    }
    case 'settings': {
      const settings = { ...model.settings, ...event.settings };
      settings.volume = Math.min(1, Math.max(0, settings.volume));
      const changed = MIC_SETTING_KEYS.some((key) => {
        const value = event.settings[key];
        return value !== undefined && value !== model.settings[key];
      });
      const mic = model.mic;
      if (!changed || !isOpen(mic)) return { ...model, settings };
      stopIfOpen(mic, effects);
      return requestMic({ ...model, settings }, effects);
    }
    case 'mic-allow':
      return model.mic.state === 'permission-needed' ? requestMic({ ...model, micAuthorized: true }, effects) : model;
    case 'session-reset': {
      stopIfOpen(model.mic, effects);
      return {
        ...model, link: 'none', host: null, micAuthorized: false,
        mic: { state: 'unavailable', reason: 'connecting' }, video: { state: 'active' },
      };
    }
    case 'mic-retry':
      return model.mic.state === 'failed' ? { ...model, mic: { state: 'idle' } } : model;
    case 'mic-opened': {
      const mic = model.mic;
      if (mic.state === 'opening' && mic.requestId === event.requestId) {
        const opened: MicState = model.settings.mic === 'muted'
          ? { state: 'muted', requestId: mic.requestId, link: 'attached' }
          : { state: 'live', requestId: mic.requestId, link: 'attached' };
        return { ...model, permission: 'granted', mic: opened };
      }
      effects.push({ type: 'stop-mic', requestId: event.requestId });
      return { ...model, permission: 'granted' };
    }
    case 'mic-denied': {
      const mic = model.mic;
      const blocked = mic.state === 'opening' && mic.requestId === event.requestId;
      return { ...model, permission: 'denied', mic: blocked ? { state: 'blocked', by: 'permission' } : mic };
    }
    case 'mic-error': {
      const mic = model.mic;
      return mic.state === 'opening' && mic.requestId === event.requestId ? { ...model, mic: { state: 'failed', reason: event.reason } } : model;
    }
    case 'mic-mute': {
      if (model.settings.mic === 'blocked') return model;
      const settings: AudioSettings = { ...model.settings, mic: 'muted' };
      const mic: MicState = model.mic.state === 'live' ? { ...model.mic, state: 'muted' } : model.mic;
      return { ...model, settings, mic };
    }
    case 'mic-unmute': {
      if (model.settings.mic === 'blocked') return model;
      const settings: AudioSettings = { ...model.settings, mic: 'on' };
      const mic: MicState = model.mic.state === 'muted' ? { ...model.mic, state: 'live' } : model.mic;
      return { ...model, settings, mic };
    }
    case 'mic-block': {
      const settings: AudioSettings = { ...model.settings, mic: 'blocked' };
      const mic = model.mic;
      if (isOpen(mic)) return { ...model, settings, mic: stop(mic, { state: 'blocked', by: 'user' }, effects) };
      return { ...model, settings, mic: { state: 'blocked', by: 'user' } };
    }
    case 'mic-unblock': {
      if (model.settings.mic !== 'blocked' && !(model.mic.state === 'blocked' && model.mic.by === 'user')) return model;
      const settings: AudioSettings = { ...model.settings, mic: 'on' };
      return { ...model, settings, mic: { state: 'idle' } };
    }
    case 'mic-grace-expired': {
      const mic = model.mic;
      if (!isOpen(mic) || mic.link !== 'grace' || mic.requestId !== event.requestId) return model;
      return { ...model, mic: stop(mic, { state: 'idle' }, effects) };
    }
    case 'mic-ended': {
      const mic = model.mic;
      if (!isOpen(mic) || mic.requestId !== event.requestId) return model;
      return { ...model, mic: stop(mic, { state: 'failed', reason: 'the microphone stopped' }, effects) };
    }
    case 'hidden': {
      if (model.video.state === 'suspended') return model;
      const live = model.mic.state === 'live';
      if (effectiveSettings(model).background === 'continue' && model.host !== null && (audible(model) || live)) {
        effects.push({ type: 'release-input' });
        effects.push(trackMask(false, !live));
        return { ...model, video: { state: 'suspended', input: live ? 'kept' : 'released' } };
      }
      effects.push({ type: 'teardown' });
      return { ...model, video: { state: 'active' } };
    }
    case 'visible': {
      if (model.video.state === 'suspended') {
        if (model.host !== null) {
          effects.push(trackMask(true));
          return { ...model, video: { state: 'resuming' } };
        }
        if (model.link === 'fallback') return { ...model, video: { state: 'resuming' } };
        effects.push({ type: 'reconnect' });
        return { ...model, video: { state: 'active' } };
      }
      if (model.video.state === 'active') effects.push({ type: 'reconnect' });
      return model;
    }
    case 'video-resumed':
      return model.video.state === 'resuming' ? { ...model, video: { state: 'active' } } : model;
  }
}

function outputView(out: AudioOutState): AudioView['output'] {
  switch (out.state) {
    case 'unavailable': {
      const reason = out.reason === 'connecting' ? 'Waiting for the stream' : out.reason === 'unsupported' ? 'This browser cannot play stream audio' : 'Desktop audio is off on this host';
      return { reason, controls: 'disabled', muted: 'muted', pill: 'none' };
    }
    case 'off':
      return out.cause === 'user'
        ? { reason: '', controls: 'enabled', muted: 'muted', pill: 'none' }
        : { reason: 'Muted to avoid echo on this computer', controls: 'enabled', muted: 'muted', pill: 'unmute' };
    case 'locked':
      return { reason: 'Click anywhere to turn on audio', controls: 'enabled', muted: 'muted', pill: 'unlock' };
    case 'failed':
      return { reason: `Audio failed: ${out.reason}`, controls: 'enabled', muted: 'muted', pill: 'none' };
    case 'buffering':
    case 'playing':
      return { reason: '', controls: 'enabled', muted: 'unmuted', pill: 'none' };
  }
}

function micView(model: AudioModel): AudioView['mic'] {
  const base: AudioView['mic'] = { label: 'Microphone', reason: '', controls: 'enabled', indicator: 'none', pill: 'none', mute: 'mute', block: 'block' };
  const mic = model.mic;
  switch (mic.state) {
    case 'unavailable':
      return {
        ...base, controls: 'disabled',
        reason: mic.reason === 'connecting' ? 'Waiting for the stream' : mic.reason === 'unsupported' ? 'This browser cannot send microphone audio' : 'The microphone is off on this host',
      };
    case 'blocked':
      return { ...base, label: 'Microphone blocked', reason: mic.by === 'permission' ? 'Microphone permission is denied in this browser' : '', block: 'unblock' };
    case 'idle':
      return { ...base, label: 'Microphone off', reason: controlling(model) ? 'Turns on when a remote app uses the microphone' : 'Only the viewer in control can use the microphone' };
    case 'permission-needed':
      return { ...base, label: 'Microphone requested', reason: 'A remote app wants your microphone', pill: 'allow' };
    case 'opening':
      return { ...base, label: 'Opening microphone…' };
    case 'live':
      return { ...base, label: 'Microphone live', indicator: 'live' };
    case 'muted':
      return { ...base, label: 'Microphone muted', indicator: 'muted', mute: 'unmute' };
    case 'failed':
      return { ...base, label: 'Microphone failed', reason: mic.reason, pill: 'retry' };
  }
}
