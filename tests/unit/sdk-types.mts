// Compile-only consumer: this never connects to a desktop.
import {
  connect, screenshot, capabilities, createClient, damageEvents, RelayError,
  type PcmChunk, type ScreenshotFormat, type ScreenshotOptions, type DamageEvent, type DamageRect, type DamageEventStream, type FrameReason, type ScreenFrame,
} from 'screen-relay';

const checkTypes = async () => {
  const desktop = await connect({ url: 'http://127.0.0.1:18094', timeout: 5000 });
  const legacySurface: { width: number; height: number } = desktop.surface;
  const pixels: Uint8Array = await screenshot({ url: 'http://127.0.0.1:18094' });
  const screenshotOptions: ScreenshotOptions = { width: 1024, format: 'jpeg', quality: 55 };
  const jpeg: Uint8Array = await screenshot({ url: 'http://127.0.0.1:18094', ...screenshotOptions });
  const clientShot: Uint8Array = await createClient().screenshot({ width: 1024, format: 'jpeg', quality: 55 });
  const sessionShot: Uint8Array = await desktop.screenshot(undefined, { format: 'jpeg', quality: 70 });
  // @ts-expect-error Only png and jpeg screenshot formats are accepted.
  await screenshot({ format: 'webp' });
  // @ts-expect-error Screenshot width is a number.
  await screenshot({ width: '1024' });
  const width: number = (await capabilities()).width;
  const encoder: string | undefined = (await capabilities()).encoder;
  const hardwareEncoder: boolean | undefined = (await capabilities()).hardware_encoder;
  const encoderState: string | undefined = (await capabilities()).encoder_state;
  const rtc: boolean | undefined = (await capabilities()).rtc;
  const iceServers: number | undefined = (await capabilities()).ice_servers;
  const transferTier: string | undefined = (await capabilities()).transfer_tier;
  const screenshotFormats: ScreenshotFormat[] | undefined = (await capabilities()).screenshot_formats;
  const eventsEndpoint: string | undefined = (await capabilities()).events;
  // @ts-expect-error The encoder name is a string when present, not a number.
  const numericEncoder: number | undefined = (await capabilities()).encoder;
  await capabilities({ url: 'https://127.0.0.1:18094', ca: 'ca.pem' });
  await capabilities({ url: 'https://127.0.0.1:18094', certificate: 'cert.pem' });
  await desktop.input({ type: 'pointerMove', x: 0.5, y: 0.5 });
  await desktop.input({ type: 'wheel', axis: 'vertical', delta: 120, x: 0, y: 1 });
  // @ts-expect-error Only the three supported mouse buttons are part of the API.
  await desktop.input({ type: 'buttonDown', button: 4, x: 0, y: 0 });
  // @ts-expect-error Keyboard input requires a USB HID usage.
  await desktop.input({ type: 'keyDown' });
  const audioSession = await connect({ audio: true });
  const output: AsyncIterable<PcmChunk> = audioSession.audio.output;
  for await (const chunk of output) {
    const timestampUs: number = chunk.timestampUs;
    const sampleRate: 48000 = chunk.sampleRate;
    const channels: 2 = chunk.channels;
    void timestampUs; void sampleRate; void channels;
  }
  const written: Promise<void> = audioSession.audio.write(new Uint8Array());
  const unsubscribe: () => void = audioSession.audio.onMicDemand(() => {});
  const microphoneDemanded: boolean = audioSession.audio.micDemanded;
  const microphoneInfo: boolean | undefined = (await capabilities()).audio_info?.microphone;
  // @ts-expect-error An audio session has no surface.
  const audioSurface = audioSession.surface;
  const recorded: Promise<Uint8Array> = createClient().recordAudio({ durationMs: 1000 });
  const injected: Promise<{ durationMs: number }> = createClient().injectAudio(new Uint8Array(), { format: 'pcm-s16le' });
  // @ts-expect-error Compressed audio is rejected; raw input uses pcm-s16le.
  createClient().injectAudio(new Uint8Array(), { format: 'mp3' });
  const grantsClient = createClient();
  const grant = await grantsClient.grants.create('watch', { ttl: 600, label: 'alice' });
  const grantId: string = grant.id;
  const grantScope: 'watch' | 'control' | 'owner' = grant.scope;
  const grantTicket: string = grant.ticket;
  const grantTicketExpires: number = grant.ticket_expires_in;
  const grantExpires: number = grant.expires_in;
  const grantToken: string | undefined = grant.token;
  const listedGrants = await grantsClient.grants.list();
  const firstGrantId: string = listedGrants[0].id;
  const firstGrantRedeemed: boolean = listedGrants[0].redeemed;
  await grantsClient.grants.revoke(grantId);
  const revokedGrants: number = await grantsClient.grants.revokeAll();
  // @ts-expect-error Only watch, control, and owner scopes are accepted.
  await grantsClient.grants.create('admin');
  // @ts-expect-error Grant ttl is a number.
  await grantsClient.grants.create('watch', { ttl: '600' });
  // @ts-expect-error Grant ids are strings.
  await grantsClient.grants.revoke(1);
  const stream: DamageEventStream = await damageEvents({ url: 'http://127.0.0.1:18094' });
  const clientStream: DamageEventStream = await createClient().damageEvents({ signal: new AbortController().signal });
  const streamSurface: { width: number; height: number } = stream.surface;
  const streamIterable: AsyncIterable<DamageEvent> = stream;
  for await (const event of stream) {
    const sequence: number = event.sequence;
    const eventTimestampUs: number = event.timestampUs;
    const eventWidth: number = event.width;
    const eventHeight: number = event.height;
    const full: boolean = event.full;
    const rects: DamageRect[] = event.rects;
    // @ts-expect-error DamageEvent exposes timestampUs, not timestamp_us.
    const wrongTimestamp = event.timestamp_us;
    void sequence; void eventTimestampUs; void eventWidth; void eventHeight; void full; void rects; void wrongTimestamp;
  }
  for await (const frame of createClient().frames({ minChangedPct: 0.5, maxIdleMs: 1000, width: 1280, quality: 60 })) {
    const typedFrame: ScreenFrame = frame;
    const reason: FrameReason = frame.reason;
    void typedFrame; void reason;
  }
  stream.close();
  clientStream.close();
  const error: Error = new RelayError('NETWORK_ERROR', 'Unavailable');
  desktop.close();
  audioSession.close();
  return {
    pixels, jpeg, clientShot, sessionShot, width, encoder, hardwareEncoder, encoderState, rtc, iceServers, transferTier,
    screenshotFormats, eventsEndpoint, numericEncoder, error, legacySurface, output, written, unsubscribe,
    microphoneDemanded, microphoneInfo, audioSurface, recorded, injected, stream, clientStream, streamSurface,
    streamIterable,
    grantId, grantScope, grantTicket, grantTicketExpires, grantExpires, grantToken, firstGrantId, firstGrantRedeemed, revokedGrants,
  };
};
void checkTypes;
