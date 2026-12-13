#include "server/backend.hpp"
#include "server/clipboard.hpp"
#include "server/config.hpp"
#include "server/metrics.hpp"
#include "server/rtc.hpp"
#include "server/wire.hpp"
#include <libwebsockets.h>
#ifdef RELAY_RTC
#include <rtc/rtc.hpp>
#endif
#include <cassert>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <random>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <sys/stat.h>
#else
#include <windows.h>
#include <aclapi.h>
#endif

#ifdef _WIN32
static bool setPrivateWindowsAcl(const std::string& path) {
  HANDLE token = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
  alignas(TOKEN_USER) unsigned char buffer[256];
  DWORD length = 0;
  const bool queried = GetTokenInformation(token, TokenUser, buffer, sizeof(buffer), &length);
  CloseHandle(token);
  if (!queried) return false;
  EXPLICIT_ACCESS_A ea{};
  ea.grfAccessPermissions = FILE_ALL_ACCESS;
  ea.grfAccessMode = SET_ACCESS;
  ea.grfInheritance = NO_INHERITANCE;
  ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
  ea.Trustee.TrusteeType = TRUSTEE_IS_USER;
  ea.Trustee.ptstrName = static_cast<LPSTR>(reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid);
  PACL dacl = nullptr;
  if (SetEntriesInAclA(1, &ea, nullptr, &dacl) != ERROR_SUCCESS) return false;
  std::string mutable_path = path;
  const DWORD rc = SetNamedSecurityInfoA(mutable_path.data(), SE_FILE_OBJECT,
                                         DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                         nullptr, nullptr, dacl, nullptr);
  LocalFree(dacl);
  return rc == ERROR_SUCCESS;
}
#endif

static bool engineConfig(const std::vector<std::string>& options, relay::Config& config, std::string* error = nullptr) {
  relay::Config parsed;
  std::vector<std::string> values = {"relay-engine", "--viewer-dir", "build/test-viewer"};
  values.insert(values.end(), options.begin(), options.end());
  std::vector<char*> argv;
  for (auto& value : values) argv.push_back(value.data());
  try {
    if (!relay::parseConfig(int(argv.size()), argv.data(), parsed)) return false;
  } catch (const std::runtime_error& exception) {
    if (error) *error = exception.what();
    return false;
  }
  config = std::move(parsed);
  return true;
}

#ifdef RELAY_RTC
namespace {
using namespace relay;
using OfferClock = std::chrono::steady_clock;

/** One-shot flag with a bounded wait for cross-thread signalling. */
struct Flag {
  std::mutex mutex;
  std::condition_variable cv;
  bool raised = false;
  void raise() {
    std::lock_guard<std::mutex> lock(mutex);
    raised = true;
    cv.notify_all();
  }
  bool wait(std::chrono::seconds timeout) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, timeout, [this] { return raised; });
  }
};

uint64_t offerNowUs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(OfferClock::now().time_since_epoch()).count());
}

