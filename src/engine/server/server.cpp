#include "server.hpp"
#include "backend.hpp"
#include "core/capture-errors.hpp"
#include "core/capture-source.hpp"
#include "core/clip-request.hpp"
#include "core/screenshot-query.hpp"
#ifdef RELAY_BACKEND_macos
#include "backends/macos/display.hpp"
#include "backends/macos/health.hpp"
#endif
#ifdef RELAY_BACKEND_android
#include "backends/linux/android/damage.hpp"
#endif
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
#include <system_error>
#include "metrics.hpp"
#ifdef __linux__
#include <sys/socket.h>
#include <netinet/in.h>
#include <linux/tcp.h>
#endif
#if LWS_LIBRARY_VERSION_NUMBER < 4003002 && !defined(_WIN32)
#include <cerrno>
#ifndef __linux__
#include <sys/socket.h>
#endif
#endif

namespace relay {
namespace {
bool writeBinary(lws* wsi, std::vector<uint8_t>& wire) {
  const size_t size = wire.size() - LWS_PRE;
  return lws_write(wsi, wire.data() + LWS_PRE, size, LWS_WRITE_BINARY) == int(size);
}

/// Wakes the service thread once one deferred reply can be written.
class ReplyFence final : public InputFence {
 public:
  ReplyFence(std::shared_ptr<Server::InputWake> wake, std::function<void(bool, size_t)> mark)
      : wake(std::move(wake)), mark(std::move(mark)) {}
  void complete(bool applied, size_t dropped) override {
    mark(applied, dropped);
    wake->cancel();
  }
 private:
  std::shared_ptr<Server::InputWake> wake;
  std::function<void(bool, size_t)> mark;
};
#ifdef __linux__
void configureStreamSocket(lws* wsi) {
  const int fd = lws_get_socket_fd(wsi);
  if (fd < 0) return;
  const int enabled = 1;
  (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
}
std::optional<FlowControl::TransportSample> streamTransportSample(lws* wsi, size_t buffered_bytes) {
  const int fd = lws_get_socket_fd(wsi);
  if (fd < 0) return std::nullopt;
  tcp_info info{};
  socklen_t length = sizeof(info);
  if (getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &length) ||
      length < offsetof(tcp_info, tcpi_delivery_rate) + sizeof(info.tcpi_delivery_rate) ||
      !info.tcpi_min_rtt || info.tcpi_min_rtt == std::numeric_limits<uint32_t>::max()) return std::nullopt;
  FlowControl::TransportSample sample;
  sample.min_rtt_us = info.tcpi_min_rtt;
  sample.rtt_us = info.tcpi_rtt;
  sample.delivery_rate_bps = std::min<uint64_t>(info.tcpi_delivery_rate, std::numeric_limits<uint64_t>::max() / 8) * 8;
  sample.notsent_bytes = info.tcpi_notsent_bytes;
  sample.snd_cwnd = info.tcpi_snd_cwnd;
  sample.total_retrans = info.tcpi_total_retrans;
  sample.app_limited = info.tcpi_delivery_rate_app_limited;
  sample.bytes_acked = info.tcpi_bytes_acked;
  sample.application_queued_bytes = buffered_bytes;
  sample.drained = !info.tcpi_unacked && !info.tcpi_notsent_bytes && !buffered_bytes;
  return sample;
}
#endif
}  // namespace
Server::Server(Config settings)
    : config(std::move(settings)),
      hub(CaptureSettings{config.fps, config.bitrate_min, config.bitrate_start, config.bitrate_max, config.encoder,
                          config.stream_scale},
          backendFor(config.backend).capture,
          [w = wake] { w->cancel(); }) {
  hub.setAudioPolicy(config.audio_policy);
  hub.setDamageSink([this](DamageEvent event) {
    if (damage.publish(std::move(event))) wake->cancel();
  });
  hub.setDamageReadySink([this](uint64_t epoch, int width, int height) {
    if (damage.markArmed(epoch, width, height)) wake->cancel();
  });
}

Server::ViewerSlot* Server::slotFor(lws* wsi) {
  for (auto& slot : viewers) if (slot.viewer == wsi) return &slot;
  return nullptr;
}

bool Server::holdsInput() const {
#ifdef RELAY_RTC
  return control || input_viewer || std::any_of(rtc.active.begin(), rtc.active.end(),
      [](const ActiveRtcSession& session) { return session.lease == InputLease::held; });
#else
  return control || input_viewer;
#endif
}

bool Server::ownsInput(const std::shared_ptr<StreamHub::Subscriber>& sub) const {
  return sub && sub->id == inputOwnerId();
}

uint64_t Server::inputOwnerId() const {
  if (input_viewer) {
    for (const auto& slot : viewers) if (slot.viewer == input_viewer) return slot.sub ? slot.sub->id : 0;
    return 0;
  }
#ifdef RELAY_RTC
  if (control) return 0;
  for (const auto& active : rtc.active) if (active.lease == InputLease::held) return active.subscriber_id;
#endif
  return 0;
}

void Server::syncInputOwner() { hub.setInputOwner(inputOwnerId()); }

void Server::wsViewerCounts(size_t& count, size_t& grantCount, bool& inputViewerHasGrant) const {
  count = 0;
  grantCount = 0;
  inputViewerHasGrant = false;
  for (const auto& slot : viewers) {
    if (!slot.viewer) continue;
    ++count;
    const auto* response = static_cast<HttpResponse*>(lws_wsi_user(slot.viewer));
    const bool hasGrant = !response || response->guest;
    if (hasGrant) ++grantCount;
    if (slot.viewer == input_viewer) inputViewerHasGrant = hasGrant;
  }
}

ConnectionPlan Server::planConnection(Socket socket, bool guest) {
  size_t count = 0, grantCount = 0;
  bool inputViewerHasGrant = false;
  wsViewerCounts(count, grantCount, inputViewerHasGrant);
#ifdef RELAY_RTC
  bool rtc_owns_input = false;
  for (const auto& active : rtc.active) {
    ++count;
    if (active.guest) ++grantCount;
    if (active.lease == InputLease::held) { rtc_owns_input = true; inputViewerHasGrant = active.guest; }
  }
  if (rtc.hasOffer() && rtcOfferSlots(planRtcAdmission(rtc.offer.grant_id, rtc.offer.guest))) {
    ++count;
    if (rtc.offer.guest) ++grantCount;
  }
  const bool stream_owns_input = input_viewer != nullptr || rtc_owns_input;
#else
  const bool stream_owns_input = input_viewer != nullptr;
#endif
  if (control && guest && socket == Socket::take) {
    const auto* owner = static_cast<HttpResponse*>(lws_wsi_user(control));
    if (!owner || !owner->guest) return {false, false, false, OpenOutcome::busy};
  }
  return connectionPlan(socket, count, stream_owns_input, control != nullptr, grantCount, guest, inputViewerHasGrant);
}

#ifdef RELAY_RTC
RtcAdmission Server::planRtcAdmission(uint64_t callerGrantId, bool callerIsGuest) const {
  size_t wsCount = 0, wsGrantCount = 0;
  bool inputViewerHasGrant = false;
  wsViewerCounts(wsCount, wsGrantCount, inputViewerHasGrant);
  size_t rtcGrantCount = 0;
  bool replaceable = false;
  for (const auto& active : rtc.active) {
    if (active.guest) ++rtcGrantCount;
    if (callerIsGuest && callerGrantId && active.guest && active.grant_id == callerGrantId) replaceable = true;
  }
  return rtcAdmission(wsCount, wsGrantCount, rtc.active.size(), rtcGrantCount, callerIsGuest ? callerGrantId : 0, replaceable);
}

void Server::abortPendingRtc(bool evictClient, uint16_t code, const char* reason) {
  if (rtc.offer.session) rtc.offer.session->close();
  lws* client = rtc.offer.client;
  rtc.offer = {};
  if (evictClient && client) evict(client, code, reason);
}

void Server::closeActiveRtc(size_t index) {
  auto active = std::move(rtc.active[index]);
  rtc.active.erase(rtc.active.begin() + index);
  if (active.subscriber_id) hub.detach(active.subscriber_id);
  if (active.lease == InputLease::held) {
    release();
    if (input) input->cancel();
  }
  if (active.session) active.session->close();
  syncInputOwner();
}

Server::ActiveRtcSession* Server::pickRtcInputOwner() {
  if (holdsInput()) return nullptr;
  const auto now = Grants::Clock::now();
  for (bool guest : {false, true}) {
    for (auto it = rtc.active.rbegin(); it != rtc.active.rend(); ++it) {
      if (!it->can_input || it->lease == InputLease::released || !it->session->everConnected() || it->session->closed() ||
          (it->grant_id && !grants.active(it->grant_id, now))) continue;
      if (it->guest == guest) return &*it;
    }
  }
  return nullptr;
}

void Server::assignRtcInput() {
  if (auto* owner = pickRtcInputOwner()) {
    owner->lease = InputLease::held;
    if (input) input->resetLocks();
  }
  syncInputOwner();
}
#endif

int Server::startStream(lws* wsi, const Target& target, const ConnectionPlan& plan) {
  if (plan.closeStream) {
    if (input_viewer) {
      auto* previous = input_viewer;
      evict(previous);
      endStream(previous, false);
    }
#ifdef RELAY_RTC
    else {
      for (size_t i = 0; i < rtc.active.size(); ++i) {
        if (rtc.active[i].lease == InputLease::held) { closeActiveRtc(i); break; }
      }
    }
#endif
  }
  if (plan.closeControl) { evict(control); endControl(false); }
  ViewerSlot* slot = nullptr;
  for (auto& viewer : viewers) if (!viewer.viewer) { slot = &viewer; break; }
  if (!slot) {
#ifdef RELAY_RTC
    assignRtcInput();
#endif
    return -1;
  }
  const SubscriberRole role = target.socket == Socket::watch ? SubscriberRole::watch : SubscriberRole::controller;
  auto sub = hub.attach(role, ++nextGeneration, target.clipboard, {}, StreamHub::Tracks{target.video, target.audio});
  if (!sub) {
#ifdef RELAY_RTC
    assignRtcInput();
#endif
    return -1;
  }
#ifdef __linux__
  configureStreamSocket(wsi);
#endif
  if (target.socket != Socket::watch) { input_viewer = wsi; input->resetLocks(); }
  *slot = ViewerSlot{};
  slot->viewer = wsi;
  slot->sub = std::move(sub);
  syncDimensions();
  slot->width = width;
  slot->height = height;
  syncInputOwner();
  updateSlotFlow(*slot);
  if (target.audio != AudioFormat::none) lws_callback_on_writable(wsi);
  return 0;
}

void Server::syncDimensions() {
  const auto dims = hub.dimensions();
  width = uint16_t(dims.first);
  height = uint16_t(dims.second);
  if (width == calibrated_width && height == calibrated_height) return;
  calibrated_width = width;
  calibrated_height = height;
#ifdef RELAY_BACKEND_macos
  try {
    const macos::Display display = macos::findDisplay();
    if (display.bounds.size.width > 0) config.point_scale_x = double(display.width) / display.bounds.size.width;
    if (display.bounds.size.height > 0) config.point_scale_y = double(display.height) / display.bounds.size.height;
  } catch (const std::exception&) {
  }
#endif
}

namespace {
std::string peerAddress(lws* wsi) {
  char ip[64] = {};
  if (lws_get_peer_simple(wsi, ip, sizeof(ip))) return ip;
  return "unknown";
}
bool clearPreauth(Server* s, lws* wsi, HttpResponse* response) {
  const bool queued = s->preauth.release(wsi);
  if (response) {
    response->awaiting_auth = false;
    std::memset(response->auth_buf, 0, sizeof(response->auth_buf));
    response->auth_len = 0;
  }
  return queued;
}
}  // namespace

int Server::admitConnection(lws* wsi, const HttpResponse* response) {
  if (!response || nextGeneration == UINT32_MAX) return -1;
  if (response->grant_id && !grants.active(response->grant_id, Grants::Clock::now())) {
    evict(wsi, LWS_CLOSE_STATUS_POLICY_VIOLATION, "grant ended");
    return 0;
  }
  const Target& target = response->target;
  const auto plan = planConnection(target.socket, response->guest);
  if (!plan.open) {
    if (plan.outcome == OpenOutcome::busy) { evict(wsi, close_busy, "busy"); return 0; }
    evict(wsi, close_full, "full");
    return 0;
  }
  if (target.socket == Socket::control) {
    control = wsi; control_generation = ++nextGeneration; control_received.clear();
    input->resetLocks();
    control_ready = true; lws_callback_on_writable(wsi);
    syncInputOwner();
    return 0;
  }
  return startStream(wsi, target, plan);
}

void Server::release() { if (input) input->releaseAll(); }
void Server::endStream(lws* wsi, bool handoff) {
  auto* slot = slotFor(wsi);
  if (!slot) return;
  if (input_viewer == wsi) { release(); input->cancel(); input_viewer = nullptr; }
  if (slot->sub) {
    hub.detach(slot->sub->id);
    slot->sub.reset();
  }
  *slot = ViewerSlot{};
#ifdef RELAY_RTC
  if (handoff) assignRtcInput();
#else
  (void)handoff;
#endif
  syncInputOwner();
}

void Server::endControl(bool handoff) {
  if (control) { release(); input->cancel(); }
  control_received.clear(); replies.clear(); control_ready = false; control_generation = 0; control = nullptr;
#ifdef RELAY_RTC
  if (handoff) assignRtcInput();
#else
  (void)handoff;
#endif
  syncInputOwner();
}

void Server::endRtc() {
#ifdef RELAY_RTC
  abortPendingRtc(false);
  while (!rtc.active.empty()) closeActiveRtc(rtc.active.size() - 1);
#endif
}

void Server::end() {
  endRtc();
  endControl();
  for (auto& slot : viewers) if (slot.viewer) endStream(slot.viewer);
  hub.setDamageObserved(false);
  hub.setDamageReadySink({});
  hub.setDamageSink({});
  damage.closeAll();
  damage_clients.clear();
}

namespace {
/** Marks an /events client closed; its timer callback then ends the stream. */
void evictDamageClient(lws* client) {
  if (auto* response = static_cast<HttpResponse*>(lws_wsi_user(client))) response->closing = true;
  lws_set_timer_usecs(client, 1);
}
}  // namespace

void Server::dropDamageClients() {
  if (damage_clients.empty()) return;
  damage.closeAll();
  hub.setDamageObserved(false);
  for (lws* client : damage_clients) evictDamageClient(client);
}

void Server::expireGrants() {
  const auto now = Grants::Clock::now();
  auto expired = [&](lws* wsi) {
    auto* response = static_cast<HttpResponse*>(lws_wsi_user(wsi));
    return response && response->grant_id && !grants.active(response->grant_id, now);
  };
  if (control && expired(control)) { evict(control, LWS_CLOSE_STATUS_POLICY_VIOLATION, "grant ended"); endControl(); }
  for (auto& slot : viewers) if (slot.viewer && expired(slot.viewer)) {
    evict(slot.viewer, LWS_CLOSE_STATUS_POLICY_VIOLATION, "grant ended");
    endStream(slot.viewer);
  }
  for (lws* client : damage_clients) if (expired(client)) evictDamageClient(client);
#ifdef RELAY_RTC
  if (rtc.hasOffer() && rtc.offer.grant_id && !grants.active(rtc.offer.grant_id, now)) {
    abortPendingRtc(true, LWS_CLOSE_STATUS_POLICY_VIOLATION, "grant ended");
  }
  for (size_t i = rtc.active.size(); i > 0; --i) {
    if ((rtc.active[i - 1].grant_id && !grants.active(rtc.active[i - 1].grant_id, now)) ||
        rtc.active[i - 1].session->closed()) {
      closeActiveRtc(i - 1);
    }
  }
  const uint64_t now_us = steadyMicros();
  for (const auto& active : rtc.active) {
    unsigned window = 1;
    uint64_t deadline = 0;
    uint32_t lowat = 0;
    hub.updateFlow(active.sub, now_us, std::nullopt, window, deadline, lowat);
  }
  assignRtcInput();
#endif
  if (!damage_clients.empty() && !hub.error().empty()) {
    dropDamageClients();
  }
#if LWS_LIBRARY_VERSION_NUMBER < 4003002 && !defined(_WIN32)
  for (lws* client : damage_clients) {
    auto* response = static_cast<HttpResponse*>(lws_wsi_user(client));
    if (!response || response->closing) continue;
    const int fd = lws_get_socket_fd(client);
    if (fd < 0) continue;
    char peek = 0;
    const ssize_t n = ::recv(fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
      response->closing = true;
      lws_callback_on_writable(client);
      lws_set_timer_usecs(client, 1);
    }
  }
#endif
}

bool Server::rotateToken(bool revoke_all_grants, size_t& revoked_count) {
  std::string next_token;
  if (config.token_file.empty() || !readTokenFile(config.token_file, next_token)) return false;
  config.token = std::move(next_token);
  ++token_epoch;
  revoked_count = grants.revokeAll(Grants::Clock::now(), !revoke_all_grants);
  auto is_master = [](lws* wsi) {
    auto* response = static_cast<HttpResponse*>(lws_wsi_user(wsi));
    return !response || !response->grant_id;
  };
  if (control && is_master(control)) { evict(control, LWS_CLOSE_STATUS_POLICY_VIOLATION, "token rotated"); endControl(); }
  for (auto& slot : viewers) if (slot.viewer && is_master(slot.viewer)) {
    evict(slot.viewer, LWS_CLOSE_STATUS_POLICY_VIOLATION, "token rotated");
    endStream(slot.viewer);
  }
  for (lws* client : damage_clients) if (is_master(client)) evictDamageClient(client);
#ifdef RELAY_RTC
  if (rtc.hasOffer() && !rtc.offer.grant_id) {
    abortPendingRtc(true, LWS_CLOSE_STATUS_POLICY_VIOLATION, "token rotated");
  }
  for (size_t i = rtc.active.size(); i > 0; --i) {
    if (!rtc.active[i - 1].grant_id) closeActiveRtc(i - 1);
  }
#endif
  expireGrants();
  return true;
}
void Server::evict(lws* wsi, uint16_t code, const char* reason) {
  auto* bytes = reinterpret_cast<unsigned char*>(const_cast<char*>(reason));
  lws_close_reason(wsi, static_cast<lws_close_status>(code), bytes, std::strlen(reason));
  closing.insert(wsi);
  lws_set_timer_usecs(wsi, 1);
}
namespace {
/** Writes one line to stderr naming the channel and fields of an input event an InputController rejected. */
void logInvalidInput(const char* channel, const InputEvent& event) {
  std::cerr << "Invalid input on " << channel << ": type=" << unsigned(event.type) << " code=" << event.code
            << " value=" << event.value << " buttons=" << event.buttons << " modifiers=" << event.modifiers
            << " reserved=" << unsigned(event.reserved) << '\n';
}
}  // namespace
bool Server::controlMessage() {
  const auto& b = control_received;
  Nsl1Header header;
  if (!parseNsl1Header(b.data(), b.size(), header) || header.flags || header.type != MessageType::input ||
      header.length != 16 || !header.sequence || header.generation != control_generation || replies.size() >= 32) return false;
  auto reply = std::make_shared<ControlReply>();
  reply->seq = header.sequence; reply->status = input->apply(inputEvent(b.data() + nsl1_header_size));
  replies.push_back(reply);
  input->fence(std::make_shared<ReplyFence>(wake, [reply](bool, size_t) { reply->ready.store(true, std::memory_order_release); }));
  lws_callback_on_writable(control); return true;
}
bool Server::streamMessage(ViewerSlot& slot) {
  if (!slot.sub) return false;
  const auto& b = slot.sub->received;
  Nsl1Header header;
  if (!parseNsl1Header(b.data(), b.size(), header)) return false;
  if (header.type == MessageType::ack) {
    if (header.flags || (header.length && header.length != 4)) return false;
    const uint64_t wait = FlowControl::ackWaitUs(b.data() + nsl1_header_size, header.length);
    if (hub.acknowledge(slot.sub, header.generation, header.sequence, steadyMicros(), wait)) updateSlotFlow(slot);
    return true;
  }
  if (header.type == MessageType::input) {
    if (header.length != 16 || header.sequence || header.flags || !hub.acceptsGeneration(slot.sub, header.generation)) return false;
    if (!ownsInput(slot.sub)) return true;
    const InputEvent event = inputEvent(b.data() + nsl1_header_size);
    if (input->apply(event) != InputStatus::invalid) return true;
    logInvalidInput("stream", event);
    return false;
  }
  if (header.type == MessageType::mic) {
    if (slot.sub->audio_format == AudioFormat::none) return false;
    if (!hub.acceptsGeneration(slot.sub, header.generation)) return false;
    if (header.generation != hub.generationFor(slot.sub)) return true;
    if (header.flags > audio_flag_pcm || !header.length || header.length > max_mic_bytes ||
        (header.flags == audio_flag_pcm && header.length % 2)) return false;
    (void)hub.writeMic(slot.sub, header.flags ? AudioFormat::pcm : AudioFormat::opus, b.data() + nsl1_header_size,
                       header.length);
    return true;
  }
  if (header.type == MessageType::track_mask) {
    if (slot.sub->audio_format == AudioFormat::none) return false;
    if (!hub.acceptsGeneration(slot.sub, header.generation)) return false;
    if (header.generation != hub.generationFor(slot.sub)) return true;
    if (header.length != 1 || header.sequence || header.flags) return false;
    return trackMessage(slot, b[nsl1_header_size]);
  }
  return false;
}
void Server::applyTracks(const std::shared_ptr<StreamHub::Subscriber>& sub, const TrackMask& mask) {
  if (mask.video) hub.resumeVideo(sub); else hub.suspendVideo(sub);
  hub.setAudioTrack(sub, mask.audio);
}

bool Server::trackMessage(ViewerSlot& slot, uint8_t byte) {
  TrackMask mask;
  if (!trackMask(byte, mask)) return false;
  const auto* response = static_cast<HttpResponse*>(lws_wsi_user(slot.viewer));
  if (mask.release_input) {
    if (input_viewer == slot.viewer) {
      release(); input->cancel(); input_viewer = nullptr;
#ifdef RELAY_RTC
      assignRtcInput();
#endif
    }
  } else if (response && response->target.socket != Socket::watch && input_viewer != slot.viewer) {
    if (holdsInput()) {
      evict(slot.viewer);
      return true;
    }
    input_viewer = slot.viewer; input->resetLocks();
  }
  syncInputOwner();
  applyTracks(slot.sub, mask);
  updateSlotFlow(slot);
  lws_callback_on_writable(slot.viewer);
  return true;
}
void Server::updateSlotFlow(ViewerSlot& slot) {
  if (!slot.viewer || !slot.sub) return;
  if (!lws_partial_buffered(slot.viewer)) slot.sub->buffered_bytes = 0;
  std::optional<FlowControl::TransportSample> sample;
#ifdef __linux__
  if (!config.proxy) sample = streamTransportSample(slot.viewer, slot.sub->buffered_bytes);
#endif
  unsigned window = 1;
  uint64_t deadline = 0;
  uint32_t lowat = 0;
  hub.updateFlow(slot.sub, steadyMicros(), sample, window, deadline, lowat);
  (void)window;
#ifdef __linux__
  if (lowat != slot.sub->notsent_lowat) {
    const int fd = lws_get_socket_fd(slot.viewer);
    if (fd >= 0) (void)setsockopt(fd, IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof(lowat));
    slot.sub->notsent_lowat = lowat;
  }
#endif
  if (deadline != slot.sub->flow_timer_due_us) {
    const uint64_t now = steadyMicros();
    lws_set_timer_usecs(slot.viewer, deadline - std::min(deadline, now));
    slot.sub->flow_timer_due_us = deadline;
  }
}

std::string Server::metrics() {
  return hub.primaryMetrics(steadyMicros());
}

std::string Server::rtcConfigJson() const {
#ifndef RELAY_RTC
  return "{\"enabled\":false,\"iceServers\":[]}";
#else
  std::string json = "{\"enabled\":true,\"iceServers\":[";
  for (size_t i = 0; i < config.ice_servers.size(); ++i) {
    if (i) json += ',';
    const auto& ice = config.ice_servers[i];
    json += "{\"urls\":" + jsonString(ice.url);
    if (!ice.username.empty()) {
      json += ",\"username\":" + jsonString(ice.username);
      json += ",\"credential\":" + jsonString(ice.credential);
    }
    json += '}';
  }
  json += "]}";
  return json;
#endif
}
int Server::writeControl(lws* wsi) {
  if (!control_ready && (replies.empty() || !replies.front()->ready.load(std::memory_order_acquire))) return 0;
  syncDimensions();
  std::vector<uint8_t> wire;
  if (control_ready) controlReady(wire, LWS_PRE, control_generation, width, height);
  else inputReply(wire, LWS_PRE, control_generation, replies.front()->seq, replies.front()->status);
  if (!writeBinary(wsi, wire)) return -1;
  if (control_ready) control_ready = false; else replies.pop_front();
  if (!replies.empty() && replies.front()->ready.load(std::memory_order_acquire)) lws_callback_on_writable(wsi);
  return 0;
}
void Server::InputWake::set(lws_context* next) {
  std::lock_guard<std::mutex> lock(mutex);
  context = next;
}
void Server::InputWake::cancel() {
  std::lock_guard<std::mutex> lock(mutex);
  if (context) lws_cancel_service(context);
}
int Server::deferInput(lws* wsi, InputStatus status, size_t applied, size_t posted) {
  auto reply = std::make_shared<InputReply>();
  reply->wsi = wsi;
  if (status == InputStatus::ok) {
    reply->status = HTTP_STATUS_OK;
    reply->body = "{\"applied\":" + std::to_string(applied) + "}";
  } else {
    const bool invalid = status == InputStatus::invalid;
    reply->status = invalid ? HTTP_STATUS_BAD_REQUEST : 422;
    reply->body = std::string("{\"error\":\"") + (invalid ? "invalid_input" : "unsupported_input") +
                  "\",\"index\":" + std::to_string(applied - 1) + "}";
  }
  { std::lock_guard<std::mutex> lock(reply_mutex); input_replies.push_back(reply); }
  input->fence(std::make_shared<ReplyFence>(wake, [reply, posted](bool complete, size_t dropped) {
    if (!complete) {
      const size_t completed = dropped < posted ? posted - dropped : 0;
      reply->status = HTTP_STATUS_CONFLICT;
      reply->body = "{\"error\":\"busy\",\"applied\":" + std::to_string(completed) + "}";
    }
    reply->ready.store(true, std::memory_order_release);
  }));
  return 0;
}
std::vector<std::shared_ptr<Server::InputReply>> Server::readyInputs() {
  std::vector<std::shared_ptr<InputReply>> ready;
  std::lock_guard<std::mutex> lock(reply_mutex);
  for (auto reply = input_replies.begin(); reply != input_replies.end();) {
    if (!(*reply)->ready.load(std::memory_order_acquire)) { ++reply; continue; }
    ready.push_back(*reply); reply = input_replies.erase(reply);
  }
  return ready;
}
void Server::forgetInput(lws* wsi) {
  std::lock_guard<std::mutex> lock(reply_mutex);
  input_replies.erase(std::remove_if(input_replies.begin(), input_replies.end(),
      [wsi](const std::shared_ptr<InputReply>& reply) { return reply->wsi == wsi; }), input_replies.end());
}
int Server::writeSlot(ViewerSlot& slot) {
  auto* wsi = slot.viewer;
  if (!wsi || !slot.sub) return -1;
  updateSlotFlow(slot);
  auto& wire = slot.wire;
  if (slot.sub->audio_format != AudioFormat::none) {
    const auto status = hub.audioStatus(slot.sub);
    const uint32_t current_gen = hub.generationFor(slot.sub);
    if (status.revision != slot.audio_status.revision || status.flags != slot.audio_status.flags ||
        current_gen != slot.audio_generation) {
      audioStateMessage(wire, LWS_PRE, current_gen, status.flags, status.revision);
      if (!writeBinary(wsi, wire)) return -1;
      slot.audio_status = status;
      slot.audio_generation = current_gen;
      lws_callback_on_writable(wsi);
      return 0;
    }
  }
  const bool generation_sent = slot.last_sent_sequence != 0 || slot.audio_status.revision != 0;
  if (generation_sent && slot.sub->clipboard_pending) {
    if (lws_partial_buffered(wsi)) {
      lws_callback_on_writable(wsi);
      return 0;
    }
    clipboardNotice(wire, LWS_PRE, hub.generationFor(slot.sub));
    if (!writeBinary(wsi, wire)) return -1;
    slot.sub->clipboard_pending = false;
    lws_callback_on_writable(wsi);
    return 0;
  }
  if (slot.sub->audio_format != AudioFormat::none) {
    AudioPacket packet;
    bool more = false;
    if (hub.popAudio(slot.sub, steadyMicros(), packet, more)) {
      if (packet.frame &&
          audioMessage(wire, LWS_PRE, hub.generationFor(slot.sub), packet.sequence, slot.sub->audio_format, *packet.frame)) {
        if (!writeBinary(wsi, wire)) return -1;
      }
      lws_callback_on_writable(wsi);
      return 0;
    }
  }
  std::optional<ViewerPacket> packet;
  std::optional<CursorImage> cursor;
  bool failed = false, more_pending = false;
  if (!hub.popOutbound(slot.sub, packet, cursor, failed, more_pending)) {
    return failed ? -1 : 0;
  }
  if (cursor) {
    if (!cursorMessage(wire, LWS_PRE, hub.generationFor(slot.sub), *cursor)) return -1;
    if (!writeBinary(wsi, wire)) return -1;
    slot.sub->buffered_bytes = lws_partial_buffered(wsi) ? wire.size() - LWS_PRE : 0;
    updateSlotFlow(slot);
    if (more_pending || slot.sub->clipboard_pending) lws_callback_on_writable(wsi);
    return 0;
  }
  const auto& f = *packet->frame;
  const uint32_t frame_gen = packet->generation ? packet->generation : hub.generationFor(slot.sub);
  if (frame_gen != slot.sent_generation) {
    slot.sent_generation = frame_gen;
    slot.last_sent_sequence = 0;
    slot.width = f.width;
    slot.height = f.height;
  }
  if (!frameMessage(wire, LWS_PRE, frame_gen, slot.last_sent_sequence, packet->sequence, f, slot.width,
                    slot.height)) return -1;
  if (!writeBinary(wsi, wire)) return -1;
  slot.sub->buffered_bytes = lws_partial_buffered(wsi) ? wire.size() - LWS_PRE : 0;
  slot.last_sent_sequence = packet->sequence;
  if (!hub.markSent(slot.sub, packet->sequence, steadyMicros(), frame_gen)) return -1;
  updateSlotFlow(slot);
  if (more_pending || slot.sub->clipboard_pending) lws_callback_on_writable(wsi);
  return 0;
}
namespace {
std::string httpBearer(lws* wsi) {
  const auto auth = header(wsi, WSI_TOKEN_HTTP_AUTHORIZATION);
  return auth.rfind("Bearer ", 0) == 0 ? auth.substr(7) : std::string{};
}
/** Generates a 64-character lowercase hex secret from the OS CSPRNG. */
bool randomHexToken(std::string& out) {
  unsigned char bytes[32];
  if (!secureRandom(bytes, sizeof(bytes))) return false;
  static const char digits[] = "0123456789abcdef";
  out.clear();
  out.reserve(64);
  for (const unsigned char byte : bytes) {
    out += digits[byte >> 4];
    out += digits[byte & 15];
  }
  return true;
}
/** True when the HTTP request carries the host token or a redeemed owner session token; binds response to that credential. */
bool authenticatedOwner(const Server& s, lws* wsi, HttpResponse* response) {
  if (authenticated(s.config, wsi)) {
    if (response) { response->grant_id = 0; response->guest = false; response->auth_epoch = s.token_epoch; }
    return true;
  }
  const auto* grant = s.grants.find(httpBearer(wsi), Grants::Clock::now());
  if (grant && grant->scope == GrantScope::owner) {
    if (response) { response->grant_id = grant->id; response->guest = false; response->auth_epoch = 0; }
    return true;
  }
  return false;
}
/** True when the credential bound to an admitted HTTP request is still valid. */
bool httpCredentialActive(const Server& s, const HttpResponse& response) {
  if (s.config.token.empty()) return true;
  return response.grant_id ? s.grants.active(response.grant_id, Grants::Clock::now())
                           : response.auth_epoch == s.token_epoch;
}
/** True when the request arrived on the dedicated loopback-only admin vhost. */
bool onAdminVhost(const Server& s, lws* wsi) {
  return s.admin_vhost && lws_get_vhost(wsi) == s.admin_vhost;
}
/** Decodes an optional percent-encoded grant label and verifies its character set and length. */
bool decodeGrantLabel(const std::string& raw, std::string& out) {
  out.clear();
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '+') {
      out += ' ';
    } else if (raw[i] == '%') {
      if (i + 2 >= raw.size()) return false;
      auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
      };
      const int hi = hex(raw[i + 1]), lo = hex(raw[i + 2]);
      if (hi < 0 || lo < 0) return false;
      out += char((hi << 4) | lo);
      i += 2;
    } else {
      out += raw[i];
    }
  }
  return validGrantLabel(out);
}
int responseHeaders(lws* wsi, unsigned status, const char* mime, size_t length, uint64_t rtcSessionId = 0) {
  unsigned char buffer[LWS_PRE+512];
  unsigned char* start = buffer+LWS_PRE;
  unsigned char* next = start;
  unsigned char* end = buffer+sizeof(buffer);
  const std::string location = rtcSessionId ? "/rtc/sessions/" + std::to_string(rtcSessionId) : std::string{};
  if (lws_add_http_common_headers(wsi, status, mime, length, &next, end) ||
      (!location.empty() && lws_add_http_header_by_name(wsi, reinterpret_cast<const unsigned char*>("location:"),
                                          reinterpret_cast<const unsigned char*>(location.data()), location.size(), &next, end)) ||
      lws_add_http_header_by_name(wsi, reinterpret_cast<const unsigned char*>("cache-control:"),
                                  reinterpret_cast<const unsigned char*>("no-store"), 8, &next, end) ||
      lws_add_http_header_by_token(wsi, WSI_TOKEN_CONNECTION,
                                   reinterpret_cast<const unsigned char*>("close"), 5, &next, end) ||
      lws_finalize_http_header(wsi, &next, end) ||
      lws_write(wsi, start, size_t(next-start), LWS_WRITE_HTTP_HEADERS) != next-start) return -1;
  lws_callback_on_writable(wsi); return 0;
}
/// Closes the HTTP connection once its response is flushed, since libwebsockets 4.1 spins on an idle
/// keep-alive connection that the peer has half-closed.
int completeResponse(lws* wsi, HttpResponse* response) {
  if (!lws_partial_buffered(wsi)) return -1;
  if (response) response->closing = true;
  lws_callback_on_writable(wsi); return 0;
}
/// Sends a JSON body inline, or streams it when it does not fit the fixed body buffer.
int jsonResponse(lws* wsi, HttpResponse* response, unsigned status, const std::string& json) {
  if (!response) return -1;
  if (json.size() > sizeof(response->body)) {
    delete response->image;
    response->image = new std::vector<uint8_t>(json.begin(), json.end());
    response->image_status = status;
    response->image_type = "application/json";
    response->image_headers = false;
    response->offset = 0;
    lws_callback_on_writable(wsi);
    return 0;
  }
  std::memcpy(response->body, json.data(), json.size()); response->length = json.size();
  return responseHeaders(wsi, status, "application/json", response->length);
}
int errorResponse(lws* wsi, HttpResponse* response, unsigned status, const char* error) {
  return jsonResponse(wsi, response, status, "{\"error\":\"" + std::string(error) + "\"}");
}
/// Runs a backend hook, reporting an exception instead of letting it unwind into libwebsockets.
template <typename Fn>
bool backendCall(Fn&& call) {
  try {
    call();
    return true;
  } catch (const std::exception& error) {
    std::cerr << "Backend call failed: " << error.what() << '\n';
  } catch (...) {
    std::cerr << "Backend call failed\n";
  }
  return false;
}
/// Reads the URI's query into name/value pairs; false when a fragment is too long to be valid.
bool queryArguments(lws* wsi, std::vector<std::pair<std::string, std::string>>& args) {
  char fragment[256];
  for (int index = 0;; ++index) {
    const int frag_len = lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, index);
    if (frag_len >= int(sizeof(fragment))) return false;
    const int length = lws_hdr_copy_fragment(wsi, fragment, sizeof(fragment), WSI_TOKEN_HTTP_URI_ARGS, index);
    if (length == -2) return false;
    if (length < 0) break;
    if (length == 0) continue;
    const std::string pair(fragment, size_t(length));
    const auto equals = pair.find('=');
    if (equals == std::string::npos) args.emplace_back(pair, std::string{});
    else args.emplace_back(pair.substr(0, equals), pair.substr(equals + 1));
  }
  return true;
}
constexpr unsigned accepted_status = 202;
constexpr char clipFileHeaders[] =
    "connection: close\r\n"
    "cache-control: no-store\r\n";
