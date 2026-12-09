#include "backends/linux/audio.hpp"

#include <pulse/pulseaudio.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace relay::linux_audio {
namespace {

constexpr uint32_t sample_rate = 48000;
constexpr uint32_t connect_timeout_usec = 3000000;
constexpr uint32_t reconnect_delay_usec = 1000000;
constexpr uint32_t capture_fragment_usec = 10000;
constexpr uint32_t mic_target_usec = 60000;
constexpr uint32_t mic_prebuffer_usec = 20000;
constexpr uint32_t mic_minimum_usec = 10000;
constexpr uint32_t mic_ceiling_usec = 120000;
constexpr uint32_t shutdown_timeout_usec = 1000000;
constexpr const char* null_sink_module = "module-null-sink";
constexpr const char* remap_source_module = "module-remap-source";

const pa_sample_spec capture_format{PA_SAMPLE_S16LE, sample_rate, 2};
const pa_sample_spec mic_format{PA_SAMPLE_S16LE, sample_rate, 1};

uint64_t nowMicros() {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

void logLine(const std::string& message) { std::fprintf(stderr, "screen-relay audio: %s\n", message.c_str()); }

const char* contextError(pa_context* context) { return pa_strerror(context ? pa_context_errno(context) : PA_ERR_UNKNOWN); }

bool submit(pa_operation* operation) {
  if (!operation) return false;
  pa_operation_unref(operation);
  return true;
}

std::string makeOwnerToken() {
  std::random_device device;
  const uint64_t value = (static_cast<uint64_t>(device()) << 32) ^ static_cast<uint64_t>(device());
  char text[17];
  std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(value));
  return text;
}

class LoopLock {
 public:
  explicit LoopLock(pa_threaded_mainloop* mainloop) : loop(mainloop) {
    if (pa_threaded_mainloop_in_thread(loop)) return;
    pa_threaded_mainloop_lock(loop);
    locked = true;
  }
  ~LoopLock() {
    if (locked) pa_threaded_mainloop_unlock(loop);
  }
  LoopLock(const LoopLock&) = delete;
  LoopLock& operator=(const LoopLock&) = delete;

 private:
  pa_threaded_mainloop* loop;
  bool locked = false;
};

class PulseBackend final : public AudioBackend {
 public:
  explicit PulseBackend(const AudioBackendConfig& settings);
  ~PulseBackend() override;

  AudioCapabilities capabilities() const override { return currentCaps(); }
  bool startOutput(AudioOutputCallback on_pcm, AudioErrorCallback on_error) override;
  void stopOutput() override;
  bool startMicDemand(MicDemandCallback on_demand) override;
  void stopMicDemand() override;
  bool writeMicPcm(const int16_t* mono, size_t frames) override;
  void flushMic() override;

 private:
  enum class Link { connecting, ready, retrying, closing };

  enum class AttachedModules { none, owned };

  enum class Boot { waiting, resolved, failed, expired };

  enum class MicLookup { managed, attached, remapped };

  struct Startup {
    Boot outcome = Boot::waiting;
    std::string reason;
  };

  struct SinkScan {
    bool speaker = false;
    bool mic_sink = false;
    std::string monitor;
  };

  struct OutputRequest {
    PulseBackend* backend;
    uint32_t index;
  };

  struct ShutdownWait {
    PulseBackend* backend;
    uint64_t expires_us = 0;
    enum class Phase { waiting, expired };
    Phase phase = Phase::waiting;
  };

  struct ModuleScan {
    PulseBackend* backend;
    enum class Status { scanning, complete, failed };
    Status status = Status::scanning;
  };

  struct UnloadWait {
    PulseBackend* backend;
    enum class Step { waiting, done };
    Step step = Step::waiting;
  };

  AudioCapabilities currentCaps() const;
  void publishCaps(const AudioCapabilities& next);
  void openConnection();
  void connectContext();
  void dropContext(bool disconnect = true);
  void becomeReady();
  void loseConnection();
  void connectFailed(const std::string& reason);
  bool failStartup(const std::string& reason);
  void scheduleRetry();
  pa_time_event* armTimer(pa_usec_t usec, pa_time_event_cb_t callback);
  void cancelTimer(pa_time_event*& timer);
  void shutdown();

  void startResolution();
  void claimModule(const pa_module_info* info);
  template <MicLookup next>
  void lookupMic();
  void loadAttachedModules();
  void checkMicSink();
  void finishResolution();
  void resolutionFailed(const std::string& reason);
  void micUnavailable(const std::string& reason);
  void micFailed(const std::string& reason);
  void unloadModule(uint32_t module);
  void unloadModules();
  void reclaimShutdownModules();
  template <typename Pending>
  void awaitOperation(pa_operation* operation, Pending pending);
  bool shutdownExpired() const;

  void openCapture();
  void closeCapture();
  void captureFailed(const std::string& reason);
  void scheduleCaptureRetry();
  void readCapture();
  void openMic();
  void closeMic();

