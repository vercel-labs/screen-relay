#pragma once

#include "core/audio.hpp"
#include "core/capture.hpp"
#include "core/clipboard.hpp"
#include "core/input.hpp"
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace relay {
constexpr size_t max_input_batch = 256;
/** NSL1 message type numbers from PROTOCOL.md. */
enum class MessageType : uint8_t {
  frame = 1,
  ack = 2,
  input = 3,
  control_ready = 4,
  input_reply = 5,
  cursor = 6,
  clipboard = 7,
  audio = 8,
  mic = 9,
  audio_state = 10,
  track_mask = 11
};
constexpr size_t nsl1_header_size = 20;
/** One decoded NSL1 message header. */
struct Nsl1Header {
  MessageType type = MessageType::ack;
  uint16_t flags = 0;
  uint32_t generation = 0;
  uint32_t sequence = 0;
  uint32_t length = 0;
};
uint16_t u16(const uint8_t* p);
uint32_t u32(const uint8_t* p);
void put(uint8_t* p, uint64_t value, unsigned count);
/**
 * Decodes the 20-byte NSL1 header of one message, rejecting a missing magic, another version, an unknown type,
 * a zero generation, and a length that disagrees with size.
 */
bool parseNsl1Header(const uint8_t* data, size_t size, Nsl1Header& out);
/** Writes every byte of a 20-byte NSL1 header so no reserved byte is left to the caller's buffer. */
void writeNsl1Header(uint8_t* dst, MessageType type, uint16_t flags, uint32_t generation, uint32_t sequence, uint32_t length);
InputEvent inputEvent(const uint8_t* p);
/** Validates an /input Content-Length header and returns 0 or the HTTP error status. */
unsigned inputLength(const std::string& text, uint64_t& length);
/** Validates a /clipboard Content-Length header and returns 0 or the HTTP error status; zero bytes clears the clipboard. */
unsigned clipboardLength(const std::string& text, uint64_t& length);
/** True for UTF-8 text without NUL, the only text the clipboard accepts. */
bool validText(const std::string& text);
/** A JSON string literal for text, with invalid UTF-8 replaced by U+FFFD. */
std::string jsonString(const std::string& text);
/** The WebSocket a request target opens. */
enum class Socket : uint8_t { none, watch, stream, take, control };
/** A request target: the socket it opens, whether a /stream wants clipboard notices, its audio encoding, and whether it starts with video. */
struct Target {
  Socket socket = Socket::none;
  bool clipboard = false;
  AudioFormat audio = AudioFormat::none;
  bool video = true;
};
/**
 * Parses /control, or /stream with query flags in the order view=1, take=1, clipboard=1, audio=1|pcm, video=0, each at most once.
 * Rejects view=1 with take=1 or clipboard=1, video=0 without audio, and any other key, value, order, or path as Socket::none.
 */
Target viewerTarget(const std::string& target);
/** What an opening WebSocket does once its connection plan is known. */
enum class OpenOutcome : uint8_t { accept, busy, reject };
/** What opening a socket does to the sockets already open. */
struct ConnectionPlan {
  bool open = false, closeStream = false, closeControl = false;
  OpenOutcome outcome = OpenOutcome::reject;
};
constexpr size_t max_viewers = 4;
constexpr uint16_t close_full = 1013;
constexpr uint16_t close_taken = 4001;
constexpr uint16_t close_busy = 4003;
constexpr uint8_t message_auth = 12;
constexpr size_t auth_frame_size = 52;
/** Bounded pending-auth WebSocket queue separating the admin listener reserve from main-listener traffic. */
class PreauthQueue {
 public:
  /** Returns true if a handshake from peer on this listener class may proceed to auth. */
  bool canAdmit(const std::string& peer, bool local_listener, bool proxy) const;
  /** Reserves a slot; when external capacity is full, evicts the oldest silent external key via evicted. */
  bool admit(void* key, const std::string& peer, bool local_listener, bool proxy, void*& evicted);
  /** Releases key's slot and returns true if it was queued. */
  bool release(void* key);
  size_t size() const { return entries_.size(); }
 private:
  struct Entry { std::string peer; bool local = false; };
  std::map<void*, Entry> entries_;
  std::deque<void*> external_order_;
  std::map<std::string, size_t> by_peer_;
  size_t local_ = 0;
};
/** Parses a 52-byte NSL1 type 12 AUTH frame into a 64-character lowercase hex token. */
bool parseAuthToken(const uint8_t* data, size_t size, std::string& hex_token);
constexpr uint16_t audio_flag_pcm = 1;
constexpr uint8_t track_video = 1;
constexpr uint8_t track_audio = 2;
constexpr uint8_t track_release_input = 4;
/** Largest type 9 payload: 40 ms of mono 48 kHz PCM16. */
constexpr size_t max_mic_bytes = 3840;
/** Largest inbound message on an audio socket: a header and the largest mic payload. */
constexpr size_t max_audio_inbound = nsl1_header_size + max_mic_bytes;
/** A decoded type 11 track mask. */
struct TrackMask {
  bool video = true;
  bool audio = true;
  bool release_input = false;
};
/** Decodes a type 11 payload byte, returning false when it sets bits other than track_*. */
bool trackMask(uint8_t byte, TrackMask& out);
/** Largest inbound message a /stream socket may send: 36 bytes for legacy sockets and max_audio_inbound once it opted into audio. */
size_t inboundLimit(AudioFormat audio);
/** Plans a connection without changing the current input owner or any active stream. */
ConnectionPlan connectionPlan(Socket socket, size_t viewerCount, bool streamOwnsInput, bool controlOpen,
                              size_t grantViewerCount, bool grant, bool inputViewerHasGrant);
/** True when a caller may replace or tear down an active WebRTC session owned by sessionGrantId (0 = session token owner). */
bool rtcSessionAuthorized(bool callerIsOwner, uint64_t callerGrantId, uint64_t sessionGrantId);
/** True when an RTC session may receive clipboard notices: only an interactive owner session, never a view-only one or a grant. */
bool rtcAllowsClipboard(bool isOwner, bool canInput);
/** Result of checking whether a WebRTC offer fits total and delegated viewer limits. */
struct RtcAdmission {
  bool allowed = false;
  bool replace = false;
};
/** Checks total and delegated viewer limits and whether an owner must replace a viewer. */
RtcAdmission rtcAdmission(size_t wsViewerCount, size_t wsGrantViewerCount,
                          size_t rtcViewerCount, size_t rtcGrantViewerCount, uint64_t callerGrantId, bool hasReplaceableGrantRtc);
/** Viewer slots a pending WebRTC offer holds while it settles: one when promoting it adds a viewer, none when it replaces one or no longer fits. */
size_t rtcOfferSlots(const RtcAdmission& admission);
/** Reports whether a new RTC offer may preempt an active gathering offer. */
bool rtcOfferCanPreempt(uint64_t pendingGrantId, uint64_t callerGrantId);
/** Reports whether a new RTC offer body upload is permitted under per-grant and total upload limits. */
bool rtcOfferUploadAllowed(bool callerHasUpload, size_t activeUploads, uint64_t callerGrantId);
enum class RtcOfferOutcome : uint8_t { waiting, answered, failed };
/** Classifies a pending RTC offer from its answer gate and terminal closed state. */
RtcOfferOutcome classifyRtcOffer(bool settled, bool hasAnswer, bool sessionClosed);
/** Maps a settled RTC offer error code to the HTTP status code returned to the client. */
unsigned rtcOfferErrorStatus(const std::string& error);
/**
 * The builders below fill out with pre zero bytes of caller padding followed by one NSL1 message.
 * They resize out to the exact message size and may reuse an existing allocation.
 * frameMessage and cursorMessage return false when the payload must not be sent.
 */
bool frameMessage(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint32_t lastSequence, const EncodedFrame& frame,
                  uint16_t width, uint16_t height);
/** Zero-copy NSL1 video builder using an explicit per-viewer sequence number for a shared EncodedFrame. */
bool frameMessage(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint32_t lastSequence, uint32_t sequence,
                  const EncodedFrame& frame, uint16_t width, uint16_t height);
/** True for a cursor whose extents fit the protocol, whose pixels match them, and whose hotspot lies inside the image. */
bool validCursor(const CursorImage& cursor);
bool cursorMessage(std::vector<uint8_t>& out, size_t pre, uint32_t generation, const CursorImage& cursor);
void controlReady(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint16_t width, uint16_t height);
/** Tells a controlling /stream viewer that the desktop clipboard changed; it reads the text from /clipboard. */
void clipboardNotice(std::vector<uint8_t>& out, size_t pre, uint32_t generation);
void inputReply(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint32_t sequence, InputStatus status);
/** Type 8: flags bit 0 set for PCM16, then the 8-byte big-endian capture time and the frame bytes in the subscriber's format; false when that encoding is empty. */
bool audioMessage(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint32_t sequence, AudioFormat format,
                  const AudioFrame& frame);
/** Type 10: one byte of audio_state_* flags then the big-endian revision, with sequence 0. */
void audioStateMessage(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint8_t flags, uint16_t revision);
}  // namespace relay
