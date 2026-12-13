#include "core/encoder.hpp"
#include "core/x264-vbv.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
std::vector<uint8_t> validIdr() {
  return {
      0, 0, 0, 1, 0x67, 0x42, 0xc0, 0x20,
      0, 0, 0, 1, 0x68, 0xce, 0x3c, 0x80,
      0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21,
  };
}

std::vector<uint8_t> validDelta() {
  return {0, 0, 0, 1, 0x41, 0x9a, 0x11, 0x22};
}

/** Deterministic fake VideoEncoder scripting exact outcomes to verify every EncoderController transition. */
class ScriptedEncoder final : public relay::VideoEncoder {
 public:
  struct Step {
    relay::EncodeStatus status = relay::EncodeStatus::encoded;
    bool keyframe = false;
    std::vector<uint8_t> annex_b;
    std::string error;
    bool submit_fail = false;
  };

  ScriptedEncoder(std::string name, bool hw, std::deque<Step> steps, bool allow_reset = true)
      : name_(std::move(name)), hw_(hw), steps_(std::move(steps)), allow_reset_(allow_reset),
        y_(640 * 360, 16), uv_(640 * 180, 128) {}

  const std::string& name() const override { return name_; }
  bool hardware() const override { return hw_; }
  relay::EncoderInput inputFormat() const override { return relay::EncoderInput::nv12; }

  relay::EncoderPlanes planes() override {
    return {{y_.data(), uv_.data()}, {640, 640}};
  }

  bool submit(const relay::EncodeRequest& req, std::string& error) override {
    Step step;
    if (!steps_.empty()) {
      step = std::move(steps_.front());
      steps_.pop_front();
    } else {
      step.status = relay::EncodeStatus::encoded;
      step.keyframe = req.force_idr;
      step.annex_b = req.force_idr ? validIdr() : validDelta();
    }
    if (step.submit_fail) {
      error = step.error.empty() ? "scripted submit failure" : step.error;
      return false;
    }
    relay::EncodeResult res;
    res.status = step.status;
    res.pts_us = req.pts_us;
    res.tag = req.tag;
    res.keyframe = step.keyframe;
    res.annex_b = std::move(step.annex_b);
    res.error = std::move(step.error);
    ready_.push_back(std::move(res));
    return true;
  }

  bool poll(std::vector<relay::EncodeResult>& out, bool) override {
    if (ready_.empty()) return false;
    while (!ready_.empty()) {
      out.push_back(std::move(ready_.front()));
      ready_.pop_front();
    }
    return true;
  }

  void flush(std::vector<relay::EncodeResult>& out) override { poll(out, false); }

  bool reset(std::string& error) override {
    ++resets;
    if (!allow_reset_) {
      error = "reset rejected";
      return false;
    }
    return true;
  }

  unsigned resets = 0;

 private:
  std::string name_;
  bool hw_;
  std::deque<Step> steps_;
  bool allow_reset_;
  std::vector<uint8_t> y_, uv_;
  std::deque<relay::EncodeResult> ready_;
};

/** Fills an NV12 surface with scrolling high-contrast text bands to stress x264 rate control at 3K. */
void fillScrollingText(const relay::EncoderPlanes& planes, int width, int height, int scroll_y) {
  for (int y = 0; y < height; ++y) {
    uint8_t* row = planes.data[0] + size_t(y) * size_t(planes.stride[0]);
    const int source_y = y + scroll_y;
    const bool text_band = (source_y % 32) >= 6 && (source_y % 32) < 22;
    std::memset(row, 240, size_t(width));
    if (!text_band) continue;
    const int x0 = width / 5;
    const int x1 = width * 3 / 4;
    for (int x = x0; x < x1; ++x) {
      const uint32_t cell = uint32_t((source_y / 32) * 997 + (x / 12) * 31);
      const uint32_t hval = (cell * 2654435761u) ^ uint32_t((source_y % 32) * 131 + (x % 12) * 17);
      if (x % 12 >= 2 && x % 12 <= 9 && ((hval >> 11) & 3) == 0 && (cell % 4) != 0) row[x] = 28;
    }
  }
  for (int y = 0; y < height / 2; ++y) {
    std::memset(planes.data[1] + size_t(y) * size_t(planes.stride[1]), 128, size_t(width));
  }
}

