#pragma once

#include "clipboard.hpp"
#include "config.hpp"
#include "core/input.hpp"
#include "core/recovery-policy.hpp"
#include "damage-stream.hpp"
#include "screenshot.hpp"
#include "stream-hub.hpp"
#include "wire.hpp"
#ifdef RELAY_RTC
#include "rtc.hpp"
#endif
#include <libwebsockets.h>
#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace relay {

struct HttpResponse {
  unsigned char body[4096], input[max_input_batch * 16];
  uint8_t auth_buf[auth_frame_size];
  char peer_ip[64];
  size_t length, input_length, input_expected, auth_len;
  std::vector<uint8_t>* image;
  std::string* upload;
  std::string* damage_payload;
  size_t offset;
  Target target;
  uint64_t upload_expected, grant_id, auth_epoch, rtc_session_id;
  uint64_t damage_subscriber;
  bool damage_write_waiting;
  bool image_headers, input_reply, input_headers, clip_request, closing, rtc_offer, guest, awaiting_auth, origin_allowed, local_preauth, admin_only, saw_first_message;
  unsigned reply_status, image_status;
  const char* image_type;
};

struct Server {
  struct InputReply {
    lws* wsi = nullptr;
    unsigned status = 0;
    std::string body;
    std::atomic<bool> ready{false};
  };
  struct ControlReply {
    uint32_t seq = 0;
    InputStatus status = InputStatus::ok;
    std::atomic<bool> ready{false};
  };
  /** Mutex-guarded context wake handle so background threads never wake a destroyed lws_context. */
  struct InputWake {
    void set(lws_context* next);
    void cancel();
    std::mutex mutex;
    lws_context* context = nullptr;
  };
  /** WebSocket binding tying one lws client to a StreamHub::Subscriber. */
  struct ViewerSlot {
    lws* viewer = nullptr;
    std::shared_ptr<StreamHub::Subscriber> sub;
    uint16_t width = 0, height = 0;
    uint32_t sent_generation = 0;
    uint32_t last_sent_sequence = 0;
    uint32_t audio_generation = 0;
    AudioStatus audio_status{};
    std::vector<uint8_t> wire;
  };

