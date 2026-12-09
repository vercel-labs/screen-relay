import assert from 'node:assert/strict';
import { describe, test } from 'node:test';
import { build } from 'esbuild';

const bundled = await build({ entryPoints: ['viewer/audio-state.ts'], bundle: true, write: false, format: 'esm', platform: 'neutral' });
const {
  initialAudio, reduceAudio, effectiveSettings, micConstraints, audible, micOpen, micSending, audioView, MIC_GRACE_MS,
} = await import('data:text/javascript;base64,' + Buffer.from(bundled.outputFiles[0].text).toString('base64'));

const BASE_CONSTRAINTS = { channelCount: 1, sampleRate: 48000, echoCancellation: true, noiseSuppression: true, autoGainControl: true };

function start(options = {}) {
  return initialAudio({ codec: 'opus', page: 'remote', input: 'controlling', ...options });
}

function host(overrides = {}) {
  return {
    type: 'host', link: 'ws', generation: 1, revision: 1, output: true, microphone: true, micDemanded: false, loopbackMix: false,
    backgroundContinue: true, echoCancellation: true, noiseSuppression: true, autoGainControl: true, ...overrides,
  };
}

function play(model, ...events) {
  return events.reduce((current, event) => reduceAudio(current, event).model, model);
}

function playing() {
  return play(start(), host(), { type: 'playout', level: 'playing' });
}

function openingMic() {
  return play(start({ permission: 'granted' }), host({ micDemanded: true }), { type: 'mic-allow' });
}

function liveMic() {
  return reduceAudio(openingMic(), { type: 'mic-opened', requestId: 1 }).model;
}

function graceMic() {
  return reduceAudio(liveMic(), { type: 'link', link: 'fallback' }).model;
}

