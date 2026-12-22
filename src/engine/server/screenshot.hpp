#pragma once

#include "core/image-crop.hpp"
#include "core/screenshot-query.hpp"
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct lws_context;

namespace relay {
/// One screenshot capture request: the frame region and the output options.
struct ScreenshotRequest {
  CropRect region{};
  ScreenshotOptions options{};
};

// One job/result globally. The worker owns its capture source and PNG codec.
class Screenshot {
 public:
  ~Screenshot() { stop(); }
  void start(lws_context* context);
  /** Requests a capture of `request.region` in frame pixels; an empty rectangle captures the whole frame. */
  bool request(const ScreenshotRequest& request = {});
  bool take(std::vector<uint8_t>& image, ScreenshotFormat& format, std::string& error);
  void finish();
  void stop();
 private:
  std::mutex mutex_;
  std::condition_variable ready_;
  std::thread worker_;
  bool busy_ = false, requested_ = false, complete_ = false, stopping_ = false;
  std::vector<uint8_t> bytes_;
  std::string error_;
  ScreenshotRequest pending_request_{};
  ScreenshotFormat ready_format_ = ScreenshotFormat::png;
  void run(lws_context* context);
};
}  // namespace relay
