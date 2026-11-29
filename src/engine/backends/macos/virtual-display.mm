#include "backends/macos/virtual-display.hpp"
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

// CoreGraphics does not declare these in a public header. The declarations match the classes and selectors
// the runtime reports on macOS 27; every call below is guarded by a class-availability check.
@interface CGVirtualDisplayDescriptor : NSObject
@property(nonatomic, assign) uint32_t vendorID;
@property(nonatomic, assign) uint32_t productID;
@property(nonatomic, assign) uint32_t serialNum;
@property(nonatomic, copy) NSString* name;
@property(nonatomic, assign) CGSize sizeInMillimeters;
@property(nonatomic, assign) uint32_t maxPixelsWide;
@property(nonatomic, assign) uint32_t maxPixelsHigh;
@property(nonatomic, assign) CGPoint redPrimary;
@property(nonatomic, assign) CGPoint greenPrimary;
@property(nonatomic, assign) CGPoint bluePrimary;
@property(nonatomic, assign) CGPoint whitePoint;
@property(nonatomic, assign) dispatch_queue_t queue;
@property(nonatomic, copy) void (^terminationHandler)(id, id);
@end

@interface CGVirtualDisplayMode : NSObject
- (instancetype)initWithWidth:(uint32_t)width height:(uint32_t)height refreshRate:(double)refreshRate;
@end

@interface CGVirtualDisplaySettings : NSObject
@property(nonatomic, assign) BOOL hiDPI;
@property(nonatomic, assign) uint32_t rotation;
@property(nonatomic, copy) NSArray* modes;
@end

@interface CGVirtualDisplay : NSObject
- (instancetype)initWithDescriptor:(CGVirtualDisplayDescriptor*)descriptor;
- (BOOL)applySettings:(CGVirtualDisplaySettings*)settings;
@property(nonatomic, readonly) uint32_t displayID;
@end