describe('audio reducer', () => {
  test('builds the documented defaults and merges overrides', () => {
    const model = start();
    assert.equal(model.codec, 'opus');
    assert.equal(model.link, 'none');
    assert.equal(model.permission, 'prompt');
    assert.equal(model.autoplay, 'unknown');
    assert.equal(model.host, null);
    assert.deepEqual(model.settings, {
      output: 'auto', volume: 1, deviceId: '', mic: 'on', background: 'host', echoCancellation: 'host', noiseSuppression: 'host', autoGainControl: 'host',
    });
    assert.deepEqual(model.out, { state: 'unavailable', reason: 'connecting' });
    assert.deepEqual(model.mic, { state: 'unavailable', reason: 'connecting' });
    assert.deepEqual(model.video, { state: 'active' });
    assert.equal(model.nextRequestId, 1);
    const custom = initialAudio({ codec: 'pcm', page: 'loopback', input: 'viewing', permission: 'denied', settings: { output: 'muted', volume: 0.4 } });
    assert.equal(custom.codec, 'pcm');
    assert.equal(custom.page, 'loopback');
    assert.equal(custom.input, 'viewing');
    assert.equal(custom.permission, 'denied');
    assert.equal(custom.settings.output, 'muted');
    assert.equal(custom.settings.volume, 0.4);
    assert.deepEqual(custom.out, { state: 'unavailable', reason: 'connecting' });
  });

  test('auto-plays on a remote page once the host snapshot arrives', () => {
    const { model, effects } = reduceAudio(start(), host());
    assert.equal(model.link, 'ws');
    assert.deepEqual(model.host, {
      generation: 1, revision: 1, output: true, microphone: true, micDemanded: false, loopbackMix: false,
      backgroundContinue: true, echoCancellation: true, noiseSuppression: true, autoGainControl: true,
    });
    assert.deepEqual(model.out, { state: 'buffering' });
    assert.deepEqual(effects, [{ type: 'start-output' }]);
    const { model: running, effects: playEffects } = reduceAudio(model, { type: 'playout', level: 'playing' });
    assert.deepEqual(running.out, { state: 'playing' });
    assert.deepEqual(playEffects, []);
    assert.equal(audioView(running).output.muted, 'unmuted');
    assert.equal(audioView(running).output.reason, '');
  });

  test('mutes a loopback page that shares the host mix while a remote page plays', () => {
    const loopback = reduceAudio(initialAudio({ codec: 'opus', page: 'loopback', input: 'controlling' }), host({ loopbackMix: true })).model;
    assert.deepEqual(loopback.out, { state: 'off', cause: 'loopback' });
    assert.deepEqual(audioView(loopback).output, {
      reason: 'Muted to avoid echo on this computer', controls: 'enabled', muted: 'muted', pill: 'unmute',
    });
    const remote = reduceAudio(start(), host({ loopbackMix: true })).model;
    assert.deepEqual(remote.out, { state: 'buffering' });
  });

  test('turning output on unmutes a loopback page and muting turns it off', () => {
    const loopback = reduceAudio(initialAudio({ codec: 'opus', page: 'loopback', input: 'controlling' }), host({ loopbackMix: true })).model;
    const { model } = reduceAudio(loopback, { type: 'output', choice: 'on' });
    assert.equal(model.settings.output, 'on');
    assert.deepEqual(model.out, { state: 'buffering' });
    assert.equal(audioView(model).output.muted, 'unmuted');
    const muted = reduceAudio(playing(), { type: 'output', choice: 'muted' }).model;
    assert.deepEqual(muted.out, { state: 'off', cause: 'user' });
    assert.deepEqual(audioView(muted).output, { reason: '', controls: 'enabled', muted: 'muted', pill: 'none' });
  });

  test('locks output when autoplay is blocked and resumes on a gesture', () => {
    const blocked = reduceAudio(play(start(), host()), { type: 'autoplay', autoplay: 'blocked' });
    assert.deepEqual(blocked.model.out, { state: 'locked' });
    assert.deepEqual(blocked.effects, []);
    assert.deepEqual(audioView(blocked.model).output, {
      reason: 'Click anywhere to turn on audio', controls: 'enabled', muted: 'muted', pill: 'unlock',
    });
    const gesture = reduceAudio(blocked.model, { type: 'gesture' });
    assert.equal(gesture.model.autoplay, 'allowed');
    assert.deepEqual(gesture.model.out, { state: 'buffering' });
    assert.deepEqual(gesture.effects, [{ type: 'start-output' }]);
  });

  test('reports the host audio switches with the exact reasons', () => {
    const { model } = reduceAudio(start(), host({ output: false, microphone: false }));
    assert.deepEqual(model.out, { state: 'unavailable', reason: 'host' });
    assert.deepEqual(model.mic, { state: 'unavailable', reason: 'host' });
    const view = audioView(model);
    assert.deepEqual(view.output, { reason: 'Desktop audio is off on this host', controls: 'disabled', muted: 'muted', pill: 'none' });
    assert.deepEqual(view.mic, {
      label: 'Microphone', reason: 'The microphone is off on this host', controls: 'disabled', indicator: 'none', pill: 'none', mute: 'mute', block: 'block',
    });
  });

  test('recovers output when the host re-enables audio on the same generation', () => {
    const disabled = play(start(), host({ output: false }));
    assert.deepEqual(disabled.out, { state: 'unavailable', reason: 'host' });
    const { model, effects } = reduceAudio(disabled, host({ output: true, revision: 2 }));
    assert.deepEqual(model.out, { state: 'buffering' });
    assert.deepEqual(effects, [{ type: 'start-output' }]);
  });

  test('requires explicit session authorization even when browser permission is already granted', () => {
    const demanded = reduceAudio(start({ permission: 'granted' }), host({ micDemanded: true }));
    assert.deepEqual(demanded.model.mic, { state: 'permission-needed' });
    assert.equal(demanded.model.micAuthorized, false);
    assert.deepEqual(demanded.effects, [{ type: 'start-output' }]);
    assert.equal(audioView(demanded.model).mic.pill, 'allow');

    const allowed = reduceAudio(demanded.model, { type: 'mic-allow' });
    assert.deepEqual(allowed.model.mic, { state: 'opening', requestId: 1 });
    assert.equal(allowed.model.micAuthorized, true);
    assert.equal(allowed.model.nextRequestId, 2);
    assert.deepEqual(allowed.effects, [{ type: 'open-mic', requestId: 1, constraints: BASE_CONSTRAINTS }]);
    assert.deepEqual(audioView(allowed.model).mic, {
      label: 'Opening microphone…', reason: '', controls: 'enabled', indicator: 'none', pill: 'none', mute: 'mute', block: 'block',
    });

    const reopened = reduceAudio(
      play(allowed.model, { type: 'mic-opened', requestId: 1 }, host({ micDemanded: false })),
      host({ micDemanded: true }),
    );
    assert.deepEqual(reopened.model.mic, { state: 'opening', requestId: 2 });
    assert.deepEqual(reopened.effects, [{ type: 'open-mic', requestId: 2, constraints: BASE_CONSTRAINTS }]);

    const reset = reduceAudio(reopened.model, { type: 'session-reset' });
    assert.equal(reset.model.micAuthorized, false);
    const nextSession = reduceAudio(reset.model, host({ generation: 2, micDemanded: true }));
    assert.deepEqual(nextSession.model.mic, { state: 'permission-needed' });
    assert.deepEqual(nextSession.effects, [{ type: 'start-output' }]);
  });

  test('asks for permission and opens the microphone after the allow event', () => {
    const asked = reduceAudio(start(), host({ micDemanded: true }));
    assert.deepEqual(asked.model.mic, { state: 'permission-needed' });
    assert.equal(audioView(asked.model).mic.pill, 'allow');
    assert.equal(audioView(asked.model).mic.reason, 'A remote app wants your microphone');
    const allowed = reduceAudio(asked.model, { type: 'mic-allow' });
    assert.deepEqual(allowed.model.mic, { state: 'opening', requestId: 1 });
    assert.deepEqual(allowed.effects, [{ type: 'open-mic', requestId: 1, constraints: BASE_CONSTRAINTS }]);
  });

  test('blocks the microphone when permission is denied', () => {
    const { model, effects } = reduceAudio(openingMic(), { type: 'mic-denied', requestId: 1 });
    assert.equal(model.permission, 'denied');
    assert.deepEqual(model.mic, { state: 'blocked', by: 'permission' });
    assert.deepEqual(effects, []);
    assert.deepEqual(audioView(model).mic, {
      label: 'Microphone blocked', reason: 'Microphone permission is denied in this browser', controls: 'enabled', indicator: 'none', pill: 'none', mute: 'mute', block: 'unblock',
    });
  });

  test('fails the microphone on a device error and retries back to opening', () => {
    const failed = reduceAudio(openingMic(), { type: 'mic-error', requestId: 1, reason: 'no device' }).model;
    assert.deepEqual(failed.mic, { state: 'failed', reason: 'no device' });
    assert.equal(audioView(failed).mic.label, 'Microphone failed');
    assert.equal(audioView(failed).mic.reason, 'no device');
    assert.equal(audioView(failed).mic.pill, 'retry');
    const retried = reduceAudio(failed, { type: 'mic-retry' });
    assert.deepEqual(retried.model.mic, { state: 'opening', requestId: 2 });
    assert.deepEqual(retried.effects, [{ type: 'open-mic', requestId: 2, constraints: BASE_CONSTRAINTS }]);
  });

  test('stops a late track whose request went stale and stays idle', () => {
    const ended = play(openingMic(), host({ micDemanded: false }));
    assert.deepEqual(ended.mic, { state: 'idle' });
    const late = reduceAudio(ended, { type: 'mic-opened', requestId: 1 });
    assert.deepEqual(late.model.mic, { state: 'idle' });
    assert.deepEqual(late.effects, [{ type: 'stop-mic', requestId: 1 }]);
  });

  test('removes the microphone when the viewer loses control', () => {
    const { model, effects } = reduceAudio(liveMic(), { type: 'input', input: 'viewing' });
    assert.deepEqual(model.mic, { state: 'idle' });
    assert.deepEqual(effects, [{ type: 'stop-mic', requestId: 1 }]);
    assert.deepEqual(audioView(model).mic, {
      label: 'Microphone off', reason: 'Only the viewer in control can use the microphone', controls: 'enabled', indicator: 'none', pill: 'none', mute: 'mute', block: 'block',
    });
  });

  test('fails a live microphone whose track the browser ended and ignores an older request', () => {
    const live = liveMic();
    const stale = reduceAudio(live, { type: 'mic-ended', requestId: 7 });
    assert.deepEqual(stale.model, live);
    assert.deepEqual(stale.effects, []);
    const ended = reduceAudio(live, { type: 'mic-ended', requestId: 1 });
    assert.deepEqual(ended.model.mic, { state: 'failed', reason: 'the microphone stopped' });
    assert.deepEqual(ended.effects, [{ type: 'stop-mic', requestId: 1 }]);
    assert.equal(audioView(ended.model).mic.pill, 'retry');
    assert.equal(audioView(ended.model).mic.indicator, 'none');
  });

  test('mutes and unmutes a live microphone', () => {
    const live = liveMic();
    assert.deepEqual(audioView(live).mic, {
      label: 'Microphone live', reason: '', controls: 'enabled', indicator: 'live', pill: 'none', mute: 'mute', block: 'block',
    });
    const { model: muted, effects: muteEffects } = reduceAudio(live, { type: 'mic-mute' });
    assert.deepEqual(muted.mic, { state: 'muted', requestId: 1, link: 'attached' });
    assert.deepEqual(muteEffects, []);
    assert.equal(audioView(muted).mic.indicator, 'muted');
    assert.equal(audioView(muted).mic.mute, 'unmute');
    const { model: unmuted } = reduceAudio(muted, { type: 'mic-unmute' });
    assert.deepEqual(unmuted.mic, { state: 'live', requestId: 1, link: 'attached' });
  });

  test('blocks a live microphone, stops the track, and reopens on unblock', () => {
    const { model, effects } = reduceAudio(liveMic(), { type: 'mic-block' });
    assert.deepEqual(model.mic, { state: 'blocked', by: 'user' });
    assert.deepEqual(effects, [{ type: 'stop-mic', requestId: 1 }]);
    assert.equal(audioView(model).mic.label, 'Microphone blocked');
    assert.equal(audioView(model).mic.reason, '');
    assert.equal(audioView(model).mic.block, 'unblock');
    const { model: reopened, effects: reopenEffects } = reduceAudio(model, { type: 'mic-unblock' });
    assert.deepEqual(reopened.mic, { state: 'opening', requestId: 2 });
    assert.deepEqual(reopenEffects, [{ type: 'open-mic', requestId: 2, constraints: BASE_CONSTRAINTS }]);
    const idleBlock = reduceAudio(play(start(), host()), { type: 'mic-block' });
    assert.deepEqual(idleBlock.model.mic, { state: 'blocked', by: 'user' });
    assert.deepEqual(idleBlock.effects, []);
  });

  test('keeps the microphone through a transport fallback and reattaches on a fresh host', () => {
    const { model, effects } = reduceAudio(liveMic(), { type: 'link', link: 'fallback' });
    assert.equal(model.link, 'fallback');
    assert.equal(model.host, null);
    assert.deepEqual(model.mic, { state: 'live', requestId: 1, link: 'grace' });
    assert.deepEqual(effects, [{ type: 'start-grace', requestId: 1, ms: 2000 }]);
    assert.equal(MIC_GRACE_MS, 2000);
    assert.equal(audioView(model).mic.indicator, 'live');
    assert.equal(micOpen(model), true);
    const reattached = reduceAudio(model, host({ micDemanded: true }));
    assert.equal(reattached.model.link, 'ws');
    assert.deepEqual(reattached.model.mic, { state: 'live', requestId: 1, link: 'attached' });
    assert.equal(reattached.effects.some((effect) => effect.type === 'stop-mic'), false);
    assert.equal(reattached.model.nextRequestId, 2);
  });

  test('stops the microphone when the grace window expires or the demand slips', () => {
    const grace = graceMic();
    const wrongId = reduceAudio(grace, { type: 'mic-grace-expired', requestId: 9 });
    assert.deepEqual(wrongId.model.mic, { state: 'live', requestId: 1, link: 'grace' });
    assert.deepEqual(wrongId.effects, []);
    const { model, effects } = reduceAudio(grace, { type: 'mic-grace-expired', requestId: 1 });
    assert.deepEqual(effects, [{ type: 'stop-mic', requestId: 1 }]);
    assert.deepEqual(model.mic, { state: 'unavailable', reason: 'connecting' });
    const quiet = reduceAudio(grace, host({ micDemanded: false }));
    assert.deepEqual(quiet.model.mic, { state: 'idle' });
    assert.deepEqual(quiet.effects.filter((effect) => effect.type === 'stop-mic'), [{ type: 'stop-mic', requestId: 1 }]);
    const offHost = reduceAudio(grace, host({ microphone: false }));
    assert.deepEqual(offHost.model.mic, { state: 'unavailable', reason: 'host' });
    assert.deepEqual(offHost.effects.filter((effect) => effect.type === 'stop-mic'), [{ type: 'stop-mic', requestId: 1 }]);
  });

  test('ignores a closed link inside the fallback grace window and drops the host otherwise', () => {
    const fallback = reduceAudio(liveMic(), { type: 'link', link: 'fallback' }).model;
    const closed = reduceAudio(fallback, { type: 'link', link: 'closed' });
    assert.equal(closed.model, fallback);
    assert.deepEqual(closed.effects, []);
    const dropped = reduceAudio(liveMic(), { type: 'link', link: 'closed' });
    assert.equal(dropped.model.host, null);
    assert.equal(dropped.model.link, 'none');
    assert.deepEqual(dropped.model.mic, { state: 'unavailable', reason: 'connecting' });
    assert.deepEqual(dropped.effects, [{ type: 'stop-mic', requestId: 1 }]);
    const rtc = reduceAudio(liveMic(), { type: 'link', link: 'rtc' });
    assert.equal(rtc.model.link, 'rtc');
    assert.deepEqual(rtc.model.mic, { state: 'live', requestId: 1, link: 'attached' });
    assert.deepEqual(rtc.effects, []);
  });

  test('suspends video and releases input when a playback-only tab hides', () => {
    const { model, effects } = reduceAudio(playing(), { type: 'hidden' });
    assert.deepEqual(model.video, { state: 'suspended', input: 'released' });
    assert.deepEqual(effects, [
      { type: 'release-input' },
      { type: 'track-mask', mask: { video: false, audio: true, releaseInput: true } },
    ]);
    assert.equal(audioView(model).status, 'Video paused while hidden · audio continues');
    assert.deepEqual(model.mic, { state: 'idle' });
    assert.deepEqual(model.out, { state: 'playing' });
  });

  test('keeps control and the live microphone when a mic tab hides', () => {
    const { model, effects } = reduceAudio(liveMic(), { type: 'hidden' });
    assert.deepEqual(model.video, { state: 'suspended', input: 'kept' });
    assert.deepEqual(effects, [
      { type: 'release-input' },
      { type: 'track-mask', mask: { video: false, audio: true, releaseInput: false } },
    ]);
    assert.deepEqual(model.mic, { state: 'live', requestId: 1, link: 'attached' });
  });

  test('tears down when a hidden tab has no audio worth keeping', () => {
    const idle = play(start(), host(), { type: 'playout', level: 'playing' }, { type: 'output', choice: 'muted' });
    assert.deepEqual(idle.out, { state: 'off', cause: 'user' });
    const { model, effects } = reduceAudio(idle, { type: 'hidden' });
    assert.deepEqual(effects, [{ type: 'teardown' }]);
    assert.deepEqual(model.video, { state: 'active' });
    assert.equal(audioView(model).status, null);
  });

  test('tears down on hide when the viewer forces background pause', () => {
    const paused = play(playing(), { type: 'settings', settings: { background: 'pause' } });
    const { model, effects } = reduceAudio(paused, { type: 'hidden' });
    assert.deepEqual(effects, [{ type: 'teardown' }]);
    assert.deepEqual(model.video, { state: 'active' });
  });

  test('tears down on hide when the host stops background audio', () => {
    const paused = play(start(), host({ backgroundContinue: false }), { type: 'playout', level: 'playing' });
    assert.deepEqual(reduceAudio(paused, { type: 'hidden' }).effects, [{ type: 'teardown' }]);
  });

  test('resumes video across hidden, visible, and video-resumed', () => {
    const hidden = play(playing(), { type: 'hidden' });
    assert.deepEqual(hidden.video, { state: 'suspended', input: 'released' });
    const shown = reduceAudio(hidden, { type: 'visible' });
    assert.deepEqual(shown.model.video, { state: 'resuming' });
    assert.deepEqual(shown.effects, [{ type: 'track-mask', mask: { video: true, audio: true, releaseInput: false } }]);
    assert.equal(audioView(shown.model).status, 'Resuming video…');
    const resumed = reduceAudio(shown.model, { type: 'video-resumed' });
    assert.deepEqual(resumed.model.video, { state: 'active' });
    assert.deepEqual(resumed.effects, []);
    assert.equal(audioView(resumed.model).status, null);
    const reconnect = reduceAudio(resumed.model, { type: 'visible' });
    assert.deepEqual(reconnect.effects, [{ type: 'reconnect' }]);
    assert.deepEqual(reconnect.model.video, { state: 'active' });
    const fallback = play(hidden, { type: 'link', link: 'fallback' });
    const fallbackShown = reduceAudio(fallback, { type: 'visible' });
    assert.deepEqual(fallbackShown.model.video, { state: 'resuming' });
    assert.deepEqual(fallbackShown.effects, []);
    const offline = play(hidden, { type: 'link', link: 'closed' });
    assert.equal(offline.host, null);
    const offlineShown = reduceAudio(offline, { type: 'visible' });
    assert.deepEqual(offlineShown.model.video, { state: 'active' });
    assert.deepEqual(offlineShown.effects, [{ type: 'reconnect' }]);
  });

  test('re-emits the track mask when a fresh host generation arrives', () => {
    const hidden = play(playing(), { type: 'hidden' });
    const fresh = reduceAudio(hidden, host({ generation: 2 }));
    assert.deepEqual(fresh.effects, [{ type: 'track-mask', mask: { video: false, audio: true, releaseInput: true } }]);
    assert.deepEqual(fresh.model.video, { state: 'suspended', input: 'released' });
    const same = reduceAudio(hidden, host({ generation: 1, revision: 2 }));
    assert.deepEqual(same.effects, []);
    const resuming = play(hidden, { type: 'visible' });
    const duringResume = reduceAudio(resuming, host({ generation: 3 }));
    assert.deepEqual(duringResume.effects, [{ type: 'track-mask', mask: { video: true, audio: true, releaseInput: false } }]);
  });

  test('reopens the microphone when its device or processing settings change', () => {
    const { model, effects } = reduceAudio(liveMic(), { type: 'settings', settings: { deviceId: 'mic-2' } });
    assert.deepEqual(effects, [
      { type: 'stop-mic', requestId: 1 },
      { type: 'open-mic', requestId: 2, constraints: { ...BASE_CONSTRAINTS, deviceId: { exact: 'mic-2' } } },
    ]);
    assert.deepEqual(model.mic, { state: 'opening', requestId: 2 });
    assert.equal(model.nextRequestId, 3);
    const loud = reduceAudio(model, { type: 'settings', settings: { volume: 4 } });
    assert.equal(loud.model.settings.volume, 1);
    assert.deepEqual(loud.effects, []);
    const quiet = reduceAudio(model, { type: 'settings', settings: { volume: -2 } });
    assert.equal(quiet.model.settings.volume, 0);
  });

  test('keeps a muted microphone muted when its settings change', () => {
    const muted = play(liveMic(), { type: 'mic-mute' });
    const { model, effects } = reduceAudio(muted, { type: 'settings', settings: { deviceId: 'mic-2' } });
    assert.deepEqual(effects, [
      { type: 'stop-mic', requestId: 1 },
      { type: 'open-mic', requestId: 2, constraints: { ...BASE_CONSTRAINTS, deviceId: { exact: 'mic-2' } } },
    ]);
    assert.deepEqual(model.mic, { state: 'opening', requestId: 2 });
    assert.equal(micSending(model), false);
    const opened = reduceAudio(model, { type: 'mic-opened', requestId: 2 });
    assert.deepEqual(opened.model.mic, { state: 'muted', requestId: 2, link: 'attached' });
    assert.equal(micSending(opened.model), false);
    const unmuted = reduceAudio(opened.model, { type: 'mic-unmute' });
    assert.deepEqual(unmuted.model.mic, { state: 'live', requestId: 2, link: 'attached' });
    assert.equal(micSending(unmuted.model), true);
  });

  test('stops the microphone when control is lost inside the fallback grace window', () => {
    const { model, effects } = reduceAudio(graceMic(), { type: 'input', input: 'viewing' });
    assert.deepEqual(effects, [{ type: 'stop-mic', requestId: 1 }]);
    assert.deepEqual(model.mic, { state: 'unavailable', reason: 'connecting' });
  });

  test('releases the input lease when a hidden microphone stops', () => {
    const hidden = play(liveMic(), { type: 'hidden' });
    assert.deepEqual(hidden.video, { state: 'suspended', input: 'kept' });
    const { model, effects } = reduceAudio(hidden, host({ micDemanded: false }));
    assert.deepEqual(model.mic, { state: 'idle' });
    assert.deepEqual(model.video, { state: 'suspended', input: 'released' });
    assert.deepEqual(effects, [
      { type: 'stop-mic', requestId: 1 },
      { type: 'track-mask', mask: { video: false, audio: true, releaseInput: true } },
    ]);
  });

  test('releases the input lease when a hidden microphone is blocked', () => {
    const hidden = play(liveMic(), { type: 'hidden' });
    const { model, effects } = reduceAudio(hidden, { type: 'mic-block' });
    assert.deepEqual(model.mic, { state: 'blocked', by: 'user' });
    assert.deepEqual(model.video, { state: 'suspended', input: 'released' });
    assert.deepEqual(effects, [
      { type: 'stop-mic', requestId: 1 },
      { type: 'track-mask', mask: { video: false, audio: true, releaseInput: true } },
    ]);
  });

  test('records a granted permission from a successful getUserMedia', () => {
    const asked = reduceAudio(start(), host({ micDemanded: true })).model;
    assert.deepEqual(asked.mic, { state: 'permission-needed' });
    const allowed = reduceAudio(asked, { type: 'mic-allow' });
    assert.deepEqual(allowed.model.mic, { state: 'opening', requestId: 1 });
    const opened = reduceAudio(allowed.model, { type: 'mic-opened', requestId: 1 });
    assert.equal(opened.model.permission, 'granted');
    const quiet = reduceAudio(opened.model, host({ micDemanded: false }));
    assert.deepEqual(quiet.model.mic, { state: 'idle' });
    const demanded = reduceAudio(quiet.model, host({ micDemanded: true }));
    assert.deepEqual(demanded.model.mic, { state: 'opening', requestId: 2 });
    assert.deepEqual(demanded.effects, [{ type: 'open-mic', requestId: 2, constraints: BASE_CONSTRAINTS }]);
  });

  test('keeps a muted microphone muted across a track end, retry, and reopen', () => {
    const muted = play(liveMic(), { type: 'mic-mute' });
    assert.equal(muted.settings.mic, 'muted');
    const ended = reduceAudio(muted, { type: 'mic-ended', requestId: 1 }).model;
    assert.deepEqual(ended.mic, { state: 'failed', reason: 'the microphone stopped' });
    const retried = reduceAudio(ended, { type: 'mic-retry' });
    assert.deepEqual(retried.model.mic, { state: 'opening', requestId: 2 });
    assert.deepEqual(retried.effects, [{ type: 'open-mic', requestId: 2, constraints: BASE_CONSTRAINTS }]);
    const opened = reduceAudio(retried.model, { type: 'mic-opened', requestId: 2 }).model;
    assert.deepEqual(opened.mic, { state: 'muted', requestId: 2, link: 'attached' });
    assert.equal(micSending(opened), false);
    const unmuted = reduceAudio(opened, { type: 'mic-unmute' }).model;
    assert.deepEqual(unmuted.mic, { state: 'live', requestId: 2, link: 'attached' });
    assert.equal(unmuted.settings.mic, 'on');
  });

  test('reopens a muted microphone as muted after a fallback grace and a new demand', () => {
    const muted = play(liveMic(), { type: 'mic-mute' });
    const grace = reduceAudio(muted, { type: 'link', link: 'fallback' }).model;
    assert.deepEqual(grace.mic, { state: 'muted', requestId: 1, link: 'grace' });
    const quiet = reduceAudio(grace, host({ micDemanded: false }));
    assert.deepEqual(quiet.model.mic, { state: 'idle' });
    assert.deepEqual(quiet.effects.filter((effect) => effect.type === 'stop-mic'), [{ type: 'stop-mic', requestId: 1 }]);
    const demanded = reduceAudio(quiet.model, host({ micDemanded: true }));
    assert.deepEqual(demanded.model.mic, { state: 'opening', requestId: 2 });
    const opened = reduceAudio(demanded.model, { type: 'mic-opened', requestId: 2 }).model;
    assert.deepEqual(opened.mic, { state: 'muted', requestId: 2, link: 'attached' });
  });

  test('reopens a muted microphone as muted after a closed link and a reconnect', () => {
    const muted = play(liveMic(), { type: 'mic-mute' });
    const dropped = reduceAudio(muted, { type: 'link', link: 'closed' });
    assert.equal(dropped.model.host, null);
    assert.equal(dropped.model.permission, 'granted');
    assert.deepEqual(dropped.model.mic, { state: 'unavailable', reason: 'connecting' });
    const reconnected = reduceAudio(dropped.model, host({ micDemanded: true }));
    assert.deepEqual(reconnected.model.mic, { state: 'opening', requestId: 2 });
    const opened = reduceAudio(reconnected.model, { type: 'mic-opened', requestId: 2 }).model;
    assert.deepEqual(opened.mic, { state: 'muted', requestId: 2, link: 'attached' });
  });

  test('reattaches a muted microphone still muted when a fresh host demands it', () => {
    const grace = reduceAudio(play(liveMic(), { type: 'mic-mute' }), { type: 'link', link: 'fallback' }).model;
    const reattached = reduceAudio(grace, host({ micDemanded: true }));
    assert.deepEqual(reattached.model.mic, { state: 'muted', requestId: 1, link: 'attached' });
    assert.equal(reattached.effects.some((effect) => effect.type === 'stop-mic'), false);
    assert.equal(micSending(reattached.model), false);
    assert.equal(micOpen(reattached.model), true);
  });

  test('opens live after an unmute even when the demand ends and returns', () => {
    const unmuted = play(liveMic(), { type: 'mic-mute' }, { type: 'mic-unmute' });
    assert.equal(unmuted.settings.mic, 'on');
    const quiet = reduceAudio(unmuted, host({ micDemanded: false })).model;
    assert.deepEqual(quiet.mic, { state: 'idle' });
    const demanded = reduceAudio(quiet, host({ micDemanded: true }));
    assert.deepEqual(demanded.model.mic, { state: 'opening', requestId: 2 });
    const opened = reduceAudio(demanded.model, { type: 'mic-opened', requestId: 2 }).model;
    assert.deepEqual(opened.mic, { state: 'live', requestId: 2, link: 'attached' });
    assert.equal(micSending(opened), true);
  });

  test('mutes an opening microphone once it opens', () => {
    const muted = reduceAudio(openingMic(), { type: 'mic-mute' });
    assert.deepEqual(muted.model.mic, { state: 'opening', requestId: 1 });
    assert.equal(muted.model.settings.mic, 'muted');
    assert.deepEqual(muted.effects, []);
    const opened = reduceAudio(muted.model, { type: 'mic-opened', requestId: 1 }).model;
    assert.deepEqual(opened.mic, { state: 'muted', requestId: 1, link: 'attached' });
    assert.equal(micSending(opened), false);
  });

  test('keeps a user microphone block across control release and host changes until unblocked', () => {
    const blocked = play(liveMic(), { type: 'mic-block' });
    assert.deepEqual(blocked.mic, { state: 'blocked', by: 'user' });
    const viewing = play(blocked, { type: 'input', input: 'viewing' }, host({ generation: 2, microphone: false, micDemanded: false }));
    assert.deepEqual(viewing.mic, { state: 'blocked', by: 'user' });
    const retaken = reduceAudio(
      play(viewing, { type: 'input', input: 'controlling' }),
      host({ generation: 3, microphone: true, micDemanded: true }),
    );
    assert.deepEqual(retaken.model.mic, { state: 'blocked', by: 'user' });
    assert.deepEqual(retaken.effects, []);
    const unblocked = reduceAudio(retaken.model, { type: 'mic-unblock' });
    assert.equal(unblocked.model.mic.state, 'opening');
    assert.equal(unblocked.effects[0]?.type, 'open-mic');
  });

  test('never mutates the model it is given', () => {
    const model = start({ permission: 'granted' });
    const snapshot = structuredClone(model);
    reduceAudio(model, host({ micDemanded: true }));
    reduceAudio(model, { type: 'hidden' });
    reduceAudio(model, { type: 'link', link: 'fallback' });
    assert.deepEqual(model, snapshot);
  });
});

