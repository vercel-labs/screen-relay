#include "backends/macos/health.hpp"
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <mach/host_info.h>
#include <mach/mach.h>
#include <mutex>

namespace relay {
namespace macos {
namespace {
std::mutex hostMutex;
bool haveHostSample = false;
host_cpu_load_info_data_t previousHostSample{};

std::mutex assertionMutex;
IOPMAssertionID assertion = kIOPMNullAssertionID;
}  // namespace

bool screenLocked() {
  bool locked = false;
  if (CFDictionaryRef session = CGSessionCopyCurrentDictionary()) {
    if (CFNumberRef value = static_cast<CFNumberRef>(
            const_cast<void*>(CFDictionaryGetValue(session, CFSTR("CGSSessionScreenIsLocked"))))) {
      int flag = 0;
      if (CFNumberGetValue(value, kCFNumberIntType, &flag)) locked = flag != 0;
    }
    CFRelease(session);
  }
  return locked;
}

double hostCpuIdlePercent() {
  host_cpu_load_info_data_t sample{};
  mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
  const mach_port_t host = mach_host_self();
  const kern_return_t kr =
      host_statistics64(host, HOST_CPU_LOAD_INFO, reinterpret_cast<host_info64_t>(&sample), &count);
  mach_port_deallocate(mach_task_self(), host);
  if (kr != KERN_SUCCESS) return 100.0;
  std::lock_guard<std::mutex> lock(hostMutex);
  if (!haveHostSample) {
    previousHostSample = sample;
    haveHostSample = true;
    return 100.0;
  }
  uint64_t idle = 0, total = 0;
  for (int index = 0; index < CPU_STATE_MAX; ++index) {
    const uint32_t now = sample.cpu_ticks[index];
    const uint32_t before = previousHostSample.cpu_ticks[index];
    const uint32_t delta = now >= before ? now - before : 0;
    total += delta;
    if (index == CPU_STATE_IDLE) idle = delta;
  }
  previousHostSample = sample;
  return total ? 100.0 * double(idle) / double(total) : 100.0;
}

bool holdDisplaySleepAssertion() {
  std::lock_guard<std::mutex> lock(assertionMutex);
  if (assertion != kIOPMNullAssertionID) return true;
  const IOReturn result = IOPMAssertionCreateWithName(kIOPMAssertionTypePreventUserIdleDisplaySleep,
                                                      kIOPMAssertionLevelOn,
                                                      CFSTR("screen-relay virtual display active"), &assertion);
  if (result != kIOReturnSuccess) {
    assertion = kIOPMNullAssertionID;
    return false;
  }
  return true;
}

void releaseDisplaySleepAssertion() {
  std::lock_guard<std::mutex> lock(assertionMutex);
  if (assertion == kIOPMNullAssertionID) return;
  IOPMAssertionRelease(assertion);
  assertion = kIOPMNullAssertionID;
}
}  // namespace macos
}  // namespace relay
