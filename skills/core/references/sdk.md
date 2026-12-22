# Node SDK

A script needs the package as a local dependency in its project. The global install (`npm install -g screen-relay`) provides only the CLI.

```sh
npm install screen-relay
```

```js
import { createClient, connect, RelayError } from 'screen-relay';
```

## Options

`createClient(options)`, `connect(options)`, and `damageEvents(options)` take the same connection options. `connect` also takes `audio`, `video`, and `viewOnly`; see [Audio](#audio).

| Option | Default | Meaning |
| --- | --- | --- |
| `url` | `http://127.0.0.1:8080` | Engine origin. |
| `token` | none | The 64-character session token. Required for a remote host. Read it with `screen-relay status --show-token --json`. |
| `timeout` | `10000` | Milliseconds. Applies per request, connection, input acknowledgement, and opening `/events` through the `ready` event. The CLI's `--timeout` is in seconds (default 10), so `--timeout 10` is `timeout: 10000`. |

## createClient

`createClient(options)` returns a client. Each call sends its own request. Coordinates are fractions of the screen from 0 to 1, the same as the CLI.

```ts
status(): Promise<Status>                          // engine metrics, not the CLI's session record
capabilities(): Promise<Capabilities>
screenshot(options?: ScreenshotOptions): Promise<Uint8Array>  // PNG by default, JPEG with format: 'jpeg'
click(x, y, { button?: 'left' | 'middle' | 'right' })
move(x, y)
scroll(x, y, { dx?, dy? })
key(...combos)
type(text)
input(events)                                      // raw SDK input events
clipboard(): Promise<string>                       // clipboard text, '' when it holds no text
setClipboard(text): Promise<void>                  // UTF-8, up to 256 KiB; '' clears it
recordAudio({ durationMs }): Promise<Uint8Array>   // 48 kHz stereo 16-bit WAV, 1 to 600000 ms
injectAudio(data, { format? }): Promise<{ durationMs }>  // plays into the microphone; WAV or raw pcm-s16le
damageEvents({ signal }?): Promise<DamageEventStream>  // desktop damage events from GET /events
frames(options?): AsyncGenerator<ScreenFrame>      // screenshots when the screen changes
```

`ScreenshotOptions` is `{ width?: number; format?: 'png' | 'jpeg'; quality?: number }`. `width` is 1 to 16384, keeps the aspect ratio, and never upscales. `quality` is 1 to 100, defaults to 75, and requires `format: 'jpeg'`. Invalid values reject with `invalid_option`.

`Capabilities` includes `encoder` (the active encoder's name), `hardware_encoder`, `encoder_state`, `rtc` (whether WebRTC is available), `ice_servers` (how many are configured), `transfer_tier` (`zero_copy`, `dirty_upload`, `full_upload`, or `software`), `screenshot_formats` (`['png', 'jpeg']`), and `events` (`'/events'`). `auto` keeps a hardware encoder while it holds the frame budget and adapts back to `x264` when it fails or falls behind, so `encoder` can change during a session.

## Grants

`client.grants` issues and manages scoped viewer links on a token-protected session. Each call needs the host token.

```ts
client.grants.create(scope, { ttl?, label? }): Promise<IssuedGrant>
client.grants.list(): Promise<GrantInfo[]>
client.grants.revoke(id): Promise<void>
client.grants.revokeAll(): Promise<number>
```

- `scope` is `'watch'`, `'control'`, or `'owner'`. A `watch` grant watches the desktop but cannot send input, sync the clipboard, or use the microphone. A `control` grant sends input and microphone audio while it holds control, and cannot use the clipboard. An `owner` grant has full viewer access but cannot manage grants or rotate the host token.
- `ttl` is seconds: 1 to 3600 for `watch` and `control`, or 1 to 43200 for `owner`. Without `ttl`, the grant lasts 3600 seconds, or 43200 seconds for `owner`.
- `label` is 1 to 32 letters, digits, `.`, `_`, or `-`. It appears in `list()` and carries no access.
- `create` resolves to `{ id, scope, ticket, ticket_expires_in, expires_in, token?, label? }`. `ticket` is single-use and expires after `ticket_expires_in`, which is at most 600 seconds. A `watch` or `control` grant includes `token` immediately. An `owner` grant has no `token` in the response; the viewer gets one when it redeems the link.
- `list` resolves to active grants shaped `{ id, scope, expires_in, redeemed, label? }`, with no ticket or token.
- `revoke(id)` ends one grant and closes its live connections. The id is the string form of a positive integer. `revokeAll()` ends every grant and returns how many it revoked.

Build a viewer link from the engine origin and the ticket. Opening it redeems the ticket once and stores the session token in that browser tab.

```js
import { createClient } from 'screen-relay';

const origin = 'https://desktop.example.com';
const client = createClient({ url: origin, token: process.env.SCREEN_RELAY_TOKEN });
const grant = await client.grants.create('watch', { ttl: 900, label: 'alice' });
console.log(`${origin}/#join=${grant.ticket}`);
```

List active grants or revoke one later when access should end:

```js
for (const item of await client.grants.list()) console.log(item.id, item.scope, item.redeemed);
await client.grants.revoke(grant.id);
```

Set `SCREEN_RELAY_TOKEN` to the session token that `screen-relay status --show-token` prints.

## connect

`connect(options)` opens a control session that owns input until `close()`. `connect({ audio: true })` opens a PCM16 audio session instead, described in [Audio](#audio).

```ts
surface: { width, height }
capabilities(): Promise<Capabilities>
status(): Promise<Status>
screenshot(path?, options?: ScreenshotOptions): Promise<Uint8Array>  // writes a file when path is set
input(event): Promise<void>                        // one raw SDK input event
close(): void
```

Only one controller sends input at a time. A control session can run while a viewer watches. A viewer that chooses **Take control** ends the session. Pending and future input and future `session.screenshot()` calls fail with `control_taken`. `session.capabilities()` and `session.status()` still make independent HTTP requests. See [One controller](../SKILL.md#one-controller).

## Audio

`connect({ audio: true })` opens a PCM16 session that also owns input, so `input()` and `audio.write()` work together. `connect({ audio: true, viewOnly: true })` is a read-only tap. Connecting while another controller holds input fails with `busy`; a viewer that chooses **Take control** ends the session with `control_taken`. `video` may only be `false`, and `viewOnly` needs `audio: true`.

```ts
audio.output                       // AsyncIterable<PcmChunk>, 48 kHz stereo s16le; nothing arrives during silence
audio.micDemanded                  // true while a desktop app records from the session microphone
audio.onMicDemand(listener)        // returns a function that removes the listener
audio.write(pcm)                   // mono 48 kHz s16le, sent in 20 ms frames; pace it yourself; Linux only
```

- `PcmChunk` is `{ data: Uint8Array; timestampUs: number; sampleRate: 48000; channels: 2 }`. `output` ends after `close()`. Read it from one consumer.
- Microphone input is Linux only, so `write()` and `injectAudio()` reject with `audio_unavailable` on macOS and Windows, and when `audio.mic: off`.
- `capabilities().audio_info` reports `output`, `microphone`, `mic_demand`, `loopback_mix`, `codecs` (`opus`, `pcm-s16le`), and `sample_rate` (48000).
- `recordAudio` opens a read-only tap and returns WAV bytes for `durationMs` (1 to 600000); silence is written as zero samples.
- `injectAudio(data, { format })` plays 16-bit PCM at 48000 Hz, mono or stereo, into the microphone and resolves with `{ durationMs }` after playback. Raw PCM needs `format: 'pcm-s16le'`; compressed formats are rejected.
- Audio and control sessions and the audio helpers reject `ca`, `certificate`, and `connect` with `invalid_option`.

```js
import { writeFile } from 'node:fs/promises';
import { createClient, connect } from 'screen-relay';

const client = createClient();
await writeFile('out.wav', await client.recordAudio({ durationMs: 5000 }));

const desktop = await connect({ audio: true });
for await (const chunk of desktop.audio.output) console.log(chunk.timestampUs);
```

## Damage events

`await damageEvents(options)` and `await client.damageEvents({ signal })` open `GET /events` and resolve with a `DamageEventStream` after the initial `ready` event. `timeout` applies only to opening the stream through the `ready` event; after that, the stream stays open until `close()`, exiting the loop, or aborting `signal`. The engine observes damage only while a stream is subscribed and encodes no video when no video viewer is connected.

```ts
surface: { width, height }       // from the initial ready event
close(): void
AsyncIterable<DamageEvent>       // sequence, timestampUs, width, height, full, rects[{ x, y, width, height }]
```

- Up to 8 streams can be open at once.
- `full: true` means the whole surface changed and `rects` is empty. More than 64 rectangles, a surface resize, or a full client queue arrives as a full-surface event.
- The SDK buffers up to 64 unread events locally; further overflow coalesces into a single `full: true` tail event, so consumers do not silently miss screen changes.
- The engine sends a `: keepalive` comment every 15 seconds on an idle connection.
- Breaking out of iteration also closes the stream. Damage events do not need input control.

## Frames on change

`client.frames(options)` yields a screenshot at the start (`reason: 'initial'`), after each settled change (`'change'`), and every `maxIdleMs` while too little changes (`'idle'`). Use it instead of polling `screenshot()`, and skip `idle` frames to save vision tokens.

```ts
for await (const frame of client.frames({ width: 1280 })) {
  if (frame.reason === 'idle') continue;
  // frame.image, changedPct, rects, width, height, sequence
}
```

- Options: `minChangedPct` (0.01), `debounceMs` (80), `maxWaitMs` (250), `maxIdleMs` (5000), `signal`, and the `ScreenshotOptions` fields, with `format` defaulting to `jpeg`.
- `rects` uses desktop pixels (`width` by `height`), even when `image` is scaled down.
- Each image is taken when the loop asks for it, so a slow loop gets the current screen.
- An `idle` frame after an input means little or nothing changed. It does not prove that the app froze.
- On Android, every change is reported as the whole screen, so `minChangedPct` does not filter small changes.
- Break out of the loop to stop, or abort `signal` to stop while it waits.

## Errors

Failures throw `RelayError`. Its `reason` is one of the reasons the CLI reports. See [Reasons and recovery](../SKILL.md#reasons-and-recovery).

## Example

```js
import { writeFile } from 'node:fs/promises';
import { createClient } from 'screen-relay';

const client = createClient();
await writeFile('screen.png', await client.screenshot());
await client.click(0.5, 0.5);
await client.type('echo hello');
await client.key('Enter');
```
