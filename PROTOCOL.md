# screen-relay wire protocol

Use this reference when writing your own viewer or client.

## Input records

`POST /input` accepts 1 to 256 consecutive 16-byte records, not JSON. Send `Content-Length` and omit the 20-byte WebSocket header. All multibyte fields are big-endian. Set unused fields to zero.

| Offset | Size | Field | Value |
| ---: | ---: | --- | --- |
| 0 | 1 byte | Type | Event type from the table below. |
| 1 | 1 byte | Reserved | Zero. |
| 2 | 2 bytes | Code | Key, button, or wheel axis. |
| 4 | 4 bytes | Value | Signed wheel delta or Unicode scalar. |
| 8, 10 | 2 bytes each | X, Y | Coordinates from 0 to 65535 across the desktop. |
| 12 | 2 bytes | Button mask | Low 5 bits only. |
| 14 | 2 bytes | Modifier mask | Low 8 bits only. |

| Type | Event | Fields |
| ---: | --- | --- |
| 1, 2 | Key down, key up | Code is a HID usage from 0 to 231. Keys are physical; the desktop layout determines the character. |
| 3 | Pointer move | X and Y are the target position. |
| 4, 5 | Button down, button up | Code is 1 to 3; X and Y are the target position. |
| 6 | Wheel | Code is 0 for vertical or 1 for horizontal; value is a multiple of 120 from -1200 to 1200. X and Y are the target position. |
| 7 | Release all | Code, value, and both masks must be zero. |
| 8 | Text | Value is one Unicode scalar from 1 to `0x10FFFF`, excluding `0xD800` to `0xDFFF`. Code and both masks must be zero. |

Text events type a character without changing held keys. Held modifiers are lifted and restored around the character. Values `0x0A` and `0x09` type Return and Tab. X11 uses up to 16 spare keys for characters absent from the layout; Wayland uses up to 32. On X11, those characters can be missed if an application freezes for over 50 ms and spare keys are reused. On X11, an absent character is unsupported if no spare key is available.

The server processes records in order and stops at the first record rejected during validation or enqueueing. A successful response reports the number of records applied, for example `{"applied":1}`. The response waits for the desktop to apply them; it does not guarantee the application reacted. Keys and buttons held by a batch are released when it ends or fails. Masks do not press or release keys or buttons: send explicit down and up events.

`POST /input` rejects a batch if the pending input plus the batch exceeds 1024 events. On an input error with `index`, records before that index were applied. A `busy` error can include `applied`, the number of records queued minus those dropped; a backend failure can make this count overstate applied input, and dropped records need not be consecutive. Do not use `applied` as a retry offset; check the desktop before retrying.

## WebSocket protocol

| Connection | Rule |
| --- | --- |
| `/stream` | Receives video and, when supported, cursor messages. Sends ACKs and input. |
| `/stream?view=1` | Receives the same messages, but does not own input. |
| `/stream?take=1` | Works like `/stream`, and takes input from the current owner. |
| `/stream?clipboard=1` | Works like `/stream` and also receives a clipboard notice when the desktop clipboard changes. |
| `/stream?take=1&clipboard=1` | Works like `/stream?take=1` and also receives clipboard notices. The bundled viewer uses it when it takes control. |
| `/stream?audio=1` | Works like `/stream` and also receives desktop audio as Opus. Use `audio=pcm` for 48 kHz stereo PCM16. |
| `/stream?audio=pcm&video=0` | An audio-control socket with no video. It receives audio and sends input and microphone audio. It closes with code 4003 when input has another owner, and with code 4001 when a viewer takes control. |
| `/stream?view=1&audio=pcm&video=0` | A read-only audio tap. It receives audio and sends no input or microphone audio. |
| `/control` | Receives a control-ready message, then sends input and receives one response per request. Up to 32 replies can be queued. |
| All | Use the `nsl1` subprotocol and binary messages. One WebSocket message contains one protocol message. A `/stream` connection without `?view=1`, or a `/control` connection, owns input and blocks `POST /input`. |

A `/stream` query is a list of flags joined with `&`, each at most once and in this order: `view=1` or `take=1`, then `clipboard=1`, then `audio=1` or `audio=pcm`, then `video=0`. The engine rejects any other key or value, a repeated flag, flags out of this order, `view=1` with `take=1`, `view=1` with `clipboard=1`, and `video=0` without `audio=1` or `audio=pcm`. For example, `/stream?take=1&clipboard=1&audio=1` and `/stream?view=1&audio=pcm&video=0` are accepted, while `/stream?audio=pcm&view=1` is rejected. `audio=1` selects Opus, `audio=pcm` selects 48 kHz stereo PCM16, and `video=0` turns off video for the socket.

