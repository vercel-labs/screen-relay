#include "screenshot.hpp"
#include "backend.hpp"
#include "server.hpp"
#include "core/capture-source.hpp"
#include "core/image-scale.hpp"
#include "core/jpeg-encode.hpp"
#include "core/png-fit.hpp"
#include "core/surface-budget.hpp"
#include <libwebsockets.h>
#include <cstdio>
#include <memory>
#include <stdexcept>

namespace relay {
namespace {
constexpr size_t max_screenshot_bytes = 8u * 1024u * 1024u;

void require(bool ok, const char* error) {
  if (!ok) throw std::runtime_error(error);
}

struct Resources {
  std::unique_ptr<CaptureSource> source;
  SurfacePlan plan;
  RgbaScaleTable table;
  std::vector<uint8_t> roi_pixels;

  void init(const Backend& backend, unsigned fps, double stream_scale) {
    source = backend.capture();
    if (!source) throw std::runtime_error("capture source unavailable");
    const auto dimensions = source->dimensions();
    const SurfaceBudget budget = SurfaceBudget::forFps(fps);
    const double effective_scale = source->handlesStreamScale() ? 1.0 : stream_scale;
    plan = planSurface(dimensions.first, dimensions.second, budget, SurfaceScaleMode::exact, effective_scale);
    if (!plan.ok()) throw std::runtime_error(surfacePlanError(dimensions.first, dimensions.second, budget.fps,
                                                             effective_scale));
    if (plan.scaled()) table.build(plan.source_width, plan.source_height, plan.stream_width, plan.stream_height);
  }

  bool changed() const { return source && source->pollChange() != SourceChange::none; }

  /** Scales the frame through table into roi_pixels and returns it as a tightly packed view. */
  FrameView scaledRegion(const FrameView& image, const RgbaScaleTable& table) {
    const int slice_w = table.dst_width;
    const int slice_h = table.dst_height;
    roi_pixels.resize(size_t(slice_w) * size_t(slice_h) * 4u);
    scaleRgbaRect(image.data, image.stride, table, roi_pixels.data(), slice_w * 4, {0, 0, slice_w, slice_h});
    return {roi_pixels.data(), slice_w * 4, slice_w, slice_h, image.format};
  }

  /** Returns the requested region as a cropped strided view of the raw frame, or as a scaled ROI buffer. */
  FrameView region(const FrameView& image, const CropRect& rect, bool whole_frame) {
    if (!plan.scaled()) {
      if (whole_frame) return {image.data, image.stride, image.width, image.height, image.format};
      return {image.data + size_t(rect.y) * size_t(image.stride) + size_t(rect.x) * 4u, image.stride, rect.width,
              rect.height, image.format};
    }
    if (whole_frame) return scaledRegion(image, table);
    return scaledRegion(image, scaleTableForRect(table, {rect.x, rect.y, rect.width, rect.height}));
  }

  std::vector<uint8_t> capture(const ScreenshotRequest& request) {
    const CropRect& rect = request.region;
    source->drainDamage();
    const FrameView image = source->capture();
    require(image.data && image.x == 0 && image.y == 0 && image.width == plan.source_width &&
                image.height == plan.source_height && image.stride >= plan.source_width * 4 &&
                image.stride <= plan.source_width * 8 &&
                (image.format == PixelFormat::BGRA || image.format == PixelFormat::ARGB),
            "unsupported screenshot frame");
    const bool whole_frame =
        rect.empty() || (rect.x == 0 && rect.y == 0 && rect.width == plan.stream_width &&
                         rect.height == plan.stream_height);
    if (!whole_frame) {
      require(validCrop(rect, plan.stream_width, plan.stream_height), "region is outside the captured frame");
    }
    FrameView view = region(image, rect, whole_frame);
    std::vector<uint8_t> scaled;
    int dst_w = 0, dst_h = 0;
    if (scaledScreenshotSize(view.width, view.height, request.options.max_width, dst_w, dst_h)) {
      scaled.resize(size_t(dst_w) * size_t(dst_h) * 4u);
      scaleWeightedRgbaFrame(view.data, view.stride, view.width, view.height, scaled.data(), dst_w * 4, dst_w, dst_h);
      view = FrameView{scaled.data(), dst_w * 4, dst_w, dst_h, view.format};
    }
    if (request.options.format == ScreenshotFormat::jpeg) {
      auto jpeg = encodeBoundedJpeg(view, request.options.quality, max_screenshot_bytes);
      if (!jpeg.ok()) throw std::runtime_error(jpeg.error);
      if (jpeg.state == JpegEncodeState::encoded_scaled) {
        std::fprintf(stderr, "screenshot: scaled %dx%d to %dx%d to fit 8 MiB JPEG limit\n",
                     view.width, view.height, jpeg.width, jpeg.height);
      }
      return std::move(jpeg.jpeg);
    }
    auto png = encodeBoundedPng(view, max_screenshot_bytes);
    if (!png.ok()) throw std::runtime_error(png.error);
    if (png.state == PngFitState::encoded_scaled) {
      std::fprintf(stderr, "screenshot: scaled %dx%d to %dx%d to fit 8 MiB PNG limit\n",
                   view.width, view.height, png.width, png.height);
    }
    return std::move(png.png);
  }
};
}  // namespace

void Screenshot::start(lws_context* context) {
  worker_ = std::thread([this, context] { run(context); });
}

bool Screenshot::request(const ScreenshotRequest& request) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (busy_ || stopping_) return false;
  busy_ = requested_ = true;
  pending_request_ = request;
  ready_.notify_one();
  return true;
}

bool Screenshot::take(std::vector<uint8_t>& image, ScreenshotFormat& format, std::string& error) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!complete_) return false;
  image = std::move(bytes_);
  format = ready_format_;
  error = std::move(error_);
  complete_ = false;
  return true;
}

void Screenshot::finish() {
  std::lock_guard<std::mutex> lock(mutex_);
  busy_ = false;
}

void Screenshot::stop() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    ready_.notify_one();
  }
  if (worker_.joinable()) worker_.join();
}

void Screenshot::run(lws_context* context) {
  auto* server = static_cast<Server*>(lws_context_user(context));
  const auto& backend = backendFor(server->config.backend);
  const unsigned fps = server->config.fps;
  const double stream_scale = server->config.stream_scale;
  std::unique_ptr<Resources> resources;
  for (;;) {
    ScreenshotRequest request;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      ready_.wait(lock, [this] { return stopping_ || requested_; });
      if (stopping_) return;
      requested_ = false;
      request = pending_request_;
    }
    std::vector<uint8_t> result;
    std::string error;
    try {
      if (resources && resources->changed()) resources.reset();
      if (!resources) {
        resources = std::make_unique<Resources>();
        resources->init(backend, fps, stream_scale);
      }
      result = resources->capture(request);
    } catch (const std::exception& failure) {
      error = failure.what();
      resources.reset();
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      bytes_ = std::move(result);
      error_ = std::move(error);
      ready_format_ = request.options.format;
      complete_ = true;
    }
    lws_cancel_service(context);
  }
}

}  // namespace relay