constexpr char viewerJsHeaders[] =
    "connection: close\r\n"
    "x-content-type-options: nosniff\r\n";
constexpr char viewerHtmlHeaders[] =
    "connection: close\r\n"
    "cache-control: no-store\r\n"
    "referrer-policy: no-referrer\r\n"
    "x-content-type-options: nosniff\r\n"
    "content-security-policy: default-src 'none'; script-src 'self' blob:; style-src 'unsafe-inline'; connect-src 'self'; img-src 'self' data:; media-src 'self' blob:; worker-src 'self' blob:; frame-ancestors 'none'\r\n"
    "x-frame-options: DENY\r\n";
void closeScreenshot(Server* server, lws* wsi, HttpResponse* response) {
  if (server->screenshot_client == wsi) {
    server->screenshot_client = nullptr;
    lws_set_timer_usecs(wsi, LWS_SET_TIMER_USEC_CANCEL);
    // During capture the slot stays busy until its worker result is safely discarded.
    if (response && response->image) server->screenshot.finish();
  }
  if (response) { delete response->image; response->image = nullptr; response->offset = 0; }
}
/// Releases an SSE client's subscription and turns damage observation off when it was the last one.
void closeDamageClient(Server* s, lws* wsi, HttpResponse* response) {
  if (!response || !response->damage_subscriber) return;
  const uint64_t id = response->damage_subscriber;
  response->damage_subscriber = 0;
  response->damage_write_waiting = false;
  response->closing = false;
  delete response->damage_payload;
  response->damage_payload = nullptr;
  response->offset = 0;
  lws_set_timer_usecs(wsi, -1);
  s->damage_clients.erase(std::remove(s->damage_clients.begin(), s->damage_clients.end(), wsi),
                          s->damage_clients.end());
  bool last = false;
  s->damage.unsubscribe(id, last);
  if (last) s->hub.setDamageObserved(false);
}
int inputResponse(lws* wsi, HttpResponse* response, Server* s) {
  const bool complete = response->input_length == response->input_expected;
  response->input_expected = 0;
  if (!complete) return -1;
  if (s->holdsInput()) return errorResponse(wsi, response, HTTP_STATUS_CONFLICT, "busy");
  const size_t count = response->input_length / 16;
  if (s->input->pending() + count > max_queued_events) return errorResponse(wsi, response, HTTP_STATUS_CONFLICT, "busy");
  size_t index = 0;
  auto status = InputStatus::ok;
  for (; index < count && status == InputStatus::ok; ++index) status = s->input->apply(inputEvent(response->input + index * 16));
  s->release();
  return s->deferInput(wsi, status, index, status == InputStatus::ok ? index : index - 1);
}
/// Queues the uploaded text as a clipboard write once the whole body arrived; the reply follows the write.
int clipboardWrite(lws* wsi, HttpResponse* response, Server* s) {
  std::string text = std::move(*response->upload);
  const bool complete = text.size() == response->upload_expected;
  delete response->upload; response->upload = nullptr;
  if (!complete) return -1;
  if (!validText(text)) return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_text");
  if (!s->clipboard.submit(wsi, std::move(text))) return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "clipboard_busy");
  return 0;
}
std::string jsonDouble(double value) {
  char text[32];
  std::snprintf(text, sizeof(text), "%.2f", value);
  return text;
}
/// Finishes a `POST /clips` body: resolves a window, validates the rectangle, and starts the recording.
int clipsStart(lws* wsi, HttpResponse* response, Server* s, const Backend& backend) {
  if (!backend.clips) return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "unsupported");
  std::string body = response->upload ? std::move(*response->upload) : std::string{};
  delete response->upload;
  response->upload = nullptr;
  response->clip_request = false;
  ClipRequest request;
  std::string error;
  if (!parseClipRequest(body, request, error))
    return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_clip");
  if (request.window) {
    if (!backend.windows) return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_clip");
    bool found = false;
    if (!backendCall([&] {
          found = backend.windows->rect(request.window, s->config.point_scale_x, s->config.point_scale_y,
                                        int(s->width), int(s->height), request.rect.x, request.rect.y,
                                        request.rect.width, request.rect.height);
        }))
      return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "backend_unavailable");
    if (!found) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "window_not_found");
  }
  const ClipHooks& clips = *backend.clips;
  if (!validCrop(request.rect, int(s->width), int(s->height)) || request.rect.width % 2 || request.rect.height % 2)
    return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_clip");
  std::string id;
  if (!backendCall([&] { id = clips.start(request, error); }))
    return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "backend_unavailable");
  if (id.empty()) {
    std::cerr << "Clip start failed: " << error << '\n';
    return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, error == "clip_busy" ? "clip_busy" : "clip_failed");
  }
  std::string status;
  if (!backendCall([&] { status = clips.status(id); }) || status.empty())
    return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "clip_failed");
  return jsonResponse(wsi, response, accepted_status, status);
}
#ifdef RELAY_RTC
/** Queues a deferred JSON HTTP response on an open client socket when one is not already pending. */
void queueHttpJson(lws* wsi, unsigned status, const std::string& body) {
  if (!wsi) return;
  auto* response = static_cast<HttpResponse*>(lws_wsi_user(wsi));
  if (!response || response->image) return;
  response->image = new std::vector<uint8_t>(body.begin(), body.end());
  response->image_status = status;
  response->image_type = "application/json";
  response->image_headers = false;
  response->offset = 0;
  lws_callback_on_writable(wsi);
}
/** Starts asynchronous ICE gathering for a WebRTC offer without blocking the lws service loop. */
int rtcOfferStart(lws* wsi, HttpResponse* response, Server* s) {
  std::string offer = std::move(*response->upload);
  const bool complete = offer.size() == response->upload_expected;
  delete response->upload; response->upload = nullptr; response->rtc_offer = false;
  const uint64_t upload_key = response->guest ? response->grant_id : 0;
  s->rtc.offer_uploads.erase(upload_key);
  lws_set_timer_usecs(wsi, LWS_SET_TIMER_USEC_CANCEL);
  if (!complete) return -1;
  if (!httpCredentialActive(*s, *response)) {
    return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
  }
  if (s->rtc.hasOffer()) {
    if (!rtcOfferCanPreempt(s->rtc.offer.guestKey(), upload_key)) {
      return errorResponse(wsi, response, HTTP_STATUS_CONFLICT, "busy");
    }
    lws* preempted = s->rtc.offer.client;
    s->abortPendingRtc(false);
    if (preempted) {
      lws_set_timer_usecs(preempted, LWS_SET_TIMER_USEC_CANCEL);
      queueHttpJson(preempted, HTTP_STATUS_CONFLICT, "{\"error\":\"busy\"}");
    }
  }
  const RtcAdmission admission = s->planRtcAdmission(response->grant_id, response->guest);
  if (!admission.allowed) {
    return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "viewer_limit");
  }
  const bool can_input = response->target.socket != Socket::watch;
  RtcCallbacks cb;
  cb.wake = [wake = s->wake] { wake->cancel(); };
  cb.request_keyframe = [s] { s->hub.requestKeyframe(); };
  cb.profile_level_id = [s] { return s->hub.profileLevelId(); };
  auto session = std::make_shared<RtcSession>(s->config.ice_servers, can_input,
                                              rtcAllowsClipboard(!response->guest, can_input), std::move(cb));
  s->rtc.offer.client = wsi;
  s->rtc.offer.session = session;
  s->rtc.offer.stage = Server::RtcOfferStage::gathering;
  s->rtc.offer.can_input = can_input;
  s->rtc.offer.grant_id = response->grant_id;
  s->rtc.offer.auth_epoch = response->auth_epoch;
  s->rtc.offer.guest = response->guest;
  session->startOffer(std::move(offer));
  lws_set_timer_usecs(wsi, 5000000);
  return 0;
}
#endif
int metricsResponse(lws* wsi, HttpResponse* response, Server* server) {
  std::string json;
  const bool available = cgroupMetrics(json);
  if (!available) json = "{\"resources_available\":false,\"usage_usec\":null,\"memory_current\":null,\"inactive_file\":null}";
  json.pop_back(); json += server->metrics() + server->captureMetrics() + "}";
  return jsonResponse(wsi, response, HTTP_STATUS_OK, json);
}
const char* recoveryStatusName(RecoveryStatus status, bool reboot_recommended) {
  if (reboot_recommended || status == RecoveryStatus::reboot_recommended) return "reboot_recommended";
  switch (status) {
    case RecoveryStatus::healthy: return "ok";
    case RecoveryStatus::degraded:
    case RecoveryStatus::recovering: return "degraded";
    case RecoveryStatus::reboot_recommended: return "reboot_recommended";
  }
  return "ok";
}
}  // namespace
std::string Server::captureMetrics() {
#ifdef RELAY_BACKEND_macos
  const TelemetrySnapshot capture = macos::captureTelemetry();
  return ",\"capture_active_fps_5s\":" + (capture.active_fps_5s ? jsonDouble(*capture.active_fps_5s) : "null") +
         ",\"capture_active_fps_60s\":" + (capture.active_fps_60s ? jsonDouble(*capture.active_fps_60s) : "null") +
         ",\"capture_dt_p95_ms\":" + jsonDouble(capture.dt_p95_ms) +
         ",\"capture_drops_gt25ms_60s\":" + std::to_string(capture.drops_gt25ms_60s) +
         ",\"capture_screen_locked\":" + (macos::screenLocked() ? "true" : "false") +
         ",\"display_refresh_hz\":60.0,\"recovery_tier\":" + std::to_string(recovery_tier) +
         ",\"reboot_recommended\":" + (reboot_recommended ? "true" : "false");
#elif defined(RELAY_BACKEND_android)
  const android::DamageStats damage = android::androidDamageTelemetry();
  if (damage.frames_total == 0) return {};
  std::string rects = "[";
  for (size_t i = 0; i < damage.last_rects.size(); ++i) {
    if (i != 0) rects += ',';
    rects += "[" + std::to_string(damage.last_rects[i].x) + "," + std::to_string(damage.last_rects[i].y) + "," +
             std::to_string(damage.last_rects[i].width) + "," + std::to_string(damage.last_rects[i].height) + "]";
  }
  rects += "]";
  return ",\"android_damage\":{\"kernel_mode\":\"" + damage.kernel_mode +
         "\",\"kernel_bytes\":" + std::to_string(damage.kernel_bytes) +
         ",\"kernel_sha256\":\"" + damage.kernel_sha256 +
         "\",\"frames_total\":" + std::to_string(damage.frames_total) +
         ",\"frames_partial\":" + std::to_string(damage.frames_partial) +
         ",\"frames_full\":" + std::to_string(damage.frames_full) +
         ",\"frames_since_dirty\":" + std::to_string(damage.frames_since_dirty) +
         ",\"last_dirty_mbs\":" + std::to_string(damage.last_dirty_mbs) +
         ",\"total_mbs\":" + std::to_string(damage.total_mbs) +
         ",\"last_dirty_pct\":" + jsonDouble(damage.last_dirty_pct) +
         ",\"last_diff_ns\":" + std::to_string(damage.last_diff_ns) + ",\"last_rects\":" + rects + "}";
#else
  return {};
#endif
}

