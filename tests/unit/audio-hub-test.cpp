#include "core/audio.hpp"
#include "hub-fixtures.hpp"

#ifdef RELAY_AUDIO
#include <opus.h>
#endif

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using hub_test::FakeSource;
using hub_test::FakeSourceState;
using hub_test::nowUs;
using hub_test::waitPacket;

constexpr double two_pi = 6.283185307179586;

void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "audio-hub-test failed: %s\n", message);
    std::exit(1);
  }
}

std::vector<int16_t> tone(size_t frames) {
  std::vector<int16_t> pcm(frames * 2);
  for (size_t i = 0; i < frames; ++i) {
    const int16_t sample = int16_t(std::lround(8000.0 * std::sin(two_pi * 1000.0 * double(i) / 48000.0)));
    pcm[i * 2] = sample;
    pcm[i * 2 + 1] = sample;
  }
  return pcm;
}

std::vector<int16_t> silence(size_t frames) { return std::vector<int16_t>(frames * 2, 0); }

#ifdef RELAY_AUDIO
std::vector<int16_t> mono_tone(size_t frames) {
  std::vector<int16_t> pcm(frames);
  for (size_t i = 0; i < frames; ++i) {
    pcm[i] = int16_t(std::lround(8000.0 * std::sin(two_pi * 1000.0 * double(i) / 48000.0)));
  }
  return pcm;
}
#endif

std::vector<std::shared_ptr<const relay::AudioFrame>> feed(relay::AudioPipeline& pipeline,
                                                           const std::vector<int16_t>& pcm, uint64_t capture_us,
                                                           relay::AudioDemand demand) {
  return pipeline.feed(pcm.data(), pcm.size() / 2, capture_us, demand);
}

struct FakeAudioState {
  relay::AudioCapabilities caps;
  bool start_output_result = true;
  std::string start_output_error;
  relay::AudioOutputCallback on_pcm;
  relay::AudioErrorCallback on_error;
  relay::MicDemandCallback on_demand;
  std::atomic<int> start_outputs{0};
  std::atomic<int> stop_outputs{0};
  std::atomic<int> mic_starts{0};
  std::atomic<int> mic_stops{0};
  std::atomic<int> flushes{0};
  std::mutex mtx;
  std::vector<int16_t> mic_written;
};

class FakeAudioBackend final : public relay::AudioBackend {
 public:
  explicit FakeAudioBackend(std::shared_ptr<FakeAudioState> state) : state_(std::move(state)) {}
  relay::AudioCapabilities capabilities() const override { return state_->caps; }
  bool startOutput(relay::AudioOutputCallback on_pcm, relay::AudioErrorCallback on_error) override {
    ++state_->start_outputs;
    state_->on_pcm = std::move(on_pcm);
    state_->on_error = std::move(on_error);
    if (!state_->start_output_error.empty() && state_->on_error) state_->on_error(state_->start_output_error);
    return state_->start_output_result;
  }
  void stopOutput() override { ++state_->stop_outputs; }
  bool startMicDemand(relay::MicDemandCallback on_demand) override {
    ++state_->mic_starts;
    state_->on_demand = std::move(on_demand);
    return true;
  }
  void stopMicDemand() override { ++state_->mic_stops; }
  bool writeMicPcm(const int16_t* mono, size_t frames) override {
    std::lock_guard<std::mutex> lock(state_->mtx);
    state_->mic_written.insert(state_->mic_written.end(), mono, mono + frames);
    return true;
  }
  void flushMic() override { ++state_->flushes; }

 private:
  std::shared_ptr<FakeAudioState> state_;
};

struct TestHub {
  std::shared_ptr<FakeSourceState> source = std::make_shared<FakeSourceState>();
  std::shared_ptr<std::atomic<unsigned>> wakes = std::make_shared<std::atomic<unsigned>>(0);
  std::unique_ptr<relay::StreamHub> hub;

  TestHub()
      : hub(std::make_unique<relay::StreamHub>(
            relay::CaptureSettings{60, 1000000, 8000000, 40000000, "auto"},
            [s = source] { return std::make_unique<FakeSource>(s); }, [w = wakes] { ++*w; })) {}

  void start() {
    std::string error;
    require(hub->start(error), "stream hub start failed");
  }
};