  void startWatcher();
  void stopWatcher();
  void handleListed(const pa_source_output_info* info, int eol);
  void fetchOutput(uint32_t index);
  void publishDemand();
  SourceOutput convert(const pa_source_output_info& info) const;

  static void onContextState(pa_context* context, void* userdata);
  static void onStartupTimeout(pa_mainloop_api* api, pa_time_event* event, const struct timeval* tv, void* userdata);
  static void onRetryTimer(pa_mainloop_api* api, pa_time_event* event, const struct timeval* tv, void* userdata);
  static void onCaptureRetry(pa_mainloop_api* api, pa_time_event* event, const struct timeval* tv, void* userdata);
  static void onCaptureReadable(pa_stream* stream, size_t nbytes, void* userdata);
  static void onCaptureStateChanged(pa_stream* stream, void* userdata);
  static void onMicStateChanged(pa_stream* stream, void* userdata);
  static void onSubscribeEvent(pa_context* context, pa_subscription_event_type_t type, uint32_t index, void* userdata);
  static void onSubscribed(pa_context* context, int success, void* userdata);
  static void onOutputListed(pa_context* context, const pa_source_output_info* info, int eol, void* userdata);
  static void onOutputFetched(pa_context* context, const pa_source_output_info* info, int eol, void* userdata);
  static void onSinkLine(pa_context* context, const pa_sink_info* info, int eol, void* userdata);
  static void onModuleLine(pa_context* context, const pa_module_info* info, int eol, void* userdata);
  template <MicLookup next>
  static void onMicSource(pa_context* context, const pa_source_info* info, int eol, void* userdata);
  static void onMicSinkLine(pa_context* context, const pa_sink_info* info, int eol, void* userdata);
  static void onNullSinkLoaded(pa_context* context, uint32_t index, void* userdata);
  static void onRemapSourceLoaded(pa_context* context, uint32_t index, void* userdata);
  static void onModuleUnloaded(pa_context* context, int success, void* userdata);
  static void onModuleUnloadState(pa_operation* operation, void* userdata);
  static void onShutdownTimeout(pa_mainloop_api* api, pa_time_event* event, const struct timeval* tv, void* userdata);
  static void onShutdownModuleLine(pa_context* context, const pa_module_info* info, int eol, void* userdata);

