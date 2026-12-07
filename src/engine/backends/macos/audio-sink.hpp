#pragma once
#include "core/audio-source.hpp"
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>

namespace relay::macos {
/// Hands desktop audio to one consumer and lets it detach only after every in-flight callback on other threads has returned.
class AudioSink {
 public:
  /// Installs the audio and error callbacks that later deliveries use, replacing any previous pair.
  void attach(AudioOutputCallback pcm, AudioErrorCallback error) {
    std::lock_guard<std::mutex> lock(mutex);
    pcm_callback = std::move(pcm);
    error_callback = std::move(error);
  }

  /// Clears both callbacks and waits for in-flight callbacks on other threads, never for the calling thread's own.
  void detach() {
    std::unique_lock<std::mutex> lock(mutex);
    pcm_callback = nullptr;
    error_callback = nullptr;
    const std::thread::id self = std::this_thread::get_id();
    idle.wait(lock, [&] { return active.size() == active.count(self); });
  }

  /// Delivers one block of interleaved stereo PCM, returning false when no audio callback is attached.
  bool deliver(const int16_t* pcm, size_t frames, uint64_t capture_us) {
    return invoke(pcm_callback, pcm, frames, capture_us);
  }

  /// Reports one audio failure, returning false when no error callback is attached.
  bool fail(const std::string& message) {
    return invoke(error_callback, message);
  }

 private:
  template <typename Callback, typename... Args>
  bool invoke(const Callback& attached, Args&&... args) {
    Callback callback;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!attached) return false;
      callback = attached;
      active.insert(std::this_thread::get_id());
    }
    const Active in_flight(*this);
    callback(std::forward<Args>(args)...);
    return true;
  }

  struct Active {
    explicit Active(AudioSink& owner) : sink(owner) {}
    ~Active() {
      std::lock_guard<std::mutex> lock(sink.mutex);
      const auto found = sink.active.find(std::this_thread::get_id());
      if (found != sink.active.end()) sink.active.erase(found);
      sink.idle.notify_all();
    }
    AudioSink& sink;
  };

  std::mutex mutex;
  std::condition_variable idle;
  AudioOutputCallback pcm_callback;
  AudioErrorCallback error_callback;
  std::multiset<std::thread::id> active;
};
}
