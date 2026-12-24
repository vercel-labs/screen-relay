#include "server.hpp"
#include "backend.hpp"
#ifdef RELAY_BACKEND_macos
#include "backends/macos/display.hpp"
#include "backends/macos/health.hpp"
#include "backends/macos/virtual-display.hpp"
#include "core/capture-errors.hpp"
#include "core/recovery-policy.hpp"
#include <chrono>
#endif
#include <csignal>
#include <iostream>
#include <unistd.h>
#include <utility>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

namespace {
volatile std::sig_atomic_t stopping = 0;
void signalStop(int) { stopping = 1; }
lws_sorted_usec_list_t heartbeat{};
lws_context* heartbeatContext = nullptr;
void heartbeatTick(lws_sorted_usec_list_t*) {
  lws_sul_schedule(heartbeatContext, 0, &heartbeat, heartbeatTick, 100000);
}
}  // namespace

int main(int argc, char** argv) {
#if defined(__GLIBC__)
  mallopt(M_ARENA_MAX, 2);
#endif
  relay::Config config;
  try {
    if (!relay::parseConfig(argc, argv, config)) return 0;
  } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 2; }
  const auto& backend = relay::backendFor(config.backend);
  relay::NativeOptions native;
  native.output = config.output;
  native.fps = config.fps;
  native.stream_scale = config.stream_scale;
  native.virtual_display = config.virtual_display;
  native.virtual_spec.width = int(config.virtual_width);
  native.virtual_spec.height = int(config.virtual_height);
  native.virtual_spec.scale = int(config.virtual_scale);
  native.virtual_spec.main = config.virtual_display_main;
  if (!backend.initialize(native)) { std::cerr << "Native backend initialization failed\n"; return 1; }
  config.point_scale_x = native.point_scale_x;
  config.point_scale_y = native.point_scale_y;
  if (config.check) return 0;
  std::signal(SIGINT, signalStop); std::signal(SIGTERM, signalStop);
  relay::Server s(config);
#ifdef RELAY_BACKEND_macos
  s.owned_virtual_display = config.virtual_display;
  s.recovery_enabled = true;
  s.hub.setRecoveryMode(true, config.virtual_display);
  if (config.virtual_display) s.power_assertion_active = relay::macos::holdDisplaySleepAssertion();
#endif
  std::string captureError;
  if (!s.hub.start(captureError)) {
    std::cerr << "Capture startup failed: " << captureError << '\n';
    s.hub.stop();
    return 1;
  }
  if (backend.audio && (config.audio_output || config.mic)) {
    try {
      auto audio = backend.audio(relay::AudioBackendConfig{config.audio_output, config.mic, config.audio_attached});
      std::string audioError;
      if (!audio) std::cerr << "Audio unavailable: no audio backend\n";
      else if (!s.hub.startAudio(std::move(audio), audioError)) std::cerr << "Audio unavailable: " << audioError << '\n';
    } catch (const std::exception& error) { std::cerr << "Audio unavailable: " << error.what() << '\n'; }
  }
  try {
    s.input = std::make_unique<relay::InputController>(backend.input());
    const auto dimensions = s.hub.dimensions();
    relay::requireSurfaceSize(dimensions.first, dimensions.second);
    s.width = uint16_t(dimensions.first); s.height = uint16_t(dimensions.second);
  } catch (const std::exception& error) { std::cerr << error.what() << '\n'; s.hub.stop(); return 1; }
  lws_set_log_level(LLL_ERR | LLL_USER, nullptr);
  lws_protocols protocols[] = {{"http", relay::callback, sizeof(relay::HttpResponse), 4096, 0, nullptr, 0},
                               {"nsl1", relay::callback, sizeof(relay::HttpResponse), 4096, 0, nullptr, 0},
                               {nullptr, nullptr, 0, 0, 0, nullptr, 0}};
  static lws_retry_bo_t ws_retry{};
  ws_retry.secs_since_valid_ping = 15;
  ws_retry.secs_since_valid_hangup = 30;
  lws_context_creation_info info{};
  info.options = LWS_SERVER_OPTION_EXPLICIT_VHOSTS;
  info.user = &s;
  info.fd_limit_per_thread = 1024;
  info.uid = -1; info.gid = -1;
  if (!config.cert.empty()) info.options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
  s.context = lws_create_context(&info);
  if (!s.context) { std::cerr << "Cannot create server context\n"; s.hub.stop(); return 1; }
  lws_context_creation_info main_info{};
  main_info.vhost_name = "main";
  main_info.port = int(config.port);
  main_info.iface = config.bind.c_str();
  main_info.protocols = protocols;
  main_info.alpn = "http/1.1";
  main_info.retry_and_idle_policy = &ws_retry;
  if (!config.cert.empty()) {
    main_info.options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
    main_info.ssl_cert_filepath = config.cert.c_str();
    main_info.ssl_private_key_filepath = config.key.c_str();
  }
  if (!lws_create_vhost(s.context, &main_info)) {
    std::cerr << "Cannot listen on " << config.bind << ':' << config.port << '\n';
    lws_context_destroy(s.context); s.context = nullptr; s.hub.stop(); return 1;
  }
  int admin_port = 0;
  if (!config.token.empty()) {
    lws_context_creation_info admin_info{};
    admin_info.vhost_name = "admin";
    admin_info.port = 0;
    admin_info.iface = "127.0.0.1";
    admin_info.protocols = protocols;
    admin_info.alpn = "http/1.1";
    admin_info.retry_and_idle_policy = &ws_retry;
    s.admin_vhost = lws_create_vhost(s.context, &admin_info);
    admin_port = s.admin_vhost ? lws_get_vhost_listen_port(s.admin_vhost) : 0;
    if (!s.admin_vhost || admin_port <= 0) {
      std::cerr << "Cannot listen on loopback admin port\n";
      lws_context_destroy(s.context); s.context = nullptr; s.hub.stop(); return 1;
    }
  }
  s.wake->set(s.context);
  s.screenshot.start(s.context);
  std::unique_ptr<relay::ClipboardBackend> clipboard;
  try {
    clipboard = backend.clipboard([&s] { s.clipboard_changed = true; s.wake->cancel(); });
  } catch (const std::exception& error) { std::cerr << "Clipboard unavailable: " << error.what() << '\n'; }
  s.clipboard.start(std::move(clipboard), [wake = s.wake] { wake->cancel(); });
  heartbeatContext = s.context;
  lws_sul_schedule(s.context, 0, &heartbeat, heartbeatTick, 100000);
  int result = 0;
  std::cerr << "Relay listening on " << config.bind << ':' << config.port << '\n';
  std::cout << "{\"ready\":true,\"pid\":" << getpid() << ",\"port\":" << config.port
            << (admin_port > 0 ? ",\"admin_port\":" + std::to_string(admin_port) : "") << "}" << std::endl;