A `/stream?view=1` connection watches without owning input, so `POST /input` and the CLI keep working while it is connected. The server ignores input messages sent on it. To take input, close the connection and open `/stream?take=1`.

The engine admits up to four `/stream` connections, with one input owner at a time. An audio socket, including a read-only audio tap, uses one of the four slots.

| Connection | Result |
| --- | --- |
| `/stream?view=1` | Opens if a viewer slot is available. No change to input ownership. |
| `/stream` | Opens and owns input if a viewer slot is available and input has no owner. |
| `/stream?take=1` | Opens and owns input if a viewer slot is available or the current owner is a viewer it can replace. The previous input owner closes with code 4001 and reason `taken`. |
| `/stream?audio=pcm&video=0` | Opens and owns input if a viewer slot is available and input has no owner. If input has another owner, it opens and closes with code 4003 and reason `busy`. |
| `/stream?view=1&audio=pcm&video=0` | Opens if a viewer slot is available. No change to input ownership. |
| `/control` | Opens and owns input if input has no owner. Otherwise it opens and closes with code 4003 and reason `busy`. |

Adding `clipboard=1` to a supported stream URL does not change these rules. A refused `/stream` connection fails its WebSocket handshake, except an audio-control socket, which opens and closes with code 4003 and reason `busy` when input has another owner. A refused `/control` connection also opens and closes with code 4003 and reason `busy`, so a client can tell it apart from an unreachable engine. Held keys and buttons are released when a connection loses input. A browser that loses input to a takeover reconnects with `?view=1`.

When the session has a token, offer both `nsl1` and `bearer.TOKEN` as subprotocols; the server selects `nsl1`. Do not put the token in a request URL.

### Grants

A grant is a second credential with a narrower scope and a lifetime, for a viewer or client that should not hold the session token. Send `POST /grants/watch` or `POST /grants/control` with the session token as `Authorization: Bearer TOKEN`. Add `?ttl=SECONDS` to set the lifetime; the default and the maximum are 3600. Add `connections=1` for a single-connection grant, such as `?ttl=120&connections=1`. The response is `{"id":"…","token":"…","expires_in":3600,"scope":"watch"}`, with `"connections":1` for a single-connection grant. A client offers the grant's `token` as `bearer.TOKEN` on a WebSocket, the same way as the session token, and sends it as `Authorization: Bearer TOKEN` on a WebRTC HTTP request.

A WebSocket that offers a grant connects from any page origin, `Origin: null` included, because apps such as MCP App hosts frame viewers on opaque or per-load origins. The grant is the scoped credential. A WebSocket or HTTP request with the session token still needs an allowed origin, and an HTTP request with a grant needs one too. Only a grant's WebSocket skips the check; see [Browser origins](https://screen-relay.dev/docs/remote-access#browser-origins).

A single-connection grant opens one connection, a WebSocket or a WebRTC session. A WebSocket claims it when the connection opens. A WebRTC session reserves it once the offer produces an answer, and the grant stays reserved while ICE connects. It becomes used once the session connects. If the session ends before it connects, the engine releases the grant, so the viewer can fall back to a WebSocket. While the session connects or stays open, the grant still authorizes `DELETE /rtc/session` and `DELETE /rtc/sessions/ID` for that session. A reserved or used grant blocks another connection: a WebSocket handshake is refused without an HTTP response or an upgrade, and `/rtc/config` or `POST /rtc` returns HTTP 401 `unauthorized`. A connection the engine refuses for another reason, such as the wrong scope or a busy `/control`, doesn't use the grant, but a connection that connected and then closed does. A copied link with a used grant no longer works.

| Scope | Connections it opens |
| --- | --- |
| `watch` | `/stream?view=1`, and a view-only WebRTC session. |
| `control` | `/stream`, `/stream?take=1`, `/stream?view=1`, `/control`, and a WebRTC session that can send input, or a view-only session with `POST /rtc?view=1`. |

Audio follows the scope. A watch grant that opens a stream with an `audio=` flag receives desktop audio output and never sends microphone audio. A control grant sends microphone audio only while it owns input.