  AudioBackendConfig config;
  mutable std::mutex caps_mutex;
  AudioCapabilities caps;
  std::string owner_token;
  std::string mic_sink_parameters;
  std::string mic_source_parameters;
  AttachedModules attached_modules = AttachedModules::none;
  pa_threaded_mainloop* loop = nullptr;
  pa_context* ctx = nullptr;
  pa_stream* capture = nullptr;
  pa_stream* mic = nullptr;
  pa_time_event* retry = nullptr;
  pa_time_event* capture_retry = nullptr;
  pa_time_event* deadline = nullptr;
  pa_time_event* shutdown_deadline = nullptr;
  ShutdownWait* shutdown_wait = nullptr;
  UnloadWait* unload_wait = nullptr;
  Link link = Link::connecting;
  Startup* startup = nullptr;
  std::string capture_source;
  uint32_t mic_index = PA_INVALID_INDEX;
  std::vector<uint32_t> modules;
  SinkScan scan;
  AudioOutputCallback on_pcm;
  AudioErrorCallback on_error;
  MicDemandCallback on_demand;
  MicDemandReconciler reconciler;
  bool demand_delivered = false;
};

PulseBackend::PulseBackend(const AudioBackendConfig& settings) : config(settings) {
  owner_token = makeOwnerToken();
  mic_sink_parameters = std::string("sink_name=") + mic_sink +
                        " rate=48000 channels=1 sink_properties=\"device.description=screen-relay-mic-input screen-relay.owner=" +
                        owner_token + "\"";
  mic_source_parameters = std::string("source_name=") + mic_source + " master=" + mic_sink +
                          ".monitor channels=1 source_properties=\"device.description=screen-relay-microphone screen-relay.owner=" +
                          owner_token + "\"";
  loop = pa_threaded_mainloop_new();
  if (!loop) throw std::runtime_error("PulseAudio is unavailable: cannot create a main loop");
  if (pa_threaded_mainloop_start(loop) < 0) {
    pa_threaded_mainloop_free(loop);
    loop = nullptr;
    throw std::runtime_error("PulseAudio is unavailable: cannot start the main loop thread");
  }
  try {
    LoopLock guard(loop);
    Startup waiting;
    startup = &waiting;
    openConnection();
    if (!deadline) deadline = armTimer(connect_timeout_usec, &PulseBackend::onStartupTimeout);
    while (waiting.outcome == Boot::waiting) pa_threaded_mainloop_wait(loop);
    cancelTimer(deadline);
    startup = nullptr;
    if (waiting.outcome == Boot::expired) throw std::runtime_error("PulseAudio is unavailable: the server did not answer in time");
    if (waiting.outcome == Boot::failed) throw std::runtime_error("PulseAudio is unavailable: " + waiting.reason);
  } catch (...) {
    startup = nullptr;
    {
      LoopLock guard(loop);
      shutdown();
    }
    pa_threaded_mainloop_stop(loop);
    pa_threaded_mainloop_free(loop);
    loop = nullptr;
    throw;
  }
}

PulseBackend::~PulseBackend() {
  if (!loop) return;
  {
    LoopLock guard(loop);
    shutdown();
  }
  pa_threaded_mainloop_stop(loop);
  pa_threaded_mainloop_free(loop);
  loop = nullptr;
}

AudioCapabilities PulseBackend::currentCaps() const {
  const std::lock_guard<std::mutex> guard(caps_mutex);
  return caps;
}

void PulseBackend::publishCaps(const AudioCapabilities& next) {
  const std::lock_guard<std::mutex> guard(caps_mutex);
  caps = next;
}

bool PulseBackend::startOutput(AudioOutputCallback pcm, AudioErrorCallback error) {
  LoopLock guard(loop);
  if (!config.enable_output) return false;
  on_pcm = std::move(pcm);
  on_error = std::move(error);
  if (ctx && link == Link::ready && !capture && !capture_source.empty()) openCapture();
  return true;
}

void PulseBackend::stopOutput() {
  LoopLock guard(loop);
  on_pcm = nullptr;
  on_error = nullptr;
}

bool PulseBackend::startMicDemand(MicDemandCallback callback) {
  LoopLock guard(loop);
  if (!config.enable_mic) return false;
  on_demand = std::move(callback);
  if (ctx && link == Link::ready && !mic && currentCaps().microphone) openMic();
  return true;
}

void PulseBackend::stopMicDemand() {
  LoopLock guard(loop);
  on_demand = nullptr;
  closeMic();
  stopWatcher();
}

bool PulseBackend::writeMicPcm(const int16_t* mono, size_t frames) {
  LoopLock guard(loop);
  if (!mic || pa_stream_get_state(mic) != PA_STREAM_READY) return false;
  if (!mono || frames == 0) return true;
  return pa_stream_write(mic, mono, frames * sizeof(int16_t), nullptr, 0, PA_SEEK_RELATIVE) == 0;
}

void PulseBackend::flushMic() {
  LoopLock guard(loop);
  if (!mic || pa_stream_get_state(mic) != PA_STREAM_READY) return;
  submit(pa_stream_flush(mic, nullptr, nullptr));
}

void PulseBackend::openConnection() {
  if (link == Link::closing) return;
  link = Link::connecting;
  connectContext();
}

void PulseBackend::connectContext() {
  pa_proplist* properties = pa_proplist_new();
  if (properties) pa_proplist_sets(properties, PA_PROP_APPLICATION_NAME, "screen-relay");
  ctx = pa_context_new_with_proplist(pa_threaded_mainloop_get_api(loop), "screen-relay", properties);
  if (properties) pa_proplist_free(properties);
  if (!ctx) {
    if (link != Link::closing) connectFailed("cannot create a PulseAudio context");
    return;
  }
  pa_context* context = ctx;
  pa_context_set_state_callback(context, &PulseBackend::onContextState, this);
  if (pa_context_connect(context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) >= 0 || ctx != context) return;
  std::string reason;
  if (link != Link::closing) reason = contextError(context);
  dropContext(false);
  if (link != Link::closing) connectFailed("cannot connect to the PulseAudio server: " + reason);
}

void PulseBackend::dropContext(bool disconnect) {
  if (!ctx) return;
  pa_context_set_state_callback(ctx, nullptr, nullptr);
  if (disconnect) pa_context_disconnect(ctx);
  pa_context_unref(ctx);
  ctx = nullptr;
}

void PulseBackend::becomeReady() {
  if (link == Link::ready || link == Link::closing) return;
  link = Link::ready;
  startResolution();
}

void PulseBackend::loseConnection() {
  if (link == Link::closing) return;
  const std::string reason = ctx ? contextError(ctx) : "the PulseAudio connection was lost";
  cancelTimer(capture_retry);
  closeCapture();
  closeMic();
  if (ctx) pa_context_set_subscribe_callback(ctx, nullptr, nullptr);
  dropContext();
  reconciler.disconnected();
  publishDemand();
  modules.clear();
  AudioCapabilities next = currentCaps();
  next.output = false;
  next.microphone = false;
  next.mic_demand = false;
  publishCaps(next);
  link = Link::retrying;
  if (!failStartup(reason)) scheduleRetry();
}

void PulseBackend::connectFailed(const std::string& reason) {
  logLine(reason);
  if (!failStartup(reason)) scheduleRetry();
}

bool PulseBackend::failStartup(const std::string& reason) {
  if (!startup) return false;
  startup->outcome = Boot::failed;
  startup->reason = reason;
  pa_threaded_mainloop_signal(loop, 0);
  return true;
}

pa_time_event* PulseBackend::armTimer(pa_usec_t usec, pa_time_event_cb_t callback) {
  pa_mainloop_api* api = pa_threaded_mainloop_get_api(loop);
  struct timeval when;
  pa_gettimeofday(&when);
  pa_timeval_add(&when, usec);
  return api->time_new(api, &when, callback, this);
}

void PulseBackend::cancelTimer(pa_time_event*& timer) {
  if (!timer) return;
  pa_threaded_mainloop_get_api(loop)->time_free(timer);
  timer = nullptr;
}

void PulseBackend::scheduleRetry() {
  if (retry || link == Link::closing) return;
  retry = armTimer(reconnect_delay_usec, &PulseBackend::onRetryTimer);
  if (!retry) logLine("cannot schedule a PulseAudio reconnect");
}

void PulseBackend::scheduleCaptureRetry() {
  if (capture_retry || link == Link::closing) return;
  capture_retry = armTimer(reconnect_delay_usec, &PulseBackend::onCaptureRetry);
  if (!capture_retry) logLine("cannot schedule a desktop audio capture retry");
}

void PulseBackend::shutdown() {
  link = Link::closing;
  cancelTimer(deadline);
  cancelTimer(retry);
  cancelTimer(capture_retry);
  closeCapture();
  closeMic();
  if (ctx) pa_context_set_subscribe_callback(ctx, nullptr, nullptr);
  ShutdownWait wait{this};
  shutdown_wait = &wait;
  wait.expires_us = nowMicros() + shutdown_timeout_usec;
  shutdown_deadline = armTimer(shutdown_timeout_usec, &PulseBackend::onShutdownTimeout);
  if (attached_modules == AttachedModules::owned && (!ctx || pa_context_get_state(ctx) != PA_CONTEXT_READY)) {
    dropContext();
    connectContext();
    reclaimShutdownModules();
  } else if (attached_modules == AttachedModules::owned && modules.empty()) {
    reclaimShutdownModules();
  }
  unloadModules();
  cancelTimer(shutdown_deadline);
  shutdown_wait = nullptr;
  attached_modules = AttachedModules::none;
  dropContext();
  reconciler.disconnected();
}

void PulseBackend::startResolution() {
  scan = SinkScan{};
  mic_index = PA_INVALID_INDEX;
  capture_source.clear();
  if (!config.attached_display) {
    if (!submit(pa_context_get_sink_info_list(ctx, &PulseBackend::onSinkLine, this))) {
      resolutionFailed("cannot list the PulseAudio sinks");
    }
    return;
  }
  capture_source = "@DEFAULT_MONITOR@";
  if (!config.enable_mic) {
    finishResolution();
  } else if (!submit(pa_context_get_module_info_list(ctx, &PulseBackend::onModuleLine, this))) {
    micUnavailable("cannot list the PulseAudio modules");
  }
}

void PulseBackend::onSinkLine(pa_context*, const pa_sink_info* info, int eol, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  if (eol == 0) {
    if (!info || !info->name) return;
    if (std::strcmp(info->name, speaker_sink) == 0) {
      backend->scan.speaker = true;
      if (info->monitor_source_name) backend->scan.monitor = info->monitor_source_name;
    } else if (std::strcmp(info->name, mic_sink) == 0) {
      backend->scan.mic_sink = true;
    }
    return;
  }
  if (backend->link != Link::ready) return;
  if (!backend->scan.speaker || backend->scan.monitor.empty()) {
    backend->resolutionFailed(std::string("the ") + speaker_sink + " sink is not available");
    return;
  }
  backend->capture_source = backend->scan.monitor;
  if (!backend->config.enable_mic || !backend->scan.mic_sink) {
    backend->finishResolution();
    return;
  }
  backend->lookupMic<MicLookup::managed>();
}

void PulseBackend::claimModule(const pa_module_info* info) {
  if (!info || !info->name || !info->argument) return;
  if ((std::strcmp(info->name, null_sink_module) == 0 && mic_sink_parameters == info->argument) ||
      (std::strcmp(info->name, remap_source_module) == 0 && mic_source_parameters == info->argument)) {
    modules.push_back(info->index);
    attached_modules = AttachedModules::owned;
  }
}

void PulseBackend::onModuleLine(pa_context*, const pa_module_info* info, int eol, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  if (eol == 0) {
    backend->claimModule(info);
    return;
  }
  if (backend->link != Link::ready) return;
  if (eol < 0) {
    backend->micUnavailable("cannot list the PulseAudio modules");
    return;
  }
  backend->lookupMic<MicLookup::attached>();
}

template <PulseBackend::MicLookup next>
void PulseBackend::lookupMic() {
  if (submit(pa_context_get_source_info_by_name(ctx, mic_source, &PulseBackend::onMicSource<next>, this))) return;
  const char* reason = "cannot query the relay microphone source";
  if constexpr (next == MicLookup::managed) {
    resolutionFailed(reason);
  } else {
    micUnavailable(reason);
  }
}

template <PulseBackend::MicLookup next>
void PulseBackend::onMicSource(pa_context*, const pa_source_info* info, int eol, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  if (eol == 0) {
    if (info) backend->mic_index = info->index;
    return;
  }
  if (backend->link != Link::ready) return;
  if constexpr (next == MicLookup::remapped) {
    if (backend->mic_index == PA_INVALID_INDEX) {
      backend->micUnavailable("the relay microphone source did not appear");
    } else {
      backend->finishResolution();
    }
  } else if (backend->mic_index != PA_INVALID_INDEX) {
    backend->checkMicSink();
  } else if constexpr (next == MicLookup::attached) {
    backend->loadAttachedModules();
  } else {
    backend->finishResolution();
  }
}

void PulseBackend::loadAttachedModules() {
  if (!submit(pa_context_load_module(ctx, null_sink_module, mic_sink_parameters.c_str(),
                                     &PulseBackend::onNullSinkLoaded, this))) {
    micUnavailable("cannot load the relay microphone sink");
  }
}

void PulseBackend::onNullSinkLoaded(pa_context*, uint32_t index, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  if (backend->link != Link::ready) return;
  if (index == PA_INVALID_INDEX) {
    backend->micUnavailable("cannot load the relay microphone sink");
    return;
  }
  backend->modules.push_back(index);
  backend->attached_modules = AttachedModules::owned;
  if (!submit(pa_context_load_module(backend->ctx, remap_source_module, backend->mic_source_parameters.c_str(),
                                     &PulseBackend::onRemapSourceLoaded, backend))) {
    backend->unloadModule(index);
    backend->micUnavailable("cannot load the relay microphone source");
  }
}

void PulseBackend::onRemapSourceLoaded(pa_context*, uint32_t index, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  if (backend->link != Link::ready) return;
  if (index == PA_INVALID_INDEX) {
    if (!backend->modules.empty()) backend->unloadModule(backend->modules.back());
    backend->micUnavailable("cannot load the relay microphone source");
    return;
  }
  backend->modules.push_back(index);
  backend->attached_modules = AttachedModules::owned;
  backend->lookupMic<MicLookup::remapped>();
}

void PulseBackend::checkMicSink() {
  scan.mic_sink = false;
  if (!submit(pa_context_get_sink_info_by_name(ctx, mic_sink, &PulseBackend::onMicSinkLine, this))) {
    mic_index = PA_INVALID_INDEX;
    finishResolution();
  }
}

void PulseBackend::onMicSinkLine(pa_context*, const pa_sink_info* info, int eol, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  if (eol == 0) {
    if (info) backend->scan.mic_sink = true;
    return;
  }
  if (backend->link != Link::ready) return;
  if (!backend->scan.mic_sink) backend->mic_index = PA_INVALID_INDEX;
  backend->finishResolution();
}

void PulseBackend::finishResolution() {
  scan = SinkScan{};
  AudioCapabilities next;
  next.output = config.enable_output && !capture_source.empty();
  next.microphone = config.enable_mic && mic_index != PA_INVALID_INDEX;
  next.mic_demand = next.microphone;
  next.loopback_mix = config.attached_display;
  next.sample_rate = sample_rate;
  publishCaps(next);
  if (startup) {
    startup->outcome = Boot::resolved;
    pa_threaded_mainloop_signal(loop, 0);
  }
  if (next.output && !capture) openCapture();
  if (on_demand && next.microphone && !mic) openMic();
}

void PulseBackend::resolutionFailed(const std::string& reason) {
  scan = SinkScan{};
  mic_index = PA_INVALID_INDEX;
  capture_source.clear();
  AudioCapabilities next;
  next.loopback_mix = config.attached_display;
  next.sample_rate = sample_rate;
  publishCaps(next);
  logLine(reason);
  if (failStartup(reason)) return;
  closeCapture();
  closeMic();
  stopWatcher();
}

void PulseBackend::micUnavailable(const std::string& reason) {
  logLine(reason);
  mic_index = PA_INVALID_INDEX;
  finishResolution();
}

void PulseBackend::micFailed(const std::string& reason) {
  logLine(reason);
  closeMic();
  stopWatcher();
  AudioCapabilities next = currentCaps();
  next.microphone = false;
  next.mic_demand = false;
  publishCaps(next);
}

void PulseBackend::unloadModule(uint32_t module) {
  const auto at = std::find(modules.begin(), modules.end(), module);
  if (at != modules.end()) modules.erase(at);
  if (!ctx || pa_context_get_state(ctx) != PA_CONTEXT_READY) return;
  submit(pa_context_unload_module(ctx, module, nullptr, nullptr));
}

void PulseBackend::unloadModules() {
  if (!ctx || pa_context_get_state(ctx) != PA_CONTEXT_READY) {
    modules.clear();
    return;
  }
  UnloadWait wait{this};
  unload_wait = &wait;
  for (uint32_t module : modules) {
    if (wait.step != UnloadWait::Step::waiting || shutdownExpired()) break;
    if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx))) break;
    pa_operation* operation = pa_context_unload_module(ctx, module, &PulseBackend::onModuleUnloaded, &wait);
    if (!operation) continue;
    pa_operation_set_state_callback(operation, &PulseBackend::onModuleUnloadState, &wait);
    awaitOperation(operation, [&] { return wait.step == UnloadWait::Step::waiting && !shutdownExpired(); });
    if (wait.step == UnloadWait::Step::done) wait.step = UnloadWait::Step::waiting;
  }
  unload_wait = nullptr;
  modules.clear();
}

