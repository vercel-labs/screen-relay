#pragma once

#include "core/audio-source.hpp"
#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <vector>

namespace relay::linux_audio {

/// The 48 kHz stereo null sink a managed session's apps play into.
inline constexpr const char* speaker_sink = "relay_speaker";
/// The mono null sink the engine writes the controller's microphone into.
inline constexpr const char* mic_sink = "relay_mic_sink";
/// The virtual microphone apps record from, remapped from the mic sink's monitor.
inline constexpr const char* mic_source = "relay_mic";

/// One recording stream (a PulseAudio source output) as the demand watcher sees it.
struct SourceOutput {
  uint32_t index = 0;
  uint32_t source = UINT32_MAX;
  bool corked = false;
  bool level_meter = false;
  bool internal = false;
};

/// Whether a recording stream is an external app actively recording from the virtual microphone.
inline bool demands(const SourceOutput& stream, uint32_t mic) {
  return stream.source == mic && !stream.corked && !stream.level_meter && !stream.internal;
}

/// Where the demand watcher is in its subscribe, snapshot, and watch cycle.
enum class WatchState { disconnected, subscribing, enumerating, watching };

/// The kind of a source-output subscription event.
enum class StreamEvent { added, changed, removed };

/// Tracks whether any external app records from the virtual microphone. It subscribes before it
/// snapshots, buffers events that arrive mid-snapshot, and tombstones removed indices so a late
/// reply cannot bring a closed stream back.
class MicDemandReconciler {
 public:
  WatchState state() const { return current; }

  /// Whether the watcher has a complete view and at least one stream demands the microphone.
  bool demanded() const {
    if (current != WatchState::watching) return false;
    return std::any_of(streams.begin(), streams.end(), [this](const auto& entry) { return demands(entry.second, mic); });
  }

  /// Starts a fresh cycle on a ready connection, forgetting everything from the previous one.
  void connected(uint32_t microphone) {
    reset();
    mic = microphone;
    current = WatchState::subscribing;
  }

  /// The subscription is live; the caller lists every source output next.
  void subscribed() {
    if (current == WatchState::subscribing) current = WatchState::enumerating;
  }

  /// Records one stream from the snapshot list unless it was removed while the list was in flight.
  void listed(const SourceOutput& stream) {
    if (current != WatchState::enumerating || tombstones.count(stream.index)) return;
    streams[stream.index] = stream;
  }

  /// Ends the snapshot and returns the indices that changed mid-snapshot, which the caller fetches.
  std::vector<uint32_t> listDone() {
    if (current != WatchState::enumerating) return {};
    current = WatchState::watching;
    tombstones.clear();
    std::vector<uint32_t> fetch(dirty.begin(), dirty.end());
    dirty.clear();
    for (uint32_t index : fetch) ++pending[index];
    return fetch;
  }

  /// Applies one subscription event and returns the indices whose details the caller fetches now.
  std::vector<uint32_t> event(StreamEvent kind, uint32_t index) {
    if (current == WatchState::disconnected) return {};
    if (kind == StreamEvent::removed) {
      streams.erase(index);
      dirty.erase(index);
      if (current != WatchState::watching || pending.count(index)) tombstones.insert(index);
      return {};
    }
    if (tombstones.count(index)) return {};
    if (current != WatchState::watching) {
      dirty.insert(index);
      return {};
    }
    ++pending[index];
    return {index};
  }

  /// Applies fetched details for one index, ignoring them when the stream was removed meanwhile.
  void fetched(const SourceOutput& stream) {
    if (settle(stream.index)) return;
    streams[stream.index] = stream;
  }

  /// The fetch for an index found no stream, so it is gone.
  void missing(uint32_t index) {
    settle(index);
    streams.erase(index);
  }

  /// The daemon connection ended; nothing demands the microphone until the next cycle completes.
  void disconnected() { reset(); }

 private:
  bool settle(uint32_t index) {
    if (current != WatchState::watching) return true;
    auto waiting = pending.find(index);
    if (waiting != pending.end() && --waiting->second == 0) pending.erase(waiting);
    if (!tombstones.count(index)) return false;
    if (!pending.count(index)) tombstones.erase(index);
    return true;
  }

  void reset() {
    current = WatchState::disconnected;
    mic = UINT32_MAX;
    streams.clear();
    pending.clear();
    tombstones.clear();
    dirty.clear();
  }

  WatchState current = WatchState::disconnected;
  uint32_t mic = UINT32_MAX;
  std::map<uint32_t, SourceOutput> streams;
  std::map<uint32_t, unsigned> pending;
  std::set<uint32_t> tombstones;
  std::set<uint32_t> dirty;
};

/// Opens the PulseAudio desktop-audio backend: the private session topology in managed sessions,
/// or the running server's default monitor plus an optional relay microphone when attached, and
/// throws std::runtime_error when no PulseAudio server is reachable. startOutput and startMicDemand
/// return false only when the config disables them, and deliver once the server returns.
std::unique_ptr<AudioBackend> makeAudioBackend(const AudioBackendConfig& config);

}
