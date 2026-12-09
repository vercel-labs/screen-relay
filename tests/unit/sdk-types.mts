// Compile-only consumer: this never connects to a desktop.
import { connect, screenshot, capabilities, createClient, RelayError, type PcmChunk } from 'screen-relay';

const checkTypes = async () => {
  const desktop = await connect({ url: 'http://127.0.0.1:18094', timeout: 5000 });
  const legacySurface: { width: number; height: number } = desktop.surface;
  const pixels: Uint8Array = await screenshot({ url: 'http://127.0.0.1:18094' });
  const width: number = (await capabilities()).width;
  const encoder: string | undefined = (await capabilities()).encoder;
  const hardwareEncoder: boolean | undefined = (await capabilities()).hardware_encoder;
  const encoderState: string | undefined = (await capabilities()).encoder_state;
  const rtc: boolean | undefined = (await capabilities()).rtc;
  const iceServers: number | undefined = (await capabilities()).ice_servers;
  const transferTier: string | undefined = (await capabilities()).transfer_tier;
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
  const firstGrantPending: boolean = listedGrants[0].ticket_pending;
  await grantsClient.grants.revoke(grantId);
  const revokedGrants: number = await grantsClient.grants.revokeAll();
  // @ts-expect-error Only watch, control, and owner scopes are accepted.
  await grantsClient.grants.create('admin');
  // @ts-expect-error Grant ttl is a number.
  await grantsClient.grants.create('watch', { ttl: '600' });
  // @ts-expect-error Grant ids are strings.
  await grantsClient.grants.revoke(1);
  const error: Error = new RelayError('NETWORK_ERROR', 'Unavailable');
  desktop.close();
  audioSession.close();
  return {
    pixels, width, encoder, hardwareEncoder, encoderState, rtc, iceServers, transferTier, numericEncoder, error,
    legacySurface, output, written, unsubscribe, microphoneDemanded, microphoneInfo, audioSurface, recorded, injected,
    grantId, grantScope, grantTicket, grantTicketExpires, grantExpires, grantToken, firstGrantId, firstGrantPending, revokedGrants,
  };
};
void checkTypes;
