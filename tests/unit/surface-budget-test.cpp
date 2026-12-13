#include "core/scaled-capture.hpp"
#include "core/surface-budget.hpp"
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <random>
#include <stdexcept>
#include <vector>

namespace {
void require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "surface-budget-test failed: %s\n", message);
    std::exit(1);
  }
}

class SyntheticSource final : public relay::CaptureSource {
 public:
  SyntheticSource(int w, int h, relay::PixelFormat fmt = relay::PixelFormat::BGRA)
      : width_(w), height_(h), format_(fmt), pixels_(size_t(w) * size_t(h) * 4u, 0) {
    fillSolid(40, 120, 200);
  }

  bool handles_scale_ = false;
  relay::SourceChange change_ = relay::SourceChange::none;
  relay::SourceChange pollChange() override { return change_; }
  bool handlesStreamScale() const override { return handles_scale_; }

  void resize(int w, int h) {
    width_ = w;
    height_ = h;
    pixels_.assign(size_t(w) * size_t(h) * 4u, 0);
    sub_pixels_.clear();
    has_sub_rect_ = false;
    has_override_damage_ = false;
    no_damage_ = false;
    fillSolid(40, 120, 200);
  }

  void fillSolid(uint8_t b, uint8_t g, uint8_t r) {
    for (size_t i = 0; i < pixels_.size(); i += 4) {
      pixels_[i] = b;
      pixels_[i + 1] = g;
      pixels_[i + 2] = r;
      pixels_[i + 3] = 255;
    }
  }

  void paintRect(int x, int y, int w, int h, uint8_t b, uint8_t g, uint8_t r) {
    for (int row = y; row < y + h; ++row) {
      for (int col = x; col < x + w; ++col) {
        uint8_t* p = pixels_.data() + (size_t(row) * size_t(width_) + size_t(col)) * 4u;
        p[0] = b;
        p[1] = g;
        p[2] = r;
        p[3] = 255;
      }
    }
    sub_rect_ = {x, y, w, h};
    has_sub_rect_ = true;
  }

  relay::WaitHandle fd() const override { return relay::WaitHandle{}; }
  std::pair<int, int> dimensions() const override { return {width_, height_}; }
  bool drainDamage() override { return true; }
  relay::PixelFormat pixelFormat() const override { return format_; }
  bool cursorSupported() const override { return true; }

  std::optional<relay::CursorImage> cursor(bool) override {
    relay::CursorImage cur;
    cur.width = 32;
    cur.height = 32;
    cur.xhot = 8;
    cur.yhot = 12;
    cur.rgba.assign(32u * 32u * 4u, 0);
    for (size_t i = 0; i < cur.rgba.size(); i += 8) std::memset(&cur.rgba[i], 255, 4);
    return cur;
  }

  void setCaptureOverrideDamage(relay::DamageRect rect) {
    override_damage_ = rect;
    has_override_damage_ = true;
  }

  relay::FrameView capture() override {
    if (has_override_damage_) {
      sub_rect_ = override_damage_;
      has_sub_rect_ = true;
      has_override_damage_ = false;
    }
    return {pixels_.data(), width_ * 4, width_, height_, format_, 0, 0};
  }

  relay::FrameView captureChanged(bool full) override {
    if (full || !has_sub_rect_) return capture();
    sub_pixels_.resize(size_t(sub_rect_.width) * size_t(sub_rect_.height) * 4u);
    for (int row = 0; row < sub_rect_.height; ++row) {
      std::memcpy(sub_pixels_.data() + size_t(row) * size_t(sub_rect_.width) * 4u,
                  pixels_.data() + (size_t(sub_rect_.y + row) * size_t(width_) + size_t(sub_rect_.x)) * 4u,
                  size_t(sub_rect_.width) * 4u);
    }
    return {sub_pixels_.data(), sub_rect_.width * 4, sub_rect_.width, sub_rect_.height, format_, sub_rect_.x, sub_rect_.y};
  }

  void reportNoDamage() { no_damage_ = true; }