void PulseBackend::reclaimShutdownModules() {
  if (!ctx) return;
  while (!shutdownExpired() && pa_context_get_state(ctx) != PA_CONTEXT_READY &&
         pa_context_get_state(ctx) != PA_CONTEXT_FAILED && pa_context_get_state(ctx) != PA_CONTEXT_TERMINATED) {
    pa_threaded_mainloop_wait(loop);
  }
  if (!ctx || shutdownExpired() || pa_context_get_state(ctx) != PA_CONTEXT_READY) return;
  modules.clear();
  ModuleScan scan{this};
  pa_operation* operation = pa_context_get_module_info_list(ctx, &PulseBackend::onShutdownModuleLine, &scan);
  if (!operation) return;
  awaitOperation(operation, [&] { return !shutdownExpired() && scan.status == ModuleScan::Status::scanning; });
}

template <typename Pending>
void PulseBackend::awaitOperation(pa_operation* operation, Pending pending) {
  while (pending() && pa_operation_get_state(operation) == PA_OPERATION_RUNNING &&
         PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx))) {
    pa_threaded_mainloop_wait(loop);
  }
  if (pa_operation_get_state(operation) == PA_OPERATION_RUNNING) {
    pa_operation_set_state_callback(operation, nullptr, nullptr);
    pa_operation_cancel(operation);
  }
  pa_operation_unref(operation);
}