std::string Server::healthJson() {
  const std::string status = recoveryStatusName(recovery_status, reboot_recommended);
  const double scale_x = config.point_scale_x > 0 ? config.point_scale_x : 1.0;
  const double scale_y = config.point_scale_y > 0 ? config.point_scale_y : 1.0;
  std::string json = "{\"status\":\"" + status + "\",\"display\":{\"owned_virtual\":" +
                     (owned_virtual_display ? "true" : "false") + ",\"width_px\":" + std::to_string(width) +
                     ",\"height_px\":" + std::to_string(height) + ",\"width_pt\":" + jsonDouble(width / scale_x) +
                     ",\"height_pt\":" + jsonDouble(height / scale_y) + ",\"scale\":" + jsonDouble(scale_x) +
                     ",\"refresh_hz\":60.0},\"capture\":{";
#ifdef RELAY_BACKEND_macos
  const TelemetrySnapshot capture = macos::captureTelemetry();
  json += "\"stream_uptime_s\":" + jsonDouble(capture.stream_uptime_s) +
          ",\"screen_locked\":" + (macos::screenLocked() ? "true" : "false") +
          ",\"active_samples_60s\":" + std::to_string(capture.active_samples_60s) +
          ",\"active_fps_5s\":" + (capture.active_fps_5s ? jsonDouble(*capture.active_fps_5s) : "null") +
          ",\"active_fps_60s\":" + (capture.active_fps_60s ? jsonDouble(*capture.active_fps_60s) : "null") +
          ",\"dt_p50_ms\":" + jsonDouble(capture.dt_p50_ms) + ",\"dt_p95_ms\":" + jsonDouble(capture.dt_p95_ms) +
          ",\"dt_p99_ms\":" + jsonDouble(capture.dt_p99_ms) + ",\"dt_max_ms\":" + jsonDouble(capture.dt_max_ms) +
          ",\"drops_gt25ms_60s\":" + std::to_string(capture.drops_gt25ms_60s) +
          ",\"idle_frames_60s\":" + std::to_string(capture.idle_frames_60s) +
          ",\"total_complete_frames\":" + std::to_string(capture.total_complete) +
          "},\"host\":{\"cpu_idle_pct\":" + jsonDouble(host_cpu_idle_pct) +
          ",\"power_assertion_active\":" + (power_assertion_active ? "true" : "false") + "}";
#else
  json += "\"stream_uptime_s\":0},\"host\":{\"cpu_idle_pct\":100,\"power_assertion_active\":false}";
#endif
  json += ",\"recovery\":{\"state\":\"" + recovery_reason +
          "\",\"tier\":" + std::to_string(recovery_tier) +
          ",\"stream_recreates_total\":" + std::to_string(stream_recreates) +
          ",\"display_recreates_total\":" + std::to_string(display_recreates) +
          ",\"reboot_recommended\":" + (reboot_recommended ? "true" : "false") + "}}";
  return json;
}

