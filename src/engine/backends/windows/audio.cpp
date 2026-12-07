#include "backends/windows/audio.hpp"
#include "backends/windows/mix-converter.hpp"
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <windows.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace relay {
namespace windows {
namespace {
using Microsoft::WRL::ComPtr;

constexpr REFERENCE_TIME buffer_duration = 200 * 10000;
constexpr GUID ieee_float_subformat{0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
constexpr GUID pcm_subformat{0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

/// Signals the capture worker when the session's default playback device changes, without blocking the caller.
class DeviceEvents final : public IMMNotificationClient {
 public:
  explicit DeviceEvents(HANDLE reopen) : reopen_(reopen) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** object) override {
    if (!object) return E_POINTER;
    if (IsEqualIID(id, __uuidof(IUnknown)) || IsEqualIID(id, __uuidof(IMMNotificationClient))) {
      *object = static_cast<IMMNotificationClient*>(this);
      AddRef();
      return S_OK;
    }
    *object = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(++references_); }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG remaining = ULONG(--references_);
    if (!remaining) delete this;
    return remaining;
  }
  HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
    if (flow == eRender && role == eConsole) SetEvent(reopen_);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

 private:
  ~DeviceEvents() = default;
  std::atomic<ULONG> references_{1};
  HANDLE reopen_;
};

/// Describes a WASAPI mix format for the converter and rejects layouts relay cannot resample.
MixFormat mixConverterFormat(const WAVEFORMATEX& mix) {
  MixFormat format{};
  format.rate = mix.nSamplesPerSec;
  format.channels = mix.nChannels;
  WORD tag = mix.wFormatTag;
  if (tag == WAVE_FORMAT_EXTENSIBLE) {
    const auto* extensible = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(&mix);
    format.channel_mask = extensible->dwChannelMask;
    if (IsEqualGUID(extensible->SubFormat, ieee_float_subformat)) tag = WAVE_FORMAT_IEEE_FLOAT;
    else if (IsEqualGUID(extensible->SubFormat, pcm_subformat)) tag = WAVE_FORMAT_PCM;
  }
  if (tag == WAVE_FORMAT_IEEE_FLOAT && mix.wBitsPerSample == 32) {
    format.sample = MixSample::f32;
  } else if (tag == WAVE_FORMAT_PCM && mix.wBitsPerSample == 16) {
    format.sample = MixSample::s16;
  } else if (tag == WAVE_FORMAT_PCM && mix.wBitsPerSample == 32) {
    format.sample = MixSample::s32;
  } else {
    throw std::runtime_error("the playback device uses an unsupported mix format");
  }
  return format;
}

/// Captures the default playback device on its own COM thread so a device change never touches video capture.
class WasapiLoopback final : public AudioBackend {
 public:
  explicit WasapiLoopback(const AudioBackendConfig& config) : config_(config) {}
  ~WasapiLoopback() override { stopOutput(); }
  AudioCapabilities capabilities() const override {
    AudioCapabilities capabilities;
    capabilities.output = config_.enable_output;
    capabilities.loopback_mix = true;
    capabilities.sample_rate = 48000;
    return capabilities;
  }
  bool startOutput(AudioOutputCallback on_pcm, AudioErrorCallback on_error) override {
    if (!config_.enable_output || worker_.joinable()) return false;
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    reopen_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!stop_event_ || !reopen_event_) {
      closeEvents();
      return false;
    }
    on_pcm_ = std::move(on_pcm);
    on_error_ = std::move(on_error);
    worker_ = std::thread([this] { run(); });
    return true;
  }
  void stopOutput() override {
    if (stop_event_) SetEvent(stop_event_);
    if (worker_.joinable()) worker_.join();
    closeEvents();
  }
  bool startMicDemand(MicDemandCallback) override { return false; }
  void stopMicDemand() override {}
  bool writeMicPcm(const int16_t*, size_t) override { return false; }
  void flushMic() override {}

 private:
  enum class Endpoint { opening, streaming, waiting, stopping };

  void run() {
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(initialized)) {
      fail("Windows audio capture could not initialize COM");
      return;
    }
    DWORD task = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Audio", &task);
    ComPtr<IMMDeviceEnumerator> enumerator;
    const HRESULT created =
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                         reinterpret_cast<void**>(enumerator.GetAddressOf()));
    if (SUCCEEDED(created)) {
      serve(enumerator.Get());
    } else {
      fail("Windows audio capture could not reach the audio device enumerator");
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    CoUninitialize();
  }

  void serve(IMMDeviceEnumerator* enumerator) {
    ComPtr<DeviceEvents> events;
    events.Attach(new DeviceEvents(reopen_event_));
    if (FAILED(enumerator->RegisterEndpointNotificationCallback(events.Get()))) events.Reset();
    Endpoint state = Endpoint::opening;
    while (state != Endpoint::stopping) {
      if (state == Endpoint::opening) state = openEndpoint(enumerator);
      else if (state == Endpoint::streaming) state = stream();
      else state = waitForEndpoint();
    }
    releaseStream();
    if (events) enumerator->UnregisterEndpointNotificationCallback(events.Get());
  }

  Endpoint openEndpoint(IMMDeviceEnumerator* enumerator) {
    releaseStream();
    ComPtr<IMMDevice> device;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf())) || !device) {
      std::fprintf(stderr, "audio: no default playback device; waiting for one\n");
      return Endpoint::waiting;
    }
    if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                reinterpret_cast<void**>(client_.GetAddressOf())))) {
      std::fprintf(stderr, "audio: the playback device did not provide an audio client; waiting\n");
      return Endpoint::waiting;
    }
    WAVEFORMATEX* mix = nullptr;
    const HRESULT mixed = client_->GetMixFormat(&mix);
    if (FAILED(mixed) || !mix) {
      if (mix) CoTaskMemFree(mix);
      std::fprintf(stderr, "audio: the playback device reported no mix format; waiting\n");
      return Endpoint::waiting;
    }
    try {
      converter_ = std::make_unique<MixConverter>(mixConverterFormat(*mix));
    } catch (const std::exception& error) {
      CoTaskMemFree(mix);
      return wait(error.what());
    }
    const HRESULT started = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK,
                                                buffer_duration, 0, mix, nullptr);
    CoTaskMemFree(mix);
    if (FAILED(started)) {
      return wait("loopback initialization failed", started);
    }
    if (FAILED(client_->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(capture_.GetAddressOf())))) {
      return wait("the playback device did not provide a capture client");
    }
    if (FAILED(client_->Start())) {
      return wait("starting the loopback stream failed");
    }
    return Endpoint::streaming;
  }

  Endpoint stream() {
    const HANDLE events[] = {stop_event_, reopen_event_};
    const DWORD signaled = WaitForMultipleObjects(2, events, FALSE, 10);
    if (signaled == WAIT_OBJECT_0) return Endpoint::stopping;
    if (signaled == WAIT_OBJECT_0 + 1) return reopen();
    if (signaled == WAIT_FAILED) return fault(signaled);
    try {
      UINT32 available = 0;
      HRESULT next = capture_->GetNextPacketSize(&available);
      while (SUCCEEDED(next) && available) {
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        const HRESULT got = capture_->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
        if (FAILED(got)) return failed(got);
        const std::vector<int16_t>& pcm =
            (flags & AUDCLNT_BUFFERFLAGS_SILENT) ? converter_->silence(frames) : converter_->convert(data, frames);
        if (!pcm.empty() && on_pcm_) on_pcm_(pcm.data(), pcm.size() / 2, captureMicros());
        const HRESULT released = capture_->ReleaseBuffer(frames);
        if (FAILED(released)) return failed(released);
        next = capture_->GetNextPacketSize(&available);
      }
      if (FAILED(next)) return failed(next);
    } catch (const std::exception& error) {
      return wait(error.what());
    }
    return Endpoint::streaming;
  }

  Endpoint waitForEndpoint() {
    const HANDLE events[] = {stop_event_, reopen_event_};
    const DWORD signaled = WaitForMultipleObjects(2, events, FALSE, 1000);
    return signaled == WAIT_OBJECT_0 ? Endpoint::stopping : Endpoint::opening;
  }

  Endpoint reopen() {
    releaseStream();
    return Endpoint::opening;
  }

  /// Reopens at once when the device went away, and otherwise backs off before reopening.
  Endpoint failed(HRESULT result) {
    return result == AUDCLNT_E_DEVICE_INVALIDATED ? reopen() : fault(result);
  }

  Endpoint fault(HRESULT result) {
    return wait("reading the playback stream failed", result);
  }

  Endpoint wait(const char* why, HRESULT result) {
    char reason[128];
    std::snprintf(reason, sizeof(reason), "%s (0x%08lx)", why, long(result));
    return wait(reason);
  }

  Endpoint wait(const char* why) {
    std::fprintf(stderr, "audio: %s; waiting\n", why);
    releaseStream();
    return Endpoint::waiting;
  }

  void releaseStream() {
    if (client_) client_->Stop();
    capture_.Reset();
    client_.Reset();
    converter_.reset();
  }

  void fail(const char* message) {
    if (on_error_) on_error_(message);
  }

  void closeEvents() {
    if (stop_event_) CloseHandle(stop_event_);
    if (reopen_event_) CloseHandle(reopen_event_);
    stop_event_ = nullptr;
    reopen_event_ = nullptr;
  }

  static uint64_t captureMicros() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
  }

  AudioBackendConfig config_;
  AudioOutputCallback on_pcm_;
  AudioErrorCallback on_error_;
  HANDLE stop_event_ = nullptr;
  HANDLE reopen_event_ = nullptr;
  std::thread worker_;
  ComPtr<IAudioClient> client_;
  ComPtr<IAudioCaptureClient> capture_;
  std::unique_ptr<MixConverter> converter_;
};
}

std::unique_ptr<AudioBackend> makeAudioBackend(const AudioBackendConfig& config) {
  return std::make_unique<WasapiLoopback>(config);
}
}
}