bool PulseBackend::shutdownExpired() const {
  if (!shutdown_wait) return false;
  if (shutdown_wait->phase == ShutdownWait::Phase::expired) return true;
  return nowMicros() >= shutdown_wait->expires_us;
}

void PulseBackend::onModuleUnloaded(pa_context*, int, void* userdata) {
  auto* waiting = static_cast<UnloadWait*>(userdata);
  waiting->step = UnloadWait::Step::done;
  pa_threaded_mainloop_signal(waiting->backend->loop, 0);
}

void PulseBackend::onModuleUnloadState(pa_operation*, void* userdata) {
  auto* waiting = static_cast<UnloadWait*>(userdata);
  pa_threaded_mainloop_signal(waiting->backend->loop, 0);
}

void PulseBackend::onShutdownTimeout(pa_mainloop_api*, pa_time_event*, const struct timeval*, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  backend->cancelTimer(backend->shutdown_deadline);
  if (backend->shutdown_wait) backend->shutdown_wait->phase = ShutdownWait::Phase::expired;
  pa_threaded_mainloop_signal(backend->loop, 0);
}

void PulseBackend::onShutdownModuleLine(pa_context*, const pa_module_info* info, int eol, void* userdata) {
  auto* scan = static_cast<ModuleScan*>(userdata);
  if (eol == 0) {
    scan->backend->claimModule(info);
    return;
  }
  scan->status = eol < 0 ? ModuleScan::Status::failed : ModuleScan::Status::complete;
  pa_threaded_mainloop_signal(scan->backend->loop, 0);
}