describe('audio helpers', () => {
  test('resolves background and processing settings from the host and overrides', () => {
    assert.deepEqual(effectiveSettings(start()), { background: 'continue', echoCancellation: true, noiseSuppression: true, autoGainControl: true });
    const hostModel = play(start(), host({ backgroundContinue: false, echoCancellation: false, noiseSuppression: false, autoGainControl: false }));
    assert.deepEqual(effectiveSettings(hostModel), { background: 'pause', echoCancellation: false, noiseSuppression: false, autoGainControl: false });
    const overridden = play(hostModel, { type: 'settings', settings: { background: 'continue', echoCancellation: 'on', noiseSuppression: 'off', autoGainControl: 'on' } });
    assert.deepEqual(effectiveSettings(overridden), { background: 'continue', echoCancellation: true, noiseSuppression: false, autoGainControl: true });
  });

  test('builds microphone constraints with the device only when one is chosen', () => {
    const model = play(start(), host());
    assert.deepEqual(micConstraints(model), BASE_CONSTRAINTS);
    assert.equal('deviceId' in micConstraints(model), false);
    const chosen = play(model, { type: 'settings', settings: { deviceId: 'mic-2' } });
    assert.deepEqual(micConstraints(chosen), { ...BASE_CONSTRAINTS, deviceId: { exact: 'mic-2' } });
  });

  test('derives audible, open, and sending flags from the state unions', () => {
    assert.equal(audible(start()), false);
    assert.equal(audible(playing()), true);
    const live = liveMic();
    assert.equal(micOpen(live), true);
    assert.equal(micSending(live), true);
    const muted = play(live, { type: 'mic-mute' });
    assert.equal(micOpen(muted), true);
    assert.equal(micSending(muted), false);
    assert.equal(micOpen(graceMic()), true);
    assert.equal(micSending(graceMic()), false);
  });

  test('renders the exact view strings for output, microphone, and status', () => {
    assert.deepEqual(audioView(start()).output, { reason: 'Waiting for the stream', controls: 'disabled', muted: 'muted', pill: 'none' });
    const unsupported = initialAudio({ codec: 'none', page: 'remote', input: 'controlling' });
    assert.deepEqual(audioView(unsupported).output, { reason: 'This browser cannot play stream audio', controls: 'disabled', muted: 'muted', pill: 'none' });
    assert.equal(audioView(unsupported).mic.reason, 'This browser cannot send microphone audio');
    const failed = play(playing(), { type: 'output-failed', reason: 'decode' });
    assert.deepEqual(failed.out, { state: 'failed', reason: 'decode' });
    assert.deepEqual(audioView(failed).output, { reason: 'Audio failed: decode', controls: 'enabled', muted: 'muted', pill: 'none' });
    const retried = reduceAudio(failed, { type: 'output', choice: 'on' });
    assert.deepEqual(retried.model.out, { state: 'buffering' });
    assert.deepEqual(retried.effects, [{ type: 'start-output' }]);
    const reconnected = reduceAudio(failed, host({ generation: 2 }));
    assert.deepEqual(reconnected.model.out, { state: 'buffering' });
    assert.deepEqual(reconnected.effects, [{ type: 'start-output' }]);
    assert.equal(audioView(playing()).status, null);
    const idleViewing = play(play(start(), host({ micDemanded: true })), { type: 'input', input: 'viewing' });
    assert.deepEqual(idleViewing.mic, { state: 'idle' });
    assert.equal(audioView(idleViewing).mic.reason, 'Only the viewer in control can use the microphone');
    assert.equal(audioView(playing()).mic.reason, 'Turns on when a remote app uses the microphone');
  });
});

