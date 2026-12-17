#include "screenshot.hpp"
#include "backend.hpp"
#include "server.hpp"
#include "core/capture-source.hpp"
#include "core/image-scale.hpp"
#include "core/jpeg-encode.hpp"
#include "core/png-fit.hpp"
#include "core/scaled-capture.hpp"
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
  int width = 0, height = 0;

  void init(const Backend& backend, unsigned fps, double stream_scale) {
    source = fitCaptureSourceToBudget(backend.capture(), fps, stream_scale);
    const auto dimensions = source->dimensions();
    width = dimensions.first;
    height = dimensions.second;
  }

  bool changed() const { return source && source->pollChange() != SourceChange::none; }

  std::vector<uint8_t> capture(const ScreenshotRequest& request) {
    const CropRect& rect = request.region;
    source->drainDamage();
    const auto image = source->capture();
    require(image.data && image.width == width && image.height == height && image.stride >= width * 4 &&
            image.stride <= width * 8 && (image.format == PixelFormat::BGRA || image.format == PixelFormat::ARGB),
            "unsupported screenshot frame");
    std::vector<uint8_t> cropped;
    FrameView view = image;
    const bool whole_frame = rect.empty() || (rect.x == 0 && rect.y == 0 && rect.width == image.width &&
                                              rect.height == image.height);
    if (!whole_frame) {
      require(validCrop(rect, image.width, image.height), "region is outside the captured frame");
      cropped = cropBgra(image.data, size_t(image.stride), rect);
      view = FrameView{cropped.data(), rect.width * 4, rect.width, rect.height, image.format};
    }
    std::vector<uint8_t> scaled;
    int dst_w = 0, dst_h = 0;
    if (scaledScreenshotSize(view.width, view.height, request.options.max_width, dst_w, dst_h)) {
      scaled.resize(size_t(dst_w) * size_t(dst_h) * 4u);
      scaleRgbaFrame(view.data, view.stride, view.width, view.height, scaled.data(), dst_w * 4, dst_w, dst_h);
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