void pipelineTests() {
  using namespace relay;

  {
    AudioPipeline pipeline;
#ifdef RELAY_AUDIO
    require(pipeline.available(), "libopus pipeline must be available when RELAY_AUDIO is defined");
#endif
    auto emitted = feed(pipeline, tone(300), 1000000, {true, false});
    require(emitted.empty(), "300 frames must not complete a 20 ms frame");
    emitted = feed(pipeline, tone(700), 1006250, {true, false});
    require(emitted.size() == 1, "300 plus 700 frames must yield one 20 ms frame");
    require(emitted.front()->capture_us == 1000000, "re-chunked frame must keep the first sample stamp");
  }

  {
    AudioPipeline pipeline;
    auto first = feed(pipeline, tone(960), 3000000, {true, false});
    require(first.size() == 1 && first.front()->capture_us == 3000000, "first frame must use its capture stamp");
    auto second = feed(pipeline, tone(960), 3020000, {true, false});
    require(second.size() == 1 && second.front()->capture_us == 3020000,
            "contiguous chunk must keep the sample-derived stamp");
    auto jumped = feed(pipeline, tone(960), 3140000, {true, false});
    require(jumped.size() == 1, "chunk after a capture jump must still yield one frame");
    require(jumped.front()->capture_us == 3140000, "100 ms capture jump must re-anchor the next frame stamp");
  }

  {
    AudioPipeline pipeline;
    auto first = feed(pipeline, tone(960), 4000000, {true, false});
    require(first.size() == 1, "non-silent frame must be emitted");
    uint64_t capture_us = 4020000;
    for (unsigned i = 0; i < 5; ++i) {
      auto emitted = feed(pipeline, silence(960), capture_us, {true, false});
      require(emitted.size() == 1, "the first five consecutive silent frames must still be emitted");
      capture_us += 20000;
    }
    for (unsigned i = 0; i < 2; ++i) {
      auto emitted = feed(pipeline, silence(960), capture_us, {true, false});
      require(emitted.empty(), "silent frames after the fifth must be dropped");
      capture_us += 20000;
    }
    auto resumed = feed(pipeline, tone(960), capture_us, {true, false});
    require(resumed.size() == 1, "the next non-silent frame must resume emission");
  }

  {
    AudioPipeline pipeline;
    const auto input = tone(960);
    auto emitted = feed(pipeline, input, 5000000, {false, true});
    require(emitted.size() == 1, "PCM demand must emit the frame");
    require(emitted.front()->pcm.size() == 3840, "PCM tap must hold 3840 little-endian bytes");
    bool matches = true;
    for (size_t i = 0; i < input.size(); ++i) {
      const uint8_t* bytes = emitted.front()->pcm.data() + i * 2;
      if (int16_t(uint16_t(bytes[0]) | (uint16_t(bytes[1]) << 8)) != input[i]) matches = false;
    }
    require(matches, "PCM tap must decode back to the interleaved stereo input");
    require(emitted.front()->opus.empty(), "PCM-only demand must leave Opus empty");
  }

  {
    AudioPipeline pipeline;
    auto emitted = feed(pipeline, tone(960), 6000000, {true, false});
    require(emitted.size() == 1, "Opus demand must emit the frame");
#ifdef RELAY_AUDIO
    require(!emitted.front()->opus.empty(), "Opus demand must encode a non-empty packet");
#endif
    require(emitted.front()->pcm.empty(), "Opus-only demand must leave PCM empty");
  }

  {
    AudioPipeline pipeline;
    auto emitted = feed(pipeline, tone(960), 7000000, {false, false});
    require(emitted.empty(), "no demand must emit nothing");
  }

  {
    AudioPipeline pipeline;
    std::vector<int16_t> decoded;
#ifdef RELAY_AUDIO
    int error = OPUS_OK;
    OpusEncoder* encoder = opus_encoder_create(audio_sample_rate, 1, OPUS_APPLICATION_VOIP, &error);
    require(error == OPUS_OK && encoder != nullptr, "could not create the test Opus encoder");
    const auto mono = mono_tone(960);
    std::vector<uint8_t> packet(4000);
    const int bytes = opus_encode(encoder, mono.data(), int(mono.size()), packet.data(), int(packet.size()));
    opus_encoder_destroy(encoder);
    require(bytes > 0, "could not encode the test mic packet");
    packet.resize(size_t(bytes));
    require(pipeline.decodeMic(AudioFormat::opus, packet.data(), packet.size(), decoded), "Opus mic packet was rejected");
    require(decoded.size() == 960, "Opus mic packet must decode to 960 mono samples");
    pipeline.resetMic();
    std::vector<int16_t> replayed;
    require(pipeline.decodeMic(AudioFormat::opus, packet.data(), packet.size(), replayed) && replayed == decoded,
            "resetMic must restore the Opus decoder state");
#endif

    const std::vector<uint8_t> pcm{0x00, 0x00, 0x34, 0x12, 0x00, 0x80, 0xff, 0xff};
    require(pipeline.decodeMic(AudioFormat::pcm, pcm.data(), pcm.size(), decoded), "valid PCM packet was rejected");
    require(decoded == std::vector<int16_t>{0, 0x1234, -32768, -1}, "PCM must decode as signed little-endian samples");
    require(pipeline.decodeMic(AudioFormat::pcm, pcm.data() + 2, 2, decoded) && decoded == std::vector<int16_t>{0x1234},
            "each PCM decode must replace the previous packet's samples");
    require(!pipeline.decodeMic(AudioFormat::pcm, pcm.data(), 3, decoded) && decoded.empty(),
            "odd PCM size must be rejected without stale samples");
    require(!pipeline.decodeMic(AudioFormat::pcm, pcm.data(), 0, decoded), "empty packet must be rejected");
    require(!pipeline.decodeMic(AudioFormat::none, pcm.data(), pcm.size(), decoded), "none format must be rejected");
  }
}