relay::EncoderConfig baseConfig(const std::string& pref = "auto") {
  return {pref, 640, 360, 60, 8000000, true};
}

relay::EncoderFactories fakeHardware() {
  return {[](const relay::EncoderConfig&, relay::EncoderReadyCallback, std::string&) {
    return std::make_unique<ScriptedEncoder>("fake_hw", true, std::deque<ScriptedEncoder::Step>{});
  }, {}};
}

relay::EncodeResult encodedFrame(uint64_t encode_ns) {
  relay::EncodeResult result;
  result.status = relay::EncodeStatus::encoded;
  result.annex_b = validDelta();
  result.encode_ns = encode_ns;
  return result;
}
}  // namespace

int main() {
  using namespace relay;
  EncoderController::clearCooldowns();

  assert(hasNalUnit(validIdr(), 5) && hasNalUnit(validIdr(), 7) && hasNalUnit(validIdr(), 8));
  assert(!hasNalUnit(validDelta(), 5));
  assert(extractProfileLevelId(validIdr()) == "42c020");

  {
    int sw_opens = 0;
    EncoderFactories f;
    f.hardware = [](const EncoderConfig&, EncoderReadyCallback, std::string&) {
      return std::make_unique<ScriptedEncoder>("fake_hw", true, std::deque<ScriptedEncoder::Step>{
          {EncodeStatus::encoded, true, validIdr(), "", false},
      });
    };
    f.software = [&](const EncoderConfig&, EncoderReadyCallback, std::string&) {
      ++sw_opens;
      return std::make_unique<ScriptedEncoder>("fake_sw", false, std::deque<ScriptedEncoder::Step>{});
    };
    EncoderController ctrl(f);
    ctrl.open(baseConfig("auto"), {});
    assert(ctrl.state() == EncoderState::hardware_active);
    assert(ctrl.hardware() && ctrl.name() == "fake_hw");
    assert(std::strcmp(transferTierName(ctrl.transferTier()), "full_upload") == 0);
    assert(ctrl.profileLevelId() == "42c020");
    assert(sw_opens == 0);

    for (unsigned i = 0; i < EncoderController::max_consecutive_drops - 1; ++i) {
      EncodeResult dropped;
      dropped.status = EncodeStatus::dropped;
      const auto d = ctrl.evaluate(dropped, false);
      assert(d.action == EncoderAction::drop);
      assert(ctrl.state() == EncoderState::hardware_active);
    }
    EncodeResult ok;
    ok.status = EncodeStatus::encoded;
    ok.annex_b = validDelta();
    assert(ctrl.evaluate(ok, false).action == EncoderAction::publish);
    assert(ctrl.state() == EncoderState::hardware_active);
    assert(ctrl.droppedFrames() == EncoderController::max_consecutive_drops - 1);

    EncodeResult fail1;
    fail1.status = EncodeStatus::failed;
    fail1.error = "transient";
    const auto d1 = ctrl.evaluate(fail1, false);
    assert(d1.action == EncoderAction::recover_idr && !d1.switched_to_software);
    assert(ctrl.state() == EncoderState::hardware_active);

    EncodeResult fail2;
    fail2.status = EncodeStatus::encoded;
    fail2.keyframe = true;
    fail2.annex_b = validDelta();
    const auto d2 = ctrl.evaluate(fail2, true);
    assert(d2.action == EncoderAction::recover_idr && d2.switched_to_software);
    assert(ctrl.state() == EncoderState::software_active);
    assert(!ctrl.hardware() && ctrl.name() == "fake_sw");
    assert(ctrl.transferTier() == TransferTier::software);
    assert(ctrl.fallbackCount() == 1);
    assert(sw_opens == 1);
  }

  {
    EncoderController::clearCooldowns();
    EncoderFactories f;
    f.hardware = [](const EncoderConfig&, EncoderReadyCallback, std::string&) {
      return std::make_unique<ScriptedEncoder>("bad_probe_hw", true, std::deque<ScriptedEncoder::Step>{
          {EncodeStatus::encoded, true, validDelta(), "", false},
      });
    };
    f.software = [](const EncoderConfig&, EncoderReadyCallback, std::string&) {
      return std::make_unique<ScriptedEncoder>("x264", false, std::deque<ScriptedEncoder::Step>{});
    };
    EncoderController ctrl(f);
    ctrl.open(baseConfig("auto"), {});
    assert(ctrl.state() == EncoderState::software_active);
    assert(ctrl.name() == "x264");
  }

  {
    EncoderController::clearCooldowns();
    EncoderFactories f;
    f.hardware = [](const EncoderConfig&, EncoderReadyCallback, std::string& err) {
      err = "no gpu";
      return nullptr;
    };
    f.software = [](const EncoderConfig&, EncoderReadyCallback, std::string&) {
      return std::make_unique<ScriptedEncoder>("x264", false, std::deque<ScriptedEncoder::Step>{});
    };
    EncoderController ctrl(f);
    ctrl.open(baseConfig("x264"), {});
    assert(ctrl.state() == EncoderState::software_active);
    EncodeResult err;
    err.status = EncodeStatus::failed;
    err.error = "boom";
    assert(ctrl.evaluate(err, false).action == EncoderAction::recover_idr);
    assert(ctrl.evaluate(err, false).action == EncoderAction::recover_idr);
    assert(ctrl.evaluate(err, false).action == EncoderAction::fatal);
    assert(ctrl.state() == EncoderState::failed);
  }

  {
    EncoderController::clearCooldowns();
    EncoderFactories f;
    f.software = [](const EncoderConfig&, EncoderReadyCallback, std::string&) {
      return std::make_unique<ScriptedEncoder>("x264", false, std::deque<ScriptedEncoder::Step>{}, false);
    };
    EncoderController ctrl(f);
    ctrl.open(baseConfig("x264"), {});
    assert(ctrl.state() == EncoderState::software_active);
    EncodeResult err;
    err.status = EncodeStatus::failed;
    err.error = "boom";
    const auto decision = ctrl.evaluate(err, false);
    assert(decision.action == EncoderAction::fatal);
    assert(ctrl.state() == EncoderState::failed);
  }

  {
    EncoderController ctrl(fakeHardware());
    EncoderController::clearCooldowns();
    auto config = baseConfig();
    config.fps = 240;
    ctrl.open(config, {});
    const auto on_budget = encodedFrame(3'750'000);
    const auto slow = encodedFrame(3'750'001);
    const auto publish_on_hardware = [&](const EncodeResult& result) {
      const auto decision = ctrl.evaluate(result, false);
      assert(decision.action == EncoderAction::publish && !decision.switched_to_software);
      assert(ctrl.state() == EncoderState::hardware_active);
    };

    const unsigned misses_below_threshold = EncoderController::budget_miss_threshold - 1;
    const unsigned on_budget_count = EncoderController::budget_window_frames - misses_below_threshold;
    publish_on_hardware(slow);
    for (unsigned i = 0; i < on_budget_count; ++i) publish_on_hardware(on_budget);
    for (unsigned i = 1; i < misses_below_threshold; ++i) publish_on_hardware(slow);
    publish_on_hardware(slow);
    const auto decision = ctrl.evaluate(slow, false);
    assert(decision.action == EncoderAction::publish && decision.switched_to_software);
    assert(ctrl.state() == EncoderState::software_active && ctrl.name() == "x264");
    assert(ctrl.fallbackCount() == 1 && hardwareEncoderCoolingDown("fake_hw"));
    assert(std::strcmp(transferTierName(ctrl.transferTier()), "software") == 0);
  }

  {
    EncoderController ctrl(fakeHardware());
    ctrl.open(baseConfig("fake_hw"), {});
    const auto slow = encodedFrame(16'000'000);
    for (unsigned i = 0; i < 2 * EncoderController::budget_window_frames; ++i) {
      const auto decision = ctrl.evaluate(slow, false);
      assert(decision.action == EncoderAction::publish && !decision.switched_to_software);
      assert(ctrl.state() == EncoderState::hardware_active);
    }
    assert(ctrl.fallbackCount() == 0);
  }

  {
    EncoderController ctrl(fakeHardware());
    ctrl.open(baseConfig(), {});
    const auto first = ctrl.onSubmitFailure("first transient failure", false);
    assert(first.action == EncoderAction::recover_idr && !first.switched_to_software);
    const auto healthy = encodedFrame(1'000'000);
    for (unsigned i = 0; i < EncoderController::recovery_healthy_streak; ++i) {
      const auto decision = ctrl.evaluate(healthy, false);
      assert(decision.action == EncoderAction::publish && !decision.switched_to_software);
    }
    const auto second = ctrl.onSubmitFailure("second transient failure", false);
    assert(second.action == EncoderAction::recover_idr && !second.switched_to_software);
    assert(ctrl.state() == EncoderState::hardware_active && ctrl.fallbackCount() == 0);
  }

  {
    EncoderController::clearCooldowns();
    EncoderController real_ctrl;
    real_ctrl.open(baseConfig("auto"), {});
    assert(real_ctrl.state() == EncoderState::hardware_active || real_ctrl.state() == EncoderState::software_active);
    assert(!real_ctrl.name().empty());
    assert(!real_ctrl.profileLevelId().empty());
  }

  {
    EncoderController x264_ctrl;
    EncoderConfig high_fps{"x264", 1280, 720, 240, 8'000'000, true};
    x264_ctrl.open(high_fps, {});
    auto& enc = x264_ctrl.active();
    uint64_t idr_bytes = 0;
    uint64_t p_bytes = 0;
    constexpr int frames = 20;
    uint32_t rng = 0x12345678u;
    for (int f = 0; f < frames; ++f) {
      const auto planes = enc.planes();
      for (int y = 0; y < high_fps.height; ++y) {
        uint8_t* row = planes.data[0] + size_t(y) * size_t(planes.stride[0]);
        for (int x = 0; x < high_fps.width; x += 4) {
          rng ^= rng << 13;
          rng ^= rng >> 17;
          rng ^= rng << 5;
          row[x] = uint8_t(rng);
          row[x + 1] = uint8_t(rng >> 8);
          row[x + 2] = uint8_t(rng >> 16);
          row[x + 3] = uint8_t(rng >> 24);
        }
      }
      std::memset(planes.data[1], 128, size_t(planes.stride[1]) * size_t(high_fps.height / 2));
      EncodeRequest req;
      req.pts_us = int64_t(f) * 33'333;
      req.tag = uint64_t(f + 1);
      req.force_idr = (f == 0);
      req.bitrate_bps = high_fps.bitrate_bps;
      std::string err;
      assert(enc.submit(req, err));
      std::vector<EncodeResult> out;
      assert(enc.poll(out, false) && out.size() == 1 && out[0].status == EncodeStatus::encoded);
      if (f == 0) idr_bytes = out[0].annex_b.size();
      else p_bytes += out[0].annex_b.size();
    }
    const uint64_t avg_p = p_bytes / uint64_t(frames - 1);
    assert(idr_bytes >= 50'000);
    assert(avg_p >= 12'000);
  }

  {
    EncoderController retina_ctrl;
    EncoderConfig retina{"x264", 3424, 1830, 60, 8'000'000, true};
    retina_ctrl.open(retina, {});
    auto& enc = retina_ctrl.active();
    unsigned keyframes = 0;
    for (int f = 0; f < 45; ++f) {
      fillScrollingText(enc.planes(), retina.width, retina.height, f * 45);
      EncodeRequest req;
      req.pts_us = int64_t(f + 1) * 16'667;
      req.tag = uint64_t(f + 1);
      req.force_idr = (f == 0 || f == 20 || f == 35);
      req.bitrate_bps = f < 15 ? 8'000'000 : (f < 30 ? 2'700'000 : 1'000'000);
      std::string err;
      assert(enc.submit(req, err));
      std::vector<EncodeResult> out;
      assert(enc.poll(out, false) && out.size() == 1);
      assert(out[0].status == EncodeStatus::encoded);
      assert(out[0].annex_b.size() > 4);
      assert(out[0].annex_b[0] == 0 && out[0].annex_b[1] == 0 && out[0].annex_b[2] == 0 &&
             out[0].annex_b[3] == 1);
      if (out[0].keyframe) {
        assert(hasNalUnit(out[0].annex_b, 5));
        ++keyframes;
      }
    }
    assert(keyframes == 3);
  }

  {
    X264VbvLimits limits;
    limits.apply(10000, 4000, false);
    int want_max = 10000;
    while (want_max > 9500 && !limits.shouldReconfigure(want_max, 4000, false)) want_max -= 100;
    assert(want_max == 9500);
    assert(10000 - want_max == 500);
    assert(limits.max_kbit == 10000 && limits.buf_kbit == 4000 && !limits.wide);

    limits.apply(want_max, 4000, false);
    assert(limits.max_kbit == 9500);
    assert(!limits.shouldReconfigure(want_max - 100, 4000, false));
    assert(limits.shouldReconfigure(want_max - 475, 4000, false));

    want_max = 9500;
    while (want_max < 10500 && !limits.shouldReconfigure(want_max, 4000, false)) want_max += 100;
    assert(want_max == 10500);
    assert(limits.max_kbit == 9500);

    assert(!limits.shouldReconfigure(9500, 3960, false));
    assert(limits.shouldReconfigure(9500, 3600, false));
    assert(limits.shouldReconfigure(9500, 4000, true));

    limits.apply(9500, 3800, true);
    assert(limits.max_kbit == 9500 && limits.buf_kbit == 3800 && limits.wide);
    limits.apply(10000, 4000, false);
    assert(!limits.shouldReconfigure(10000, 4000, false));
    assert(!limits.shouldReconfigure(10400, 4370, false));
    assert(limits.shouldReconfigure(11000, 4400, false));
    assert(limits.shouldReconfigure(10000, 4000, true));
  }

  {
    const EncoderConfig config{"x264", 320, 240, 30, 2'000'000, true};
    std::string err;
    const auto encoder = createX264Encoder(config, err);
    assert(encoder && err.empty());
    for (int f = 0; f < 6; ++f) {
      EncodeRequest req;
      req.pts_us = int64_t(f) * 33'333;
      req.tag = uint64_t(f + 1);
      req.force_idr = f == 0;
      req.bitrate_bps = config.bitrate_bps - uint64_t(f) * 20'000;
      assert(encoder->submit(req, err));
      std::vector<EncodeResult> out;
      assert(encoder->poll(out, false) && out.size() == 1 && out[0].status == EncodeStatus::encoded);
    }
    assert(encoder->reset(err));
    EncodeRequest req;
    req.pts_us = 6 * 33'333;
    req.tag = 7;
    req.force_idr = true;
    req.bitrate_bps = config.bitrate_bps;
    assert(encoder->submit(req, err));
    std::vector<EncodeResult> out;
    assert(encoder->poll(out, false) && out.size() == 1);
    assert(out[0].status == EncodeStatus::encoded && out[0].keyframe && hasNalUnit(out[0].annex_b, 5));
  }

  std::puts("encoder state machine and VBV reconfiguration checks passed");
  return 0;
}