  Config config;
  Grants grants;
  uint64_t token_epoch = 1;
  lws_context* context = nullptr;
  lws_vhost* admin_vhost = nullptr;
  std::shared_ptr<InputWake> wake = std::make_shared<InputWake>();
  DamageStream damage;
  std::vector<lws*> damage_clients;
  StreamHub hub;
  std::array<ViewerSlot, max_viewers> viewers;
  lws* input_viewer = nullptr;
  lws* control = nullptr;
  /** Sockets scheduled to close with a status code on their next timer callback. */
  std::set<lws*> closing;
  PreauthQueue preauth;
  Screenshot screenshot;
  lws* screenshot_client = nullptr;
  ClipboardWorker clipboard;
  std::atomic<bool> clipboard_changed{false};
  bool control_ready = false;
  uint32_t control_generation = 0;
  std::vector<uint8_t> control_received;
  std::deque<std::shared_ptr<ControlReply>> replies;
  std::mutex reply_mutex;
  std::deque<std::shared_ptr<InputReply>> input_replies;
  std::unique_ptr<InputController> input;
  uint32_t nextGeneration = 0;
  uint16_t width = 0, height = 0;
  uint16_t calibrated_width = 0, calibrated_height = 0;
  bool owned_virtual_display = false, power_assertion_active = false, reboot_recommended = false,
       recovery_enabled = false;
  RecoveryStatus recovery_status = RecoveryStatus::healthy;
  double host_cpu_idle_pct = 100.0;
  int recovery_tier = 0;
  std::string recovery_reason = "healthy";
  uint64_t stream_recreates = 0, display_recreates = 0;
#ifdef RELAY_RTC
  /** Explicit stage of an in-flight POST /rtc offer before promotion to an active session. */
  enum class RtcOfferStage : uint8_t { none, gathering };
  /** Input lease of one RTC session; a released lease is never auto-assigned until the session reclaims it. */
  enum class InputLease : uint8_t { idle, held, released };
  struct ActiveRtcSession {
    uint64_t session_id = 0;
    std::shared_ptr<RtcSession> session;
    std::shared_ptr<StreamHub::Subscriber> sub;
    uint64_t subscriber_id = 0;
    uint64_t grant_id = 0;
    bool guest = false;
    bool can_input = false;
    InputLease lease = InputLease::idle;
    bool can_receive_clipboard = false;
    AudioStatus audio_status{};
    uint64_t guestKey() const { return guest ? grant_id : 0; }
  };
  struct PendingRtcOffer {
    RtcOfferStage stage = RtcOfferStage::none;
    lws* client = nullptr;
    std::shared_ptr<RtcSession> session;
    uint64_t grant_id = 0;
    uint64_t auth_epoch = 0;
    bool guest = false;
    bool can_input = false;
    uint64_t guestKey() const { return guest ? grant_id : 0; }
  };
  struct RtcSlot {
    std::vector<ActiveRtcSession> active;
    PendingRtcOffer offer;
    std::set<uint64_t> offer_uploads;
    uint64_t next_session_id = 0;
    bool hasOffer() const { return offer.stage != RtcOfferStage::none; }
  };
  RtcSlot rtc;
#endif
  explicit Server(Config settings);
  ViewerSlot* slotFor(lws* wsi);
  void wsViewerCounts(size_t& count, size_t& grantCount, bool& inputViewerHasGrant) const;
  ConnectionPlan planConnection(Socket socket, bool guest);
#ifdef RELAY_RTC
  RtcAdmission planRtcAdmission(uint64_t callerGrantId, bool callerIsGuest) const;
  void abortPendingRtc(bool evictClient, uint16_t code = LWS_CLOSE_STATUS_POLICY_VIOLATION,
                       const char* reason = "grant ended");
  void closeActiveRtc(size_t index);
  ActiveRtcSession* pickRtcInputOwner();
  void assignRtcInput();
#endif
  int startStream(lws* wsi, const Target& target, const ConnectionPlan& plan);
  /** Admits an authenticated WebSocket to /control or a stream slot. */
  int admitConnection(lws* wsi, const HttpResponse* response);
  /** Whether sub currently owns the desktop input. */
  bool ownsInput(const std::shared_ptr<StreamHub::Subscriber>& sub) const;
  /** The id of the subscriber that owns input right now, 0 when none does. */
  uint64_t inputOwnerId() const;
  /** Tells StreamHub which subscriber owns input and the microphone. */
  void syncInputOwner();
  /** Applies a type 11 track mask to the socket's subscriber and its input state. */
  bool trackMessage(ViewerSlot& slot, uint8_t byte);
  void applyTracks(const std::shared_ptr<StreamHub::Subscriber>& sub, const TrackMask& mask);
  void updateSlotFlow(ViewerSlot& slot);
  int writeSlot(ViewerSlot& slot);
  /** Refreshes the cached stream width and height from the live capture surface after a resize. */
  void syncDimensions();
  void release();
  void endStream(lws* wsi, bool handoff = true);
  void endControl(bool handoff = true);
  void endRtc();
  void end();
  void expireGrants();
  /** Reloads the host token file, revokes owner (or all) grants, and closes master-token connections. */
  bool rotateToken(bool revoke_all_grants, size_t& revoked_count);
  void dropDamageClients();
  /** Sends a close code from the timer callback; defaults to the takeover code. */
  void evict(lws* wsi, uint16_t code = close_taken, const char* reason = "taken");
  bool holdsInput() const;
  bool streamMessage(ViewerSlot& slot);
  bool controlMessage();
  std::string metrics();
  /// Capture and recovery fields for /metrics, each prefixed with a comma; empty on backends without them.
  std::string captureMetrics();
  /// The /health body.
  std::string healthJson();
  std::string rtcConfigJson() const;
  /** Holds the HTTP response until the input backend applies or drops the batch. */
  int deferInput(lws* wsi, InputStatus status, size_t applied, size_t posted);
  std::vector<std::shared_ptr<InputReply>> readyInputs();
  void forgetInput(lws* wsi);
  int writeControl(lws* wsi);
};

int callback(lws* wsi, lws_callback_reasons reason, void* user, void* in, size_t len);
}  // namespace relay