const processors = new Map();

class StubPort {
  constructor() {
    this.messages = [];
    this.onmessage = null;
  }

  postMessage(message, transfer) {
    this.messages.push({ message, transfer: transfer ?? [] });
  }
}

class StubAudioWorkletProcessor {
  constructor() {
    this.port = new StubPort();
  }
}

globalThis.sampleRate = 48000;
globalThis.AudioWorkletProcessor = StubAudioWorkletProcessor;
globalThis.registerProcessor = (name, constructor) => processors.set(name, constructor);

const { outputFiles } = await build({
  entryPoints: ['viewer/audio-worklet.ts'],
  bundle: true,
  write: false,
  format: 'esm',
  platform: 'neutral',
});
const module = await import(`data:text/javascript;base64,${Buffer.from(outputFiles[0].text).toString('base64')}`);
const { PlayoutRing, MicChunker } = module;

function ones(length, value = 1) {
  return new Float32Array(length).fill(value);
}

function pull(ring, length = 128) {
  const left = new Float32Array(length);
  const right = new Float32Array(length);
  ring.pull(left, right);
  return { left, right };
}

describe('audio worklet', () => {
  test('buffers silently until 60 ms is available, then plays', () => {
    const ring = new PlayoutRing(48000);
    ring.push(ones(960), ones(960));
    const silent = pull(ring);
    assert.equal(ring.level, 'buffering');
    assert.ok(silent.left.every((sample) => sample === 0));
    assert.ok(silent.right.every((sample) => sample === 0));
    assert.equal(ring.buffered, 960);

    ring.push(ones(960), ones(960));
    ring.push(ones(960), ones(960));
    assert.equal(ring.buffered, 2880);
    assert.equal(ring.level, 'buffering');

    const started = pull(ring);
    assert.equal(ring.level, 'playing');
    assert.equal(started.left[0], 0);
    assert.equal(started.left[127], 1);
  });

  test('fades in from zero and reaches full scale after the ramp', () => {
    const ring = new PlayoutRing(48000);
    ring.push(ones(2880), ones(2880));
    const { left, right } = pull(ring);
    assert.equal(left[0], 0);
    assert.equal(right[0], 0);
    assert.ok(Math.abs(left[1] - 1 / 120) < 1e-6);
    assert.ok(Math.abs(left[119] - 119 / 120) < 1e-6);
    assert.equal(left[120], 1);
    assert.equal(left[127], 1);
  });

  test('drops the oldest frames back to the target when the cap is exceeded', () => {
    const ring = new PlayoutRing(48000);
    ring.push(ones(7200), ones(7200));
    assert.equal(ring.buffered, 7200);
    assert.equal(ring.dropped, 0);
    ring.push(ones(200), ones(200));
    assert.equal(ring.buffered, 2880);
    assert.equal(ring.dropped, 4520);
  });

  test('fades the tail, zero-fills, and buffers again on underrun', () => {
    const ring = new PlayoutRing(48000);
    ring.push(ones(2880), ones(2880));
    pull(ring);
    assert.equal(ring.level, 'playing');
    for (let i = 0; i < 21; i += 1) pull(ring);
    assert.equal(ring.buffered, 64);
    assert.equal(ring.underruns, 0);

    const tail = pull(ring);
    assert.equal(ring.underruns, 1);
    assert.equal(ring.level, 'buffering');
    assert.ok(Math.abs(tail.left[63]) < 1e-6);
    assert.ok(tail.left.slice(64).every((sample) => sample === 0));
    assert.ok(tail.right.slice(64).every((sample) => sample === 0));

    const silent = pull(ring);
    assert.ok(silent.left.every((sample) => sample === 0));
  });

  test('flushes buffered frames and resets to buffering', () => {
    const ring = new PlayoutRing(48000);
    ring.push(ones(3840), ones(3840));
    pull(ring);
    assert.equal(ring.level, 'playing');
    ring.flush();
    assert.equal(ring.buffered, 0);
    assert.equal(ring.level, 'buffering');
    const silent = pull(ring);
    assert.ok(silent.left.every((sample) => sample === 0));
  });

  test('downmixes stereo to mono and emits fixed frames across uneven pushes', () => {
    const chunker = new MicChunker(960);
    const frames = [];
    frames.push(...chunker.push([ones(400, 1), ones(400, 3)]));
    assert.equal(frames.length, 0);
    frames.push(...chunker.push([ones(600, 1), ones(600, 3)]));
    assert.equal(frames.length, 1);
    assert.equal(frames[0].length, 960);
    assert.equal(frames[0][0], 2);
    assert.equal(frames[0][959], 2);
    frames.push(...chunker.push([ones(920, 1), ones(920, 3)]));
    assert.equal(frames.length, 2);
    assert.equal(frames[1].length, 960);
    assert.equal(frames[1][0], 2);
  });

  test('relay-playout pulls frames and reports level changes', () => {
    const Playout = processors.get('relay-playout');
    const processor = new Playout();
    const outputs = [[new Float32Array(128), new Float32Array(128)]];

    processor.process([], outputs);
    assert.equal(processor.port.messages.length, 0);
    assert.ok(outputs[0][0].every((sample) => sample === 0));

    processor.port.onmessage({ data: { type: 'frame', left: ones(960), right: ones(960) } });
    processor.process([], outputs);
    assert.equal(processor.port.messages.length, 0);
    assert.ok(outputs[0][0].every((sample) => sample === 0));

    processor.port.onmessage({ data: { type: 'frame', left: ones(960), right: ones(960) } });
    processor.port.onmessage({ data: { type: 'frame', left: ones(960), right: ones(960) } });
    processor.process([], outputs);
    assert.equal(processor.port.messages.length, 1);
    const playing = processor.port.messages[0].message;
    assert.equal(playing.type, 'level');
    assert.equal(playing.level, 'playing');
    assert.equal(playing.underruns, 0);
    assert.equal(playing.dropped, 0);
    assert.ok(playing.bufferedMs > 0);

    processor.process([], outputs);
    assert.equal(processor.port.messages.length, 1);

    processor.port.onmessage({ data: { type: 'flush' } });
    processor.process([], outputs);
    assert.equal(processor.port.messages.length, 2);
    const buffering = processor.port.messages[1].message;
    assert.equal(buffering.level, 'buffering');
    assert.equal(buffering.bufferedMs, 0);
  });

  test('relay-capture posts mono mic frames with a transfer list', () => {
    const Capture = processors.get('relay-capture');
    const capture = new Capture();
    const outputs = [[new Float32Array(128)]];
    capture.process([[]], outputs);
    assert.equal(capture.port.messages.length, 0);

    capture.process([[ones(960, 0.5)]], outputs);
    assert.equal(capture.port.messages.length, 1);
    const { message, transfer } = capture.port.messages[0];
    assert.equal(message.type, 'mic');
    assert.equal(message.samples.length, 960);
    assert.equal(message.samples[0], 0.5);
    assert.equal(transfer.length, 1);
    assert.equal(transfer[0], message.samples.buffer);
    assert.ok(outputs[0][0].every((sample) => sample === 0));
  });
});