namespace {
int serve(lws* wsi, lws_callback_reasons reason, void* user, void* in, size_t len) {
  auto* s = static_cast<Server*>(lws_context_user(lws_get_context(wsi)));
  if (!s) return 0;
  const Backend& backend = backendFor(s->config.backend);
  switch (reason) {
    case LWS_CALLBACK_HTTP: {
      const std::string path(static_cast<const char*>(in), len);
      auto* response = static_cast<HttpResponse*>(user);
      if (response) { response->input_reply = false; response->input_headers = false; response->clip_request = false; response->reply_status = 0; response->rtc_offer = false; response->rtc_session_id = 0; response->grant_id = 0; response->auth_epoch = 0; response->guest = false; response->damage_write_waiting = false; }
      const bool admin_vhost = onAdminVhost(*s, wsi);
      if (admin_vhost && path != "/token" && path != "/grants" && path.rfind("/grants/", 0) != 0 &&
          path != "/health" && path != "/capabilities") {
        return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
      }
      if (path == "/token") {
        if (!response) return -1;
        if (!admin_vhost) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
        if (lws_hdr_total_length(wsi, WSI_TOKEN_POST_URI) <= 0) {
          return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
        }
        if (!localRequest(s->config, wsi)) return errorResponse(wsi, response, HTTP_STATUS_FORBIDDEN, "forbidden");
        if (s->config.token.empty() || !authenticated(s->config, wsi)) {
          return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
        }
        bool revoke_all = false;
        std::vector<std::pair<std::string, std::string>> args;
        if (!queryArguments(wsi, args)) return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_query");
        for (const auto& arg : args) {
          if (arg.first == "revoke_grants" && arg.second == "1" && !revoke_all) revoke_all = true;
          else return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_query");
        }
        size_t revoked = 0;
        if (!s->rotateToken(revoke_all, revoked)) {
          return errorResponse(wsi, response, HTTP_STATUS_INTERNAL_SERVER_ERROR, "token_file_invalid");
        }
        return jsonResponse(wsi, response, HTTP_STATUS_OK,
                            "{\"rotated\":true,\"revoked_grants\":" + std::to_string(revoked) + "}");
      }
      if (path == "/redeem") {
        if (!response) return -1;
        if (lws_hdr_total_length(wsi, WSI_TOKEN_POST_URI) <= 0) {
          return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
        }
        if (!localRequest(s->config, wsi)) return errorResponse(wsi, response, HTTP_STATUS_FORBIDDEN, "forbidden");
        if (s->config.token.empty()) return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
        Grants::Redeemed redeemed{};
        if (!s->grants.redeem(httpBearer(wsi), Grants::Clock::now(), redeemed)) {
          return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
        }
        return jsonResponse(wsi, response, HTTP_STATUS_OK,
                            "{\"id\":\"" + std::to_string(redeemed.id) + "\",\"token\":\"" + redeemed.token +
                            "\",\"scope\":\"" + grantScopeName(redeemed.scope) +
                            "\",\"expires_in\":" + std::to_string(redeemed.expires_in) + "}");
      }
      if (path == "/input") {
        if (!response) return -1;
        if (lws_hdr_total_length(wsi, WSI_TOKEN_POST_URI) <= 0) {
          return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
        }
        if (!localRequest(s->config, wsi)) return errorResponse(wsi, response, HTTP_STATUS_FORBIDDEN, "forbidden");
        if (!authenticatedOwner(*s, wsi, response)) return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
        uint64_t length = 0;
        if (const auto status = inputLength(header(wsi, WSI_TOKEN_HTTP_CONTENT_LENGTH), length)) {
          return errorResponse(wsi, response, status, status == HTTP_STATUS_LENGTH_REQUIRED ? "length_required" :
                               status == HTTP_STATUS_REQ_ENTITY_TOO_LARGE ? "too_large" : "invalid_input");
        }
        if (s->holdsInput()) return errorResponse(wsi, response, HTTP_STATUS_CONFLICT, "busy");
        response->input_length = 0; response->input_expected = length; return 0;
      }
      if (path == "/rtc/config") {
        if (!response) return -1;
        if (lws_hdr_total_length(wsi, WSI_TOKEN_GET_URI) <= 0) {
          return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
        }
        if (!localRequest(s->config, wsi)) return errorResponse(wsi, response, HTTP_STATUS_FORBIDDEN, "forbidden");
        if (!authenticatedOwner(*s, wsi, response) && !s->grants.find(httpBearer(wsi), Grants::Clock::now())) {
          return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
        }
        return jsonResponse(wsi, response, HTTP_STATUS_OK, s->rtcConfigJson());
      }
#ifdef RELAY_RTC
      if (path == "/rtc") {
        if (!response) return -1;
        if (lws_hdr_total_length(wsi, WSI_TOKEN_POST_URI) <= 0) {
          return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
        }
        if (!localRequest(s->config, wsi)) return errorResponse(wsi, response, HTTP_STATUS_FORBIDDEN, "forbidden");
        response->grant_id = 0;
        response->auth_epoch = 0;
        response->guest = false;
        Socket requested_socket = Socket::stream;
        const bool caller_is_master = authenticated(s->config, wsi);
        if (caller_is_master) {
          response->auth_epoch = s->token_epoch;
        } else {
          const auto* grant = s->grants.find(httpBearer(wsi), Grants::Clock::now());
          if (!grant) return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
          response->grant_id = grant->id;
          response->guest = grant->scope != GrantScope::owner;
          if (grant->scope == GrantScope::watch) requested_socket = Socket::watch;
        }
        if (lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, 0) > 0) {
          char arg[8] = {};
          const int length = lws_hdr_copy_fragment(wsi, arg, sizeof(arg), WSI_TOKEN_HTTP_URI_ARGS, 0);
          if (length < 0 || std::string(arg, size_t(length)) != "view=1" ||
              lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, 1) > 0) {
            return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_query");
          }
          requested_socket = Socket::watch;
        }
        const uint64_t caller_key = response->guest ? response->grant_id : 0;
        if (s->rtc.hasOffer() && !rtcOfferCanPreempt(s->rtc.offer.guestKey(), caller_key)) {
          return errorResponse(wsi, response, HTTP_STATUS_CONFLICT, "busy");
        }
        if (!rtcOfferUploadAllowed(s->rtc.offer_uploads.count(caller_key) != 0,
                                   s->rtc.offer_uploads.size(), caller_key)) {
          return errorResponse(wsi, response, HTTP_STATUS_CONFLICT, "busy");
        }
        const RtcAdmission admission = s->planRtcAdmission(response->grant_id, response->guest);
        if (!admission.allowed) {
          return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "viewer_limit");
        }
        uint64_t length = 0;
        if (!unsignedNumber(header(wsi, WSI_TOKEN_HTTP_CONTENT_LENGTH), length) || !length || length > 65536) {
          return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_offer");
        }
        s->rtc.offer_uploads.insert(caller_key);
        lws_set_timer_usecs(wsi, 5000000);
        response->target.socket = requested_socket;
        response->upload = new std::string();
        response->upload->reserve(size_t(length));
        response->upload_expected = length;
        response->rtc_offer = true;
        return 0;
      }
      if (path == "/rtc/session" || path.rfind("/rtc/sessions/", 0) == 0) {
        if (!response) return -1;
        if (lws_hdr_total_length(wsi, WSI_TOKEN_DELETE_URI) <= 0) {
          return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
        }
        if (!localRequest(s->config, wsi)) return errorResponse(wsi, response, HTTP_STATUS_FORBIDDEN, "forbidden");
        bool caller_is_owner = authenticated(s->config, wsi);
        uint64_t caller_grant_id = 0;
        if (!caller_is_owner) {
          const auto* grant = s->grants.find(httpBearer(wsi), Grants::Clock::now());
          if (!grant) return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
          caller_grant_id = grant->id;
          caller_is_owner = grant->scope == GrantScope::owner;
        }
        uint64_t session_id = 0;
        if (path != "/rtc/session" && (!unsignedNumber(path.substr(14), session_id) || !session_id)) {
          return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
        }
        size_t index = s->rtc.active.size();
        for (size_t i = s->rtc.active.size(); i > 0; --i) {
          const auto& active = s->rtc.active[i - 1];
          if (session_id ? active.session_id == session_id : active.grant_id == caller_grant_id) {
            index = i - 1;
            break;
          }
        }
        if (index == s->rtc.active.size()) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
        if (!rtcSessionAuthorized(caller_is_owner, caller_grant_id, s->rtc.active[index].grant_id)) {
          return errorResponse(wsi, response, HTTP_STATUS_FORBIDDEN, "forbidden");
        }
        s->closeActiveRtc(index);
        s->assignRtcInput();
        return jsonResponse(wsi, response, HTTP_STATUS_OK, "{\"ended\":true}");
      }
#endif
      if (path == "/clipboard") {
        if (!response) return -1;
        const bool write = lws_hdr_total_length(wsi, WSI_TOKEN_POST_URI) > 0;
        if (!write && lws_hdr_total_length(wsi, WSI_TOKEN_GET_URI) <= 0) {
          return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
        }
        if (!localRequest(s->config, wsi)) return errorResponse(wsi, response, HTTP_STATUS_FORBIDDEN, "forbidden");
        if (!authenticatedOwner(*s, wsi, response)) return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
        if (!s->clipboard.available()) return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "clipboard_unavailable");
        if (!write) {
          if (!s->clipboard.submit(wsi, std::nullopt)) return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "clipboard_busy");
          return 0;
        }
        uint64_t length = 0;
        if (const auto status = clipboardLength(header(wsi, WSI_TOKEN_HTTP_CONTENT_LENGTH), length)) {
          return errorResponse(wsi, response, status, status == HTTP_STATUS_LENGTH_REQUIRED ? "length_required" :
                               status == HTTP_STATUS_REQ_ENTITY_TOO_LARGE ? "too_large" : "invalid_text");
        }
        response->upload = new std::string();
        response->upload->reserve(size_t(length));
        response->upload_expected = length;
        return length ? 0 : clipboardWrite(wsi, response, s);
      }
      if (path == "/clips" || path.rfind("/clips/", 0) == 0) {
        if (!response) return -1;
        s->syncDimensions();
        if (!localRequest(s->config, wsi)) return errorResponse(wsi, response, HTTP_STATUS_FORBIDDEN, "forbidden");
        if (!authenticatedOwner(*s, wsi, response)) return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
        if (!backend.clips) return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "unsupported");
        const ClipHooks& clips = *backend.clips;
        if (path == "/clips") {
          if (lws_hdr_total_length(wsi, WSI_TOKEN_POST_URI) <= 0)
            return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
          uint64_t length = 0;
          const std::string text = header(wsi, WSI_TOKEN_HTTP_CONTENT_LENGTH);
          if (text.empty()) return errorResponse(wsi, response, HTTP_STATUS_LENGTH_REQUIRED, "length_required");
          if (!unsignedNumber(text, length) || length > 16384)
            return errorResponse(wsi, response, HTTP_STATUS_REQ_ENTITY_TOO_LARGE, "too_large");
          response->upload = new std::string();
          response->upload->reserve(size_t(length));
          response->upload_expected = length;
          response->clip_request = true;
          return length ? 0 : clipsStart(wsi, response, s, backend);
        }
        const std::string name = path.substr(7);
        if (name.rfind("clip", 0) != 0) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
        const std::string id = name;
        if (name.size() > 4 && name.compare(name.size() - 4, 4, ".mp4") == 0) {
          if (lws_hdr_total_length(wsi, WSI_TOKEN_GET_URI) <= 0)
            return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
          std::string file;
          if (!backendCall([&] { file = clips.path(name.substr(0, name.size() - 4)); }))
            return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "backend_unavailable");
          std::error_code statError;
          if (file.empty() || !std::filesystem::is_regular_file(file, statError) || statError)
            return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "clip_not_ready");
          return lws_serve_http_file(wsi, file.c_str(), "video/mp4", clipFileHeaders,
                                     int(sizeof(clipFileHeaders) - 1)) < 0 ? -1 : 0;
        }
        if (name.size() > 5 && name.compare(name.size() - 5, 5, "/stop") == 0) {
          if (lws_hdr_total_length(wsi, WSI_TOKEN_POST_URI) <= 0)
            return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
          const std::string stop_id = name.substr(0, name.size() - 5);
          std::string error;
          bool stopped = false;
          if (!backendCall([&] { stopped = clips.stop(stop_id, error); }))
            return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "backend_unavailable");
          if (!stopped) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
          std::string status;
          if (!backendCall([&] { status = clips.status(stop_id); }))
            return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "backend_unavailable");
          if (status.empty()) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
          return jsonResponse(wsi, response, HTTP_STATUS_OK, status);
        }
        if (lws_hdr_total_length(wsi, WSI_TOKEN_DELETE_URI) > 0) {
          bool removed = false;
          if (!backendCall([&] { removed = clips.remove(id); }))
            return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "backend_unavailable");
          if (!removed) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
          return jsonResponse(wsi, response, HTTP_STATUS_OK, "{\"deleted\":true}");
        }
        if (lws_hdr_total_length(wsi, WSI_TOKEN_GET_URI) <= 0)
          return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
        std::string status;
        if (!backendCall([&] { status = clips.status(id); }))
          return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "backend_unavailable");
        if (status.empty()) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
        return jsonResponse(wsi, response, HTTP_STATUS_OK, status);
      }
      if (path == "/grants" || path.rfind("/grants/", 0) == 0) {
        if (!response) return -1;
        if (!localRequest(s->config, wsi)) return errorResponse(wsi, response, HTTP_STATUS_FORBIDDEN, "forbidden");
        if (s->config.token.empty() || !authenticated(s->config, wsi)) {
          return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
        }
        if (path == "/grants") {
          if (lws_hdr_total_length(wsi, WSI_TOKEN_GET_URI) > 0) {
            const auto now = Grants::Clock::now();
            const auto entries = s->grants.list(now);
            std::string json = "{\"grants\":[";
            for (size_t i = 0; i < entries.size(); ++i) {
              if (i) json += ',';
              const auto& entry = entries[i];
              const auto remaining = std::chrono::duration_cast<std::chrono::seconds>(entry.expires - now).count();
              const uint64_t expires_in = remaining > 0 ? uint64_t(remaining) : 1;
              json += "{\"id\":\"" + std::to_string(entry.id) + "\",\"scope\":\"" + grantScopeName(entry.scope) +
                      "\",\"label\":" + jsonString(entry.label) + ",\"expires_in\":" + std::to_string(expires_in) +
                      ",\"redeemed\":" + (entry.redeemed ? "true" : "false") + "}";
            }
            json += "]}";
            return jsonResponse(wsi, response, HTTP_STATUS_OK, json);
          }
          if (lws_hdr_total_length(wsi, WSI_TOKEN_DELETE_URI) > 0) {
            const size_t revoked = s->grants.revokeAll(Grants::Clock::now(), false);
            s->expireGrants();
            return jsonResponse(wsi, response, HTTP_STATUS_OK, "{\"revoked\":" + std::to_string(revoked) + "}");
          }
          return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
        }
        const auto name = path.substr(8);
        if (name == "watch" || name == "control" || name == "owner") {
          if (lws_hdr_total_length(wsi, WSI_TOKEN_POST_URI) <= 0) {
            return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
          }
          const GrantScope scope = name == "watch" ? GrantScope::watch : name == "control" ? GrantScope::control : GrantScope::owner;
          const uint64_t max_ttl = Grants::maxTtl(scope);
          uint64_t ttl = max_ttl;
          std::string label;
          bool ttl_seen = false, label_seen = false;
          char arg[128] = {};
          for (int index = 0; lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, index) > 0; ++index) {
            const int length = lws_hdr_copy_fragment(wsi, arg, sizeof(arg), WSI_TOKEN_HTTP_URI_ARGS, index);
            if (length < 0) return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_query");
            const std::string pair(arg, size_t(length));
            if (pair.rfind("label=", 0) == 0) {
              if (label_seen || !decodeGrantLabel(pair.substr(6), label)) {
                return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_label");
              }
              label_seen = true;
            } else if (pair.rfind("ttl=", 0) == 0) {
              if (ttl_seen || !unsignedNumber(pair.substr(4), ttl) || !ttl || ttl > max_ttl) {
                return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_ttl");
              }
              ttl_seen = true;
            } else {
              return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_query");
            }
          }
          std::string token, ticket;
          if (!randomHexToken(token) || !randomHexToken(ticket)) {
            return errorResponse(wsi, response, HTTP_STATUS_INTERNAL_SERVER_ERROR, "random_failed");
          }
          const auto id = s->grants.issue(token, ticket, scope, Grants::Clock::now(), ttl, label);
          if (!id) return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "grant_limit");
          const uint64_t ticket_ttl = std::min<uint64_t>(ttl, Grants::max_ticket_ttl);
          std::string json = "{\"id\":\"" + std::to_string(id) + "\"";
          if (scope != GrantScope::owner) json += ",\"token\":\"" + token + "\"";
          json += ",\"ticket\":\"" + ticket + "\",\"expires_in\":" + std::to_string(ttl) +
                  ",\"ticket_expires_in\":" + std::to_string(ticket_ttl) +
                  ",\"scope\":\"" + name + "\",\"label\":" + jsonString(label) + "}";
          return jsonResponse(wsi, response, HTTP_STATUS_OK, json);
        }
        uint64_t id = 0;
        if (!unsignedNumber(name, id) || !id) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
        if (lws_hdr_total_length(wsi, WSI_TOKEN_DELETE_URI) <= 0) {
          return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
        }
        if (!s->grants.revoke(id, Grants::Clock::now())) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
        s->expireGrants();
        return jsonResponse(wsi, response, HTTP_STATUS_OK, "{\"revoked\":true}");
      }
      if (path == "/metrics" || path == "/capabilities" || path == "/screenshot.png" || path == "/screenshot" || path == "/windows" || path == "/health" || path == "/events") {
        if (lws_hdr_total_length(wsi, WSI_TOKEN_GET_URI) <= 0) {
          return errorResponse(wsi, response, HTTP_STATUS_METHOD_NOT_ALLOWED, "method_not_allowed");
        }
        s->syncDimensions();
        if (!localRequest(s->config, wsi)) return errorResponse(wsi, response, HTTP_STATUS_FORBIDDEN, "forbidden");
        if (!authenticatedOwner(*s, wsi, response)) return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
        if (path == "/metrics") return metricsResponse(wsi, response, s);
        if (path == "/health")
          return jsonResponse(wsi, response, s->reboot_recommended ? HTTP_STATUS_SERVICE_UNAVAILABLE : HTTP_STATUS_OK,
                              s->healthJson());
        if (path == "/windows") {
          if (!backend.windows) return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "unsupported");
          std::string json;
          if (!backendCall([&] { json = backend.windows->json(s->config.point_scale_x, s->config.point_scale_y); }))
            return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "backend_unavailable");
          return jsonResponse(wsi, response, HTTP_STATUS_OK, json);
        }
        if (path == "/screenshot.png" || path == "/screenshot") {
          std::vector<std::pair<std::string, std::string>> args;
          if (!queryArguments(wsi, args)) return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_query");
          ScreenshotOptions options;
          if (!parseScreenshotOptions(args, options)) return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_query");
          CropRect rect;
          std::string regionError;
          const std::string* window = nullptr;
          const std::string* isolated = nullptr;
          for (const auto& arg : args) {
            if (arg.first == "window") window = &arg.second;
            else if (arg.first == "isolated") isolated = &arg.second;
          }
          if (isolated && *isolated == "1") return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "unsupported");
          if (window) {
            if (!backend.windows) return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "unsupported");
            uint64_t id = 0;
            if (!unsignedNumber(*window, id) || !id || id > std::numeric_limits<uint32_t>::max())
              return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_region");
            bool found = false;
            if (!backendCall([&] {
                  found = backend.windows->rect(uint32_t(id), s->config.point_scale_x, s->config.point_scale_y,
                                                int(s->width), int(s->height), rect.x, rect.y, rect.width,
                                                rect.height);
                }))
              return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "backend_unavailable");
            if (!found) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "window_not_found");
          } else if (!parseRegionQuery(args, s->config.point_scale_x, s->config.point_scale_y, int(s->width),
                                       int(s->height), rect, regionError)) {
            return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "invalid_region");
          }
          if (s->screenshot_client || !s->screenshot.request(ScreenshotRequest{rect, options})) {
            return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "busy");
          }
          s->screenshot_client = wsi; response->image_headers = false; response->offset = 0;
          lws_set_timer_usecs(wsi, 5000000); return 0;
        }
        if (path == "/events") {
          if (!response) return -1;
          if (!s->hub.error().empty()) {
            return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "capture_unavailable");
          }
          uint64_t first_epoch = 0;
          const uint64_t id = s->damage.subscribe(int(s->width), int(s->height), first_epoch);
          if (id == 0) return errorResponse(wsi, response, HTTP_STATUS_SERVICE_UNAVAILABLE, "busy");
          unsigned char header[LWS_PRE + 512], *start = header + LWS_PRE, *next = start,
              *end = header + sizeof(header) - 1;
          if (lws_add_http_common_headers(wsi, HTTP_STATUS_OK, "text/event-stream",
                                          LWS_ILLEGAL_HTTP_CONTENT_LEN, &next, end) ||
              lws_add_http_header_by_name(wsi, reinterpret_cast<const unsigned char*>("cache-control:"),
                                          reinterpret_cast<const unsigned char*>("no-store"), 8, &next, end) ||
              lws_add_http_header_by_name(wsi, reinterpret_cast<const unsigned char*>("x-accel-buffering:"),
                                          reinterpret_cast<const unsigned char*>("no"), 2, &next, end) ||
              lws_finalize_write_http_header(wsi, start, &next, end)) {
            bool last = false;
            s->damage.unsubscribe(id, last);
            return -1;
          }
          lws_http_mark_sse(wsi);
          response->damage_subscriber = id;
          response->damage_payload = nullptr;
          response->offset = 0;
          s->damage_clients.push_back(wsi);
          if (first_epoch) s->hub.setDamageObserved(true, first_epoch);
          response->damage_write_waiting = true;
          lws_set_timer_usecs(wsi, DamageStream::keepalive_interval_us);
          if (s->damage.hasPending(id)) lws_callback_on_writable(wsi);
          return 0;
        }
        const std::string backend_name = s->input->name();
        const auto stats = s->hub.stats();
        const auto audio = s->hub.audioCapabilities();
        const auto audio_policy = s->hub.audioPolicy();
        const std::string audio_error = s->hub.audioError();
        const bool rtc_enabled =