A grant never opens a URL with `clipboard=1`, and a WebRTC session opened with a grant receives no clipboard notices on its `events` data channel. The HTTP endpoints that accept a grant are `GET /rtc/config`, `POST /rtc`, `DELETE /rtc/session`, and `DELETE /rtc/sessions/ID`. A grant can end only the WebRTC session it created; any other session returns HTTP 403 `forbidden`. Every other HTTP request, including `/clipboard`, `/input`, `/screenshot.png`, `/screenshot`, `/capabilities`, `/metrics`, `/events`, and `/grants`, still needs the session token. Grant connections share up to three browser slots. One of the four browser slots is reserved for a connection that uses the session token.

A grant can open connections until it ends. It ends when its lifetime runs out, or when you send `DELETE /grants/ID` with the session token, which returns 200. The engine then closes the connections opened with that grant and refuses new ones. Connections opened with the session token or another grant stay open. The engine keeps at most 32 active grants in memory. A request to create a grant returns HTTP 503 `grant_limit` when that limit is reached, HTTP 400 `invalid_ttl` when the requested lifetime is outside 1 to 3600 whole seconds, HTTP 400 `invalid_connections` when `connections` is anything but `1` or appears twice, or HTTP 400 `invalid_query` when a query parameter is 64 characters or longer. If two connections with an unused single-connection grant arrive at once, the one that opens second is refused: a WebSocket closes with code `1008` and reason `grant used`, and a WebRTC offer returns HTTP 401 `unauthorized`. Stopping the session ends them all. A live WebSocket closed because its grant ended receives close code `1008` with reason `grant ended`. A WebRTC session closed because its grant ended has no WebSocket close code; its peer connection closes.

The bundled viewer accepts a grant in its link. `#token=GRANT_TOKEN&scope=watch` opens a watch grant: the viewer connects only to `/stream?view=1` and offers no way to take control. `#token=GRANT_TOKEN&scope=control` opens a control grant: the viewer connects to `/stream`, `/stream?take=1`, or `/stream?view=1` without `clipboard=1`. With either scope, a link without a transport fragment uses the WebSocket stream and sends no HTTP request. Adding `#transport=rtc` or `#transport=rtc-only` makes the viewer call `/rtc/config` and `POST /rtc`, with `?view=1` when it watches only. The grant authorizes those requests. A link with only `#token=` is treated as the session token.

### Messages

Every message starts with this 20-byte header.

| Header offset | Size | Field |
| ---: | ---: | --- |
| 0 | 4 bytes | ASCII `NSL1`. |
| 4 | 1 byte | Version: `1`. |
| 5 | 1 byte | Message type from the table below. |
| 6 | 2 bytes | Flags: zero except bit 0, which marks a keyframe on a video frame and PCM16 on an audio message. |
| 8 | 4 bytes | Nonzero generation, incremented for each connection and for each mid-stream display resize. |
| 12 | 4 bytes | Sequence; meaning depends on message type. |
| 16 | 4 bytes | Payload length in bytes. |

A mid-stream display resize starts a new generation that begins with a keyframe at the new dimensions and sequence 1. In-flight input messages stamped with the immediately preceding generation are still accepted until the viewer acknowledges the new generation.