  bool changedRects(std::vector<relay::DamageRect>& out) override {
    if (no_damage_) {
      out.clear();
      return true;
    }
    if (!has_sub_rect_) return false;
    out = {sub_rect_};
    return true;
  }

 private:
  int width_, height_;
  relay::PixelFormat format_;
  std::vector<uint8_t> pixels_;
  std::vector<uint8_t> sub_pixels_;
  relay::DamageRect sub_rect_{};
  bool has_sub_rect_ = false;
  relay::DamageRect override_damage_{};
  bool has_override_damage_ = false;
  bool no_damage_ = false;
};
}  // namespace

int main() {
  using namespace relay;

  require(h264LevelIdc(1280, 720, 60) == 32, "720p60 should be level 3.2");
  require(h264LevelIdc(1920, 1080, 60) == 42, "1080p60 should be level 4.2");
  require(h264LevelIdc(3840, 2160, 60) == 52, "4K60 should be level 5.2");
  require(h264LevelIdc(3008, 1692, 60) == 52, "3008x1692@60 should be level 5.2");
  require(h264LevelIdc(3008, 1692, 120) == 60, "3008x1692@120 exceeds level 5.2 (level 6.0)");
  require(h264LevelIdc(6016, 3384, 60) == 61, "6016x3384@60 should be level 6.1");
  require(h264LevelIdc(6016, 3384, 240) == h264_level_unsupported, "a rate beyond level 6.2 must be unsupported");
  require(h264LevelIdc(16384, 16384, 60) == h264_level_unsupported, "a frame beyond level 6.2 must be unsupported");
  require(h264LevelIdc(std::numeric_limits<int>::max(), std::numeric_limits<int>::max(),
                       std::numeric_limits<unsigned>::max()) == h264_level_unsupported,
          "a macroblock rate that overflows uint64 must be unsupported");
  require(h264LevelIdc(268435455, 268435455, 65536) == h264_level_unsupported,
          "a frame whose macroblock rate wraps to zero must be unsupported");
  require(h264LevelIdc(3840, 2160, 0) == h264LevelIdc(3840, 2160, 1), "fps 0 must count as one frame per second");
  require(macroblocksPerSecond(2, 3) == 6 && macroblocksPerSecond(0, 0) == 0, "macroblock rate mismatch");
  require(macroblocksPerSecond(uint64_t(1) << 62, 8) == std::numeric_limits<uint64_t>::max(),
          "an overflowing macroblock rate must saturate");

  {
    const auto p = planSurface(3840, 2160, SurfaceBudget::forFps(60), SurfaceScaleMode::exact);
    require(p.state == SurfaceFitState::native && !p.scaled(), "4K60 must stay native");
    require(p.stream_width == 3840 && p.stream_height == 2160 && p.h264_level_idc == 52, "4K60 plan mismatch");
  }
  {
    const auto p = planSurface(2160, 3840, SurfaceBudget::forFps(60), SurfaceScaleMode::exact);
    require(p.state == SurfaceFitState::native && p.stream_width == 2160 && p.stream_height == 3840,
            "portrait 4K60 must stay native");
  }
  {
    const auto p = planSurface(3024, 1964, SurfaceBudget::forFps(60), SurfaceScaleMode::exact);
    require(p.state == SurfaceFitState::native, "14-inch MBP Retina must stay native");
  }
  {
    const auto p = planSurface(3456, 2234, SurfaceBudget::forFps(60), SurfaceScaleMode::exact);
    require(p.state == SurfaceFitState::native, "16-inch MBP Retina must stay native");
  }
  {
    const auto p = planSurface(1365, 767, SurfaceBudget::forFps(60), SurfaceScaleMode::exact);
    require(p.state == SurfaceFitState::clamped_even && p.stream_width == 1364 && p.stream_height == 766,
            "odd dimensions must clamp even");
  }
  {
    const auto p = planSurface(5120, 1440, SurfaceBudget::forFps(60), SurfaceScaleMode::exact);
    require(p.state == SurfaceFitState::scaled_axis_limit && p.stream_width == 4096 && p.stream_height == 1152,
            "5120x1440 ultrawide must scale to 4096 axis limit");
    require(p.h264_level_idc <= 52, "ultrawide must fit level 5.2");
  }
  {
    const auto p60 = planSurface(6016, 3384, SurfaceBudget::forFps(60), SurfaceScaleMode::exact);
    require(p60.state == SurfaceFitState::scaled_level_budget && p60.ok() && p60.scaled(), "6K@60 must scale");
    require(p60.h264_level_idc <= 52 && p60.stream_width <= 4096 && p60.stream_height <= 4096, "6K@60 must fit level 5.2");
    require((p60.stream_width & 1) == 0 && (p60.stream_height & 1) == 0, "6K@60 stream size must be even");
    require(std::abs(double(p60.stream_width) / p60.stream_height - 6016.0 / 3384.0) < 0.01, "6K@60 aspect drift");

    const auto p120 = planSurface(6016, 3384, SurfaceBudget::forFps(120), SurfaceScaleMode::exact);
    require(p120.state == SurfaceFitState::scaled_level_budget && p120.h264_level_idc <= 52, "6K@120 must fit level 5.2");
    require(p120.stream_width < p60.stream_width, "120 fps must scale smaller than 60 fps");
  }
  {
    const auto p3k60 = planSurface(3008, 1692, SurfaceBudget::forFps(60), SurfaceScaleMode::exact);
    require(p3k60.state == SurfaceFitState::native, "3008x1692@60 must stay native");
    const auto p3k120 = planSurface(3008, 1692, SurfaceBudget::forFps(120), SurfaceScaleMode::exact);
    require(p3k120.state == SurfaceFitState::scaled_level_budget && p3k120.h264_level_idc <= 52,
            "3008x1692@120 must scale down to level 5.2");
  }
  {
    const auto win6k = planSurface(6016, 3384, SurfaceBudget::forFps(60), SurfaceScaleMode::power_of_two);
    require(win6k.ok() && win6k.shift == 1 && win6k.stream_width == 3008 && win6k.stream_height == 1692,
            "Windows power-of-two 6K@60 must shift by 1 to 3008x1692");
    const auto win4k120 = planSurface(3840, 2160, SurfaceBudget::forFps(120), SurfaceScaleMode::power_of_two);
    require(win4k120.ok() && win4k120.shift == 1 && win4k120.stream_width == 1920 && win4k120.stream_height == 1080,
            "Windows power-of-two 4K@120 must shift by 1 to 1920x1080");
    const auto win8k60 = planSurface(7680, 4320, SurfaceBudget::forFps(60), SurfaceScaleMode::power_of_two);
    require(win8k60.ok() && win8k60.shift == 1 && win8k60.stream_width == 3840 && win8k60.stream_height == 2160,
            "Windows power-of-two 8K@60 must shift by 1 to 3840x2160");
  }
  {
    const auto rejected = planSurface(20000, 240, SurfaceBudget::forFps(60), SurfaceScaleMode::exact);
    require(!rejected.ok() && rejected.state == SurfaceFitState::rejected, "extreme aspect ratio must be rejected");
  }

  {
    const auto p = planSurface(3424, 1830, SurfaceBudget::forFps(60), SurfaceScaleMode::exact, 0.5);
    require(p.ok() && p.state == SurfaceFitState::scaled_requested, "0.5 scale on a native 3424x1830 must be requested scaling");
    require(p.stream_width == 1712 && p.stream_height == 914, "0.5 scale on 3424x1830 must halve the surface");
    const auto shifted = planSurface(3424, 1830, SurfaceBudget::forFps(60), SurfaceScaleMode::power_of_two, 0.5);
    require(shifted.ok() && shifted.shift == 1 && shifted.stream_width == 1712 && shifted.stream_height == 914,
            "power-of-two 0.5 scale on 3424x1830 must shift by 1");
  }
  {
    const auto p = planSurface(5120, 2160, SurfaceBudget::forFps(60), SurfaceScaleMode::exact, 0.5);
    require(p.ok() && p.stream_width == 2560 && p.stream_height == 1080, "0.5 scale on 5120x2160 must halve the surface");
    const auto shifted = planSurface(5120, 2160, SurfaceBudget::forFps(60), SurfaceScaleMode::power_of_two, 0.5);
    require(shifted.ok() && shifted.shift == 1 && shifted.stream_width == 2560 && shifted.stream_height == 1080,
            "power-of-two 0.5 scale on 5120x2160 must halve the surface");
  }
  {
    const auto p = planSurface(1280, 720, SurfaceBudget::forFps(60), SurfaceScaleMode::exact, 0.1);
    require(!p.ok() && p.state == SurfaceFitState::rejected, "0.1 scale on 1280x720 must be rejected");
    const auto shifted = planSurface(1280, 720, SurfaceBudget::forFps(60), SurfaceScaleMode::power_of_two, 0.1);
    require(!shifted.ok() && shifted.state == SurfaceFitState::rejected, "power-of-two 0.1 scale on 1280x720 must be rejected");
  }
  {
    require(planSurface(3424, 1830, SurfaceBudget::forFps(60), SurfaceScaleMode::exact, 1.0).state == SurfaceFitState::native,
            "1.0 scale must keep the native surface");
    require(planSurface(3424, 1830, SurfaceBudget::forFps(60), SurfaceScaleMode::exact, NAN).state == SurfaceFitState::native,
            "nan scale must keep the native surface");
    require(planSurface(3424, 1830, SurfaceBudget::forFps(60), SurfaceScaleMode::exact, 1.5).state == SurfaceFitState::native,
            "scale above 1 must keep the native surface");
    require(planSurface(3424, 1830, SurfaceBudget::forFps(60), SurfaceScaleMode::exact, 0.0).state == SurfaceFitState::native,
            "zero scale must keep the native surface");
  }

  {
    auto raw = std::make_unique<SyntheticSource>(1280, 720);
    auto* raw_ptr = raw.get();
    SurfacePlan plan;
    auto fitted = fitCaptureSourceToBudget(std::move(raw), 60, 1.0, &plan);
    require(fitted.get() == raw_ptr && !plan.scaled(), "native source must not be wrapped");
  }
  {
    auto raw = std::make_unique<SyntheticSource>(5120, 2880);
    auto* raw_ptr = raw.get();
    SurfacePlan plan;
    auto fitted = fitCaptureSourceToBudget(std::move(raw), 60, 1.0, &plan);
    require(fitted.get() != raw_ptr && plan.scaled(), "5K source must be wrapped by ScaledCaptureSource");
    const auto dims = fitted->dimensions();
    require(dims.first == plan.stream_width && dims.second == plan.stream_height, "scaled dimensions mismatch");
    const auto initial = fitted->captureChanged(true);
    require(initial.width == dims.first && initial.height == dims.second, "initial scaled frame size mismatch");
    require(initial.data[0] == 40 && initial.data[1] == 120 && initial.data[2] == 200, "initial solid color mismatch");

    raw_ptr->paintRect(1024, 576, 1024, 576, 210, 50, 30);
    raw_ptr->setCaptureOverrideDamage({3072, 1728, 512, 288});
    const auto updated = fitted->captureChanged(false);
    std::vector<DamageRect> rects;
    require(fitted->changedRects(rects) && rects.size() == 2, "scaled sub-rect bootstrap must preserve both original and new damage");
    const int cx = int(int64_t(1536) * dims.first / 5120);
    const int cy = int(int64_t(864) * dims.second / 2880);
    const bool covers_original = (rects[0].x <= cx && cx < rects[0].x + rects[0].width &&
                                  rects[0].y <= cy && cy < rects[0].y + rects[0].height);
    require(covers_original, "original sub-rect damage was lost during shadow bootstrap");
    const uint8_t* px = updated.data + size_t(cy) * size_t(updated.stride) + size_t(cx) * 4u;
    require(px[0] == 210 && px[1] == 50 && px[2] == 30, "scaled sub-rect center pixel mismatch");
    require(updated.data[0] == 40 && updated.data[1] == 120 && updated.data[2] == 200, "untouched pixel corrupted");

    const auto cur = fitted->cursor(true);
    require(cur && cur->width < 32 && cur->height < 32 && cur->xhot < cur->width && cur->yhot < cur->height,
            "scaled cursor dimensions/hotspot mismatch");
    require(cur->rgba[0] == 255 && cur->rgba[1] == 255 && cur->rgba[2] == 255,
            "scaled cursor must not darken straight-alpha edges");
  }
  {
    auto raw = std::make_unique<SyntheticSource>(5120, 2880);
    auto* raw_ptr = raw.get();
    auto fitted = fitCaptureSourceToBudget(std::move(raw), 60);
    fitted->captureChanged(true);
    raw_ptr->reportNoDamage();
    fitted->captureChanged(false);
    std::vector<DamageRect> rects;
    require(fitted->changedRects(rects) && rects.empty(), "empty source damage must report no stream damage");
  }

  {
    auto raw = std::make_unique<SyntheticSource>(5120, 2880);
    auto* raw_ptr = raw.get();
    raw->change_ = SourceChange::rebind;
    auto fitted = fitCaptureSourceToBudget(std::move(raw), 60);
    require(fitted.get() != raw_ptr, "a rebinding source must still be wrapped");
    require(fitted->pollChange() == SourceChange::rebind, "a fitted source forwards a geometry change");
  }
  {
    auto raw = std::make_unique<SyntheticSource>(5120, 2880);
    auto* raw_ptr = raw.get();
    raw->change_ = SourceChange::replace;
    auto fitted = fitCaptureSourceToBudget(std::move(raw), 60);
    require(fitted.get() != raw_ptr, "a retired source must still be wrapped");
    require(fitted->pollChange() == SourceChange::replace, "a fitted source forwards retirement");
  }
  {
    auto raw = std::make_unique<SyntheticSource>(5120, 2880);
    auto* raw_ptr = raw.get();
    SurfacePlan plan;
    auto fitted = fitCaptureSourceToBudget(std::move(raw), 60, 1.0, &plan);
    require(fitted.get() != raw_ptr && plan.scaled(), "5K source must be wrapped before re-fitting");
    raw_ptr->resize(2560, 1440);
    SurfacePlan refit;
    auto resized = fitCaptureSourceToBudget(std::move(fitted), 60, 1.0, &refit);
    require(resized.get() == raw_ptr, "re-fitting a wrapped source must unwrap it before planning");
    require(refit.state == SurfaceFitState::native && !refit.scaled(), "a shrunk source must plan from its new size");
    require(resized->dimensions() == std::make_pair(2560, 1440), "a re-fitted source must report the new dimensions");
  }
  {
    auto raw = std::make_unique<SyntheticSource>(5120, 2880);
    auto* raw_ptr = raw.get();
    auto fitted = fitCaptureSourceToBudget(std::move(raw), 60);
    raw_ptr->resize(6016, 3384);
    SurfacePlan plan;
    auto resized = fitCaptureSourceToBudget(std::move(fitted), 60, 1.0, &plan);
    require(resized.get() != raw_ptr && plan.scaled() && plan.source_width == 6016,
            "a grown source must be re-wrapped for its new size");
    require(resized->dimensions() == std::make_pair(plan.stream_width, plan.stream_height),
            "a re-wrapped source must report the new stream dimensions");
  }

  {
    auto raw = std::make_unique<SyntheticSource>(1712, 914);
    auto* raw_ptr = raw.get();
    SurfacePlan plan;
    auto fitted = fitCaptureSourceToBudget(std::move(raw), 60, 0.5, &plan);
    require(fitted.get() != raw_ptr, "a plain source must be wrapped for a 0.5 stream scale");
    require(plan.state == SurfaceFitState::scaled_requested && plan.stream_width == 856 && plan.stream_height == 456,
            "0.5 stream scale on 1712x914 must produce 856x456");
    require(fitted->dimensions().first == 856 && fitted->dimensions().second == 456,
            "a wrapped source must report the scaled dimensions");
  }
  {
    auto raw = std::make_unique<SyntheticSource>(1712, 914);
    raw->handles_scale_ = true;
    auto* raw_ptr = raw.get();
    SurfacePlan plan;
    auto fitted = fitCaptureSourceToBudget(std::move(raw), 60, 0.5, &plan);
    require(fitted.get() == raw_ptr && !plan.scaled(), "a source that handles stream scale must not be scaled twice");
    require(fitted->dimensions().first == 1712 && fitted->dimensions().second == 914,
            "a source that handles stream scale must keep its dimensions");
  }
  {
    auto raw = std::make_unique<SyntheticSource>(1280, 720);
    bool named = false;
    try {
      fitCaptureSourceToBudget(std::move(raw), 60, 0.1);
    } catch (const std::runtime_error& error) {
      named = std::strstr(error.what(), "stream.scale") != nullptr;
    }
    require(named, "a stream scale below 320x240 must name stream.scale in the error");
  }
  {
    auto raw = std::make_unique<SyntheticSource>(1280, 720);
    raw->handles_scale_ = true;
    bool threw = false;
    try {
      fitCaptureSourceToBudget(std::move(raw), 60, 0.1);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    require(!threw, "a source that handles stream scale must ignore stream.scale");
  }
  {
    std::mt19937 rng(20261213u);
    const unsigned rates[] = {1, 10, 24, 25, 30, 50, 60, 72, 90, 120, 144, 240};
    const double scales[] = {1.0, 0.75, 0.5, 0.25, 0.1};
    for (int iteration = 0; iteration < 5000; ++iteration) {
      const int width = 1 + int(rng() % 8000);
      const int height = 1 + int(rng() % 8000);
      const unsigned fps = rates[rng() % (sizeof(rates) / sizeof(rates[0]))];
      const double scale = scales[rng() % (sizeof(scales) / sizeof(scales[0]))];
      const auto mode = (rng() & 1u) ? SurfaceScaleMode::exact : SurfaceScaleMode::power_of_two;
      const SurfaceBudget budget = SurfaceBudget::forFps(fps);
      const auto plan = planSurface(width, height, budget, mode, scale);
      if (!plan.ok()) {
        require(plan.state == SurfaceFitState::rejected, "a rejected plan must report the rejected state");
        continue;
      }
      require(plan.source_width == width && plan.source_height == height, "a plan must keep its source dimensions");
      require(plan.stream_width >= min_frame_width && plan.stream_height >= min_frame_height,
              "an accepted plan must respect the minimum frame size");
      require(plan.stream_width <= max_frame_width && plan.stream_height <= max_frame_height,
              "an accepted plan must respect the maximum frame size");
      require((plan.stream_width & 1) == 0 && (plan.stream_height & 1) == 0, "an accepted plan must be even");
      require(plan.stream_width <= width && plan.stream_height <= height, "an accepted plan must not enlarge the source");
      require(fitsSurfaceBudget(plan.stream_width, plan.stream_height, budget), "an accepted plan must fit the budget");
      require(plan.frame_macroblocks == surfaceMacroblocks(plan.stream_width, plan.stream_height),
              "a plan must report its macroblock count");
      require(plan.macroblocks_per_sec == plan.frame_macroblocks * uint64_t(fps) &&
              plan.macroblocks_per_sec == macroblocksPerSecond(plan.frame_macroblocks, fps),
              "a plan must report its macroblock rate");
      require(plan.h264_level_idc == h264LevelIdc(plan.stream_width, plan.stream_height, fps) &&
              plan.h264_level_idc <= budget.max_h264_level_idc && plan.h264_level_idc != h264_level_unsupported,
              "an accepted plan must report its exact H.264 level");
      require(plan.scaled() == (plan.stream_width != width || plan.stream_height != height),
              "a plan must report whether it scaled");
    }
  }
  std::puts("surface budget and scaler checks passed");
  return 0;
}