#ifdef RELAY_RTC
            true;
#else
            false;
#endif
        const std::string json = "{\"version\":1,\"backend\":\"" + backend_name +
            "\",\"width\":" + std::to_string(s->width) + ",\"height\":" + std::to_string(s->height) +
            ",\"fps\":" + std::to_string(s->config.fps) +
            ",\"input\":{\"keyboard\":true,\"pointer\":true,\"buttons\":true,\"wheel\":true}," +
            "\"screenshot\":\"/screenshot.png\",\"screenshot_region\":true,\"screenshot_formats\":[\"png\",\"jpeg\"]" +
            (backend.windows ? ",\"windows\":\"/windows\"" : "") +
            (backend.clips ? ",\"clips\":\"/clips\"" : "") +
            ",\"health\":\"/health\",\"events\":\"/events\",\"control\":\"/control\",\"wayland\":" +
            (backend_name == "wayland" ? "true" : "false") +
            ",\"max_input_pending\":32,\"cursor\":" + (stats.cursor_supported ? "true" : "false") +
            ",\"encoder\":" + jsonString(stats.encoder) +
            ",\"hardware_encoder\":" + (stats.hardware_encoder ? "true" : "false") +
            ",\"encoder_state\":" + jsonString(stats.encoder_state) +
            ",\"transfer_tier\":" + jsonString(transferTierName(stats.transfer_tier)) +
            ",\"rtc\":" + (rtc_enabled ? "true" : "false") +
            ",\"ice_servers\":" + std::to_string(s->config.ice_servers.size()) +
            ",\"input_endpoint\":\"/input\",\"max_input_batch\":" + std::to_string(max_input_batch) +
            ",\"audio\":" + (audio.output ? "true" : "false") +
            ",\"audio_info\":{\"output\":" + (audio.output ? "true" : "false") +
            ",\"microphone\":" + (audio.microphone ? "true" : "false") +
            ",\"mic_demand\":" + (audio.mic_demand ? "true" : "false") +
            ",\"loopback_mix\":" + (audio.loopback_mix ? "true" : "false") +
            ",\"codecs\":" + (audio.output || audio.microphone ? "[\"opus\",\"pcm-s16le\"]" : "[]") +
            ",\"sample_rate\":" + std::to_string(audio.sample_rate) +
            ",\"background\":\"" + (audio_policy.background_continue ? "continue" : "pause") + "\"" +
            ",\"echo_cancellation\":" + (audio_policy.echo_cancellation ? "true" : "false") +
            ",\"noise_suppression\":" + (audio_policy.noise_suppression ? "true" : "false") +
            ",\"auto_gain_control\":" + (audio_policy.auto_gain_control ? "true" : "false") +
            ",\"error\":" + (audio_error.empty() ? std::string("null") : jsonString(audio_error)) + "}" +
            ",\"clipboard\":" + (s->clipboard.available() ? "true" : "false") +
            ",\"clipboard_endpoint\":\"/clipboard\",\"max_clipboard_bytes\":" + std::to_string(max_clipboard_bytes) +
            ",\"resize\":false,\"ime\":false}";
        return jsonResponse(wsi, response, HTTP_STATUS_OK, json);
      }
      std::string file; const char* mime = nullptr; const char* headers = nullptr; int headerCount = 0;
      if (path == "/" || path == "/index.html") {
        file=s->config.viewer+"/index.html"; mime="text/html";
        headers=viewerHtmlHeaders; headerCount=int(sizeof(viewerHtmlHeaders)-1);
      }
      if (path == "/viewer.js") {
        file=s->config.viewer+"/viewer.js"; mime="application/javascript";
        headers=viewerJsHeaders; headerCount=int(sizeof(viewerJsHeaders)-1);
      }
      if (file.empty()) return errorResponse(wsi, response, HTTP_STATUS_NOT_FOUND, "not_found");
      return lws_serve_http_file(wsi, file.c_str(), mime, headers, headerCount) < 0 ? -1 : 0;
    }
    case LWS_CALLBACK_HTTP_WRITEABLE: {
      auto* response = static_cast<HttpResponse*>(user);
      if (!response) return -1;
      if (response->damage_subscriber) {
        if (response->closing || !s->hub.error().empty()) {
          closeDamageClient(s, wsi, response);
          return -1;
        }
        const lws_filepos_t allowance = lws_get_peer_write_allowance(wsi);
        if (allowance == 0) {
          response->damage_write_waiting = response->damage_payload != nullptr ||
                                           s->damage.hasPending(response->damage_subscriber) ||
                                           s->damage.awaitingReady(response->damage_subscriber);
          return 0;
        }
        bool more = false;
        if (!response->damage_payload) {
          std::string payload;
          if (!s->damage.nextPayload(response->damage_subscriber, payload, more)) {
            response->damage_write_waiting = s->damage.awaitingReady(response->damage_subscriber);
            return 0;
          }
          response->damage_payload = new std::string(std::move(payload));
          response->offset = 0;
        }
        const size_t remaining = response->damage_payload->size() - response->offset;
        const size_t count = allowance > 0 ? std::min<size_t>(remaining, size_t(allowance)) : remaining;
        std::vector<unsigned char> frame(LWS_PRE + count);
        std::memcpy(frame.data() + LWS_PRE, response->damage_payload->data() + response->offset, count);
        if (lws_write(wsi, frame.data() + LWS_PRE, count, LWS_WRITE_HTTP) != int(count)) {
          closeDamageClient(s, wsi, response);
          return -1;
        }
        response->offset += count;
        if (response->offset >= response->damage_payload->size()) {
          delete response->damage_payload;
          response->damage_payload = nullptr;
          response->offset = 0;
        }
        const bool pending_chunk = response->damage_payload != nullptr;
        const bool partial = lws_partial_buffered(wsi) != 0;
        if (!pending_chunk && !more) more = s->damage.hasPending(response->damage_subscriber);
        lws_set_timer_usecs(wsi, DamageStream::keepalive_interval_us);
        response->damage_write_waiting = pending_chunk || more || partial;
        if (pending_chunk || more || partial) lws_callback_on_writable(wsi);
        return 0;
      }
      if (response->closing) return completeResponse(wsi, response);
      if (response->input_reply) {
        if (!response->input_headers) {
          response->input_headers = true;
          return responseHeaders(wsi, response->reply_status, "application/json", response->length);
        }
        response->input_reply = false;
      }
      if (response->image) {
        if (!response->image_headers) {
          response->image_headers = true;
          return responseHeaders(wsi, response->image_status, response->image_type, response->image->size(), response->rtc_session_id);
        }
        unsigned char chunk[LWS_PRE + 16384];
        const size_t count = std::min<size_t>(16384, response->image->size() - response->offset);
        const bool final = response->offset + count == response->image->size();
        std::memcpy(chunk+LWS_PRE, response->image->data()+response->offset, count);
        if (lws_write(wsi, chunk+LWS_PRE, count, final ? LWS_WRITE_HTTP_FINAL : LWS_WRITE_HTTP) != int(count)) return -1;
        response->offset += count;
        if (!final) { lws_callback_on_writable(wsi); return 0; }
        closeScreenshot(s, wsi, response); return completeResponse(wsi, response);
      }
      if (!response->length) return 0;
      unsigned char buffer[LWS_PRE + sizeof(response->body)];
      std::memcpy(buffer + LWS_PRE, response->body, response->length);
      const size_t count = response->length;
      response->length = 0;
      if (lws_write(wsi, buffer + LWS_PRE, count, LWS_WRITE_HTTP_FINAL) != int(count)) return -1;
      return completeResponse(wsi, response);
    }
    case LWS_CALLBACK_HTTP_BODY: {
      auto* response = static_cast<HttpResponse*>(user);
      if (response && response->upload) {
        if (len > response->upload_expected - response->upload->size()) return -1;
        response->upload->append(static_cast<const char*>(in), len);
        return 0;
      }
      if (!response || !response->input_expected) return 0;
      if (len > response->input_expected - response->input_length) return -1;
      std::memcpy(response->input + response->input_length, in, len); response->input_length += len;
      return 0;
    }
    case LWS_CALLBACK_HTTP_BODY_COMPLETION: {
      auto* response = static_cast<HttpResponse*>(user);
      if (response && (response->upload || response->input_expected || response->clip_request) &&
          !httpCredentialActive(*s, *response)) {
#ifdef RELAY_RTC
        if (response->rtc_offer) {
          s->rtc.offer_uploads.erase(response->guest ? response->grant_id : 0);
          response->rtc_offer = false;
          lws_set_timer_usecs(wsi, LWS_SET_TIMER_USEC_CANCEL);
        }
#endif
        delete response->upload; response->upload = nullptr;
        response->clip_request = false;
        response->input_expected = 0;
        return errorResponse(wsi, response, HTTP_STATUS_UNAUTHORIZED, "unauthorized");
      }
      if (response && response->clip_request) {
        if (!backend.clips) return errorResponse(wsi, response, HTTP_STATUS_BAD_REQUEST, "unsupported");
        return clipsStart(wsi, response, s, backend);
      }
#ifdef RELAY_RTC
      if (response && response->upload && response->rtc_offer) return rtcOfferStart(wsi, response, s);
#endif
      if (response && response->upload) return clipboardWrite(wsi, response, s);
      return response && response->input_expected ? inputResponse(wsi, response, s) : 0;
    }
    case LWS_CALLBACK_CLOSED_HTTP: {
      auto* response = static_cast<HttpResponse*>(user);
      closeScreenshot(s, wsi, response); closeDamageClient(s, wsi, response);
      s->forgetInput(wsi); s->clipboard.forget(wsi);
#ifdef RELAY_RTC
      if (response && response->rtc_offer) {
        s->rtc.offer_uploads.erase(response->guest ? response->grant_id : 0);
        response->rtc_offer = false;
      }
      if (s->rtc.offer.client == wsi) s->abortPendingRtc(false);
#endif
      if (response) { delete response->upload; response->upload = nullptr; }
      return 0;
    }
    case LWS_CALLBACK_HTTP_FILE_COMPLETION: return completeResponse(wsi, static_cast<HttpResponse*>(user));
    case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION: {
      const bool on_admin = onAdminVhost(*s, wsi);
      char uri[256] = {}, arg[256] = {};
      if (lws_hdr_copy(wsi, uri, sizeof(uri), WSI_TOKEN_GET_URI) <= 0 || !user) return 1;
      std::string target(uri);
      for (int index = 0; lws_hdr_fragment_length(wsi, WSI_TOKEN_HTTP_URI_ARGS, index) > 0; ++index) {
        const int length = lws_hdr_copy_fragment(wsi, arg, sizeof(arg), WSI_TOKEN_HTTP_URI_ARGS, index);
        if (length < 0) return 1;
        target += index ? '&' : '?';
        target.append(arg, size_t(length));
      }
      const Target parsed = viewerTarget(target);
      if (parsed.socket == Socket::none || !localHost(s->config, wsi) || s->nextGeneration == UINT32_MAX) return 1;
      auto* response = static_cast<HttpResponse*>(user);
      response->grant_id = 0;
      response->auth_epoch = 0;
      response->guest = false;
      response->auth_len = 0;
      response->local_preauth = false;
      response->admin_only = on_admin;
      response->saw_first_message = false;
      response->target = parsed;
      if (!s->config.token.empty()) {
        const bool origin_ok = allowedOrigin(s->config, wsi);
        if (on_admin && !origin_ok) return 1;
        const std::string peer = origin_ok ? peerAddress(wsi) : peerAddress(wsi) + ":untrusted";
        if (!s->preauth.canAdmit(peer, on_admin, s->config.proxy)) return 1;
        std::memset(response->peer_ip, 0, sizeof(response->peer_ip));
        std::memcpy(response->peer_ip, peer.data(), std::min(peer.size(), sizeof(response->peer_ip) - 1));
        response->origin_allowed = origin_ok;
        response->local_preauth = on_admin;
        response->awaiting_auth = true;
        return 0;
      }
      if (on_admin || !allowedOrigin(s->config, wsi)) return 1;
      response->origin_allowed = true;
      response->awaiting_auth = false;
      if (s->planConnection(parsed.socket, false).outcome == OpenOutcome::reject) return 1;
      return 0;
    }
    case LWS_CALLBACK_ESTABLISHED: {
      auto* response = static_cast<HttpResponse*>(user);
      if (!response || s->nextGeneration == UINT32_MAX) return -1;
      if (response->awaiting_auth) {
        void* evicted = nullptr;
        if (!s->preauth.admit(wsi, response->peer_ip, response->local_preauth, s->config.proxy, evicted)) return -1;
        if (evicted) {
          auto* stale = static_cast<lws*>(evicted);
          clearPreauth(s, stale, static_cast<HttpResponse*>(lws_wsi_user(stale)));
          s->closing.insert(stale);
          lws_set_timer_usecs(stale, 1);
        }
        lws_set_timer_usecs(wsi, 2000000);
        return 0;
      }
      return s->admitConnection(wsi, response);
    }
    case LWS_CALLBACK_RECEIVE: {
      if (s->closing.count(wsi)) return 0;
      auto* response = static_cast<HttpResponse*>(user);
      if (response && response->awaiting_auth) {
        if (!lws_frame_is_binary(wsi) || len > auth_frame_size - response->auth_len) {
          clearPreauth(s, wsi, response);
          lws_set_timer_usecs(wsi, LWS_SET_TIMER_USEC_CANCEL);
          s->evict(wsi, LWS_CLOSE_STATUS_POLICY_VIOLATION, "unauthorized");
          return 0;
        }
        std::memcpy(response->auth_buf + response->auth_len, in, len);
        response->auth_len += len;
        if (!lws_is_final_fragment(wsi) || lws_remaining_packet_payload(wsi)) return 0;
        std::string token;
        const bool valid = parseAuthToken(response->auth_buf, response->auth_len, token);
        clearPreauth(s, wsi, response);
        lws_set_timer_usecs(wsi, LWS_SET_TIMER_USEC_CANCEL);
        if (!valid) {
          s->evict(wsi, LWS_CLOSE_STATUS_POLICY_VIOLATION, "unauthorized");
          return 0;
        }
        if (secretEqual(token, s->config.token)) {
          if (!response->origin_allowed) {
            s->evict(wsi, LWS_CLOSE_STATUS_POLICY_VIOLATION, "forbidden");
            return 0;
          }
          response->grant_id = 0;
          response->guest = false;
        } else {
          if (response->admin_only) {
            s->evict(wsi, LWS_CLOSE_STATUS_POLICY_VIOLATION, "unauthorized");
            return 0;
          }
          const auto* grant = s->grants.find(token, Grants::Clock::now());
          if (!grant) {
            s->evict(wsi, LWS_CLOSE_STATUS_POLICY_VIOLATION, "unauthorized");
            return 0;
          }
          if (grant->scope == GrantScope::owner) {
            if (!response->origin_allowed) {
              s->evict(wsi, LWS_CLOSE_STATUS_POLICY_VIOLATION, "forbidden");
              return 0;
            }
            response->guest = false;
          } else {
            if (response->target.clipboard || (grant->scope == GrantScope::watch && response->target.socket != Socket::watch)) {
              s->evict(wsi, LWS_CLOSE_STATUS_POLICY_VIOLATION, "forbidden");
              return 0;
            }
            response->guest = true;
          }
          response->grant_id = grant->id;
        }
        return s->admitConnection(wsi, response);
      }
      if (response && response->grant_id && !s->grants.active(response->grant_id, Grants::Clock::now())) {
        s->expireGrants();
        return 0;
      }
      auto* slot = s->slotFor(wsi);
      if (!slot && s->control != wsi) return -1;
      auto& received = slot ? slot->sub->received : s->control_received;
      if (!lws_frame_is_binary(wsi) || len > 65536 - received.size()) return -1;
      received.insert(received.end(), static_cast<uint8_t*>(in), static_cast<uint8_t*>(in) + len);
      const size_t normal_limit = slot ? inboundLimit(slot->sub->audio_format) : size_t(36);
      const bool allow_auth = s->config.token.empty() && response && !response->saw_first_message;
      if (received.size() > std::max(normal_limit, allow_auth ? auth_frame_size : size_t(0))) return -1;
      if (lws_is_final_fragment(wsi) && !lws_remaining_packet_payload(wsi)) {
        if (response) response->saw_first_message = true;
        if (allow_auth) {
          std::string ignored;
          if (parseAuthToken(received.data(), received.size(), ignored)) {
            received.clear();
            return 0;
          }
          if (received.size() > normal_limit) return -1;
        }
        if (!(slot ? s->streamMessage(*slot) : s->controlMessage())) return -1;
        received.clear();
      }
      return 0;
    }
    case LWS_CALLBACK_SERVER_WRITEABLE: {
      if (s->closing.count(wsi)) return 0;
      const auto* response = static_cast<HttpResponse*>(user);
      if (response && response->awaiting_auth) return 0;
      if (response && response->grant_id && !s->grants.active(response->grant_id, Grants::Clock::now())) {
        s->expireGrants();
        return 0;
      }
      if (auto* slot = s->slotFor(wsi)) {
        const int result = s->writeSlot(*slot);
        if (slot->width) { s->width = slot->width; s->height = slot->height; }
        return result;
      }
      return s->control == wsi ? s->writeControl(wsi) : -1;
    }
    case LWS_CALLBACK_EVENT_WAIT_CANCELLED: {
      s->syncDimensions();
      if (s->clipboard_changed.exchange(false)) {
        s->hub.notifyClipboard();
      }
      for (auto& slot : s->viewers) if (slot.viewer) {
        s->updateSlotFlow(slot);
        lws_callback_on_writable(slot.viewer);
      }
      if (s->control) lws_callback_on_writable(s->control);
      for (lws* client : s->damage_clients) {
        auto* response = static_cast<HttpResponse*>(lws_wsi_user(client));
        if (!response || !response->damage_subscriber || !s->damage.hasPending(response->damage_subscriber)) continue;
        if (!response->damage_write_waiting) {
          response->damage_write_waiting = true;
          lws_set_timer_usecs(client, DamageStream::keepalive_interval_us);
        }
        lws_callback_on_writable(client);
      }
#ifdef RELAY_RTC
      if (s->rtc.offer.stage == Server::RtcOfferStage::gathering && s->rtc.offer.session) {
        std::string answer, error;
        const bool settled = s->rtc.offer.session->takeAnswer(answer, error);
        const RtcOfferOutcome outcome = classifyRtcOffer(settled, !answer.empty() && error.empty(), s->rtc.offer.session->closed());
        if (outcome != RtcOfferOutcome::waiting) {
          auto finished = std::move(s->rtc.offer.session);
          lws* client = s->rtc.offer.client;
          const bool offer_can_input = s->rtc.offer.can_input;
          const uint64_t offer_grant_id = s->rtc.offer.grant_id;
          const uint64_t offer_auth_epoch = s->rtc.offer.auth_epoch;
          const bool offer_guest = s->rtc.offer.guest;
          s->rtc.offer.stage = Server::RtcOfferStage::none;
          s->rtc.offer.client = nullptr;
          s->rtc.offer.can_input = false;
          s->rtc.offer.grant_id = 0;
          s->rtc.offer.auth_epoch = 0;
          s->rtc.offer.guest = false;
          if (client) lws_set_timer_usecs(client, LWS_SET_TIMER_USEC_CANCEL);
          auto* response = client ? static_cast<HttpResponse*>(lws_wsi_user(client)) : nullptr;
          const bool grant_expired = !s->config.token.empty() &&
                                     (offer_grant_id != 0 ? !s->grants.active(offer_grant_id, Grants::Clock::now())
                                                          : offer_auth_epoch != s->token_epoch);
          const RtcAdmission admission = s->planRtcAdmission(offer_grant_id, offer_guest);
          const bool generation_exhausted = s->nextGeneration == UINT32_MAX || s->rtc.next_session_id == UINT64_MAX;
          if (outcome == RtcOfferOutcome::failed || grant_expired || !admission.allowed || generation_exhausted || !client || !response) {
            finished->close();
            if (client && response) {
              const std::string code = grant_expired ? "unauthorized"
                                     : (!admission.allowed || generation_exhausted) ? "viewer_limit"
                                     : (error.empty() ? "rtc_failed" : error);
              const unsigned status = grant_expired ? unsigned(HTTP_STATUS_UNAUTHORIZED)
                                    : (!admission.allowed || generation_exhausted) ? unsigned(HTTP_STATUS_SERVICE_UNAVAILABLE)
                                    : rtcOfferErrorStatus(code);
              const std::string body = "{\"error\":" + jsonString(code) + "}";
              response->image = new std::vector<uint8_t>(body.begin(), body.end());
              response->image_status = status;
              response->image_type = "application/json";
              response->image_headers = false; response->offset = 0;
              lws_callback_on_writable(client);
            }
          } else {
            std::weak_ptr<RtcSession> weak_rtc = finished;
            StreamHub::SubscriberSinks sinks;
            sinks.frame = [weak_rtc](const std::shared_ptr<const EncodedFrame>& frame, uint32_t generation, uint32_t sequence) {
              if (auto locked = weak_rtc.lock()) locked->pushFrame(frame, generation, sequence);
            };
            sinks.cursor = [weak_rtc](uint32_t generation, const CursorImage& cursor) {
              if (auto locked = weak_rtc.lock()) locked->pushCursor(generation, cursor);
            };
            const SubscriberRole role = offer_can_input ? SubscriberRole::rtc : SubscriberRole::watch;
            const bool can_receive_clipboard = rtcAllowsClipboard(!offer_guest, offer_can_input);
            if (can_receive_clipboard) {
              sinks.clipboard = [weak_rtc](uint32_t generation) {
                if (auto locked = weak_rtc.lock()) locked->pushClipboardNotice(generation);
              };
            }
            sinks.audio = [weak_rtc](uint32_t, const AudioPacket& packet) {
              if (auto locked = weak_rtc.lock()) locked->pushAudio(packet.frame);
            };
            auto sub = s->hub.attach(role, ++s->nextGeneration, can_receive_clipboard, std::move(sinks),
                                     StreamHub::Tracks{true, finished->audioNegotiated() ? AudioFormat::opus : AudioFormat::none});
            if (!sub) {
              finished->close();
              const std::string body = "{\"error\":\"capture_unavailable\"}";
              response->image = new std::vector<uint8_t>(body.begin(), body.end());
              response->image_status = HTTP_STATUS_SERVICE_UNAVAILABLE;
              response->image_type = "application/json";
              response->image_headers = false; response->offset = 0;
              lws_callback_on_writable(client);
            } else {
              if (admission.replace) {
                auto replace = std::find_if(s->rtc.active.begin(), s->rtc.active.end(),
                    [offer_grant_id, offer_guest](const Server::ActiveRtcSession& active) {
                      return offer_guest ? (active.guest && active.grant_id == offer_grant_id) : active.guest;
                    });
                if (replace == s->rtc.active.end() && !offer_guest) {
                  replace = s->rtc.active.begin();
                }
                if (replace != s->rtc.active.end()) {
                  s->closeActiveRtc(size_t(replace - s->rtc.active.begin()));
                } else {
                  lws* victim = nullptr;
                  for (auto& slot : s->viewers) {
                    if (!slot.viewer) continue;
                    const auto* r = static_cast<HttpResponse*>(lws_wsi_user(slot.viewer));
                    if (!offer_guest && r && r->guest) { victim = slot.viewer; break; }
                    if (!victim) victim = slot.viewer;
                  }
                  if (victim) { s->evict(victim); s->endStream(victim, false); }
                }
              }
              const uint64_t session_id = ++s->rtc.next_session_id;
              s->rtc.active.push_back({session_id, std::move(finished), sub, sub->id, offer_grant_id,
                                       offer_guest, offer_can_input, Server::InputLease::idle, can_receive_clipboard});
              s->assignRtcInput();
              response->rtc_session_id = session_id;
              response->image = new std::vector<uint8_t>(answer.begin(), answer.end());
              response->image_status = 201;
              response->image_type = "application/sdp";
              response->image_headers = false; response->offset = 0;
              lws_callback_on_writable(client);
            }
          }
        }
      }
      for (size_t i = s->rtc.active.size(); i > 0; --i) {
        auto& active = s->rtc.active[i - 1];
        if ((active.grant_id && !s->grants.active(active.grant_id, Grants::Clock::now())) || active.session->closed()) {
          s->closeActiveRtc(i - 1);
          continue;
        }
        for (const auto& ack : active.session->takeAcks()) {
          const uint64_t now = steadyMicros();
          if (s->hub.acknowledge(active.sub, ack.generation, ack.sequence, now, ack.wait_us)) {
            unsigned window = 1;
            uint64_t deadline = 0;
            uint32_t lowat = 0;
            s->hub.updateFlow(active.sub, now, std::nullopt, window, deadline, lowat);
          }
        }
        for (const auto& record : active.session->takeInput()) {
          if (s->ownsInput(active.sub) && s->input && s->input->pending() < max_queued_events) {
            const InputEvent event = inputEvent(record.data());
            if (s->input->apply(event) == InputStatus::invalid) logInvalidInput("rtc", event);
          }
        }
        for (const auto& payload : active.session->takeMic()) {
          s->hub.writeMic(active.sub, AudioFormat::opus, payload.data(), payload.size());
        }
        bool closed_active = false;
        for (const auto& entry : active.session->takeTrackMasks()) {
          if (entry.generation != active.sub->generation) continue;
          TrackMask mask;
          if (!trackMask(entry.mask, mask)) continue;
          if (mask.release_input) {
            if (active.lease == Server::InputLease::held) {
              s->release();
              if (s->input) s->input->cancel();
            }
            active.lease = Server::InputLease::released;
          } else if (active.lease != Server::InputLease::held && active.can_input) {
            if (s->holdsInput()) {
              s->closeActiveRtc(i - 1);
              closed_active = true;
              break;
            }
            active.lease = Server::InputLease::held;
            if (s->input) s->input->resetLocks();
          }
          s->syncInputOwner();
          s->applyTracks(active.sub, mask);
        }
        if (closed_active) continue;
        if (active.sub->audio_format != AudioFormat::none || active.session->micNegotiated()) {
          const auto status = s->hub.audioStatus(active.sub);
          if (status.revision != active.audio_status.revision || status.flags != active.audio_status.flags) {
            active.session->pushAudioState(active.sub->generation, status.flags, status.revision);
            active.audio_status = status;
          }
        }
      }
      s->assignRtcInput();
#endif
      for (const auto& reply : s->readyInputs()) {
        auto* response = reply->wsi ? static_cast<HttpResponse*>(lws_wsi_user(reply->wsi)) : nullptr;
        if (!response) continue;
        std::memcpy(response->body, reply->body.data(), reply->body.size());
        response->length = reply->body.size();
        response->reply_status = reply->status;
        response->input_reply = true; response->input_headers = false;
        lws_callback_on_writable(reply->wsi);
      }
      for (auto& reply : s->clipboard.take()) {
        auto* response = static_cast<HttpResponse*>(lws_wsi_user(reply.client));
        if (!response) continue;
        if (!httpCredentialActive(*s, *response)) {
          const std::string body = "{\"error\":\"unauthorized\"}";
          response->image = new std::vector<uint8_t>(body.begin(), body.end());
          response->image_status = HTTP_STATUS_UNAUTHORIZED;
        } else {
          response->image = new std::vector<uint8_t>(reply.body.begin(), reply.body.end());
          response->image_status = reply.status;
        }
        response->image_type = "application/json";
        response->image_headers = false; response->offset = 0;
        lws_callback_on_writable(reply.client);
      }
      std::vector<uint8_t> image; std::string error;
      ScreenshotFormat format = ScreenshotFormat::png;
      if (s->screenshot.take(image, format, error)) {
        if (!s->screenshot_client) { s->screenshot.finish(); return 0; }
        auto* response = static_cast<HttpResponse*>(lws_wsi_user(s->screenshot_client));
        if (!response) { s->screenshot_client = nullptr; s->screenshot.finish(); return 0; }
        if (!httpCredentialActive(*s, *response)) {
          const std::string body = "{\"error\":\"unauthorized\"}";
          image.assign(body.begin(), body.end());
          response->image_status = HTTP_STATUS_UNAUTHORIZED;
          response->image_type = "application/json";
        } else {
          response->image_status = error.empty() ? HTTP_STATUS_OK : HTTP_STATUS_SERVICE_UNAVAILABLE;
          response->image_type = error.empty() ? screenshotContentType(format) : "application/json";
          if (!error.empty()) {
            std::cerr << "Screenshot failed: " << error << '\n';
            const std::string body = "{\"error\":\"screenshot_unavailable\"}";
            image.assign(body.begin(), body.end());
          }
        }
        response->image = new std::vector<uint8_t>(std::move(image));
        lws_callback_on_writable(s->screenshot_client);
      }
      return 0;
    }
    case LWS_CALLBACK_TIMER:
      if (s->closing.erase(wsi)) return -1;
      if (clearPreauth(s, wsi, static_cast<HttpResponse*>(user))) {
        s->evict(wsi, LWS_CLOSE_STATUS_POLICY_VIOLATION, "unauthorized");
        return 0;
      }
      if (s->screenshot_client == wsi) { closeScreenshot(s, wsi, static_cast<HttpResponse*>(user)); return -1; }
