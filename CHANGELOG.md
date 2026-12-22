# screen-relay

## 0.3.0

<!-- release:start -->

### Breaking Changes

- **First-frame WebSocket authentication** replaces the `bearer.<token>` WebSocket subprotocol: clients must connect with the `nsl1` subprotocol only and send a 52-byte binary NSL1 type 12 authentication frame within 2 seconds, or the engine closes the connection with `1008 unauthorized` (#146)
- **Viewer response headers** now set `Content-Security-Policy` with `script-src 'self' blob:`, blocking inline `<script>` elements and inline `on*` event attributes in custom viewer pages (#144)
- **One-time redemption tickets** replace single-connection grants (`connections=1`): exchange a ticket once at `POST /redeem` for a scoped session token (#145)

### New Features

- Added the **Linux Android backend** (`--backend android`) for streaming and controlling native Android runtimes over a Unix socket and input FIFO, with opt-in ARM64 NEON damage tracking (#109, #179)
- Added **one-time join links, grant commands, and live token rotation** across the engine, viewer, CLI, and Node SDK (`screen-relay link`, `screen-relay grants`, and `screen-relay token rotate`) (#145, #147, #148)
- Added **JPEG screenshots and resize options**: `/screenshot`, the CLI, and the Node SDK accept `format`, `quality`, and `width` parameters (#171, #172, #175)
- Added **desktop damage events**: subscribe to opt-in `GET /events` server-sent events from HTTP, the CLI, or the Node SDK to observe changed regions across capture backends (#173, #174, #175)
- Added **display scaling** via `stream.scale` to stream a display at a fraction of its native resolution (#157)
- Added **dynamic display resize** via XRandR on X11 and continuous streaming across display size changes on macOS (#158, #159)
- Added **region and window screenshots, window listing, and clip recording** (#113)
- Added **capture health reporting and stalled capture recovery**, keeping the display awake while streaming (#114)

### Bug Fixes

- Fixed **crashes when cropping scaled screenshots** (#180)
- Fixed **fatal encoder crashes** and preserved scaled shadow damage across frames (#162)
- Fixed **proxy bitrate drops**, high-DPI VBV floor calculations, and invalid input logging (#155)
- Fixed **macOS mouse wheel scrolling** to send 100 pixels per notch (#156)
- Fixed **view-only WebRTC clipboard access** by disabling clipboard subscriptions and gating host writes for view-only viewers (#151)
- Fixed **Android frame reads** by guarding shared-memory reads with shrink-seal checks and bounded reads (#153)

### Improvements

- **Virtual display lifecycle** owns one virtual display per session and stops screen capture synchronously on shutdown (#112)
- **Viewer and SDK performance** reuses frame buffers across transports, caches viewer canvas geometry and SDK capabilities, and lowers timer churn (#161, #166, #167)
- **Capture and encoding throughput** vectorizes RGBA area scaling with NEON and SSE2, speeds up PNG filtering and compression, adds x264 VBV hysteresis and SIMD NV12 conversion, and elects the flow driver from current input ownership (#152, #163, #164, #165, #168)
- **Engine builds and releases** compile object files in parallel with header dependency tracking and publish npm, PyPI, and GitHub releases from one approval (#139, #169)

### Documentation

- Added **authentication, grant, screenshot, and event guides** covering one-time join links, token rotation, first-frame WebSocket authentication, JPEG screenshots, and `/events` SSE (#149, #175)

### Contributors

- @ctate
- @lahfir
- @Railly

<!-- release:end -->

## 0.2.0

### New Features

- Added **hardware-accelerated video encoding**: sessions probe native VideoToolbox on macOS and FFmpeg hardware encoders on Linux and Windows, fall back to `x264` when unavailable, and support frame rates up to 240 fps (#85)
- Added **opt-in WebRTC transport**: builds compiled with `RTC=1` accept STUN and TURN servers and upgrade browser viewers from WebSocket to WebRTC with automatic fallback (#87, #88)
- Added **encoder and ICE settings**: select an encoder with `stream.encoder`, `--encoder`, or `SCREEN_RELAY_ENCODER`, and configure STUN or TURN servers with `server.ice_servers`, `--ice-server`, or `SCREEN_RELAY_ICE_SERVERS` (#88)
- Added **desktop audio**: a session streams the desktop's sound to the viewer over Opus or PCM16, and `screen-relay audio record` saves it to a WAV file (#132, #133, #134, #135)
- Added **microphone input**: the controlling viewer sends its microphone on demand after per-session approval, and `screen-relay audio inject` plays a WAV or raw PCM file into the session microphone (#133, #134, #135)
- Added **audio settings**: `audio.*` in `config.yaml`, `up` flags such as `--audio-output` and `--mic`, and matching environment variables (#135)
- Added a **Python launcher** on PyPI, so `uvx screen-relay` runs the same CLI from Python tooling using its own cache and `node` (#127)

### Improvements

- **Multi-viewer sessions** share one capture and encode pass across connected viewers instead of encoding separately for each viewer (#86)
- **High-refresh streams** pace oversampled frames to the viewer display's refresh rate and hold `x264` quality at 120 and 240 fps (#85, #87)
- **Desktop audio** uses a private PulseAudio daemon for managed Linux sessions (or the existing PulseAudio or `pipewire-pulse` server for attached `--display` sessions, and none when audio is disabled), captures natively on macOS 13 and later without a driver, and uses WASAPI on Windows (#133)
- The **viewer** keeps audio playing while its tab is hidden and suspends the video instead of dropping the connection (#134)
- The **Node SDK** reports encoder, transfer tier, WebRTC, and audio capabilities, streams live PCM16 audio via `connect({ audio: true })`, and adds `recordAudio()` and `injectAudio()` helpers (#88, #135)
- The **Vercel Sandbox image** builds on the universal base image with Python 3.14 and `uv` next to Node.js and rebuilds on a daily schedule (#126, #128)

### Documentation

- Added **encoder, WebRTC, and audio guides** across the CLI, configuration, protocol, SDK, platform, and troubleshooting docs and agent skills (#88, #135)

### Contributors

- @erulkey
- @lahfir
- @scotttrinh

## 0.1.6

### Bug Fixes

- Streams from **large displays** scale down to fit H.264 Level 5.2 at the configured frame rate (#97)
- In browsers that allow keyboard lock, tap **Escape** while controlling the fullscreen viewer to send it to the remote desktop, or hold it to exit fullscreen (#103)

### Improvements

- **PNG screenshots** use stronger compression before reducing image dimensions to fit the 8 MiB limit (#97)
- **Windows setup** verifies MSYS2 before running its tools and explains how to install a fresh copy if the checks fail (#80)
- **Remote status** prints one line per field and shows `?` for unknown values without changing `--json` output (#122)

### Documentation

- The **HTTP and grant examples** show how to use a private session token file with `curl` (#121)
- The **docs header and link previews** use the Vercel Labs design, and each docs page gets a new preview image URL when its title changes (#106, #107, #108)

### Contributors

- @ctate
- @lahfir

## 0.1.5

### Bug Fixes

- Fixed **pasting into the remote desktop**, which failed when the viewer lost focus, read an empty host clipboard, or missed the paste shortcut on the desktop canvas (#101)
- Fixed **clipboard notices** echoing the engine's own writes. A stream opened with `clipboard=1` now gets a notice only when a desktop application changes the clipboard, not after `POST /clipboard` (#101)

### Improvements

- The **desktop clipboard** handles more text formats on X11, Wayland, and Windows, so more applications can exchange text with the viewer (#101)

### Contributors

- @lahfir

## 0.1.4

### New Features

- Added **single-connection grants**: `POST /grants/watch` and `POST /grants/control` take `connections=1` for a grant that opens one WebSocket. Its connection stays open, and every later handshake with the grant is refused (#98)
- Added the **Vercel Sandbox image** back, with a prebuilt engine distributed under GPL-3.0 because it links x264. The image carries the license texts, x264's notices, and the exact sources of both (#96)

### Improvements

- **Grant WebSockets connect from any page origin**, `Origin: null` included, so viewers embedded in MCP App hosts on opaque or per-load origins can connect. The session token and HTTP requests keep the `--allow-origin` check (#98)
- **Grant requests** reject an oversized query parameter with `invalid_query` and a repeated or invalid `connections` with `invalid_connections`, instead of ignoring the rest of the query (#98)

### Documentation

- Added the **GPL-3.0 text** in `LICENSES/GPL-3.0.txt` for the prebuilt engine, and noted it in the README and third-party notices (#96)

### Contributors

- @joshuasoup
- @lahfir

## 0.1.3

### New Features

- Added **scoped grants**: `POST /grants/watch` and `POST /grants/control` create a viewer credential with its own scope and lifetime, and `DELETE /grants/ID` revokes it and closes its connections. Grants replace the one-time viewer tickets from 0.1.2, and `POST /tickets` is gone (#74)
- Added **viewer control handoff**: the first viewer gets control when input is idle, and other viewers can watch or choose **Take control** from an agent (#70)
- Added **clipboard sync**: the viewer syncs text with the remote desktop while it holds control, and the CLI and SDK can read and set the remote clipboard (#71)

### Improvements

- **Browser origins** must now be listed for remote sessions. A session with `--public` accepts its own origin, loopback pages on the same address, and each origin in the new `--allow-origin` option, and never `Origin: null` (#76)
- The **engine listens on loopback** unless `--bind` sets an address, including with `--public` (#73)
- The **SDK** applies the same response body limit on every HTTP transport, and settles each request on completion, interruption, or its deadline (#78)
- **Named Wayland sessions** clear the runtime state they manage when the session stops (#79)

### Documentation

- Updated the **MCP app example** to use scoped grants, with watch access by default and optional control (#75)
- Guides store **client tokens** in owner-only files (#77)
- Described screen-relay as for **humans and AI agents** (#69)

### Contributors

- @lahfir

## 0.1.2

### New Features

- Added **one-time viewer tickets**: `POST /tickets` returns a ticket that opens one WebSocket within 60 seconds, so a custom client can connect without holding the session token (#64)

### Improvements

- **GitHub releases** no longer attach `relay-engine` binaries. `screen-relay install` already builds the engine on each machine (#67)

### Contributors

- @joshuasoup
- @lahfir

## 0.1.1

### New Features

- Added **Windows hosts**: `screen-relay install`, `up`, `down`, `status`, `logs`, `run`, and `doctor` work on Windows, with MSYS2 at `C:\msys64` providing the build tools and the libraries the engine loads (#57)

### Bug Fixes

- Fixed **TLS verification** skipping the host name check when the SDK was given a CA file. `ca` now checks the chain and the URL host name, and the new `certificate` option pins one exact server certificate (#54)
- Fixed **wheel scrolling** sending at least one notch for every wheel event, which scrolled the desktop dozens of notches during a short trackpad swipe. The viewer now adds up wheel distance and sends a notch for every 100 pixels (#61)
- Fixed **Windows setup** running an MSYS2 installation that another local account could have created first. `install` and `doctor` now check the owner and the write rules of the paths they run and load (#60)

### Improvements

- The **viewer opens view-only**. Choose **Take control** to own input and **Release control** to hand it back, so the CLI or SDK can send input while the viewer is open (#56)

### Documentation

- Added **platform demos** to the overview and to the Linux, macOS, and Windows pages (#59)
- Pointed documentation links at screen-relay.dev, showed screen-relay as a Labs experiment, and gave every diagram node even padding (#53, #55)

### Contributors

- @ctate
- @lahfir
- @Railly

## 0.1.0

### New Features

- Added the **install command**: `screen-relay install` installs the system packages and builds the engine on Linux and macOS. It replaces `./install.sh` (#52)
- Added **first-run setup to `up`**: on a machine that is not set up, `screen-relay up` asks which backend to use at a terminal, installs the packages, builds the engine, and then starts the session. Without a terminal it needs `--yes` (#52)

### Improvements

- Renamed the npm package, the CLI command, and the SDK import from `desktop-relay` and `relay` to **screen-relay**. Environment variables now start with `SCREEN_RELAY_`, the config file is `~/.config/screen-relay/config.yaml`, and session state is under `~/.local/state/screen-relay` (#52)
- The npm package now ships the **engine source**, so `npm install -g screen-relay` is the only install step. It needs Node 22 or newer (#52)
- Added the **Apache-2.0 license** and third-party notices (#52)

### Documentation

- Replaced the clone-and-install instructions with the npm commands in the docs and the agent skills (#52)

### Contributors

- @lahfir

## 0.0.1

### New Features

- First release of **relay**: the engine streams a Linux, macOS, or Windows desktop to a browser, and the `relay` CLI and the Node SDK control it
- The `desktop-relay` npm package ships the `relay` CLI, the Node SDK, and the agent skills
- Each GitHub release attaches a `relay-engine` binary for Linux x64 and ARM64, macOS ARM64 and x64, and Windows x64. A binary needs the x264 and libwebsockets libraries it was built against, so `./install.sh` remains the supported way to install the engine

### Contributors

- @ctate
- @lahfir