namespace relay {
namespace macos {
namespace {
constexpr double refresh_hz = 60.0;
constexpr double pixels_per_inch = 128.0;

std::mutex ownerMutex;
VirtualDisplaySpec ownerSpec;
bool haveOwnerSpec = false;
CGVirtualDisplay* owned = nil;
CGVirtualDisplayDescriptor* ownerDescriptor = nil;
dispatch_queue_t ownerQueue = nil;
NSArray* ownerModes = nil;
id ownerTerminationHandler = nil;

bool classesAvailable() {
  return NSClassFromString(@"CGVirtualDisplay") != nil && NSClassFromString(@"CGVirtualDisplayDescriptor") != nil &&
         NSClassFromString(@"CGVirtualDisplayMode") != nil && NSClassFromString(@"CGVirtualDisplaySettings") != nil;
}

/// Waits until CoreGraphics reports the display's settled pixel size and refresh rate, or times out.
bool settle(uint32_t id, const VirtualDisplaySpec& spec) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    if (CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id)) {
      const bool settled = CGDisplayModeGetPixelWidth(mode) == size_t(spec.pixelWidth()) &&
                           CGDisplayModeGetPixelHeight(mode) == size_t(spec.pixelHeight()) &&
                           std::fabs(CGDisplayModeGetRefreshRate(mode) - refresh_hz) < 0.5;
      CGDisplayModeRelease(mode);
      if (settled) return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return false;
}

std::vector<CGDirectDisplayID> onlineDisplays() {
  uint32_t count = 0;
  if (CGGetOnlineDisplayList(0, nullptr, &count) != kCGErrorSuccess) return {};
  std::vector<CGDirectDisplayID> ids(count);
  if (count && CGGetOnlineDisplayList(count, ids.data(), &count) != kCGErrorSuccess) return {};
  ids.resize(count);
  return ids;
}

/// Moves the owned display to the main position, or beside the current main display, in one configuration change.
bool placeDisplay(uint32_t id, const VirtualDisplaySpec& spec) {
  CGDisplayConfigRef config = nullptr;
  if (CGBeginDisplayConfiguration(&config) != kCGErrorSuccess) return false;
  bool placed = true;
  if (spec.main) {
    placed = CGConfigureDisplayOrigin(config, id, 0, 0) == kCGErrorSuccess;
    for (const auto other : onlineDisplays()) {
      if (other == id) continue;
      const CGRect bounds = CGDisplayBounds(other);
      if (bounds.origin.x == 0 && bounds.origin.y == 0 &&
          CGConfigureDisplayOrigin(config, other, spec.width, 0) != kCGErrorSuccess)
        placed = false;
    }
  } else {
    const CGRect mainBounds = CGDisplayBounds(CGMainDisplayID());
    placed = CGConfigureDisplayOrigin(config, id, int32_t(mainBounds.size.width), 0) == kCGErrorSuccess;
  }
  if (CGCompleteDisplayConfiguration(config, kCGConfigureForSession) != kCGErrorSuccess) placed = false;
  if (!placed) std::fprintf(stderr, "Virtual display was created but could not be positioned; continuing at its default origin\n");
  return placed;
}
}  // namespace

bool virtualDisplayAvailable() { return classesAvailable(); }

uint32_t createLocked(const VirtualDisplaySpec& spec, std::string& error);

uint32_t createVirtualDisplay(const VirtualDisplaySpec& spec, std::string& error) {
  std::lock_guard<std::mutex> lock(ownerMutex);
  return createLocked(spec, error);
}

uint32_t createLocked(const VirtualDisplaySpec& spec, std::string& error) {
  if (owned) {
    error = "This engine already owns a virtual display";
    return 0;
  }
  if (!virtualDisplayAvailable()) {
    error = "This macOS version does not provide the CGVirtualDisplay classes; use --output DISPLAY_ID instead";
    return 0;
  }
  @autoreleasepool {
    CGVirtualDisplayDescriptor* descriptor = [[CGVirtualDisplayDescriptor alloc] init];
    descriptor.name = @"Screen Relay Virtual Display";
    descriptor.vendorID = 0x1e6d;
    descriptor.productID = 0x5b11;
    // A fresh serial per create keeps WindowServer from restoring saved settings for a display it just removed;
    // reusing one made the replacement fail to settle at its mode.
    static uint32_t nextSerial = 1;
    descriptor.serialNum = nextSerial++;
    descriptor.sizeInMillimeters = CGSizeMake(double(spec.width) * 25.4 / pixels_per_inch,
                                             double(spec.height) * 25.4 / pixels_per_inch);
    descriptor.maxPixelsWide = uint32_t(spec.pixelWidth());
    descriptor.maxPixelsHigh = uint32_t(spec.pixelHeight());
    descriptor.redPrimary = CGPointMake(0.64, 0.33);
    descriptor.greenPrimary = CGPointMake(0.30, 0.60);
    descriptor.bluePrimary = CGPointMake(0.15, 0.06);
    descriptor.whitePoint = CGPointMake(0.3127, 0.3290);
    ownerQueue = dispatch_queue_create("relay.macos.vdisplay", DISPATCH_QUEUE_SERIAL);
    descriptor.queue = ownerQueue;
    ownerTerminationHandler = [^(id display, id reason) {
      (void)display;
      (void)reason;
      std::fprintf(stderr, "Virtual display terminated\n");
    } copy];
    descriptor.terminationHandler = ownerTerminationHandler;
    ownerDescriptor = descriptor;
    CGVirtualDisplay* display = [[CGVirtualDisplay alloc] initWithDescriptor:descriptor];
    if (!display) {
      error = "Creating the virtual display failed";
      return 0;
    }
    CGVirtualDisplaySettings* settings = [[CGVirtualDisplaySettings alloc] init];
    settings.hiDPI = spec.scale >= 2;
    settings.rotation = 0;
    ownerModes = @[ [[CGVirtualDisplayMode alloc] initWithWidth:uint32_t(spec.width)
                                                         height:uint32_t(spec.height)
                                                    refreshRate:refresh_hz] ];
    settings.modes = ownerModes;
    if (![display applySettings:settings]) {
      error = "Applying the virtual display mode failed";
      return 0;
    }
    const uint32_t id = display.displayID;
    if (!id) {
      error = "The virtual display did not report a display ID";
      return 0;
    }
    if (!settle(id, spec)) {
      error = "The virtual display did not settle at " + std::to_string(spec.pixelWidth()) + "x" +
              std::to_string(spec.pixelHeight()) + " at 60 Hz";
      return 0;
    }
    owned = display;
    ownerSpec = spec;
    haveOwnerSpec = true;
    static bool registered = false;
    if (!registered) { std::atexit(destroyVirtualDisplay); registered = true; }
    placeDisplay(id, spec);
    return id;
  }
}

uint32_t replaceVirtualDisplay(std::string& error) {
  std::lock_guard<std::mutex> lock(ownerMutex);
  if (!haveOwnerSpec) {
    error = "This engine does not own a virtual display";
    return 0;
  }
  const VirtualDisplaySpec spec = ownerSpec;
  // A second display can be created while the old one is still alive; doing it after the old one is removed
  // leaves WindowServer reporting no mode for the replacement. Keep the old objects alive until the new
  // display has settled, and restore them if it does not.
  CGVirtualDisplay* previous = owned;
  CGVirtualDisplayDescriptor* previousDescriptor = ownerDescriptor;
  dispatch_queue_t previousQueue = ownerQueue;
  NSArray* previousModes = ownerModes;
  id previousHandler = ownerTerminationHandler;
  owned = nil;
  ownerDescriptor = nil;
  ownerQueue = nil;
  ownerModes = nil;
  ownerTerminationHandler = nil;
  const uint32_t id = createLocked(spec, error);
  if (!id) {
    owned = previous;
    ownerDescriptor = previousDescriptor;
    ownerQueue = previousQueue;
    ownerModes = previousModes;
    ownerTerminationHandler = previousHandler;
  }
  return id;
}

void destroyVirtualDisplay() {
  std::lock_guard<std::mutex> lock(ownerMutex);
  owned = nil;
  ownerDescriptor = nil;
  ownerQueue = nil;
  ownerModes = nil;
  ownerTerminationHandler = nil;
}
}  // namespace macos
}  // namespace relay