#ifdef RELAY_RTC
      if (auto* response = static_cast<HttpResponse*>(user); response && response->rtc_offer) {
        s->rtc.offer_uploads.erase(response->guest ? response->grant_id : 0);
        delete response->upload; response->upload = nullptr; response->rtc_offer = false;
        return -1;
      }
      if (s->rtc.offer.client == wsi) {
        const bool gathering = s->rtc.offer.stage == Server::RtcOfferStage::gathering;
        s->abortPendingRtc(false);
        if (gathering) {
          queueHttpJson(wsi, HTTP_STATUS_SERVICE_UNAVAILABLE, "{\"error\":\"rtc_timeout\"}");
          return 0;
        }
        return -1;
      }
#endif
      if (auto* slot = s->slotFor(wsi)) {
        slot->sub->flow_timer_due_us = 0;
        if (s->hub.timedOut(slot->sub, steadyMicros())) {
          std::cerr << "Viewer capture or flow failed\n"; s->endStream(wsi); return -1;
        }
        s->updateSlotFlow(*slot);
        return 0;
      }
      if (s->control == wsi) return 0;
      if (auto* response = static_cast<HttpResponse*>(user); response && response->damage_subscriber) {
        if (response->closing || !s->hub.error().empty() || response->damage_write_waiting || lws_partial_buffered(wsi)) {
          closeDamageClient(s, wsi, response);
          return -1;
        }
        if (s->damage.markKeepalive(response->damage_subscriber)) {
          response->damage_write_waiting = true;
          lws_callback_on_writable(wsi);
        }
        lws_set_timer_usecs(wsi, DamageStream::keepalive_interval_us);
        return 0;
      }
      return -1;
    case LWS_CALLBACK_HTTP_CONFIRM_UPGRADE: {
      char upgrade[32];
      const int n = lws_hdr_copy(wsi, upgrade, sizeof(upgrade), WSI_TOKEN_UPGRADE);
      if (n <= 0 || n >= int(sizeof(upgrade))) return -1;
      for (int i = 0; i < n; ++i) upgrade[i] = char(std::tolower(static_cast<unsigned char>(upgrade[i])));
      return std::strcmp(upgrade, "websocket") == 0 ? 0 : -1;
    }
    case LWS_CALLBACK_CLOSED:
      s->closing.erase(wsi);
      clearPreauth(s, wsi, static_cast<HttpResponse*>(user));
      s->endStream(wsi);
      if (s->control == wsi) s->endControl();
#ifdef RELAY_RTC
      s->assignRtcInput();
#endif
      return 0;
    default: return 0;
  }
}
}
int callback(lws* wsi, lws_callback_reasons reason, void* user, void* in, size_t len) {
  try {
    return serve(wsi, reason, user, in, len);
  } catch (const std::exception& error) {
    std::cerr << "Request failed: " << error.what() << '\n';
  } catch (...) {
    std::cerr << "Request failed\n";
  }
  return reason == LWS_CALLBACK_EVENT_WAIT_CANCELLED ? 0 : -1;
}
}  // namespace relay