void PulseBackend::openCapture() {
  capture = pa_stream_new(ctx, "screen-relay desktop audio", &capture_format, nullptr);
  if (!capture) {
    captureFailed("cannot create the desktop audio capture stream");
    return;
  }
  pa_stream_set_state_callback(capture, &PulseBackend::onCaptureStateChanged, this);
  pa_stream_set_read_callback(capture, &PulseBackend::onCaptureReadable, this);
  pa_buffer_attr attributes{};
  attributes.maxlength = static_cast<uint32_t>(-1);
  attributes.fragsize = static_cast<uint32_t>(pa_usec_to_bytes(capture_fragment_usec, &capture_format));
  if (pa_stream_connect_record(capture, capture_source.c_str(), &attributes,
                               static_cast<pa_stream_flags_t>(PA_STREAM_ADJUST_LATENCY | PA_STREAM_DONT_MOVE)) < 0) {
    captureFailed(std::string("cannot record desktop audio: ") + contextError(ctx));
  }
}

void PulseBackend::captureFailed(const std::string& reason) {
  closeCapture();
  AudioCapabilities next = currentCaps();
  next.output = false;
  publishCaps(next);
  logLine(reason);
  if (link == Link::ready && ctx && pa_context_get_state(ctx) == PA_CONTEXT_READY) scheduleCaptureRetry();
}