| Type | Direction | Payload and sequence |
| ---: | --- | --- |
| 1 | Server to `/stream` | Width and height (2 bytes each), capture time in microseconds (8 bytes), and an H.264 Annex B access unit. Sequence starts at 1 and increases per frame. The first and recovery frames are keyframes with SPS and PPS. |
| 2 | `/stream` to server | Optional 4-byte payload: how long the frame waited inside the viewer, from its arrival to the draw or drop, as big-endian microseconds that saturate at 4294967295. An empty payload counts as no wait, and the server counts a wait longer than the frame's whole capture-to-ACK time as no wait. ACK each frame in order after drawing it or dropping it for a newer frame; use its generation and sequence. Only the oldest outstanding frame earns credit. |
| 3 | Client to either endpoint | One 16-byte input record. Sequence is zero on `/stream` or a nonzero request ID on `/control`. Ignored on `/stream?view=1`. |
| 4 | Server to `/control` | Desktop width and height, 2 bytes each. Sequence is zero. |
| 5 | Server to `/control` | One status byte: 0 accepted, 1 invalid, 2 unsupported. Sequence echoes the request ID. A status of 0 does not report a later backend failure. |
| 6 | Server to `/stream` | Width, height, hotspot X, and hotspot Y (2 bytes each), followed by straight-alpha RGBA pixels row by row. Sequence is zero. No ACK is needed. |
| 7 | Server to a `/stream` opened with `clipboard=1` | Clipboard notice: a desktop application changed the clipboard. Changes made through `POST /clipboard` do not send a notice. Empty payload, sequence zero, no ACK. Read the text with `GET /clipboard`. |
| 8 | Server to an audio `/stream` | Desktop audio. Sequence starts at 1 for each socket. Payload is an 8-byte big-endian steady-clock time in microseconds, then one 20 ms frame: an Opus packet, or 3840 bytes of interleaved 48 kHz stereo s16le PCM. Header flags bit 0 set means PCM16, and clear means Opus. No ACK. Nothing is sent during silence, which starts after five silent 20 ms frames. |
| 9 | An audio `/stream` to server | Microphone audio. Sequence starts at 1 and increases; the server accepts any value. Payload is one mono Opus packet or mono 48 kHz s16le PCM, at most 3840 bytes (40 ms of PCM). Header flags bit 0 set means PCM16, and clear means Opus. The server drops it unless the socket owns input, and closes the socket when the payload is larger than 3840 bytes or a PCM payload has an odd length. |
| 10 | Server to an audio `/stream` | Audio state. Flags and sequence are zero. Payload is 3 bytes: one byte of state bits, then a 2-byte unsigned big-endian revision. The revision is one counter for the whole session, shared with WebRTC viewers; it starts at 1, increases when the state changes, and skips 0 when it wraps. Every message carries the complete state. The server sends it first on every audio socket. |
| 11 | An audio `/stream` to server | Track mask. Flags and sequence are zero. Payload is 1 byte. |

Types 8 through 11 exist only on `/stream` sockets opened with `audio=1` or `audio=pcm`. A `/stream` socket without `audio=` and every `/control` socket never receive them, and their inbound messages stay limited to 36 bytes. An audio socket accepts inbound messages up to 3860 bytes, the header plus the largest microphone payload. A client waits for type 10 before it sends type 9 or type 11.

Type 10 starts with one byte of state bits.

| Bit | Value | State | Meaning |
| ---: | ---: | --- | --- |
| 0 | 1 | Output | Desktop audio output is available. |
| 1 | 2 | Microphone | Session microphone input is available. Always clear on view-only and watch connections. |
| 2 | 4 | Mic demand | A desktop app is recording from the session microphone. Set only on the socket that owns input. |
| 3 | 8 | Loopback mix | Captured output is the host's own mix, as on macOS, Windows, and an attached Linux `--display` session. A viewer on the same machine starts muted. |
| 4 | 16 | Background continue | The host default for `audio.background` is `continue`. |
| 5 | 32 | Echo cancellation | The host default asks browsers for echo cancellation. |
| 6 | 64 | Noise suppression | The host default asks browsers for noise suppression. |
| 7 | 128 | Auto gain control | The host default asks browsers for auto gain control. |

Type 11 is a one-byte mask.

| Bit | Value | Mask bit | Meaning |
| ---: | ---: | --- | --- |
| 0 | 1 | Video | Clear suspends video delivery on that socket without closing it. Set resumes video with a fresh keyframe. |
| 1 | 2 | Audio | Clear stops type 8 messages on that socket. Set resumes them. |
| 2 | 4 | Release input | Gives up input ownership. A hidden browser tab with an idle microphone sends it to stop holding input. |

Only the socket that owns input has its type 9 messages accepted. Taking control or disconnecting stops microphone input at once.

A WebRTC session carries the same desktop audio on its own Opus track. The track also sends microphone audio when the session controls input, and only receives when the session is view-only. Types 10 and 11 travel on the `events` data channel inside the same 20-byte header.

`/stream?audio=pcm&video=0` is a `/stream` socket, not `/control`: it receives no type 4 `controlReady` and no type 5 `inputResponse`. Type 10 arrives first, and its header generation is the connection generation. Send input as type 3 with sequence 0 and that generation, the same as any `/stream` socket. If input has another owner, the socket closes with code 4003 and reason `busy`. When a viewer takes control, it closes with code 4001 and reason `taken`. `/stream?view=1&audio=pcm&video=0` is a read-only audio tap.