void hubTests() {
  using namespace relay;

  {
    TestHub h;
    h.start();
    auto sub = h.hub->attach(SubscriberRole::controller, 1, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(sub != nullptr, "audio-only attach without a backend must succeed");
    require(h.hub->audioState() == HubState::stopped, "audio must stay stopped without a backend");
    const auto status = h.hub->audioStatus(sub);
    require((status.flags & audio_state_output) == 0, "no output bit without a backend");
    require((status.flags & audio_state_bg_continue) != 0, "default policy must report background_continue");
    require((status.flags & audio_state_aec) != 0, "default policy must report aec");
    require((status.flags & audio_state_ns) != 0, "default policy must report ns");
    require((status.flags & audio_state_agc) != 0, "default policy must report agc");
    std::string error;
    require(!h.hub->startAudio(nullptr, error), "startAudio must reject a null backend");
    require(error == "no audio backend", "null backend must report 'no audio backend'");
  }

#ifndef RELAY_AUDIO
  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    std::string error;
    require(!h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error),
            "startAudio must fail when RELAY_AUDIO=0");
    require(error == "audio is disabled in this build", "disabled build error mismatch");
    require(h.hub->audioState() == HubState::stopped, "disabled build must keep audio stopped");
  }
#else
  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error), "audio-only startAudio failed");
    auto sub = h.hub->attach(SubscriberRole::controller, 2, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(sub != nullptr, "audio-only attach failed");
    require(h.hub->audioState() == HubState::streaming, "an audio subscriber must drive streaming");
    require(h.hub->state() == HubState::idle, "video must stay idle for a pure audio session");
    require(audio->start_outputs.load() == 1, "startOutput must be called once");
    require(h.source->captures.load() == 0, "audio-only flow must not capture video");

    const auto pcm = tone(1920);
    const uint64_t capture = 1000000;
    audio->on_pcm(pcm.data(), 1920, capture);
    AudioPacket first, second;
    bool more = false;
    require(h.hub->popAudio(sub, capture, first, more), "first audio packet missing");
    require(first.sequence == 1 && first.frame && first.frame->pcm.size() == 3840,
            "first packet must be sequence 1 with 3840 PCM bytes");
    require(more, "both audio packets must be queued");
    require(h.hub->popAudio(sub, capture, second, more), "second audio packet missing");
    require(second.sequence == 2 && second.frame && second.frame->pcm.size() == 3840,
            "second packet must be sequence 2 with 3840 PCM bytes");
    require(!more, "the queue must be empty after two pops");
    require(audio->stop_outputs.load() == 0, "stopOutput must not run while streaming");
    h.hub->detach(sub->id);
    require(h.hub->audioState() == HubState::idle, "detach must return audio to idle");
    require(audio->stop_outputs.load() == 1, "detach must stop output once");
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error), "encode-once startAudio failed");
    auto opus_sub = h.hub->attach(SubscriberRole::watch, 3, false, {}, StreamHub::Tracks{false, AudioFormat::opus});
    auto pcm_sub = h.hub->attach(SubscriberRole::watch, 4, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(opus_sub != nullptr && pcm_sub != nullptr, "encode-once attach failed");
    const auto pcm = tone(audio_frame_samples);
    const uint64_t capture = 2000000;
    audio->on_pcm(pcm.data(), audio_frame_samples, capture);
    AudioPacket opus_packet, pcm_packet;
    bool more = false;
    require(h.hub->popAudio(opus_sub, capture, opus_packet, more), "opus packet missing");
    require(h.hub->popAudio(pcm_sub, capture, pcm_packet, more), "pcm packet missing");
    require(opus_packet.frame == pcm_packet.frame, "both subscribers must share one encoded frame");
    require(!opus_packet.frame->pcm.empty(), "the shared frame must carry PCM");
#ifdef RELAY_AUDIO
    require(!opus_packet.frame->opus.empty(), "the shared frame must carry Opus");
#endif
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error), "queue startAudio failed");

    auto controller = h.hub->attach(SubscriberRole::controller, 5, false, {}, StreamHub::Tracks{true, AudioFormat::pcm});
    require(controller != nullptr, "video+audio controller attach failed");
    ViewerPacket idr;
    require(waitPacket(*h.hub, controller, idr), "controller did not receive its IDR");
    require(h.hub->markSent(controller, idr.sequence, nowUs()), "markSent IDR failed");
    require(h.hub->acknowledge(controller, 5, idr.sequence, nowUs(), 0), "ack IDR failed");
    const size_t flow_frames = controller->flow.frames.size();
    const size_t flow_bytes = controller->flow.bytes;

    auto watcher = h.hub->attach(SubscriberRole::watch, 6, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(watcher != nullptr, "audio-only watcher attach failed");
    const auto pcm = tone(audio_frame_samples);
    for (int i = 0; i < 15; ++i) {
      audio->on_pcm(pcm.data(), audio_frame_samples, 4000000 + uint64_t(i) * 20000);
    }
    require(watcher->audio_pending.size() == StreamHub::max_audio_pending, "the audio queue must hold exactly the cap");
    require(watcher->audio_pending.front().sequence == 6, "the oldest retained packet must be sequence 6");
    require(watcher->audio_pending.back().sequence == 15, "the newest packet must be sequence 15");
    require(controller->flow.frames.size() == flow_frames && controller->flow.bytes == flow_bytes,
            "audio must not touch the video flow queue");
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error), "stale startAudio failed");
    auto sub = h.hub->attach(SubscriberRole::watch, 7, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    const auto pcm = tone(audio_frame_samples);
    const uint64_t capture = 5000000;
    audio->on_pcm(pcm.data(), audio_frame_samples, capture);
    AudioPacket packet;
    bool more = false;
    const uint64_t stale_at = capture + audio_max_age_us + 1;
    require(!h.hub->popAudio(sub, stale_at, packet, more), "stale audio must be discarded");
    require(sub->audio_pending.empty(), "a stale discard must empty the queue");
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error), "track startAudio failed");
    auto sub = h.hub->attach(SubscriberRole::watch, 8, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(h.hub->audioState() == HubState::streaming, "an audio subscriber must stream");
    require(audio->start_outputs.load() == 1, "startOutput must run once");
    h.hub->setAudioTrack(sub, false);
    require(h.hub->audioState() == HubState::idle, "disabling the audio track must return to idle");
    require(audio->stop_outputs.load() == 1, "disabling the audio track must stop output");
    const auto pcm = tone(audio_frame_samples);
    audio->on_pcm(pcm.data(), audio_frame_samples, 6000000);
    AudioPacket packet;
    bool more = false;
    require(!h.hub->popAudio(sub, 6000000, packet, more), "a disabled audio track must receive nothing");
    h.hub->setAudioTrack(sub, true);
    require(h.hub->audioState() == HubState::streaming, "re-enabling the audio track must stream again");
    require(audio->start_outputs.load() == 2, "re-enabling must start output again");
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error), "failure startAudio failed");
    auto controller = h.hub->attach(SubscriberRole::controller, 9, false);
    ViewerPacket idr;
    require(waitPacket(*h.hub, controller, idr), "controller did not receive its IDR");
    require(h.hub->markSent(controller, idr.sequence, nowUs()), "markSent IDR failed");
    require(h.hub->acknowledge(controller, 9, idr.sequence, nowUs(), 0), "ack IDR failed");
    auto audio_sub = h.hub->attach(SubscriberRole::watch, 10, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(audio_sub != nullptr, "audio subscriber attach failed");
    require(h.hub->audioState() == HubState::streaming, "audio must stream before failure");
    const uint16_t before = h.hub->audioStatus(audio_sub).revision;

    audio->on_error("boom");
    require(h.hub->audioState() == HubState::failed, "an audio error must enter failed");
    require(h.hub->audioError() == "boom", "the audio error message must be stored");
    require((h.hub->audioStatus(audio_sub).flags & audio_state_output) == 0, "failed audio must clear the output bit");
    require(h.hub->audioStatus(audio_sub).revision > before, "an audio failure must bump the revision");

    h.source->shade = 90;
    h.source->damage();
    ViewerPacket next;
    require(waitPacket(*h.hub, controller, next), "video stalled after an audio failure");
    require(h.hub->state() == HubState::streaming, "video must keep streaming after an audio failure");
    require(h.hub->error().empty(), "an audio failure must not surface as a video error");
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    audio->start_output_result = false;
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error),
            "startAudio must succeed even when output later fails");
    auto controller = h.hub->attach(SubscriberRole::controller, 11, false);
    ViewerPacket idr;
    require(waitPacket(*h.hub, controller, idr), "controller did not receive its IDR");
    require(h.hub->audioState() == HubState::idle, "audio must idle before any audio subscriber");
    auto audio_sub = h.hub->attach(SubscriberRole::watch, 12, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(audio_sub != nullptr, "audio subscriber attach failed");
    require(h.hub->audioState() == HubState::failed, "a failed startOutput must enter failed");
    require(h.hub->audioError() == "audio output failed to start", "startOutput failure message mismatch");
    require(h.hub->state() == HubState::streaming, "video must be unaffected by an audio start failure");
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    audio->start_output_result = false;
    audio->start_output_error = "device busy";
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error),
            "startAudio must succeed before startOutput reports a specific error");
    auto audio_sub = h.hub->attach(SubscriberRole::watch, 21, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(audio_sub != nullptr, "audio subscriber attach failed");
    require(h.hub->audioState() == HubState::failed, "startOutput error must enter failed");
    require(h.hub->audioError() == "device busy", "specific startOutput error reason must be preserved");
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.microphone = true;
    audio->caps.mic_demand = true;
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error), "mic startAudio failed");
    require(h.hub->micState() == MicState::idle, "the mic must be idle after start");
    require(audio->mic_starts.load() == 1, "startMicDemand must be called once");

    auto owner = h.hub->attach(SubscriberRole::controller, 13, false, {}, StreamHub::Tracks{false, AudioFormat::none});
    auto other = h.hub->attach(SubscriberRole::controller, 14, false, {}, StreamHub::Tracks{false, AudioFormat::none});
    auto watch = h.hub->attach(SubscriberRole::watch, 15, false, {}, StreamHub::Tracks{false, AudioFormat::none});
    require(owner != nullptr && other != nullptr && watch != nullptr, "mic subscribers attach failed");

    std::vector<uint8_t> mic(1920, 0);
    require(h.hub->writeMic(owner, AudioFormat::pcm, mic.data(), mic.size()) == MicResult::dropped,
            "a non-owner mic write must be dropped");

    h.hub->setInputOwner(owner->id);
    const int flushes_after_owner = audio->flushes.load();
    require(h.hub->writeMic(owner, AudioFormat::pcm, mic.data(), mic.size()) == MicResult::accepted,
            "an owner mic write while idle must be accepted");
    require(audio->mic_written.size() == 960, "the backend must receive 960 mono samples");
    require(h.hub->micState() == MicState::idle, "the mic must stay idle until demand");

    audio->on_demand(true);
    require(h.hub->micState() == MicState::demanded, "demand must move the mic to demanded");
    const auto owner_status = h.hub->audioStatus(owner);
    const auto other_status = h.hub->audioStatus(other);
    const auto watch_status = h.hub->audioStatus(watch);
    require((owner_status.flags & audio_state_mic_demand) != 0, "the owner must report mic demand");
    require((owner_status.flags & audio_state_mic) != 0, "the owner must report the mic");
    require((other_status.flags & audio_state_mic) != 0, "a non-owner controller must report the mic");
    require((other_status.flags & audio_state_mic_demand) == 0, "a non-owner must not report mic demand");
    require((watch_status.flags & audio_state_mic) == 0, "a watch subscriber must not report the mic");
    require((watch_status.flags & audio_state_mic_demand) == 0, "a watch subscriber must not report mic demand");

    require(h.hub->writeMic(owner, AudioFormat::pcm, mic.data(), mic.size()) == MicResult::accepted,
            "an owner mic write while demanded must be accepted");
    require(h.hub->micState() == MicState::live, "an accepted mic write must move demanded to live");

    const uint16_t before_switch = h.hub->audioStatus(owner).revision;
    h.hub->setInputOwner(other->id);
    require(h.hub->micState() == MicState::demanded, "an owner change must move live to demanded");
    require(audio->flushes.load() == flushes_after_owner + 1, "an owner change must flush the mic once");
    require(h.hub->audioStatus(owner).revision > before_switch, "an owner change must bump the revision");
    require((h.hub->audioStatus(owner).flags & audio_state_mic_demand) == 0, "the old owner must lose mic demand");
    require((h.hub->audioStatus(other).flags & audio_state_mic_demand) != 0, "the new owner must gain mic demand");
    require(h.hub->writeMic(owner, AudioFormat::pcm, mic.data(), mic.size()) == MicResult::dropped,
            "the old owner mic write must be dropped after handoff");

    const uint16_t before_release = h.hub->audioStatus(owner).revision;
    audio->on_demand(false);
    require(h.hub->micState() == MicState::idle, "demand release must move the mic to idle");
    require(h.hub->audioStatus(owner).revision > before_release, "demand release must bump the revision");
  }

  {
    TestHub h;
    h.start();
    auto sub = h.hub->attach(SubscriberRole::watch, 16, false, {}, StreamHub::Tracks{false, AudioFormat::none});
    require(sub != nullptr, "policy subscriber attach failed");
    const uint16_t before = h.hub->audioStatus(sub).revision;
    h.hub->setAudioPolicy(AudioPolicy{false, true, false, true});
    const auto status = h.hub->audioStatus(sub);
    require((status.flags & audio_state_bg_continue) == 0, "background_continue must be off");
    require((status.flags & audio_state_aec) != 0, "echo_cancellation must be on");
    require((status.flags & audio_state_ns) == 0, "noise_suppression must be off");
    require((status.flags & audio_state_agc) != 0, "auto_gain_control must be on");
    require(status.revision > before, "a policy change must bump the revision");
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    audio->caps.microphone = true;
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error), "stopAudio startAudio failed");
    auto sub = h.hub->attach(SubscriberRole::watch, 17, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(sub != nullptr, "stopAudio subscriber attach failed");
    require(h.hub->audioState() == HubState::streaming, "audio must stream before stop");
    require(audio->start_outputs.load() == 1, "startOutput must run once before stop");
    require(audio->mic_starts.load() == 1, "startMicDemand must run once before stop");
    h.hub->stopAudio();
    require(h.hub->audioState() == HubState::stopped, "stopAudio must return audio to stopped");
    require(h.hub->micState() == MicState::unavailable, "stopAudio must clear the mic");
    require(audio->stop_outputs.load() == 1, "stopAudio must stop output once");
    require(audio->mic_stops.load() == 1, "stopAudio must stop mic demand once");
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    audio->caps.microphone = true;
    audio->caps.mic_demand = true;
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error), "refresh startAudio failed");
    auto sub = h.hub->attach(SubscriberRole::controller, 18, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(sub != nullptr, "refresh subscriber attach failed");
    require(h.hub->audioState() == HubState::streaming, "audio must stream before the outage");
    h.hub->setInputOwner(sub->id);
    audio->on_demand(true);
    require(h.hub->micState() == MicState::demanded, "the mic must be demanded before the outage");
    const uint16_t before_outage = h.hub->audioStatus(sub).revision;

    audio->caps.output = false;
    audio->caps.microphone = false;
    h.hub->refreshAudioCapabilities();
    const auto outage = h.hub->audioStatus(sub);
    require(outage.revision > before_outage, "an availability change must bump the revision");
    require((outage.flags & audio_state_output) == 0, "output must clear during the outage");
    require((outage.flags & audio_state_mic) == 0, "the mic must clear during the outage");
    require((outage.flags & audio_state_mic_demand) == 0, "mic demand must clear during the outage");
    const auto outage_caps = h.hub->audioCapabilities();
    require(!outage_caps.output && !outage_caps.microphone, "capabilities must report the outage");
    require(h.hub->audioState() == HubState::streaming, "the outage must not demote audio");
    require(h.hub->micState() == MicState::demanded, "the outage must not demote the mic");
    const std::vector<uint8_t> mic(1920, 0);
    require(h.hub->writeMic(sub, AudioFormat::pcm, mic.data(), mic.size()) == MicResult::dropped,
            "mic writes must be dropped during the outage");

    audio->caps.output = true;
    audio->caps.microphone = true;
    h.hub->refreshAudioCapabilities();
    const auto recovered = h.hub->audioStatus(sub);
    require(recovered.revision > outage.revision, "recovery must bump the revision");
    require((recovered.flags & audio_state_output) != 0, "output must return after recovery");
    require((recovered.flags & audio_state_mic) != 0, "the mic must return after recovery");
    require((recovered.flags & audio_state_mic_demand) != 0, "mic demand must return after recovery");
    const auto recovered_caps = h.hub->audioCapabilities();
    require(recovered_caps.output && recovered_caps.microphone, "capabilities must report recovery");
    h.hub->refreshAudioCapabilities();
    require(h.hub->audioStatus(sub).revision == recovered.revision,
            "an unchanged refresh must not bump the revision");
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error),
            "startAudio must accept a backend that reports no audio yet");
    require(h.hub->audioState() == HubState::stopped, "audio must stay stopped without backend capabilities");
    require(h.hub->micState() == MicState::unavailable, "the mic must stay unavailable without backend capabilities");
    require(audio->mic_starts.load() == 0, "startMicDemand must not run without microphone capability");
    auto sub = h.hub->attach(SubscriberRole::watch, 19, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(sub != nullptr, "late-capability subscriber attach failed");
    require(h.hub->audioState() == HubState::stopped, "a subscriber must not stream without backend output");

    audio->caps.output = true;
    audio->caps.microphone = true;
    h.hub->refreshAudioCapabilities();
    require(h.hub->audioState() == HubState::streaming, "output must start once the backend reports it");
    require(audio->start_outputs.load() == 1, "refresh must start output once");
    require(h.hub->micState() == MicState::idle, "the mic must promote to idle once reported");
    require(audio->mic_starts.load() == 1, "refresh must start mic demand once");
  }

  {
    TestHub h;
    h.start();
    auto audio = std::make_shared<FakeAudioState>();
    audio->caps.output = true;
    std::string error;
    require(h.hub->startAudio(std::make_unique<FakeAudioBackend>(audio), error), "outage startAudio failed");
    require(h.hub->audioState() == HubState::idle, "audio must idle after start");
    require(audio->start_outputs.load() == 0, "startAudio must not start output without subscribers");

    audio->caps.output = false;
    h.hub->refreshAudioCapabilities();
    require(h.hub->audioState() == HubState::idle, "an output outage must keep audio idle");

    auto sub = h.hub->attach(SubscriberRole::watch, 20, false, {}, StreamHub::Tracks{false, AudioFormat::pcm});
    require(sub != nullptr, "outage subscriber attach failed");
    require(h.hub->audioState() == HubState::idle, "a subscriber must not start output during an outage");
    require(audio->start_outputs.load() == 0, "startOutput must not run during an outage");
    require(h.hub->audioError().empty(), "an outage must not record an audio error");
    require((h.hub->audioStatus(sub).flags & audio_state_output) == 0,
            "the output bit must stay clear during an outage");

    audio->caps.output = true;
    h.hub->refreshAudioCapabilities();
    require(h.hub->audioState() == HubState::streaming,
            "output recovery must start streaming for the waiting subscriber");
    require(audio->start_outputs.load() == 1, "output recovery must start output once");
    require((h.hub->audioStatus(sub).flags & audio_state_output) != 0,
            "the output bit must return after recovery");
    const auto pcm = tone(audio_frame_samples);
    const uint64_t capture = 8000000;
    audio->on_pcm(pcm.data(), audio_frame_samples, capture);
    AudioPacket packet;
    bool more = false;
    require(h.hub->popAudio(sub, capture, packet, more), "a waiting subscriber must receive audio after recovery");
    require(packet.frame && !packet.frame->pcm.empty(), "the recovered packet must carry PCM");
  }
#endif
}
}  // namespace

int main() {
  pipelineTests();
  hubTests();
  std::puts("audio pipeline checks passed");
  return 0;
}