#ifdef RELAY_BACKEND_macos
  relay::RecoveryPolicy recovery;
  double recoveryDue = 0;
  bool errorSeen = false;
  const auto currentCaptureError = [&]() {
    std::string error = s.hub.error();
    const std::string source_error = relay::macos::captureFailure();
    if (relay::terminalCaptureError(source_error) || error.empty()) error = source_error;
    return error;
  };
  const auto recoveryCheck = [&]() {
    const std::string error = currentCaptureError();
    const bool display_changed = relay::displayIdentityError(error) && !s.owned_virtual_display;
    if (relay::terminalCaptureError(error) || display_changed) {
      std::cerr << "Capture worker failed: " << error << '\n';
      return false;
    }
    const auto window = relay::macos::captureWindow(15.0);
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const double cpu_idle = relay::macos::hostCpuIdlePercent();
    s.host_cpu_idle_pct = cpu_idle;
    const double* active_fps = (s.owned_virtual_display && window.fps) ? &*window.fps : nullptr;
    const auto decision =
        recovery.evaluate(relay::macos::screenLocked(), cpu_idle < 20.0, !error.empty(),
                          s.owned_virtual_display, active_fps, window.p95_ms, window.samples, now);
    s.recovery_reason = decision.reason;
    s.recovery_tier = decision.tier;
    s.recovery_status = decision.status;
    if (decision.status == relay::RecoveryStatus::reboot_recommended) {
      s.reboot_recommended = true;
      s.hub.setRecoveryExhausted(true);
    }
    if (decision.status == relay::RecoveryStatus::recovering) {
      std::string failure;
      bool replaced = true;
      if (decision.tier == 1) {
        relay::macos::resetCapture();
      } else if (decision.tier == 2 && s.owned_virtual_display) {
        auto lifecycle = relay::macos::holdCaptureLifecycle();
        relay::macos::resetCapture();
        if (const uint32_t id = relay::macos::replaceVirtualDisplay(failure)) {
          relay::macos::selectDisplay(id);
          ++s.display_recreates;
        } else {
          std::cerr << "Display recreate failed: " << failure << '\n';
          replaced = false;
        }
        failure.clear();
      }
      s.dropDamageClients();
      const bool restarted = s.hub.restart(failure);
      if (!restarted && !failure.empty()) std::cerr << "Capture restart failed: " << failure << '\n';
      if (decision.tier == 1 && restarted) ++s.stream_recreates;
      if (!replaced || !restarted) s.recovery_status = relay::RecoveryStatus::degraded;
    }
    errorSeen = !currentCaptureError().empty();
    return true;
  };
#endif
  while (!stopping) {
    if (lws_service(s.context, 100) < 0) {
      std::cerr << "WebSocket service failed\n";
      result = 1; break;
    }
    s.expireGrants();
    s.hub.refreshAudioCapabilities();
#ifdef RELAY_BACKEND_macos
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const bool new_error = !errorSeen && !currentCaptureError().empty();
    if (now >= recoveryDue || new_error) {
      recoveryDue = now + 15.0;
      if (!recoveryCheck()) { result = 1; break; }
    }
#else
    captureError = s.hub.error();
    if (!captureError.empty()) {
      std::cerr << "Capture worker failed: " << captureError << '\n';
      result = 1; break;
    }
#endif
  }
  if (backend.clips && backend.clips->stopAll) {
    try {
      backend.clips->stopAll();
    } catch (const std::exception& error) {
      std::cerr << "Stopping clips failed: " << error.what() << '\n';
    }
  }
#ifdef RELAY_BACKEND_macos
  relay::macos::releaseDisplaySleepAssertion();
#endif
  s.end();
  s.hub.stop();
  s.screenshot.stop();
  s.clipboard.stop();
  s.input.reset();
  const auto stats = s.hub.stats();
  std::cerr << "capture_stats encoder=" << stats.encoder
            << " state=" << stats.encoder_state
            << " transfer=" << relay::transferTierName(stats.transfer_tier)
            << " captures=" << stats.captures
            << " encoded=" << stats.encoded
            << " dropped=" << stats.dropped_frames
            << " fallbacks=" << stats.fallback_count
            << " capture_ns=" << stats.capture_ns
            << " convert_ns=" << stats.convert_ns
            << " encode_ns=" << stats.encode_ns << '\n';
  lws_sul_cancel(&heartbeat);
  s.wake->set(nullptr);
  lws_context_destroy(s.context); s.context = nullptr; heartbeatContext = nullptr;
  return result;
}
