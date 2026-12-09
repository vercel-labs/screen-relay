#include "server.hpp"
#include "backend.hpp"
#ifdef RELAY_BACKEND_macos
#include "backends/macos/clip-recorder.hpp"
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
  native.virtual_display = config.virtual_display;
  native.virtual_spec.width = int(config.virtual_width);
  native.virtual_spec.height = int(config.virtual_height);
  native.virtual_spec.scale = int(config.virtual_scale);
  native.virtual_spec.main = config.virtual_display_main;
  if (!backend.initialize(native)) { std::cerr << "Native backend initialization failed\n"; return 1; }
  config.point_scale = native.point_scale;
  if (config.check) return 0;
  std::signal(SIGINT, signalStop); std::signal(SIGTERM, signalStop);
  relay::Server s(config);
#ifdef RELAY_BACKEND_macos
  s.owned_virtual_display = config.virtual_display;
  s.recovery_enabled = true;
  if (config.virtual_display) relay::macos::holdDisplaySleepAssertion();
#endif
  std::string captureError;
  if (!s.streams[0]->capture.start(captureError)) {
    std::cerr << "Capture startup failed: " << captureError << '\n';
    s.streams[0]->capture.stop(); return 1;
  }
  try {
    s.input = std::make_unique<relay::InputController>(backend.input());
    const auto dimensions = s.streams[0]->capture.dimensions();
    relay::requireSurfaceSize(dimensions.first, dimensions.second);
    s.width = uint16_t(dimensions.first); s.height = uint16_t(dimensions.second);
  } catch (const std::exception& error) { std::cerr << error.what() << '\n'; s.streams[0]->capture.stop(); return 1; }
  lws_protocols protocols[] = {{"http", relay::callback, sizeof(relay::HttpResponse), 4096, 0, nullptr, 0}, {"nsl1", relay::callback, sizeof(relay::HttpResponse), 4096, 0, nullptr, 0}, {nullptr, nullptr, 0, 0, 0, nullptr, 0}};
  lws_context_creation_info info{};
  info.port=int(config.port); info.iface=config.bind.c_str(); info.protocols=protocols; info.user=&s;
  info.fd_limit_per_thread = 1024;
  // shortcut: native TLS supports HTTP/1.1 only, enable HTTP/2 after multiplexed-response lifecycle tests.
  info.alpn = "http/1.1";
  if (!config.cert.empty()) {
    info.options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
    info.ssl_cert_filepath = config.cert.c_str(); info.ssl_private_key_filepath = config.key.c_str();
  }
  info.uid=-1; info.gid=-1;
  s.context=lws_create_context(&info);
  if (!s.context) { std::cerr << "Cannot listen on " << config.bind << ':' << config.port << '\n'; s.streams[0]->capture.stop(); return 1; }
  s.wake->set(s.context);
  s.screenshot.start(s.context);
  std::unique_ptr<relay::ClipboardBackend> clipboard;
  try {
    clipboard = backend.clipboard([&s] { s.clipboard_changed = true; s.wake->cancel(); });
  } catch (const std::exception& error) { std::cerr << "Clipboard unavailable: " << error.what() << '\n'; }
  s.clipboard.start(std::move(clipboard), [wake = s.wake] { wake->cancel(); });
  heartbeatContext=s.context;
  lws_sul_schedule(s.context, 0, &heartbeat, heartbeatTick, 100000);
  int result = 0;
  std::cerr << "Relay listening on " << config.bind << ':' << config.port << '\n';
  std::cout << "{\"ready\":true,\"pid\":" << getpid() << ",\"port\":" << config.port << "}" << std::endl;
#ifdef RELAY_BACKEND_macos
  relay::RecoveryPolicy recovery;
  double recoveryDue = 0;
  const auto recoveryCheck = [&]() {
    const std::string error = s.captureError();
    const bool display_changed = relay::displayIdentityError(error) && !s.owned_virtual_display;
    if (relay::terminalCaptureError(error) || display_changed) {
      std::cerr << "Capture worker failed: " << error << '\n';
      return false;
    }
    const auto window = relay::macos::captureWindow(15.0);
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    const double cpu_idle = relay::macos::hostCpuIdlePercent();
    s.host_cpu_idle_pct = cpu_idle;
    const auto decision =
        recovery.evaluate(relay::macos::screenLocked(), cpu_idle < 20.0, !error.empty(),
                          s.owned_virtual_display, window.fps ? &*window.fps : nullptr, window.p95_ms, window.samples, now);
    s.recovery_reason = decision.reason;
    s.recovery_tier = decision.tier;
    s.recovery_status = decision.status;
    if (decision.status == relay::RecoveryStatus::reboot_recommended) s.reboot_recommended = true;
    if (decision.status == relay::RecoveryStatus::recovering) {
      std::string failure;
      bool replaced = true;
      if (decision.tier == 1) {
        // Start a fresh stream even if a screenshot source still holds the old shared capture.
        relay::macos::resetCapture();
      } else if (decision.tier == 2 && s.owned_virtual_display) {
        // Release the stream on the old display before WindowServer creates the replacement; an active capture
        // on the display being replaced keeps the new one from settling at its mode.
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
      const size_t restarted = s.restartCaptures(failure);
      if (!failure.empty()) std::cerr << "Capture restart failed: " << failure << '\n';
      if (decision.tier == 1 && restarted > 0) ++s.stream_recreates;
      if (!replaced || !failure.empty()) s.recovery_status = relay::RecoveryStatus::degraded;
    }
    return true;
  };
#endif
  while (!stopping) {
    if (lws_service(s.context, 100) < 0) {
      std::cerr << "WebSocket service failed\n";
      result = 1; break;
    }
    s.expireGrants();
#ifdef RELAY_BACKEND_macos
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now >= recoveryDue) {
      recoveryDue = now + 15.0;
      if (!recoveryCheck()) { result = 1; break; }
    }
#else
    captureError = s.captureError();
    if (!captureError.empty()) {
      std::cerr << "Capture worker failed: " << captureError << '\n';
      result = 1; break;
    }
#endif
  }
#ifdef RELAY_BACKEND_macos
  relay::macos::stopAllClips();
  relay::macos::releaseDisplaySleepAssertion();
#endif
  s.end(); s.streams[0]->capture.stop(); s.screenshot.stop(); s.clipboard.stop(); s.input.reset();
  const auto stats=s.streams[0]->capture.stats();
  std::cerr << "capture_stats captures=" << stats.captures << " encoded=" << stats.encoded
            << " capture_ns=" << stats.capture_ns << " convert_ns=" << stats.convert_ns << " encode_ns=" << stats.encode_ns << '\n';
  lws_sul_cancel(&heartbeat);
  s.wake->set(nullptr);
  lws_context_destroy(s.context); s.context=nullptr; heartbeatContext=nullptr;
  return result;
}