/** Gathers a client offer and returns its SDP, or an empty string when gathering does not finish in time. */
std::string gatherOffer(const std::shared_ptr<rtc::PeerConnection>& pc) {
  pc->setLocalDescription();
  const auto deadline = OfferClock::now() + std::chrono::seconds(5);
  while (pc->gatheringState() != rtc::PeerConnection::GatheringState::Complete && OfferClock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  const auto local = pc->localDescription();
  if (pc->gatheringState() != rtc::PeerConnection::GatheringState::Complete || !local) return {};
  return std::string(*local);
}

/** Starts the offer and polls the answer gate for up to five seconds. */
bool settleAnswer(RtcSession& session, const std::string& offer, std::string& answer, std::string& error) {
  session.startOffer(offer);
  const auto deadline = OfferClock::now() + std::chrono::seconds(5);
  while (OfferClock::now() < deadline) {
    if (session.takeAnswer(answer, error)) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

/** The direction of the first audio media in an answer, or Unknown when the answer has none. */
rtc::Description::Direction answerAudioDirection(const std::string& sdp) {
  rtc::Description answer(sdp, rtc::Description::Type::Answer);
  for (int i = 0; i < answer.mediaCount(); ++i) {
    const auto entry = answer.media(i);
    if (!std::holds_alternative<rtc::Description::Media*>(entry)) continue;
    const auto* media = std::get<rtc::Description::Media*>(entry);
    if (media && media->type() == "audio") return media->direction();
  }
  return rtc::Description::Direction::Unknown;
}

std::shared_ptr<RtcSession> makeRtcSession(bool can_send_input) {
  RtcCallbacks callbacks;
  return std::make_shared<RtcSession>(std::vector<IceServer>{}, can_send_input, false, std::move(callbacks));
}
}
#endif

int main() {
  using namespace relay;
  uint64_t parsed = 0;
  assert(statValue("usage_usec 12345\nuser_usec 9\n", "usage_usec", parsed) && parsed == 12345);
  assert(!statValue("usage_usec 12x\n", "usage_usec", parsed));
  assert(!statValue("usage_usec 1\nusage_usec 2\n", "usage_usec", parsed));
  assert(!unsignedNumber("18446744073709551616", parsed));
  uint8_t b[8] = {}; put(b, 0x12345678, 4); assert(u32(b) == 0x12345678);
  put(b, 0xabcd, 2); assert(u16(b) == 0xabcd);
  assert(loopbackOrigin("http://127.0.0.1:8080") && loopbackOrigin("https://localhost"));
  assert(!loopbackOrigin("http://localhost.evil:8080") && !loopbackOrigin("http://localhost:0"));
  assert(!loopbackOrigin("http://localhost:8080/path") && !loopbackOrigin("null"));
  assert(loopbackHost("localhost:8080") && loopbackHost("127.0.0.1:19110"));
  assert(!loopbackHost("localhost.evil:8080") && !loopbackHost("user@localhost") && !loopbackHost("localhost:0"));
  assert(exactHttpsOrigin("https://app.example.com") && exactHttpsOrigin("https://app.example.com:8443"));
  for (const char* origin : {"*", "null", "", "https://", "https://*.example.com", "http://app.example.com", "https://App.example.com",
                             "https://app.example.com/", "https://app.example.com:443", "https://app.example.com:08443",
                             "https://app.example.com:65536", "https://app.example.com:", "https://user@app.example.com",
                             "https://.example.com", "https://app.example.com.", "https://[::1]", " https://app.example.com"}) {
    assert(!exactHttpsOrigin(origin));
  }
  assert(exactLoopbackHttpOrigin("http://localhost:8081") && exactLoopbackHttpOrigin("http://127.0.0.1:3000"));
  assert(exactLoopbackHttpOrigin("http://localhost") && exactLoopbackHttpOrigin("http://127.0.0.1"));
  for (const char* origin : {"http://app.example.com", "http://app.example.com:8081", "http://LOCALHOST:8081",
                             "http://localhost.evil:8081", "http://localhost:8081/", "http://localhost:80",
                             "http://127.0.0.1:80", "http://localhost:08081", "http://localhost:65536",
                             "http://localhost:", "https://localhost:8081", "http://[::1]:8081"}) {
    assert(!exactLoopbackHttpOrigin(origin));
  }
  assert(exactAllowedOrigin("https://app.example.com") && exactAllowedOrigin("http://localhost:8081"));
  assert(!exactAllowedOrigin("http://app.example.com") && !exactAllowedOrigin("*") && !exactAllowedOrigin("null"));
  {
    Config local;
    assert(originAllowed(local, "http://127.0.0.1:8080") && originAllowed(local, "http://localhost:3000"));
    assert(!originAllowed(local, "https://app.example.com") && !originAllowed(local, "null") && !originAllowed(local, "") &&
           !originAllowed(local, "*") && !originAllowed(local, "http://localhost.evil:8080"));
    local.allowed_origins = {"https://app.example.com"};
    assert(originAllowed(local, "https://app.example.com") && originAllowed(local, "http://localhost:8080"));
    assert(!originAllowed(local, "https://app.example.com:8443") && !originAllowed(local, "https://sub.app.example.com") &&
           !originAllowed(local, "https://app.example.com.evil.test") && !originAllowed(local, "http://app.example.com") &&
           !originAllowed(local, "https://APP.example.com") && !originAllowed(local, "null"));
    Config remote;
    remote.origin = "https://desk.example.com"; remote.authority = "desk.example.com";
    assert(originAllowed(remote, "https://desk.example.com"));
    assert(!originAllowed(remote, "http://localhost:8080") && !originAllowed(remote, "http://127.0.0.1:8080") &&
           !originAllowed(remote, "https://desk.example.com:8443") && !originAllowed(remote, "http://desk.example.com") &&
           !originAllowed(remote, "https://app.example.com") && !originAllowed(remote, "null") && !originAllowed(remote, ""));
    remote.allowed_origins = {"https://app.example.com", "https://host.example.net:8443", "http://localhost:8081"};
    assert(originAllowed(remote, "https://app.example.com") && originAllowed(remote, "https://host.example.net:8443") &&
           originAllowed(remote, "http://localhost:8081") && originAllowed(remote, "https://desk.example.com"));
    assert(!originAllowed(remote, "https://host.example.net") && !originAllowed(remote, "http://localhost:8080") &&
           !originAllowed(remote, "http://localhost:8082") && !originAllowed(remote, "http://127.0.0.1:8081"));
  }
  {
    Config config;
    std::string error;
    for (const char* value : {"", "*", "null", "https://*.example.com", "http://app.example.com", "https://app.example.com/",
                              "https://app.example.com,", ",https://app.example.com", "https://a.example.com,,https://b.example.com",
                              "https://a.example.com, https://b.example.com", "http://localhost:80", "http://localhost:8081/",
                              "http://LOCALHOST:8081", "http://localhost.evil:8081"}) {
      error.clear();
      assert(!engineConfig({"--allow-origin", value}, config, &error) && error.rfind("Allowed origins must be", 0) == 0);
    }
    std::string many = "https://h0.example.com";
    for (int index = 1; index <= 16; ++index) many += ",https://h" + std::to_string(index) + ".example.com";
    error.clear();
    assert(!engineConfig({"--allow-origin", many}, config, &error) && error.rfind("Allowed origins must be", 0) == 0);
    error.clear();
    assert(!engineConfig({"--allow-origin", "https://a.example.com,https://b.example.com:8443"}, config, &error) &&
           error == "Allowed origins require a token");
#ifndef _WIN32
    const std::string tokenFile = "build/server-test-token";
    std::remove(tokenFile.c_str());
    { std::ofstream file(tokenFile); file << std::string(64, 'a') << '\n'; }
    assert(!chmod(tokenFile.c_str(), 0600));
    assert(engineConfig({"--token-file", tokenFile, "--allow-origin", "https://a.example.com,https://b.example.com:8443"}, config));
    assert((config.allowed_origins == std::vector<std::string>{"https://a.example.com", "https://b.example.com:8443"}));
    assert(engineConfig({"--token-file", tokenFile, "--allow-origin", "https://a.example.com,http://localhost:8081"}, config));
    assert((config.allowed_origins == std::vector<std::string>{"https://a.example.com", "http://localhost:8081"}));
    error.clear();
    assert(!engineConfig({"--token-file", tokenFile, "--allow-origin", "http://app.example.com,http://localhost:8081"}, config, &error) &&
           error.rfind("Allowed origins must be", 0) == 0);
    for (const auto& [input, expected] : std::vector<std::pair<const char*, const char*>>{
           {"https://DESK.Example.com:443", "desk.example.com"},
           {"https://DESK.Example.com:08443", "desk.example.com:8443"},
           {"https://[2001:DB8::1]:443", "[2001:db8::1]"}}) {
      assert(engineConfig({"--token-file", tokenFile, "--public-origin", input, "--behind-tls-proxy"}, config));
      assert(config.authority == expected);
      assert(originAllowed(config, "https://" + config.authority));
    }
    std::remove(tokenFile.c_str());
#endif
  }
  uint8_t event[16] = {6, 0, 0, 1, 0xff, 0xff, 0xff, 0x88};
  event[13] = 16; event[15] = 128;
  const auto input = inputEvent(event);
  assert(input.type == 6 && input.code == 1 && input.value == -120 && input.buttons == 16 && input.modifiers == 128);
  uint64_t length = 0;
  assert(inputLength("", length) == HTTP_STATUS_LENGTH_REQUIRED && inputLength("0", length) == HTTP_STATUS_BAD_REQUEST);
  assert(inputLength("17", length) == HTTP_STATUS_BAD_REQUEST && inputLength("-16", length) == HTTP_STATUS_BAD_REQUEST);
  assert(!inputLength("4096", length) && length == 4096 && inputLength("4112", length) == HTTP_STATUS_REQ_ENTITY_TOO_LARGE);
  {
    Grants grants;
    const auto start = Grants::Clock::now();
    const auto watch = grants.issue("watch", GrantScope::watch, start, 1);
    const auto control = grants.issue("control", GrantScope::control, start, 2);
    assert(watch && control && watch != control);
    assert(grants.find("watch", start)->scope == GrantScope::watch);
    assert(grants.find("control", start)->scope == GrantScope::control);
    assert(!grants.find("missing", start));
    assert(!grants.active(watch, start + std::chrono::seconds(1)));
    assert(!grants.find("watch", start + std::chrono::seconds(1)));
    assert(grants.revoke(control) && !grants.active(control, start));
    for (size_t i = 0; i < Grants::capacity; ++i) {
      assert(grants.issue(std::to_string(i), GrantScope::watch, start + std::chrono::seconds(2), 1));
    }
    assert(!grants.issue("full", GrantScope::watch, start + std::chrono::seconds(2), 1));
    assert(grants.find("0", start + std::chrono::seconds(2)));
  }
  {
    Grants grants;
    const auto start = Grants::Clock::now();
    const auto once = grants.issue("once", GrantScope::control, start, 60, true);
    assert(grants.find("once", start) && grants.available("once", start));
    assert(grants.reserve(once));
    assert(grants.find("once", start) && !grants.available("once", start));
    assert(!grants.reserve(once) && !grants.claim(once));
    grants.release(once);
    assert(grants.find("once", start) && grants.available("once", start));
    assert(grants.claim(once));
    assert(grants.find("once", start) && !grants.available("once", start));
    assert(!grants.claim(once) && !grants.reserve(once));
    assert(grants.active(once, start));
    assert(grants.revoke(once) && !grants.active(once, start) && !grants.claim(once) && !grants.find("once", start));
  }
  {
    Grants grants;
    const auto start = Grants::Clock::now();
    const auto once = grants.issue("once", GrantScope::control, start, 60, true);
    assert(grants.reserve(once));
    grants.commit(once);
    assert(grants.find("once", start)->use == Grants::Use::used);
    assert(grants.find("once", start) && !grants.available("once", start));
    grants.release(once);
    assert(grants.find("once", start) && !grants.available("once", start));
    assert(!grants.claim(once) && !grants.reserve(once));
    assert(grants.revoke(once) && !grants.active(once, start) && !grants.find("once", start));
  }
  {
    Grants grants;
    const auto start = Grants::Clock::now();
    const auto many = grants.issue("many", GrantScope::control, start, 60);
    assert(grants.available("many", start));
    assert(grants.reserve(many) && grants.available("many", start));
    grants.commit(many);
    assert(grants.available("many", start));
    grants.release(many);
    assert(grants.available("many", start));
    assert(grants.claim(many) && grants.claim(many) && grants.find("many", start) && grants.available("many", start));
  }
  {
    Grants grants;
    const auto start = Grants::Clock::now();
    const auto once = grants.issue("once", GrantScope::control, start, 60, true);
    assert(grants.claim(once));
    assert(!grants.issue("once", GrantScope::control, start, 60, true));
  }
  {
    unsigned char first[300] = {}, second[300] = {};
    assert(secureRandom(first, sizeof(first)) && secureRandom(second, sizeof(second)));
    assert(std::memcmp(first, second, sizeof(first)) != 0);
    // The tail past getentropy's 256-byte limit is filled too.
    const unsigned char zero[44] = {};
    assert(std::memcmp(first + 256, zero, sizeof(zero)) != 0);
  }
  const auto target = [](const char* text, Socket socket, bool clipboard, AudioFormat audio, bool video) {
    const auto parsed = viewerTarget(text);
    return parsed.socket == socket && parsed.clipboard == clipboard && parsed.audio == audio && parsed.video == video;
  };
  assert(target("/control", Socket::control, false, AudioFormat::none, true));
  assert(target("/stream", Socket::stream, false, AudioFormat::none, true));
  assert(target("/stream?view=1", Socket::watch, false, AudioFormat::none, true));
  assert(target("/stream?take=1", Socket::take, false, AudioFormat::none, true));
  assert(target("/stream?clipboard=1", Socket::stream, true, AudioFormat::none, true));
  assert(target("/stream?take=1&clipboard=1", Socket::take, true, AudioFormat::none, true));
  assert(target("/stream?audio=1", Socket::stream, false, AudioFormat::opus, true));
  assert(target("/stream?audio=pcm", Socket::stream, false, AudioFormat::pcm, true));
  assert(target("/stream?view=1&audio=1", Socket::watch, false, AudioFormat::opus, true));
  assert(target("/stream?view=1&audio=pcm&video=0", Socket::watch, false, AudioFormat::pcm, false));
  assert(target("/stream?audio=pcm&video=0", Socket::stream, false, AudioFormat::pcm, false));
  assert(target("/stream?take=1&clipboard=1&audio=1", Socket::take, true, AudioFormat::opus, true));
  assert(target("/stream?take=1&audio=1&video=0", Socket::take, false, AudioFormat::opus, false));
  assert(target("/stream?clipboard=1&audio=pcm", Socket::stream, true, AudioFormat::pcm, true));
  for (const char* text : {"/", "/stream?view=0", "/stream?view=1&x=2", "/control?view=1", "/stream?control=1",
                           "/stream?take=0", "/control?take=1", "/stream?view=1&take=1", "/stream?clipboard=0",
                           "/stream?view=1&clipboard=1", "/control?clipboard=1", "/stream?clipboard=1&take=1",
                           "/stream?", "/stream?video=0", "/stream?audio=2", "/stream?audio=opus",
                           "/stream?audio=1&audio=1", "/stream?audio=1&audio=pcm", "/stream?video=0&audio=1",
                           "/stream?audio=1&take=1", "/stream?audio=1&video=1", "/stream?view=1&view=1",
                           "/stream?&audio=1", "/stream?audio=1&", "/streams", "/stream/x", "/control?audio=1",
                           "/stream?Audio=1", "/stream?view=1&take=1&audio=1"}) {
    assert(viewerTarget(text).socket == Socket::none);
  }
  {
    struct Row { Socket socket; size_t viewerCount; bool owns, control, open, closeStream, closeControl; };
    const Row rows[] = {
      {Socket::watch, 0, false, false, true, false, false},
      {Socket::watch, 1, true, false, true, false, false},
      {Socket::watch, 1, false, true, true, false, false},
      {Socket::watch, max_viewers, true, false, false, false, false},
      {Socket::stream, 0, false, false, true, false, false},
      {Socket::stream, 1, false, false, true, false, false},
      {Socket::stream, 1, true, false, false, false, false},
      {Socket::stream, 0, false, true, false, false, false},
      {Socket::stream, max_viewers, false, false, false, false, false},
      {Socket::control, max_viewers, false, false, true, false, false},
      {Socket::control, 1, true, false, false, false, false},
      {Socket::control, 0, false, true, false, false, false},
      {Socket::take, 1, true, false, true, true, false},
      {Socket::take, 1, false, true, true, false, true},
      {Socket::take, max_viewers, true, false, true, true, false},
      {Socket::take, max_viewers, false, true, false, false, false},
      {Socket::none, 0, false, false, false, false, false},
    };
    for (const auto& row : rows) {
      const auto plan = connectionPlan(row.socket, row.viewerCount, row.owns, row.control, 0, false, false);
      assert(plan.open == row.open && plan.closeStream == row.closeStream && plan.closeControl == row.closeControl);
    }
    const auto grantLimit = max_viewers - 1;
    assert(!connectionPlan(Socket::watch, grantLimit, false, false, grantLimit, true, false).open);
    assert(connectionPlan(Socket::watch, grantLimit, false, false, grantLimit, false, false).open);
    assert(connectionPlan(Socket::watch, max_viewers - 1, false, false, grantLimit - 1, true, false).open);
    assert(!connectionPlan(Socket::watch, max_viewers, false, false, grantLimit - 1, true, false).open);
    assert(!connectionPlan(Socket::take, max_viewers, true, false, grantLimit, true, false).open);
    const auto replacement = connectionPlan(Socket::take, grantLimit, true, false, grantLimit, true, true);
    assert(replacement.open && replacement.closeStream);
    assert(!connectionPlan(Socket::take, max_viewers, true, false, max_viewers, true, true).open);
    assert(!connectionPlan(Socket::take, max_viewers + 1, true, false, grantLimit, false, true).open);
    assert(connectionPlan(Socket::take, max_viewers, true, false, grantLimit, false, true).open);
    assert(connectionPlan(Socket::control, grantLimit, false, false, grantLimit, true, false).open);
  }
  {
    assert(openOutcome(Target{Socket::stream, false, AudioFormat::none, true}, true, false) == OpenOutcome::accept);
    assert(openOutcome(Target{Socket::watch, false, AudioFormat::none, true}, true, true) == OpenOutcome::accept);
    assert(openOutcome(Target{Socket::control, false, AudioFormat::none, true}, false, true) == OpenOutcome::busy);
    assert(openOutcome(Target{Socket::control, false, AudioFormat::none, true}, false, false) == OpenOutcome::busy);
    assert(openOutcome(Target{Socket::stream, false, AudioFormat::opus, true}, false, true) == OpenOutcome::busy);
    assert(openOutcome(Target{Socket::stream, false, AudioFormat::pcm, false}, false, true) == OpenOutcome::busy);
    assert(openOutcome(Target{Socket::stream, true, AudioFormat::opus, true}, false, true) == OpenOutcome::busy);
    assert(openOutcome(Target{Socket::stream, false, AudioFormat::none, true}, false, true) == OpenOutcome::reject);
    assert(openOutcome(Target{Socket::stream, false, AudioFormat::none, true}, false, false) == OpenOutcome::reject);
    assert(openOutcome(Target{Socket::take, false, AudioFormat::none, true}, false, true) == OpenOutcome::reject);
    assert(openOutcome(Target{Socket::watch, false, AudioFormat::none, true}, false, true) == OpenOutcome::reject);
    assert(openOutcome(Target{Socket::watch, false, AudioFormat::opus, true}, false, true) == OpenOutcome::reject);
    assert(openOutcome(Target{Socket::take, false, AudioFormat::opus, true}, false, true) == OpenOutcome::reject);
    assert(openOutcome(Target{Socket::none, false, AudioFormat::none, true}, false, false) == OpenOutcome::reject);
    assert(openOutcome(Target{Socket::stream, false, AudioFormat::pcm, false}, false, false) == OpenOutcome::reject);
    assert(inboundLimit(AudioFormat::none) == 36);
    assert(inboundLimit(AudioFormat::opus) == max_audio_inbound);
    assert(inboundLimit(AudioFormat::pcm) == max_audio_inbound);
  }
  assert(clipboardLength("", length) == HTTP_STATUS_LENGTH_REQUIRED && clipboardLength("x", length) == HTTP_STATUS_BAD_REQUEST);
  assert(!clipboardLength("0", length) && length == 0);
  assert(!clipboardLength("262144", length) && clipboardLength("262145", length) == HTTP_STATUS_REQ_ENTITY_TOO_LARGE);
  assert(validText("") && validText("caf\xc3\xa9 \xe2\x9c\x93 \xf0\x9f\x9a\x80\n"));
  for (const std::string& bad : {std::string("a\0b", 3), std::string("\xff"), std::string("\xc0\xaf"), std::string("\xed\xa0\x80"),
                                 std::string("\xf4\x90\x80\x80"), std::string("\xe2\x9c")}) {
    assert(!validText(bad));
  }
  assert(jsonString("a\"b\\c\n\t\r\x01\xe2\x9c\x93") == "\"a\\\"b\\\\c\\n\\t\\r\\u0001\xe2\x9c\x93\"");
  assert(jsonString("x\xffy\xe2\x9c") == "\"x\\ufffdy\\ufffd\\ufffd\"");
  {
    std::vector<uint8_t> notice;
    clipboardNotice(notice, 1, 9);
    const uint8_t expected[] = {0, 'N', 'S', 'L', '1', 1, 7, 0, 0, 0, 0, 0, 9, 0, 0, 0, 0, 0, 0, 0, 0};
    assert(notice == std::vector<uint8_t>(expected, expected + sizeof(expected)));
  }
  {
    const auto hex = [](const std::vector<uint8_t>& bytes) {
      static const char digits[] = "0123456789abcdef";
      std::string text;
      for (uint8_t byte : bytes) { text += digits[byte >> 4]; text += digits[byte & 15]; }
      return text;
    };
    std::vector<uint8_t> audio;
    AudioFrame frame;
    frame.capture_us = 0x0001020304050607ULL;
    frame.opus = {0xaa, 0xbb};
    assert(audioMessage(audio, 0, 5, 7, AudioFormat::opus, frame));
    assert(hex(audio) == "4e534c310108000000000005000000070000000a0001020304050607aabb");
    frame.pcm = {0x01, 0x02, 0x03, 0x04};
    assert(audioMessage(audio, 0, 5, 7, AudioFormat::pcm, frame));
    assert(hex(audio) == "4e534c310108000100000005000000070000000c000102030405060701020304");
    audioStateMessage(audio, 0, 3, 0x2b, 0x0102);
    assert(hex(audio) == "4e534c31010a00000000000300000000000000032b0102");
    assert(audioMessage(audio, size_t(LWS_PRE), 5, 7, AudioFormat::opus, frame));
    assert(audio.size() == size_t(LWS_PRE) + 30);
    bool zeroPre = true;
    for (size_t i = 0; i < size_t(LWS_PRE); ++i) zeroPre = zeroPre && audio[i] == 0;
    assert(zeroPre);
    assert(hex(std::vector<uint8_t>(audio.begin() + LWS_PRE, audio.end())) ==
           "4e534c310108000000000005000000070000000a0001020304050607aabb");
    assert(!audioMessage(audio, 0, 5, 0, AudioFormat::opus, frame));
    assert(!audioMessage(audio, 0, 5, 7, AudioFormat::none, frame));
    AudioFrame empty;
    empty.capture_us = 1;
    assert(!audioMessage(audio, 0, 5, 7, AudioFormat::opus, empty));
    AudioFrame two;
    two.capture_us = 1;
    two.pcm = {0x01, 0x02};
    assert(!audioMessage(audio, 0, 5, 7, AudioFormat::pcm, two));
    for (uint8_t byte = 0; byte < 8; ++byte) {
      TrackMask mask;
      assert(trackMask(byte, mask));
      assert(mask.video == bool(byte & track_video) && mask.audio == bool(byte & track_audio) &&
             mask.release_input == bool(byte & track_release_input));
    }
    TrackMask mask;
    assert(!trackMask(8, mask) && !trackMask(0xff, mask));
    TrackMask six;
    assert(trackMask(6, six) && !six.video && six.audio && six.release_input);
  }
  {
    struct Fake final : ClipboardBackend {
      std::string text = "first";
      std::optional<std::string> read() override { return text; }
      bool write(const std::string& value) override { text = value; return true; }
    };
    std::mutex mutex;
    std::condition_variable woke;
    size_t wakes = 0;
    ClipboardWorker worker;
    assert(!worker.available() && !worker.submit(nullptr, std::nullopt));
    worker.start(std::make_unique<Fake>(), [&] { std::lock_guard<std::mutex> lock(mutex); ++wakes; woke.notify_all(); });
    auto* a = reinterpret_cast<lws*>(1);
    auto* b = reinterpret_cast<lws*>(2);
    assert(worker.submit(a, std::string("second")) && worker.submit(b, std::nullopt));
    { std::unique_lock<std::mutex> lock(mutex); woke.wait(lock, [&] { return wakes == 2; }); }
    const auto replies = worker.take();
    assert(replies.size() == 2 && replies[0].client == a && replies[0].status == 200 && replies[0].body == "{\"length\":6}");
    assert(replies[1].client == b && replies[1].body == "{\"text\":\"second\"}");
    assert(worker.submit(a, std::nullopt));
    { std::unique_lock<std::mutex> lock(mutex); woke.wait(lock, [&] { return wakes == 3; }); }
    worker.forget(a);
    assert(worker.take().empty());
    worker.stop();
    assert(!worker.submit(a, std::nullopt));
  }
  assert(clipboardReply(std::nullopt, true, false).status == 503 && clipboardReply(std::string("x"), false, false).status == 503);
  assert(clipboardReply(std::string(max_clipboard_bytes + 1, 'a'), true, true).status == 413);
  std::vector<uint8_t> out;
  controlReady(out, 2, 7, 1280, 720);
  const uint8_t ready[] = {0, 0, 'N', 'S', 'L', '1', 1, 4, 0, 0, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0, 4, 5, 0, 2, 208};
  assert(out == std::vector<uint8_t>(ready, ready + sizeof(ready)));
#ifdef RELAY_BACKEND_macos
  {
    const auto& macos = backendFor("macos");
    assert(macos.windows && macos.windows->json && macos.windows->rect);
    assert(macos.clips && macos.clips->start && macos.clips->status && macos.clips->stop && macos.clips->path &&
           macos.clips->remove && macos.clips->stopAll);
  }
#endif
  Config engine;
  const std::string defaultName = defaultBackend().name;
  assert(engineConfig({}, engine) && engine.backend == defaultName && engine.fps == 60 &&
         engine.bitrate_min == 1000000 && engine.bitrate_start == 8000000 && engine.bitrate_max == 40000000 &&
         engine.encoder == "auto");
  assert(engineConfig({"--backend", defaultName, "--output", "HDMI-A-1"}, engine) &&
         engine.backend == defaultName && engine.output == "HDMI-A-1");
  assert(engineConfig({"--check", "--viewer-dir", "build/missing-viewer"}, engine) && engine.check);
  std::string error;
  assert(!engineConfig({"--backend", "wayland2"}, engine, &error));
  assert(error.find("wayland2") != std::string::npos && error.find(backendNames()) != std::string::npos);
  assert(!engineConfig({"--output"}, engine, &error));
  assert(error == "Missing value for --output");
  assert(engineConfig({"--fps", "10"}, engine) && engine.fps == 10);
  assert(engineConfig({"--fps", "60"}, engine) && engine.fps == 60);
  assert(engineConfig({"--fps", "120"}, engine) && engine.fps == 120);
  assert(engineConfig({"--fps", "240"}, engine) && engine.fps == 240);
  assert(!engineConfig({"--fps", "9"}, engine) && !engineConfig({"--fps", "241"}, engine));
  assert(!engineConfig({"--fps", "-1"}, engine) && !engineConfig({"--fps", "30x"}, engine));
  assert(engineConfig({"--stream-scale", "0.1"}, engine) && engine.stream_scale == 0.1);
  assert(engineConfig({"--stream-scale", "0.5"}, engine) && engine.stream_scale == 0.5);
  assert(engineConfig({"--stream-scale", "1"}, engine) && engine.stream_scale == 1.0);
  assert(engineConfig({"--stream-scale", "1.0"}, engine) && engine.stream_scale == 1.0);
  assert(engineConfig({}, engine) && engine.stream_scale == 1.0);
  assert(!engineConfig({"--stream-scale", "0"}, engine));
  assert(!engineConfig({"--stream-scale", "0.09"}, engine));
  assert(!engineConfig({"--stream-scale", "1.01"}, engine));
  assert(!engineConfig({"--stream-scale", "nan"}, engine));
  assert(!engineConfig({"--stream-scale", "inf"}, engine));
  assert(!engineConfig({"--stream-scale", "abc"}, engine));
  assert(!engineConfig({"--stream-scale", "0.5x"}, engine));
  assert(!engineConfig({"--stream-scale"}, engine));
  assert(engineConfig({"--bitrate-min", "250000", "--bitrate-start", "250000", "--bitrate-max", "100000000"}, engine));
  assert(engine.bitrate_min == 250000 && engine.bitrate_start == 250000 && engine.bitrate_max == 100000000);
  assert(engineConfig({"--bitrate-start", "15000000", "--bitrate-max", "20000000"}, engine));
  assert(!engineConfig({"--bitrate-min", "249999"}, engine));
  assert(!engineConfig({"--bitrate-max", "100000001"}, engine));
  assert(!engineConfig({"--bitrate-min", "9000000"}, engine));
  assert(!engineConfig({"--bitrate-start", "40000001"}, engine));
  assert(engineConfig({"--encoder", "x264"}, engine) && engine.encoder == "x264");
  assert(engineConfig({"--encoder", "nvenc_1"}, engine) && engine.encoder == "nvenc_1");
  for (const std::string value : {"", "x264-hw", "x264 hw", "x264/hw", "x264#hw"}) {
    error.clear();
    assert(!engineConfig({"--encoder", value}, engine, &error));
  }
  assert(engineConfig({}, engine) && engine.audio_output && engine.mic && !engine.audio_attached &&
         engine.audio_policy.background_continue && engine.audio_policy.echo_cancellation &&
         engine.audio_policy.noise_suppression && engine.audio_policy.auto_gain_control);
  assert(engineConfig({"--audio-output", "auto"}, engine) && engine.audio_output);
  assert(engineConfig({"--audio-output", "off"}, engine) && !engine.audio_output);
  assert(engineConfig({"--mic", "on-demand"}, engine) && engine.mic);
  assert(engineConfig({"--mic", "off"}, engine) && !engine.mic);
  assert(engineConfig({"--audio-background", "continue"}, engine) && engine.audio_policy.background_continue);
  assert(engineConfig({"--audio-background", "pause"}, engine) && !engine.audio_policy.background_continue);
  assert(engineConfig({"--echo-cancellation", "on"}, engine) && engine.audio_policy.echo_cancellation);
  assert(engineConfig({"--echo-cancellation", "off"}, engine) && !engine.audio_policy.echo_cancellation);
  assert(engineConfig({"--noise-suppression", "on"}, engine) && engine.audio_policy.noise_suppression);
  assert(engineConfig({"--noise-suppression", "off"}, engine) && !engine.audio_policy.noise_suppression);
  assert(engineConfig({"--auto-gain-control", "on"}, engine) && engine.audio_policy.auto_gain_control);
  assert(engineConfig({"--auto-gain-control", "off"}, engine) && !engine.audio_policy.auto_gain_control);
  assert(engineConfig({"--audio-attached", "--fps", "30"}, engine) && engine.audio_attached && engine.fps == 30);
  for (const auto& [options, message] : std::vector<std::pair<std::vector<std::string>, const char*>>{
         {{"--audio-output", "on"}, "--audio-output must be auto or off"},
         {{"--mic", "on"}, "--mic must be on-demand or off"},
         {{"--audio-background", "stop"}, "--audio-background must be continue or pause"},
         {{"--echo-cancellation", "yes"}, "--echo-cancellation must be on or off"},
         {{"--noise-suppression", "maybe"}, "--noise-suppression must be on or off"},
         {{"--auto-gain-control", "1"}, "--auto-gain-control must be on or off"}}) {
    error.clear();
    assert(!engineConfig(options, engine, &error) && error == message);
  }
  error.clear();
  assert(!engineConfig({"--mic"}, engine, &error) && error == "Missing value for --mic");
  {
    IceServer server;
    assert(parseIceServer("stun:stun.example.com", server) && server.raw == "stun:stun.example.com" && server.url == "stun:stun.example.com" &&
           server.username.empty() && server.credential.empty());
    assert(parseIceServer("stun:[2001:db8::1]:3478", server) && server.url == "stun:[2001:db8::1]:3478");
    assert(parseIceServer("turn:relay.example.com:3478?transport=udp", server) && server.url == "turn:relay.example.com:3478?transport=udp");
    assert(parseIceServer("turn:user:pass@relay.example.com:3478?transport=tcp", server) &&
           server.url == "turn:relay.example.com:3478?transport=tcp" && server.username == "user" && server.credential == "pass");
    assert(parseIceServer("turns:alice:secret@[2001:db8::1]:5349?transport=tcp", server) &&
           server.url == "turns:[2001:db8::1]:5349?transport=tcp" && server.username == "alice" && server.credential == "secret");
    for (const std::string spec : {"", "TURN:relay.example.com", "turn:user@relay.example.com", "turn::pass@relay.example.com",
                                   "turn:user:pass@relay.example.com:0", "turn:user:pass@relay.example.com:65536",
                                   "turn:user:pass@relay.example.com:080", "stun:user:pass@relay.example.com",
                                   "turn:relay.example.com?transport=icmp", "turn:relay.example.com?transport=tcp&foo=bar",
                                   "stun:relay.example.com?transport=udp", "turn:relay.example.com/path",
                                   "turn:relay.example.com#frag", " turn:relay.example.com ",
                                   "turn:user:pass@relay.example.com:3478?transport=tcp ",
                                   "stun:[dead.beef]:3478", "stun:[1..2]:3478"}) {
      IceServer invalid;
      assert(!parseIceServer(spec, invalid));
    }
  }
  {
    Config ice;
    std::string error;
    assert(engineConfig({"--ice-server", "stun:stun.example.com", "--ice-server", "turn:user:pass@relay.example.com:3478?transport=tcp"}, ice, &error));
    assert(ice.ice_servers.size() == 2);
    assert(ice.ice_servers[0].url == "stun:stun.example.com");
    assert(ice.ice_servers[1].url == "turn:relay.example.com:3478?transport=tcp");
    assert(ice.ice_servers[1].username == "user" && ice.ice_servers[1].credential == "pass");
    std::vector<std::string> many_ice_servers;
    for (int index = 0; index < 8; ++index) {
      many_ice_servers.push_back("--ice-server");
      many_ice_servers.push_back("stun:stun" + std::to_string(index) + ".example.com");
    }
    assert(engineConfig(many_ice_servers, ice, &error) && ice.ice_servers.size() == 8);
    many_ice_servers.push_back("--ice-server");
    many_ice_servers.push_back("stun:overflow.example.com");
    error.clear();
    assert(!engineConfig(many_ice_servers, ice, &error));
  }
  {
    const auto ice_file = std::filesystem::path("build/test-ice-servers.txt");
    {
      std::ofstream out(ice_file);
      out << "# comment\n\nstun:stun.example.com\nturn:alice:secret@turn.example.com:3478?transport=tcp\n";
    }
#ifdef _WIN32
    assert(setPrivateWindowsAcl(ice_file.string()));
#else
    chmod(ice_file.c_str(), 0644);
    Config bad_mode;
    std::string mode_error;
    assert(!engineConfig({"--ice-servers-file", ice_file.string()}, bad_mode, &mode_error));
    chmod(ice_file.c_str(), 0600);
#endif
    Config from_file;
    assert(engineConfig({"--ice-servers-file", ice_file.string()}, from_file));
    assert(from_file.ice_servers.size() == 2);
    assert(from_file.ice_servers[0].url == "stun:stun.example.com");
    assert(from_file.ice_servers[1].url == "turn:turn.example.com:3478?transport=tcp");
    assert(from_file.ice_servers[1].username == "alice" && from_file.ice_servers[1].credential == "secret");
    std::filesystem::remove(ice_file);
  }
  {
    assert(rtcSessionAuthorized(true, 0, 0));
    assert(rtcSessionAuthorized(true, 0, 7));
    assert(rtcSessionAuthorized(false, 7, 7));
    assert(!rtcSessionAuthorized(false, 7, 0));
    assert(!rtcSessionAuthorized(false, 7, 8));
    assert(!rtcSessionAuthorized(false, 0, 0));

    assert(rtcAllowsClipboard(true, true));
    assert(!rtcAllowsClipboard(true, false));
    assert(!rtcAllowsClipboard(false, true));
    assert(!rtcAllowsClipboard(false, false));

    assert(rtcAdmission(0, 0, 0, 0, 7, false).allowed);
    assert(rtcAdmission(2, 1, 1, 1, 7, false).allowed);
    assert(!rtcAdmission(2, 2, 1, 1, 7, false).allowed);
    assert(!rtcAdmission(2, 1, 2, 1, 7, false).allowed);
    assert(rtcAdmission(2, 2, 1, 1, 0, false).allowed);
    const auto takeover = rtcAdmission(2, 1, 2, 1, 0, false);
    assert(takeover.allowed && takeover.replace);
    const auto grant_replacement = rtcAdmission(2, 2, 1, 1, 7, true);
    assert(grant_replacement.allowed && grant_replacement.replace);
    assert(!rtcAdmission(3, 1, 2, 1, 0, false).allowed);
    assert(!connectionPlan(Socket::take, 1, true, false, 0, true, false).open);

    const size_t replacing = rtcOfferSlots(rtcAdmission(2, 2, 1, 1, 7, true));
    assert(replacing == 0);
    assert(connectionPlan(Socket::watch, 3 + replacing, false, false, 3 + replacing, false, false).open);
    assert(connectionPlan(Socket::stream, 3 + replacing, false, false, 3 + replacing, false, false).open);
    const size_t adding = rtcOfferSlots(rtcAdmission(2, 2, 0, 0, 7, false));
    assert(adding == 1);
    assert(!connectionPlan(Socket::watch, 2 + adding, false, false, 2 + adding, true, false).open);
    assert(connectionPlan(Socket::watch, 2 + adding, false, false, 2 + adding, false, false).open);
    assert(rtcOfferSlots(rtcAdmission(2, 2, 1, 1, 7, false)) == 0);
    assert(rtcOfferSlots(rtcAdmission(2, 1, 2, 1, 0, false)) == 0);
    assert(rtcOfferSlots(rtcAdmission(2, 2, 1, 1, 0, false)) == 1);
  }
  {
    RtcAnswerGate gate;
    std::string answer, error;
    assert(!gate.settled() && !gate.take(answer, error));
  }
  {
    RtcAnswerGate gate;
    assert(gate.begin() && gate.state() == RtcAnswerState::pending && !gate.begin());
  }
  {
    RtcAnswerGate gate;
    std::string answer, error;
    assert(gate.begin());
    gate.reject("rtc_failed");
    gate.resolve("sdp");
    assert(gate.state() == RtcAnswerState::failed && gate.take(answer, error) && error == "rtc_failed" && answer.empty());
  }
  {
    RtcAnswerGate gate;
    std::string answer, error;
    assert(gate.begin());
    gate.resolve("v=0");
    gate.reject("rtc_closed");
    assert(gate.state() == RtcAnswerState::answered && gate.take(answer, error) && answer == "v=0" && error.empty());
  }
  {
    RtcAnswerGate gate;
    std::string answer, error;
    assert(gate.begin());
    gate.reject("");
    assert(gate.state() == RtcAnswerState::failed && gate.take(answer, error) && error == "rtc_failed" && answer.empty());
  }
  {
    assert(classifyRtcOffer(false, false, false) == RtcOfferOutcome::waiting);
    assert(classifyRtcOffer(true, true, false) == RtcOfferOutcome::answered);
    assert(classifyRtcOffer(true, false, false) == RtcOfferOutcome::failed);
    assert(classifyRtcOffer(false, false, true) == RtcOfferOutcome::failed);
    assert(rtcOfferErrorStatus("no_h264") == HTTP_STATUS_BAD_REQUEST);
    assert(rtcOfferErrorStatus("invalid_offer") == HTTP_STATUS_BAD_REQUEST);
    assert(rtcOfferErrorStatus("rtc_failed") == HTTP_STATUS_SERVICE_UNAVAILABLE);
    assert(rtcOfferErrorStatus("no_answer") == HTTP_STATUS_SERVICE_UNAVAILABLE);
    assert(rtcOfferErrorStatus("rtc_timeout") == HTTP_STATUS_SERVICE_UNAVAILABLE);
    assert(rtcOfferCanPreempt(7, 0));
    assert(!rtcOfferCanPreempt(0, 0));
    assert(!rtcOfferCanPreempt(0, 7));
    assert(!rtcOfferCanPreempt(7, 8));
    assert(rtcOfferUploadAllowed(false, 0, 7));
    assert(!rtcOfferUploadAllowed(true, 1, 7));
    assert(!rtcOfferUploadAllowed(false, max_viewers, 7));
    assert(rtcOfferUploadAllowed(false, max_viewers, 0));
    assert(!rtcOfferUploadAllowed(true, max_viewers, 0));
  }
#ifdef RELAY_RTC
  {
    struct DirectionCase {
      std::optional<rtc::Description::Direction> audio_direction;
      bool can_send_input;
      rtc::Description::Direction answer_audio_direction;
      bool audio_negotiated;
      bool mic_negotiated;
    };
    using Direction = rtc::Description::Direction;
    const DirectionCase cases[] = {
      {Direction::SendRecv, true, Direction::SendRecv, true, true},
      {Direction::SendRecv, false, Direction::SendOnly, true, false},
      {Direction::RecvOnly, true, Direction::SendOnly, true, false},
      {std::nullopt, true, Direction::Unknown, false, false},
    };
    for (const auto& test : cases) {
      auto pc = std::make_shared<rtc::PeerConnection>();
      rtc::Description::Video video("0", rtc::Description::Direction::RecvOnly);
      video.addH264Codec(102);
      auto video_track = pc->addTrack(video); (void)video_track;
      std::shared_ptr<rtc::Track> audio_track;
      if (test.audio_direction) {
        rtc::Description::Audio audio("1", *test.audio_direction);
        audio.addOpusCodec(111);
        audio_track = pc->addTrack(audio);
      }
      const auto offer = gatherOffer(pc);
      assert(!offer.empty());
      auto session = makeRtcSession(test.can_send_input);
      std::string answer, error;
      assert(settleAnswer(*session, offer, answer, error) && error.empty());
      assert(answerAudioDirection(answer) == test.answer_audio_direction);
      assert(session->audioNegotiated() == test.audio_negotiated && session->micNegotiated() == test.mic_negotiated);
      session->close();
    }
  }
  {
    auto pc = std::make_shared<rtc::PeerConnection>();
    rtc::Description::Video video("0", rtc::Description::Direction::RecvOnly);
    video.addH264Codec(102);
    auto video_track = pc->addTrack(video); (void)video_track;
    constexpr uint32_t client_ssrc = 0x11112222;
    rtc::Description::Audio audio("1", rtc::Description::Direction::SendRecv);
    audio.addOpusCodec(111);
    audio.addSSRC(client_ssrc, "client", "client-audio", "client-audio");
    auto audio_track = pc->addTrack(audio);
    auto client_config = std::make_shared<rtc::RtpPacketizationConfig>(client_ssrc, "client", 111, rtc::OpusRtpPacketizer::DefaultClockRate);
    auto client_packetizer = std::make_shared<rtc::OpusRtpPacketizer>(client_config);
    client_packetizer->addToChain(std::make_shared<rtc::OpusRtpDepacketizer>());
    audio_track->setMediaHandler(client_packetizer);

    struct ReceivedFrames {
      std::mutex mutex;
      std::vector<uint32_t> timestamps;
    };
    auto received = std::make_shared<ReceivedFrames>();
    audio_track->onFrame([received](rtc::binary data, rtc::FrameInfo info) {
      (void)data;
      std::lock_guard<std::mutex> lock(received->mutex);
      received->timestamps.push_back(info.timestamp);
    });

    auto events = pc->createDataChannel("events");
    struct ReceivedEvents {
      std::mutex mutex;
      std::vector<std::vector<uint8_t>> messages;
    };
    auto messages = std::make_shared<ReceivedEvents>();
    events->onMessage([messages](rtc::message_variant message) {
      const auto* bytes = std::get_if<rtc::binary>(&message);
      if (!bytes) return;
      std::vector<uint8_t> copied(bytes->size());
      std::memcpy(copied.data(), bytes->data(), bytes->size());
      std::lock_guard<std::mutex> lock(messages->mutex);
      messages->messages.push_back(std::move(copied));
    });

    const auto offer = gatherOffer(pc);
    assert(!offer.empty());
    auto session = makeRtcSession(true);
    std::string answer, error;
    assert(settleAnswer(*session, offer, answer, error) && !answer.empty() && error.empty());
    assert(session->audioNegotiated() && session->micNegotiated());

    auto connected = std::make_shared<Flag>();
    pc->onStateChange([connected](rtc::PeerConnection::State state) {
      if (state == rtc::PeerConnection::State::Connected) connected->raise();
    });
    pc->setRemoteDescription(rtc::Description(answer, rtc::Description::Type::Answer));
    const bool client_connected = connected->wait(std::chrono::seconds(10));
    bool engine_connected = false;
    const auto engine_deadline = OfferClock::now() + std::chrono::seconds(10);
    while (!engine_connected && OfferClock::now() < engine_deadline) {
      engine_connected = session->everConnected();
      if (!engine_connected) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!client_connected || !engine_connected) {
      std::fprintf(stderr, "RTC loopback: ICE could not connect on loopback (engine %s)\n", rtcStateName(session->state()));
      return 1;
    }
    auto events_open = std::make_shared<Flag>();
    if (events->isOpen()) events_open->raise();
    else events->onOpen([events_open] { events_open->raise(); });
    assert(events_open->wait(std::chrono::seconds(10)));

    const std::vector<uint8_t> mic_payload = {0xf8, 0xff, 0xfe, 0x01};
    for (int i = 0; i < 3; ++i) {
      audio_track->sendFrame(reinterpret_cast<const std::byte*>(mic_payload.data()), mic_payload.size(),
                             rtc::FrameInfo(uint32_t(i)));
    }
    bool mic_ok = false;
    const auto mic_deadline = OfferClock::now() + std::chrono::seconds(10);
    while (!mic_ok && OfferClock::now() < mic_deadline) {
      for (const auto& payload : session->takeMic()) if (payload == mic_payload) mic_ok = true;
      if (!mic_ok) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(mic_ok);

    const uint64_t base = offerNowUs();
    for (int i = 0; i < 12; ++i) {
      auto frame = std::make_shared<AudioFrame>();
      frame->capture_us = base + uint64_t(i) * 20000;
      frame->opus = {0xf8, 0xff, 0xfe};
      session->pushAudio(frame);
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::vector<uint32_t> stamps;
    const auto audio_deadline = OfferClock::now() + std::chrono::seconds(10);
    while (stamps.size() < 5 && OfferClock::now() < audio_deadline) {
      {
        std::lock_guard<std::mutex> lock(received->mutex);
        stamps = received->timestamps;
      }
      if (stamps.size() < 5) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(stamps.size() >= 5);
    for (size_t i = 1; i < 5; ++i) assert(stamps[i] - stamps[i - 1] == 960);

    rtc::binary mask(21, std::byte{0});
    mask[0] = std::byte{'N'};
    mask[1] = std::byte{'S'};
    mask[2] = std::byte{'L'};
    mask[3] = std::byte{'1'};
    mask[4] = std::byte{1};
    mask[5] = std::byte{11};
    mask[11] = std::byte{1};
    mask[19] = std::byte{1};
    mask[20] = std::byte{2};
    events->send(mask);
    bool mask_ok = false;
    const auto mask_deadline = OfferClock::now() + std::chrono::seconds(10);
    while (!mask_ok && OfferClock::now() < mask_deadline) {
      for (const auto& entry : session->takeTrackMasks()) {
        if (entry.generation == 1 && entry.mask == 2) mask_ok = true;
      }
      if (!mask_ok) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(mask_ok);

    session->pushAudioState(7, 0x2b, 0x0102);
    bool state_ok = false;
    const auto state_deadline = OfferClock::now() + std::chrono::seconds(10);
    while (!state_ok && OfferClock::now() < state_deadline) {
      {
        std::lock_guard<std::mutex> lock(messages->mutex);
        for (const auto& message : messages->messages) {
          if (message.size() == 23 && message[5] == 10 && message[20] == 0x2b &&
              message[21] == 0x01 && message[22] == 0x02) state_ok = true;
        }
      }
      if (!state_ok) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    assert(state_ok);
    session->close();
  }
#endif
#ifndef RELAY_RTC
  {
    std::mutex mutex;
    std::condition_variable ready;
    bool woke = false;
    RtcCallbacks callbacks;
    callbacks.wake = [&] {
      std::lock_guard<std::mutex> lock(mutex);
      woke = true;
      ready.notify_one();
    };
    RtcSession session({}, true, false, std::move(callbacks));
    assert(session.state() == RtcState::idle && !session.closed());
    session.startOffer("offer");
    {
      std::unique_lock<std::mutex> lock(mutex);
      assert(ready.wait_for(lock, std::chrono::seconds(2), [&] { return woke; }));
    }
    std::string answer, error;
    assert(session.takeAnswer(answer, error) && answer.empty() && error == "rtc_disabled");
    assert(session.closed() && !session.canSendInput() && !session.canReceiveClipboard());
    assert(session.takeInput().empty() && session.takeAcks().empty());
    session.close();
  }
#endif
  {
    for (Socket socket : {Socket::none, Socket::watch, Socket::stream, Socket::take, Socket::control}) {
      for (size_t viewers = 0; viewers <= max_viewers; ++viewers) {
        for (bool owns : {false, true}) {
          for (bool control_open : {false, true}) {
            for (size_t grants = 0; grants <= max_viewers; ++grants) {
              for (bool grant : {false, true}) {
                for (bool input_grant : {false, true}) {
                  const auto plan = connectionPlan(socket, viewers, owns, control_open, grants, grant, input_grant);
                  const bool taking = socket == Socket::take;
                  const bool viewer_socket = socket == Socket::watch || socket == Socket::stream || taking;
                  assert(plan.closeStream == (plan.open && taking && owns));
                  assert(plan.closeControl == (plan.open && taking && control_open));
                  assert(taking || (!plan.closeStream && !plan.closeControl));
                  assert(socket != Socket::none || !plan.open);
                  assert(!(taking && grant && owns && !input_grant) || !plan.open);
                  assert(!(grant && !input_grant) || !plan.closeStream);
                  assert(!plan.open || !viewer_socket || (taking && owns ? viewers <= max_viewers : viewers + 1 <= max_viewers));
                  if (plan.open && viewer_socket && grant) {
                    if (taking && owns && input_grant) assert(grants <= max_viewers - 1);
                    else assert(grants + 1 <= max_viewers - 1);
                  }
                  if (socket == Socket::stream || socket == Socket::control) assert(!plan.open || (!owns && !control_open));
                }
              }
            }
          }
        }
      }
    }
  }
  {
    for (size_t ws_viewers = 0; ws_viewers <= max_viewers; ++ws_viewers) {
      for (size_t ws_grants = 0; ws_grants <= ws_viewers; ++ws_grants) {
        for (size_t rtc_viewers = 0; rtc_viewers <= max_viewers; ++rtc_viewers) {
          for (size_t rtc_grants = 0; rtc_grants <= rtc_viewers; ++rtc_grants) {
            for (uint64_t caller : {uint64_t(0), uint64_t(7)}) {
              for (bool replaceable : {false, true}) {
                const auto admission = rtcAdmission(ws_viewers, ws_grants, rtc_viewers, rtc_grants, caller, replaceable);
                const size_t total = ws_viewers + rtc_viewers, grants = ws_grants + rtc_grants;
                if (admission.allowed) assert(total <= max_viewers);
                if (admission.allowed && !admission.replace) assert(total + 1 <= max_viewers);
                if (admission.allowed && caller) assert(grants <= max_viewers - 1);
                if (admission.replace && caller) assert(replaceable && rtc_viewers >= 1 && rtc_grants >= 1);
                if (admission.replace && caller) assert(total <= max_viewers && grants <= max_viewers - 1);
                if (admission.replace && !caller) assert(total == max_viewers);
                assert(rtcOfferSlots(admission) == (admission.allowed && !admission.replace ? 1u : 0u));
                if (rtcOfferSlots(admission)) assert(total + 1 <= max_viewers);
                if (caller && total < max_viewers && grants < max_viewers - 1) assert(admission.allowed && !admission.replace);
                if (admission.allowed && !admission.replace && caller) assert(total < max_viewers && grants < max_viewers - 1);
                if (!caller && total < max_viewers) assert(admission.allowed && !admission.replace);
                if (!caller && total > max_viewers) assert(!admission.allowed);
              }
            }
          }
        }
      }
    }
  }
  {
    struct ModelGrant {
      uint64_t id = 0;
      std::string token;
      GrantScope scope = GrantScope::watch;
      Grants::Clock::time_point expires;
      bool single = false;
      Grants::Use use = Grants::Use::unused;
      bool revoked = false;
      bool claimed = false;
    };
    Grants grants;
    std::vector<ModelGrant> model;
    const auto base = Grants::Clock::now();
    uint64_t offset = 0, last_id = 0;
    std::mt19937 rng(99173u);
    const auto now = [&] { return base + std::chrono::seconds(offset); };
    const auto live = [&] {
      size_t count = 0;
      for (const auto& grant : model) if (!grant.revoked && now() < grant.expires) ++count;
      return count;
    };
    const auto find = [&](uint64_t id) -> ModelGrant* {
      for (auto& grant : model) if (grant.id == id) return &grant;
      return nullptr;
    };
    const auto byToken = [&](const std::string& token) -> ModelGrant* {
      for (auto& grant : model) {
        if (!grant.revoked && now() < grant.expires && grant.token == token) return &grant;
      }
      return nullptr;
    };
    for (int step = 0; step < 3000; ++step) {
      const uint32_t op = rng() % 9;
      const uint64_t id = model.empty() || rng() % 4 == 0 ? rng() % 48 : model[rng() % model.size()].id;
      if (op == 0) {
        const std::string token = "t" + std::to_string(rng() % 24);
        const uint64_t ttl = rng() % 4 == 0 ? rng() % 120 : 1 + rng() % (Grants::max_ttl + 2);
        const bool single = (rng() & 1u) != 0;
        const GrantScope scope = (rng() & 1u) ? GrantScope::watch : GrantScope::control;
        model.erase(std::remove_if(model.begin(), model.end(),
                                   [&](const ModelGrant& grant) { return now() >= grant.expires; }), model.end());
        const bool expected = live() < Grants::capacity && ttl >= 1 && ttl <= Grants::max_ttl && !byToken(token);
        const uint64_t issued = grants.issue(token, scope, now(), ttl, single);
        assert((issued != 0) == expected);
        if (expected) {
          assert(issued > last_id);
          last_id = issued;
          model.push_back({issued, token, scope, now() + std::chrono::seconds(ttl), single});
        }
      } else if (op == 1 || op == 2) {
        ModelGrant* grant = find(id);
        const bool expected = grant && (!grant->single || grant->use == Grants::Use::unused);
        const bool claimed = op == 1 ? grants.claim(id) : grants.reserve(id);
        assert(claimed == expected);
        if (claimed && grant && grant->single) {
          if (op == 1) {
            assert(!grant->claimed);
            grant->claimed = true;
            grant->use = Grants::Use::used;
          } else {
            grant->use = Grants::Use::reserved;
          }
        }
      } else if (op == 3) {
        grants.commit(id);
        ModelGrant* grant = find(id);
        if (grant && grant->single && grant->use == Grants::Use::reserved) grant->use = Grants::Use::used;
      } else if (op == 4) {
        grants.release(id);
        ModelGrant* grant = find(id);
        if (grant && grant->single && grant->use == Grants::Use::reserved) grant->use = Grants::Use::unused;
      } else if (op == 5) {
        ModelGrant* grant = find(id);
        assert(grants.revoke(id) == (grant != nullptr));
        if (grant) model.erase(model.begin() + (grant - model.data()));
      } else if (op == 6) {
        offset += rng() % 90;
      } else {
        const std::string token = "t" + std::to_string(rng() % 24);
        ModelGrant* grant = byToken(token);
        const auto* found = grants.find(token, now());
        assert((found != nullptr) == (grant != nullptr));
        if (found && grant) assert(found->id == grant->id && found->scope == grant->scope);
        assert((grants.available(token, now()) != nullptr) ==
               (grant && (!grant->single || grant->use == Grants::Use::unused)));
      }
      assert(live() <= Grants::capacity);
      for (const auto& grant : model) {
        const bool alive = !grant.revoked && now() < grant.expires;
        assert(grants.active(grant.id, now()) == alive);
        assert((grants.find(grant.token, now()) != nullptr) == alive);
        if (alive) assert((grants.available(grant.token, now()) != nullptr) == (!grant.single || grant.use == Grants::Use::unused));
      }
    }
  }
  {
    std::mt19937 rng(4242u);
    const char alphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789.:[]@*/#- _";
    std::vector<std::string> origins = {"", "null", "*", "http://localhost", "http://localhost:8080",
                                        "http://127.0.0.1:1", "https://localhost", "http://localhost.evil:8080",
                                        "http://LOCALHOST:8080", "http://localhost:0", "http://localhost:65536",
                                        "http://localhost:08080", "https://app.example.com", "https://app.example.com:8443",
                                        "http://user@localhost:8080", "http://localhost:8080/path", "http://[::1]:8080",
                                        " https://app.example.com"};
    for (int index = 0; index < 400; ++index) {
      std::string text;
      const size_t length = rng() % 24;
      for (size_t k = 0; k < length; ++k) text += alphabet[rng() % (sizeof(alphabet) - 1)];
      origins.push_back(std::move(text));
    }
    Config local;
    for (const auto& origin : origins) assert(originAllowed(local, origin) == loopbackOrigin(origin));
    Config remote;
    remote.origin = "https://desk.example.com";
    remote.authority = "desk.example.com";
    remote.allowed_origins = {"https://app.example.com", "http://localhost:8081"};
    for (const auto& origin : origins) {
      const bool exact = origin == remote.origin || origin == "https://app.example.com" || origin == "http://localhost:8081";
      assert(originAllowed(remote, origin) == exact);
    }
    std::vector<std::string> hosts = {"localhost", "localhost:8080", "localhost:0", "localhost:65535", "localhost:65536",
                                      "localhost:", "localhost:080", "LOCALHOST", "127.0.0.1", "127.0.0.1:1",
                                      "127.0.0.1:65535", "127.0.0.1:65536", "127.0.0.1:08080", "localhost.evil:8080",
                                      "localhost:8080/path", "user@localhost", "[::1]:8080", "", "localhost:00080",
                                      "127.0.0.01"};
    const char host_alphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.:[]@-";
    for (int index = 0; index < 400; ++index) {
      std::string text;
      const size_t length = rng() % 20;
      for (size_t k = 0; k < length; ++k) text += host_alphabet[rng() % (sizeof(host_alphabet) - 1)];
      hosts.push_back(std::move(text));
    }
    const auto acceptable = [](const std::string& host) {
      const auto colon = host.find(':');
      const std::string name = host.substr(0, colon);
      if (name != "localhost" && name != "127.0.0.1") return false;
      if (colon == std::string::npos) return true;
      const std::string port = host.substr(colon + 1);
      if (port.empty() || port.size() > 5) return false;
      unsigned value = 0;
      for (char c : port) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + unsigned(c - '0');
      }
      return value > 0 && value <= 65535;
    };
    for (const auto& host : hosts) assert(loopbackHost(host) == acceptable(host));
  }
  return 0;
}
