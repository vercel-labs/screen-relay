#include "core/recovery-policy.hpp"
#include <cstdio>
#include <cstdlib>

namespace {
void require(bool condition, const char* message) {
  if (!condition) { std::fprintf(stderr, "recovery-policy-test failed: %s\n", message); std::exit(1); }
}
relay::RecoveryDecision slow(relay::RecoveryPolicy& policy, bool owned, double now) {
  const double fps = 40.0;
  return policy.evaluate(false, false, false, owned, &fps, 40.0, 500, now);
}
}  // namespace

int main() {
  relay::RecoveryPolicy policy;
  const double healthy_fps = 59.9;
  auto decision = policy.evaluate(false, false, false, true, &healthy_fps, 17.0, 500, 0);
  require(decision.status == relay::RecoveryStatus::healthy, "a steady stream is healthy");
  decision = policy.evaluate(true, false, false, true, &healthy_fps, 17.0, 500, 15);
  require(decision.status == relay::RecoveryStatus::degraded && decision.reason == "screen_locked", "a locked screen is degraded only");
  decision = policy.evaluate(false, true, false, true, &healthy_fps, 17.0, 500, 30);
  require(decision.status == relay::RecoveryStatus::degraded && decision.reason == "host_cpu_saturated", "a busy host is degraded only");
  decision = policy.evaluate(false, false, false, true, nullptr, 0.0, 0, 45);
  require(decision.status == relay::RecoveryStatus::healthy, "an idle desktop never recovers");

  require(slow(policy, true, 60).status == relay::RecoveryStatus::healthy, "one slow window is not enough");
  decision = slow(policy, true, 75);
  require(decision.status == relay::RecoveryStatus::recovering && decision.tier == 1, "two slow windows recreate the stream");

  decision = slow(policy, true, 90);
  require(decision.status == relay::RecoveryStatus::healthy, "the stream recreate clears the streak");
  decision = slow(policy, true, 105);
  require(decision.status == relay::RecoveryStatus::degraded && decision.reason == "stream_cooldown", "a second attempt waits for the cooldown");
  decision = slow(policy, true, 120);
  require(decision.reason == "stream_cooldown", "the cooldown holds");
  decision = slow(policy, true, 135);
  require(decision.status == relay::RecoveryStatus::recovering && decision.tier == 1, "the second attempt runs after the cooldown");

  decision = slow(policy, true, 150);
  decision = slow(policy, true, 165);
  require(decision.status == relay::RecoveryStatus::recovering && decision.tier == 2, "an exhausted stream budget recreates the display");

  decision = slow(policy, true, 180);
  decision = slow(policy, true, 195);
  require(decision.status == relay::RecoveryStatus::recovering && decision.tier == 1, "the display recreate restores the stream budget");
  decision = slow(policy, true, 210);
  decision = slow(policy, true, 225);
  require(decision.status == relay::RecoveryStatus::degraded, "another attempt waits for the cooldown");
  decision = slow(policy, true, 240);
  require(decision.reason == "stream_cooldown", "the third attempt waits for the cooldown");
  decision = slow(policy, true, 255);
  require(decision.status == relay::RecoveryStatus::recovering && decision.tier == 1, "the third attempt runs");
  decision = slow(policy, true, 270);
  decision = slow(policy, true, 285);
  require(decision.status == relay::RecoveryStatus::reboot_recommended && decision.tier == 3, "a cooling-down display recreate advises a reboot");
  require(slow(policy, true, 300).status == relay::RecoveryStatus::reboot_recommended, "a reboot recommendation is sticky");

  relay::RecoveryPolicy unowned;
  unowned.evaluate(false, false, false, false, &healthy_fps, 17.0, 500, 0);
  for (int i = 0; i < 8; ++i) decision = slow(unowned, false, 15.0 * (i + 1));
  require(decision.status == relay::RecoveryStatus::reboot_recommended, "no owned display means no tier 2");

  relay::RecoveryPolicy failing;
  decision = failing.evaluate(false, false, true, true, &healthy_fps, 17.0, 500, 0);
  require(decision.status == relay::RecoveryStatus::recovering && decision.tier == 1, "a stream failure recreates the stream");

  std::puts("recovery policy checks passed");
  return 0;
}