void PulseBackend::closeCapture() {
  if (!capture) return;
  pa_stream* stream = capture;
  capture = nullptr;
  pa_stream_set_read_callback(stream, nullptr, nullptr);
  pa_stream_set_state_callback(stream, nullptr, nullptr);
  pa_stream_disconnect(stream);
  pa_stream_unref(stream);
}

void PulseBackend::onCaptureReadable(pa_stream*, size_t, void* userdata) {
  static_cast<PulseBackend*>(userdata)->readCapture();
}

void PulseBackend::readCapture() {
  for (;;) {
    if (!capture) return;
    pa_stream* stream = capture;
    const void* data = nullptr;
    size_t bytes = 0;
    if (pa_stream_peek(stream, &data, &bytes) < 0) {
      captureFailed(std::string("cannot read desktop audio: ") + contextError(ctx));
      return;
    }
    if (bytes == 0) return;
    const AudioOutputCallback callback = on_pcm;
    if (data && callback) callback(static_cast<const int16_t*>(data), bytes / 4, nowMicros());
    if (capture != stream) return;
    pa_stream_drop(stream);
  }
}

void PulseBackend::onCaptureStateChanged(pa_stream* stream, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  if (backend->capture != stream || backend->link != Link::ready) return;
  switch (pa_stream_get_state(stream)) {
    case PA_STREAM_READY: {
      AudioCapabilities next = backend->currentCaps();
      next.output = backend->config.enable_output;
      backend->publishCaps(next);
      break;
    }
    case PA_STREAM_FAILED:
      backend->captureFailed(std::string("desktop audio capture stopped: ") + contextError(backend->ctx));
      break;
    default:
      break;
  }
}

void PulseBackend::openMic() {
  mic = pa_stream_new(ctx, "screen-relay microphone", &mic_format, nullptr);
  if (!mic) {
    micFailed("cannot create the microphone playback stream");
    return;
  }
  pa_stream_set_state_callback(mic, &PulseBackend::onMicStateChanged, this);
  pa_buffer_attr attributes{};
  attributes.maxlength = static_cast<uint32_t>(pa_usec_to_bytes(mic_ceiling_usec, &mic_format));
  attributes.tlength = static_cast<uint32_t>(pa_usec_to_bytes(mic_target_usec, &mic_format));
  attributes.prebuf = static_cast<uint32_t>(pa_usec_to_bytes(mic_prebuffer_usec, &mic_format));
  attributes.minreq = static_cast<uint32_t>(pa_usec_to_bytes(mic_minimum_usec, &mic_format));
  attributes.fragsize = static_cast<uint32_t>(-1);
  if (pa_stream_connect_playback(mic, mic_sink, &attributes,
                                 static_cast<pa_stream_flags_t>(PA_STREAM_ADJUST_LATENCY | PA_STREAM_DONT_MOVE), nullptr,
                                 nullptr) < 0) {
    micFailed(std::string("cannot open the microphone stream: ") + contextError(ctx));
    return;
  }
  startWatcher();
}

void PulseBackend::closeMic() {
  if (!mic) return;
  pa_stream* stream = mic;
  mic = nullptr;
  pa_stream_set_state_callback(stream, nullptr, nullptr);
  pa_stream_disconnect(stream);
  pa_stream_unref(stream);
}

void PulseBackend::onMicStateChanged(pa_stream* stream, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  if (backend->mic != stream || backend->link != Link::ready) return;
  if (pa_stream_get_state(stream) != PA_STREAM_FAILED) return;
  backend->micFailed(std::string("the microphone stream stopped: ") + contextError(backend->ctx));
}

void PulseBackend::startWatcher() {
  reconciler.connected(mic_index);
  publishDemand();
  pa_context_set_subscribe_callback(ctx, &PulseBackend::onSubscribeEvent, this);
  if (!submit(pa_context_subscribe(ctx, PA_SUBSCRIPTION_MASK_SOURCE_OUTPUT, &PulseBackend::onSubscribed, this))) {
    logLine("cannot subscribe to PulseAudio source output events");
    stopWatcher();
  }
}

void PulseBackend::stopWatcher() {
  if (ctx && pa_context_get_state(ctx) == PA_CONTEXT_READY) {
    pa_context_set_subscribe_callback(ctx, nullptr, nullptr);
    submit(pa_context_subscribe(ctx, PA_SUBSCRIPTION_MASK_NULL, nullptr, nullptr));
  }
  reconciler.disconnected();
  publishDemand();
}

void PulseBackend::onSubscribed(pa_context* context, int success, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  if (!success) {
    logLine(std::string("cannot watch microphone demand: ") + contextError(context));
    backend->stopWatcher();
    return;
  }
  backend->reconciler.subscribed();
  backend->publishDemand();
  if (!submit(pa_context_get_source_output_info_list(context, &PulseBackend::onOutputListed, backend))) {
    backend->handleListed(nullptr, -1);
  }
}

void PulseBackend::onOutputListed(pa_context*, const pa_source_output_info* info, int eol, void* userdata) {
  static_cast<PulseBackend*>(userdata)->handleListed(info, eol);
}

