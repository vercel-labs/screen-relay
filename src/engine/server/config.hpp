#pragma once

#include "core/audio.hpp"
#include "ice.hpp"
#include <libwebsockets.h>
#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace relay {

struct Config {
  std::string bind = "127.0.0.1", viewer, token, token_file, origin, authority, cert, key, backend, output, encoder = "auto";
  unsigned port = 8080;
  unsigned fps = 60;
  bool virtual_display = false, virtual_display_main = false;
  double point_scale_x = 1.0, point_scale_y = 1.0;
  double stream_scale = 1.0;
  unsigned virtual_width = 1512, virtual_height = 982, virtual_scale = 2;
  uint64_t bitrate_min = 1000000, bitrate_start = 8000000, bitrate_max = 40000000;
  bool proxy = false, insecure_local = false, check = false;
  bool audio_output = true, mic = true, audio_attached = false;
  AudioPolicy audio_policy;
  std::vector<std::string> allowed_origins;
  std::vector<IceServer> ice_servers;
};

bool unsignedNumber(const std::string& text, uint64_t& value);
/** Parses and validates one STUN, TURN, or TURNS specification, including optional user:pass credentials. */
bool parseIceServer(const std::string& spec, IceServer& out);
/** Fills config from argv and throws std::runtime_error on invalid options; returns false after printing --help. */
bool parseConfig(int argc, char** argv, Config& config);
bool secretEqual(const std::string& a, const std::string& b);
std::string header(lws* wsi, lws_token_indexes token);
bool authenticated(const Config& config, lws* wsi, bool websocket = false);
/** Validates permissions and reads a 64-character lowercase hex token from path. */
bool readTokenFile(const std::string& path, std::string& token, std::string* error = nullptr);
/** True for an optional grant label up to 32 safe ASCII characters. */
bool validGrantLabel(const std::string& label);

enum class GrantScope { watch, control, owner };

/** Returns the wire name of a grant scope. */
const char* grantScopeName(GrantScope scope);

class Grants {
 public:
  using Clock = std::chrono::steady_clock;
  static constexpr size_t capacity = 32;
  static constexpr uint64_t max_ttl = 3600;
  static constexpr uint64_t max_owner_ttl = 43200;
  static constexpr uint64_t max_ticket_ttl = 600;
  static constexpr size_t max_label = 32;
  struct Grant {
    uint64_t id;
    std::string token;
    std::string ticket;
    GrantScope scope;
    std::string label;
    Clock::time_point expires;
    Clock::time_point ticket_expires;
    bool redeemed = false;
  };
  struct Redeemed {
    uint64_t id;
    std::string token;
    GrantScope scope;
    uint64_t expires_in;
  };
  /** Returns the maximum TTL in seconds allowed for scope. */
  static uint64_t maxTtl(GrantScope scope);
  /** Issues a scoped grant with a session token and a single-use redemption ticket. */
  uint64_t issue(std::string token, std::string ticket, GrantScope scope, Clock::time_point now,
                 uint64_t ttl, std::string label = {});
  /** Redeems a single-use ticket once and erases it from memory; returns false when invalid or expired. */
  bool redeem(const std::string& ticket, Clock::time_point now, Redeemed& out);
  /** Returns the live grant for a session token; unredeemed owner grants are inactive until redeemed. */
  const Grant* find(const std::string& token, Clock::time_point now) const;
  bool active(uint64_t id, Clock::time_point now) const;
  /** Prunes expired grants and returns the live entries without modifying redemption state. */
  std::vector<Grant> list(Clock::time_point now);
  bool revoke(uint64_t id, Clock::time_point now);
  /** Prunes expired grants and revokes every live grant, or only owner-scoped grants when owner_only is true. */
  size_t revokeAll(Clock::time_point now, bool owner_only = false);
 private:
  void prune(Clock::time_point now);
  std::vector<Grant> grants;
  uint64_t last_id = 0;
};

/** Fills out with bytes from the OS CSPRNG rather than lws_get_random. */
bool secureRandom(unsigned char* out, size_t size);
std::string websocketBearer(lws* wsi);
bool loopbackOrigin(const std::string& origin);
/** Whether the Host names this session: a loopback host, or the --public authority. */
bool localHost(const Config& config, lws* wsi);
/** Whether a request may come from its Origin header, if it sent one. */
bool allowedOrigin(const Config& config, lws* wsi);
bool loopbackHost(const std::string& host);
/** True for a lowercase https://HOST[:PORT] origin without path, wildcard, or default port. */
bool exactHttpsOrigin(const std::string& origin);
/** True for a lowercase http://localhost[:PORT] or http://127.0.0.1[:PORT] origin without port 80. */
bool exactLoopbackHttpOrigin(const std::string& origin);
/** True for an origin --allow-origin accepts. */
bool exactAllowedOrigin(const std::string& origin);
/** Decides whether a request Origin header is permitted by the server configuration. */
bool originAllowed(const Config& config, const std::string& origin);
bool localRequest(const Config& config, lws* wsi);
}  // namespace relay