| Rule | Detail |
| --- | --- |
| Encoding | All integers are unsigned big-endian except the signed input value. Reject malformed messages and unknown types or versions. |
| Flow control | At most 3 seconds of frames at the configured frame rate, and 8 MiB, can be in flight. With frames outstanding, the stream closes after about 3 seconds without ACK progress or when the oldest frame reaches 3 seconds. |
| Frame size | An access unit is at most 8 MiB; the complete message is at most 8,388,640 bytes. Decode frames in order. |
| Counters | Reconnect when the frame sequence reaches 4294967295. If the generation reaches that value, restart the session before connecting again. |
| Cursor | At most 256 by 256 pixels, with the hotspot inside the image. Eight zero bytes restore the local arrow; a transparent image hides the cursor. The cursor does not follow pointer jumps made by the desktop. |
| Disconnect | Held input is released. Reconnecting does not replay requests. |
| Clipboard | Only a `/stream` opened with `clipboard=1` receives type 7, so a client that rejects unknown types keeps working. Several changes close together can arrive as one notice, and one change can arrive as more than one. |

## Screenshots

`GET /screenshot.png` and `GET /screenshot` return the desktop without the cursor, even when another client owns input. With no query parameters, the response is a PNG. The image is limited to 8 MiB; to fit the limit, the engine may scale either PNG or JPEG output down further. The engine closes the request after 5 seconds. A second concurrent screenshot returns HTTP 503 `busy`.

These optional query parameters control the output:

| Parameter | Value |
| --- | --- |
| `width` | Integer from 1 to 16384. Upper bound on the output width: downscales to at most this width and keeps the aspect ratio. Never upscales. |
| `format` | `png` or `jpeg`. Default `png`. A JPEG response has content type `image/jpeg`. |
| `quality` | Integer from 1 to 100. Default `75`. Requires `format=jpeg`. |

An invalid value also returns HTTP 400 `invalid_query`.

## Damage events

`GET /events` streams desktop damage as Server-Sent Events with `Content-Type: text/event-stream`. When the session has a token, `/events` requires the session bearer token, matching `/screenshot.png` and `/windows`; a grant cannot open it. Up to 8 clients can subscribe at once, and another gets HTTP 503 `busy`. The engine observes damage only while at least one client is subscribed. With no video viewer connected, it reports damage without encoding video. On Wayland, `wlr-screencopy` delivers damage through `copy_with_damage` while subscribed, still with zero H.264 encoding; when no video stream has started, disconnecting the last subscriber cancels the pending `copy_with_damage` request.

A new subscription first receives:

```text
event: ready
data: {"width":1920,"height":1080}
```

`ready` reports the current surface size. Each later change sends a `damage` event whose SSE `id` is the sequence:

```text
id: 42
event: damage
data: {"sequence":42,"timestamp_us":1234567,"width":1920,"height":1080,"full":false,"rects":[{"x":1,"y":2,"width":3,"height":4}]}
```

| Field | Meaning |
| --- | --- |
| `sequence` | Monotonically increasing counter across engine damage events, matching the SSE `id`. A new subscription can start above 1, and queue overflow that coalesces events leaves gaps. |
| `timestamp_us` | Time of the event in microseconds. |
| `width`, `height` | Surface size for this event. |
| `full` | `true` when the whole surface changed. `rects` is empty when `full` is `true`. |
| `rects` | Changed rectangles as `{x, y, width, height}` in surface pixels. |

An event with more than 64 rectangles is sent as a full-surface event with `full: true` and an empty `rects` array. A surface resize sends a full-surface event with the new dimensions. Each client queues up to 32 events; when its queue is full, the newest event replaces the last queued event with a full-surface event. On an idle connection, the engine sends a `: keepalive` comment every 15 seconds.

## Capabilities

`GET /capabilities` keeps `audio` as a boolean and adds `audio_info`, an object with these fields.

| Field | Type | Meaning |
| --- | --- | --- |
| `output` | boolean | Desktop audio output is available. |
| `microphone` | boolean | Session microphone input is available. |
| `mic_demand` | boolean | The engine can tell when a desktop app starts or stops recording from the session microphone. Live demand arrives only in type 10. |
| `loopback_mix` | boolean | Captured output is the host's own mix. |
| `codecs` | string array | `"opus"` or `"pcm-s16le"`. |
| `sample_rate` | number | `48000`. |

`GET /capabilities` also returns `screenshot_formats`, an array with `"png"` and `"jpeg"`, and `events`, which is `"/events"`.
