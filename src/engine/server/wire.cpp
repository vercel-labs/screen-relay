#include "wire.hpp"
#include "config.hpp"
#include "core/capture-source.hpp"
#include "core/flow.hpp"
#include <libwebsockets.h>
#include <algorithm>
#include <cstring>

namespace relay {
namespace {
/** Resizes out to one padded message, zeroes the caller padding, and writes the NSL1 header over the 20-byte prefix. */
uint8_t* beginMessage(std::vector<uint8_t>& out, size_t pre, size_t header_size, size_t payload_size, MessageType type,
                      uint16_t flags, uint32_t generation, uint32_t sequence) {
  out.resize(pre + header_size + payload_size);
  std::memset(out.data(), 0, pre);
  auto* p = out.data() + pre;
  writeNsl1Header(p, type, flags, generation, sequence, uint32_t(header_size + payload_size - nsl1_header_size));
  return p;
}
}  // namespace
uint16_t u16(const uint8_t* p) { return (uint16_t(p[0]) << 8) | p[1]; }
uint32_t u32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
void put(uint8_t* p, uint64_t value, unsigned count) {
  while (count) { p[--count] = uint8_t(value); value >>= 8; }
}
void writeNsl1Header(uint8_t* dst, MessageType type, uint16_t flags, uint32_t generation, uint32_t sequence, uint32_t length) {
  std::memcpy(dst, "NSL1", 4);
  dst[4] = 1;
  dst[5] = uint8_t(type);
  put(dst + 6, flags, 2);
  put(dst + 8, generation, 4);
  put(dst + 12, sequence, 4);
  put(dst + 16, length, 4);
}
bool parseNsl1Header(const uint8_t* data, size_t size, Nsl1Header& out) {
  if (!data || size < nsl1_header_size || std::memcmp(data, "NSL1", 4) || data[4] != 1) return false;
  const uint8_t type = data[5];
  if (type < uint8_t(MessageType::frame) || type > uint8_t(MessageType::track_mask)) return false;
  const uint32_t generation = u32(data + 8);
  if (!generation || u32(data + 16) != size - nsl1_header_size) return false;
  out.type = MessageType(type);
  out.flags = u16(data + 6);
  out.generation = generation;
  out.sequence = u32(data + 12);
  out.length = u32(data + 16);
  return true;
}
InputEvent inputEvent(const uint8_t* p) {
  const uint32_t raw = u32(p + 4);
  const int64_t value = raw <= INT32_MAX ? int64_t(raw) : int64_t(raw) - (int64_t(1) << 32);
  return {p[0], p[1], u16(p+2), int32_t(value), u16(p+8), u16(p+10), u16(p+12), u16(p+14)};
}
unsigned inputLength(const std::string& text, uint64_t& length) {
  if (text.empty()) return HTTP_STATUS_LENGTH_REQUIRED;
  if (!unsignedNumber(text, length) || !length || length % 16) return HTTP_STATUS_BAD_REQUEST;
  return length > max_input_batch * 16 ? HTTP_STATUS_REQ_ENTITY_TOO_LARGE : 0;
}
unsigned clipboardLength(const std::string& text, uint64_t& length) {
  if (text.empty()) return HTTP_STATUS_LENGTH_REQUIRED;
  if (!unsignedNumber(text, length)) return HTTP_STATUS_BAD_REQUEST;
  return length > max_clipboard_bytes ? HTTP_STATUS_REQ_ENTITY_TOO_LARGE : 0;
}
namespace {
/// Length of the UTF-8 sequence at i, or 0 when it is invalid, overlong, a surrogate, or past U+10FFFF.
size_t utf8Length(const std::string& text, size_t i) {
  const auto byte = [&](size_t at) { return at < text.size() ? uint8_t(text[at]) : uint8_t(0); };
  const uint8_t lead = byte(i);
  if (lead < 0x80) return 1;
  const size_t count = lead >= 0xc2 && lead <= 0xdf ? 2 : lead >= 0xe0 && lead <= 0xef ? 3 : lead >= 0xf0 && lead <= 0xf4 ? 4 : 0;
  if (!count || i + count > text.size()) return 0;
  for (size_t k = 1; k < count; ++k) if ((byte(i + k) & 0xc0) != 0x80) return 0;
  const uint8_t next = byte(i + 1);
  if ((lead == 0xe0 && next < 0xa0) || (lead == 0xed && next > 0x9f) || (lead == 0xf0 && next < 0x90) || (lead == 0xf4 && next > 0x8f)) return 0;
  return count;
}
}  // namespace
bool validText(const std::string& text) {
  for (size_t i = 0; i < text.size();) {
    const size_t count = utf8Length(text, i);
    if (!count || !text[i]) return false;
    i += count;
  }
  return true;
}
std::string jsonString(const std::string& text) {
  static const char digits[] = "0123456789abcdef";
  std::string out = "\"";
  for (size_t i = 0; i < text.size();) {
    const size_t count = utf8Length(text, i);
    const uint8_t c = uint8_t(text[i]);
    if (!count) { out += "\\ufffd"; ++i; continue; }
    if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
    else if (c == '\n') out += "\\n";
    else if (c == '\t') out += "\\t";
    else if (c == '\r') out += "\\r";
    else if (c < 0x20) { out += "\\u00"; out += digits[c >> 4]; out += digits[c & 15]; }
    else out.append(text, i, count);
    i += count;
  }
  return out + '"';
}
Target viewerTarget(const std::string& target) {
  if (target == "/control") return {Socket::control, false, AudioFormat::none, true};
  if (target != "/stream" && target.compare(0, 8, "/stream?") != 0) return {};
  if (target == "/stream") return {Socket::stream, false, AudioFormat::none, true};
  const std::string query = target.substr(8);
  if (query.empty()) return {};
  Target result{Socket::stream, false, AudioFormat::none, true};
  bool seen[5] = {};
  int last = -1;
  for (size_t pos = 0;;) {
    const size_t amp = query.find('&', pos);
    const std::string flag = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
    int index = -1;
    if (flag == "view=1") index = 0;
    else if (flag == "take=1") index = 1;
    else if (flag == "clipboard=1") index = 2;
    else if (flag == "audio=1") { index = 3; result.audio = AudioFormat::opus; }
    else if (flag == "audio=pcm") { index = 3; result.audio = AudioFormat::pcm; }
    else if (flag == "video=0") index = 4;
    if (index < 0 || index <= last || seen[index]) return {};
    seen[index] = true;
    last = index;
    if (amp == std::string::npos) break;
    pos = amp + 1;
  }
  if ((seen[0] && seen[1]) || (seen[0] && seen[2]) || (seen[4] && !seen[3])) return {};
  result.socket = seen[0] ? Socket::watch : seen[1] ? Socket::take : Socket::stream;
  result.clipboard = seen[2];
  result.video = !seen[4];
  return result;
}
ConnectionPlan connectionPlan(Socket socket, size_t viewerCount, bool streamOwnsInput, bool controlOpen,
                              size_t grantViewerCount, bool grant, bool inputViewerHasGrant) {
  const bool idle = !streamOwnsInput && !controlOpen;
  const bool replacing = socket == Socket::take && streamOwnsInput && (!grant || inputViewerHasGrant);
  const bool capacity = viewerCount < max_viewers || (viewerCount == max_viewers && replacing);
  const bool grantCapacity = !grant || grantViewerCount < max_viewers - 1 ||
                             (grantViewerCount == max_viewers - 1 && replacing && inputViewerHasGrant);
  switch (socket) {
    case Socket::none: return {};
    case Socket::control:
      return idle ? ConnectionPlan{true, false, false, OpenOutcome::accept}
                  : ConnectionPlan{false, false, false, OpenOutcome::busy};
    case Socket::watch:
      return capacity && grantCapacity ? ConnectionPlan{true, false, false, OpenOutcome::accept} : ConnectionPlan{};
    case Socket::stream:
      if (!idle) return {false, false, false, OpenOutcome::busy};
      return capacity && grantCapacity ? ConnectionPlan{true, false, false, OpenOutcome::accept} : ConnectionPlan{};
    case Socket::take:
      if (grant && streamOwnsInput && !inputViewerHasGrant) return {false, false, false, OpenOutcome::busy};
      return capacity && grantCapacity ? ConnectionPlan{true, streamOwnsInput, controlOpen, OpenOutcome::accept} : ConnectionPlan{};
  }
  return {};
}
bool rtcSessionAuthorized(bool callerIsOwner, uint64_t callerGrantId, uint64_t sessionGrantId) {
  if (callerIsOwner) return true;
  return callerGrantId != 0 && sessionGrantId != 0 && callerGrantId == sessionGrantId;
}
bool rtcAllowsClipboard(bool isOwner, bool canInput) {
  return isOwner && canInput;
}
RtcAdmission rtcAdmission(size_t wsViewerCount, size_t wsGrantViewerCount,
                          size_t rtcViewerCount, size_t rtcGrantViewerCount, uint64_t callerGrantId, bool hasReplaceableGrantRtc) {
  const size_t total = wsViewerCount + rtcViewerCount;
  if (!callerGrantId) return {total <= max_viewers, total == max_viewers};
  const size_t grants = wsGrantViewerCount + rtcGrantViewerCount;
  if (total < max_viewers && grants < max_viewers - 1) return {true, false};
  const bool replace = hasReplaceableGrantRtc && rtcViewerCount && rtcGrantViewerCount &&
                       total <= max_viewers && grants <= max_viewers - 1;
  return {replace, replace};
}
size_t rtcOfferSlots(const RtcAdmission& admission) {
  return admission.allowed && !admission.replace ? 1 : 0;
}
bool rtcOfferCanPreempt(uint64_t pendingGrantId, uint64_t callerGrantId) {
  return callerGrantId == 0 && pendingGrantId != 0;
}
bool rtcOfferUploadAllowed(bool callerHasUpload, size_t activeUploads, uint64_t callerGrantId) {
  if (callerHasUpload) return false;
  return callerGrantId == 0 || activeUploads < max_viewers;
}
RtcOfferOutcome classifyRtcOffer(bool settled, bool hasAnswer, bool sessionClosed) {
  if (settled) return hasAnswer ? RtcOfferOutcome::answered : RtcOfferOutcome::failed;
  return sessionClosed ? RtcOfferOutcome::failed : RtcOfferOutcome::waiting;
}
unsigned rtcOfferErrorStatus(const std::string& error) {
  return error == "no_h264" || error == "invalid_offer" || error == "invalid_query"
      ? HTTP_STATUS_BAD_REQUEST : HTTP_STATUS_SERVICE_UNAVAILABLE;
}
bool frameMessage(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint32_t lastSequence, const EncodedFrame& f,
                  uint16_t width, uint16_t height) {
  return frameMessage(out, pre, generation, lastSequence, f.sequence, f, width, height);
}
bool frameMessage(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint32_t lastSequence, uint32_t sequence,
                  const EncodedFrame& f, uint16_t width, uint16_t height) {
  if (!sequence || sequence != lastSequence + 1 || !f.width || !f.height ||
      f.width > width || f.height > height || f.annex_b.empty() || f.annex_b.size() > FlowControl::max_bytes ||
      (!lastSequence && !f.keyframe)) return false;
  auto* p = beginMessage(out, pre, 32, f.annex_b.size(), MessageType::frame, f.keyframe ? 1 : 0, generation, sequence);
  put(p+20, f.width, 2); put(p+22, f.height, 2); put(p+24, f.pts_us, 8);
  std::memcpy(p+32, f.annex_b.data(), f.annex_b.size());
  return true;
}
bool validCursor(const CursorImage& c) {
  return c.width <= CursorImage::max_extent && c.height <= CursorImage::max_extent &&
         c.rgba.size() == size_t(c.width) * c.height * 4 &&
         (c.width && c.height ? c.xhot < c.width && c.yhot < c.height : !c.width && !c.height && !c.xhot && !c.yhot);
}
bool cursorMessage(std::vector<uint8_t>& out, size_t pre, uint32_t generation, const CursorImage& c) {
  if (!validCursor(c)) return false;
  auto* p = beginMessage(out, pre, 28, c.rgba.size(), MessageType::cursor, 0, generation, 0);
  put(p+20, c.width, 2); put(p+22, c.height, 2); put(p+24, c.xhot, 2); put(p+26, c.yhot, 2);
  std::copy(c.rgba.begin(), c.rgba.end(), p+28);
  return true;
}
void controlReady(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint16_t width, uint16_t height) {
  auto* p = beginMessage(out, pre, 24, 0, MessageType::control_ready, 0, generation, 0);
  put(p+20, width, 2); put(p+22, height, 2);
}
void clipboardNotice(std::vector<uint8_t>& out, size_t pre, uint32_t generation) {
  beginMessage(out, pre, nsl1_header_size, 0, MessageType::clipboard, 0, generation, 0);
}
void inputReply(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint32_t sequence, InputStatus status) {
  auto* p = beginMessage(out, pre, 21, 0, MessageType::input_reply, 0, generation, sequence);
  p[20] = uint8_t(status);
}
size_t inboundLimit(AudioFormat audio) {
  return audio == AudioFormat::none ? 36 : max_audio_inbound;
}
bool trackMask(uint8_t byte, TrackMask& out) {
  const uint8_t known = track_video | track_audio | track_release_input;
  if (byte & ~known) return false;
  out.video = (byte & track_video) != 0;
  out.audio = (byte & track_audio) != 0;
  out.release_input = (byte & track_release_input) != 0;
  return true;
}
namespace {
constexpr size_t max_pending_auth = 64;
constexpr size_t max_pending_auth_per_peer = 4;
constexpr size_t max_pending_auth_local = 16;
}
bool PreauthQueue::canAdmit(const std::string& peer, bool local_listener, bool proxy) const {
  if (local_listener) return local_ < max_pending_auth_local;
  if (!proxy) {
    const auto it = by_peer_.find(peer);
    if (it != by_peer_.end() && it->second >= max_pending_auth_per_peer) return false;
  }
  return true;
}
bool PreauthQueue::admit(void* key, const std::string& peer, bool local_listener, bool proxy, void*& evicted) {
  evicted = nullptr;
  if (!canAdmit(peer, local_listener, proxy)) return false;
  if (!local_listener && external_order_.size() >= max_pending_auth) {
    void* oldest = external_order_.front();
    release(oldest);
    evicted = oldest;
  }
  entries_[key] = Entry{peer, local_listener};
  if (local_listener) {
    ++local_;
  } else {
    external_order_.push_back(key);
    ++by_peer_[peer];
  }
  return true;
}
bool PreauthQueue::release(void* key) {
  const auto it = entries_.find(key);
  if (it == entries_.end()) return false;
  const Entry entry = std::move(it->second);
  entries_.erase(it);
  if (entry.local) {
    if (local_) --local_;
  } else {
    const auto order = std::find(external_order_.begin(), external_order_.end(), key);
    if (order != external_order_.end()) external_order_.erase(order);
    const auto count = by_peer_.find(entry.peer);
    if (count != by_peer_.end()) {
      if (count->second <= 1) by_peer_.erase(count);
      else --count->second;
    }
  }
  return true;
}
bool parseAuthToken(const uint8_t* data, size_t size, std::string& hex_token) {
  if (!data || size != auth_frame_size || std::memcmp(data, "NSL1", 4) ||
      data[4] != 1 || data[5] != message_auth || u16(data + 6) != 0 ||
      u32(data + 8) != 0 || u32(data + 12) != 0 || u32(data + 16) != 32) {
    return false;
  }
  static const char digits[] = "0123456789abcdef";
  hex_token.clear();
  hex_token.reserve(64);
  for (size_t i = 0; i < 32; ++i) {
    hex_token += digits[data[20 + i] >> 4];
    hex_token += digits[data[20 + i] & 15];
  }
  return true;
}
bool audioMessage(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint32_t sequence, AudioFormat format,
                  const AudioFrame& frame) {
  if (format == AudioFormat::none || !sequence) return false;
  const std::vector<uint8_t>& data = format == AudioFormat::pcm ? frame.pcm : frame.opus;
  if (data.empty() || (format == AudioFormat::pcm && data.size() % 4)) return false;
  auto* p = beginMessage(out, pre, 28, data.size(), MessageType::audio, format == AudioFormat::pcm ? audio_flag_pcm : 0,
                         generation, sequence);
  put(p+20, frame.capture_us, 8);
  std::memcpy(p+28, data.data(), data.size());
  return true;
}
void audioStateMessage(std::vector<uint8_t>& out, size_t pre, uint32_t generation, uint8_t flags, uint16_t revision) {
  auto* p = beginMessage(out, pre, 23, 0, MessageType::audio_state, 0, generation, 0);
  p[20] = flags; put(p+21, revision, 2);
}
}  // namespace relay