void PulseBackend::handleListed(const pa_source_output_info* info, int eol) {
  if (eol == 0) {
    if (!info) return;
    reconciler.listed(convert(*info));
    publishDemand();
    return;
  }
  if (eol < 0) logLine("cannot list the PulseAudio source outputs");
  const std::vector<uint32_t> indices = reconciler.listDone();
  publishDemand();
  for (uint32_t index : indices) fetchOutput(index);
}

void PulseBackend::onSubscribeEvent(pa_context*, pa_subscription_event_type_t type, uint32_t index, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  if ((static_cast<int>(type) & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) != PA_SUBSCRIPTION_EVENT_SOURCE_OUTPUT) return;
  StreamEvent kind = StreamEvent::changed;
  switch (static_cast<int>(type) & PA_SUBSCRIPTION_EVENT_TYPE_MASK) {
    case PA_SUBSCRIPTION_EVENT_NEW:
      kind = StreamEvent::added;
      break;
    case PA_SUBSCRIPTION_EVENT_CHANGE:
      kind = StreamEvent::changed;
      break;
    case PA_SUBSCRIPTION_EVENT_REMOVE:
      kind = StreamEvent::removed;
      break;
    default:
      return;
  }
  const std::vector<uint32_t> indices = backend->reconciler.event(kind, index);
  backend->publishDemand();
  for (uint32_t fetch : indices) backend->fetchOutput(fetch);
}

void PulseBackend::fetchOutput(uint32_t index) {
  auto* request = new (std::nothrow) OutputRequest{this, index};
  if (!request) {
    logLine("cannot track a PulseAudio source output");
    return;
  }
  if (!submit(pa_context_get_source_output_info(ctx, index, &PulseBackend::onOutputFetched, request))) {
    delete request;
    logLine("cannot query a PulseAudio source output");
  }
}

void PulseBackend::onOutputFetched(pa_context*, const pa_source_output_info* info, int eol, void* userdata) {
  auto* request = static_cast<OutputRequest*>(userdata);
  PulseBackend* backend = request->backend;
  if (eol == 0) {
    if (info) {
      backend->reconciler.fetched(backend->convert(*info));
      backend->publishDemand();
    }
    return;
  }
  if (eol < 0) {
    backend->reconciler.missing(request->index);
    backend->publishDemand();
  }
  delete request;
}

void PulseBackend::publishDemand() {
  const bool demanded = reconciler.demanded();
  if (demanded == demand_delivered) return;
  demand_delivered = demanded;
  const MicDemandCallback callback = on_demand;
  if (callback) callback(demanded);
}

SourceOutput PulseBackend::convert(const pa_source_output_info& info) const {
  SourceOutput stream;
  stream.index = info.index;
  stream.source = info.source;
  stream.corked = info.corked != 0;
  stream.level_meter = info.resample_method && std::strcmp(info.resample_method, "peaks") == 0;
  if (!stream.level_meter && info.proplist) {
    const char* monitor = pa_proplist_gets(info.proplist, "stream.monitor");
    stream.level_meter = monitor && std::strcmp(monitor, "true") == 0;
  }
  stream.internal = info.client == PA_INVALID_INDEX || (ctx && info.client == pa_context_get_index(ctx));
  return stream;
}

void PulseBackend::onContextState(pa_context* context, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  if (backend->ctx != context) return;
  if (backend->link == Link::closing) {
    pa_threaded_mainloop_signal(backend->loop, 0);
    return;
  }
  switch (pa_context_get_state(context)) {
    case PA_CONTEXT_READY:
      backend->becomeReady();
      break;
    case PA_CONTEXT_FAILED:
    case PA_CONTEXT_TERMINATED:
      backend->loseConnection();
      break;
    default:
      break;
  }
}

void PulseBackend::onStartupTimeout(pa_mainloop_api*, pa_time_event*, const struct timeval*, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  backend->cancelTimer(backend->deadline);
  if (backend->startup && backend->startup->outcome == Boot::waiting) backend->startup->outcome = Boot::expired;
  pa_threaded_mainloop_signal(backend->loop, 0);
}

void PulseBackend::onRetryTimer(pa_mainloop_api*, pa_time_event*, const struct timeval*, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  backend->cancelTimer(backend->retry);
  backend->openConnection();
}

void PulseBackend::onCaptureRetry(pa_mainloop_api*, pa_time_event*, const struct timeval*, void* userdata) {
  auto* backend = static_cast<PulseBackend*>(userdata);
  backend->cancelTimer(backend->capture_retry);
  if (backend->link != Link::ready || !backend->ctx || pa_context_get_state(backend->ctx) != PA_CONTEXT_READY) return;
  if (backend->capture || backend->capture_source.empty()) return;
  backend->openCapture();
}

}

std::unique_ptr<AudioBackend> makeAudioBackend(const AudioBackendConfig& config) {
  return std::make_unique<PulseBackend>(config);
}

}
