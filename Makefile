CXX ?= g++
ifeq ($(OS),Windows_NT)
BACKENDS ?= windows
endif
ifeq ($(shell uname -s),Darwin)
BACKENDS ?= macos
PLATFORM_PKGS = openssl
endif
BACKENDS ?= x11
HAS_WAYLAND = $(filter wayland,$(BACKENDS))
HAS_ANDROID = $(filter android,$(BACKENDS))
HAS_MACOS = $(filter macos,$(BACKENDS))
AVAILABLE_BACKENDS = x11 wayland windows macos android
RELAY_AUDIO ?= 1
AUDIO_ENABLED := $(if $(filter 0,$(RELAY_AUDIO)),,1)
AUDIO_PKGS_linux = $(if $(AUDIO_ENABLED),libpulse)
AUDIO_SRCS = src/engine/backends/linux/audio.cpp src/engine/backends/windows/audio.cpp src/engine/backends/windows/mix-converter.cpp
BACKEND_PKGS_x11 = x11 xext xdamage xfixes xrandr xtst $(AUDIO_PKGS_linux)
BACKEND_DIR_x11 = linux/x11
BACKEND_DIR_android = linux/android
BACKEND_PKGS_wayland = wayland-client xkbcommon $(AUDIO_PKGS_linux)
BACKEND_DIR_wayland = linux/wayland
BACKEND_DIR_windows = windows
BACKEND_PKGS_windows = $(if $(AUDIO_ENABLED),libswresample libavutil)
BACKEND_LIBS_windows = -ld3d11 -ldxgi -lbcrypt $(if $(AUDIO_ENABLED),-lole32 -lmmdevapi -lavrt)
BACKEND_FLAGS_windows = -DNOMINMAX -D_WIN32_WINNT=0x0A00
BACKEND_DIR_macos = macos
MACOS_MIN_FLAG = -mmacosx-version-min=12.3
BACKEND_FLAGS_macos = $(MACOS_MIN_FLAG) -Werror=unguarded-availability-new
BACKEND_LIBS_macos = -framework ScreenCaptureKit -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework CoreGraphics -framework ApplicationServices -framework AppKit -framework Foundation -framework AVFoundation -framework IOKit
ifneq ($(filter-out $(AVAILABLE_BACKENDS),$(BACKENDS)),)
$(error Unknown BACKENDS '$(filter-out $(AVAILABLE_BACKENDS),$(BACKENDS))'; available: $(AVAILABLE_BACKENDS))
endif
ifeq ($(strip $(BACKENDS)),)
$(error BACKENDS must name at least one backend; available: $(AVAILABLE_BACKENDS))
endif
BACKEND_PKGS = $(sort $(foreach backend,$(BACKENDS),$(BACKEND_PKGS_$(backend))))
BACKEND_DIRS = $(sort $(foreach backend,$(BACKENDS),$(BACKEND_DIR_$(backend))))
BACKEND_CPPFLAGS = $(foreach backend,$(sort $(BACKENDS)),-DRELAY_BACKEND_$(backend) $(BACKEND_FLAGS_$(backend)))
CODEC_PKGS = x264
HWENC ?= $(shell pkg-config --exists libavcodec libavutil && echo 1)
ifeq ($(HWENC),1)
CODEC_PKGS += libavcodec libavutil
CODEC_CPPFLAGS += -DRELAY_HWENC
endif
ifeq ($(AUDIO_ENABLED),1)
CODEC_PKGS += opus
CODEC_CPPFLAGS += -DRELAY_AUDIO
endif
PKGS = $(sort $(BACKEND_PKGS) $(CODEC_PKGS) $(PLATFORM_PKGS) libwebsockets zlib)
CPPFLAGS += -Isrc/engine $(BACKEND_CPPFLAGS) $(CODEC_CPPFLAGS) $(shell pkg-config --cflags $(PKGS))
CXXFLAGS ?= -O2
CXXFLAGS += -std=c++17 -Wall -Wextra -Wpedantic -pthread
BACKEND_LIBS = $(foreach backend,$(BACKENDS),$(BACKEND_LIBS_$(backend)))
PLATFORM_LDFLAGS = $(if $(HAS_MACOS),$(MACOS_MIN_FLAG))
LDLIBS += $(shell pkg-config --libs $(PKGS)) $(BACKEND_LIBS) -pthread
ifeq ($(RTC),1)
RTC_PKGS := $(shell pkg-config --exists libdatachannel && echo libdatachannel)
RTC_CPPFLAGS = -DRELAY_RTC $(if $(RTC_PKGS),$(shell pkg-config --cflags $(RTC_PKGS)),$(if $(wildcard /opt/homebrew/include/rtc),-I/opt/homebrew/include))
RTC_LDLIBS = $(if $(RTC_PKGS),$(shell pkg-config --libs $(RTC_PKGS)),$(if $(wildcard /opt/homebrew/lib/libdatachannel.*),-L/opt/homebrew/lib) -ldatachannel)
endif
CPPFLAGS += $(RTC_CPPFLAGS)
LDLIBS += $(RTC_LDLIBS)
CODEC_LDLIBS = $(shell pkg-config --libs $(CODEC_PKGS))

CORE_SRCS = $(wildcard src/engine/core/*.cpp)
ENCODER_PLATFORM_SRCS = $(if $(HAS_MACOS),src/engine/backends/macos/vt_encoder.mm)
ENCODER_PLATFORM_FLAGS = $(if $(HAS_MACOS),$(BACKEND_FLAGS_macos) -fobjc-arc) $(if $(filter windows,$(BACKENDS)),$(BACKEND_FLAGS_windows))
ENCODER_PLATFORM_LIBS = $(if $(HAS_MACOS),-framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework CoreFoundation)
BACKEND_SRCS = $(filter-out $(if $(AUDIO_ENABLED),,$(AUDIO_SRCS)),$(foreach dir,$(BACKEND_DIRS),$(wildcard src/engine/backends/$(dir)/*.cpp src/engine/backends/$(dir)/*.mm)) $(if $(filter x11 wayland,$(BACKENDS)),src/engine/backends/linux/audio.cpp))
ENGINE_SRCS = $(CORE_SRCS) $(wildcard src/engine/server/*.cpp) $(BACKEND_SRCS)

OBJDIR = build/obj
TEST_OBJDIR = build/test-obj
CORE_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(CORE_SRCS))
BACKEND_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(patsubst %.mm,$(OBJDIR)/%.o,$(BACKEND_SRCS)))
ENCODER_PLATFORM_OBJS = $(patsubst %.mm,$(OBJDIR)/%.o,$(ENCODER_PLATFORM_SRCS))
ENGINE_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(patsubst %.mm,$(OBJDIR)/%.o,$(ENGINE_SRCS)))
AUDIO_TEST_SRCS = $(if $(AUDIO_ENABLED),src/engine/backends/windows/mix-converter.cpp)
AUDIO_TEST_OBJS = $(patsubst %.cpp,$(TEST_OBJDIR)/%.o,$(AUDIO_TEST_SRCS))
AUDIO_TEST_PKGS = $(if $(AUDIO_ENABLED),libswresample)
BACKEND_TEST_PKGS = $(CODEC_PKGS) libavcodec libavutil libswscale $(AUDIO_TEST_PKGS)
BACKEND_TEST_CFLAGS = $(shell pkg-config --cflags $(BACKEND_TEST_PKGS))
BACKEND_TEST_LIBS = $(shell pkg-config --libs $(BACKEND_TEST_PKGS))
SERVER_TEST_SRCS = src/engine/server/clipboard.cpp src/engine/server/config.cpp src/engine/server/metrics.cpp src/engine/server/rtc.cpp src/engine/server/wire.cpp src/engine/server/backend.cpp
SERVER_TEST_OBJS = $(patsubst %.cpp,$(OBJDIR)/%.o,$(SERVER_TEST_SRCS))
TEST_SRCS = tests/unit/encoder-state-test.cpp tests/unit/stream-hub-test.cpp tests/unit/audio-hub-test.cpp tests/unit/backend-source-test.cpp tests/unit/server-test.cpp
TEST_OBJS = $(patsubst tests/%.cpp,$(TEST_OBJDIR)/%.o,$(TEST_SRCS))
OBJECT_DEPS = $(sort $(ENGINE_OBJS) $(AUDIO_TEST_OBJS) $(TEST_OBJS))

WAYLAND_PROTOCOLS = wlr-data-control-unstable-v1 wlr-screencopy-unstable-v1 wlr-virtual-pointer-unstable-v1 virtual-keyboard-unstable-v1
.PHONY: all deps install test test-color test-flow test-capture-bucket test-cpu-budget test-capture-errors test-capture-telemetry test-recovery-policy test-surface-budget test-image-crop test-image-scale test-screenshot-query test-clip-id test-clip-request test-virtual-display-spec test-png-fit test-jpeg-encode test-input test-encoder-state test-stream-hub test-damage-stream test-audio-hub test-backend test-server test-keymap test-android test-android-damage test-macos-keys clean FORCE
all: relay-engine

ifeq ($(HAS_WAYLAND),wayland)
WAYLAND_SCANNER = $(shell pkg-config --variable=wayland_scanner wayland-scanner)
WAYLAND_PROTOCOL_HEADERS = $(addprefix build/protocols/,$(addsuffix -client-protocol.h,$(WAYLAND_PROTOCOLS)))
WAYLAND_PROTOCOL_SOURCES = $(addprefix build/protocols/,$(addsuffix -protocol.c,$(WAYLAND_PROTOCOLS)))
WAYLAND_PROTOCOL_OBJECTS = $(addprefix build/protocols/,$(addsuffix -protocol.o,$(WAYLAND_PROTOCOLS)))
CPPFLAGS += -Ibuild/protocols

$(WAYLAND_PROTOCOL_HEADERS): build/protocols/%-client-protocol.h: src/engine/backends/linux/wayland/protocols/%.xml
	mkdir -p $(@D)
	$(WAYLAND_SCANNER) client-header $< $@

$(WAYLAND_PROTOCOL_SOURCES): build/protocols/%-protocol.c: src/engine/backends/linux/wayland/protocols/%.xml
	mkdir -p $(@D)
	$(WAYLAND_SCANNER) private-code $< $@

$(WAYLAND_PROTOCOL_OBJECTS): build/protocols/%-protocol.o: build/protocols/%-protocol.c build/protocols/%-client-protocol.h build/options
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(OBJECT_DEPS): $(WAYLAND_PROTOCOL_HEADERS)
endif

deps:
	@$(CXX) --version >/dev/null 2>&1
	@pkg-config --exists --print-errors $(PKGS) $(if $(HAS_WAYLAND),wayland-scanner)

PREFIX ?= /usr/local

install: relay-engine
	@test -f dist/viewer/viewer.js || { echo 'Run npm run build first (dist/viewer is missing).' >&2; exit 1; }
	install -d "$(DESTDIR)$(PREFIX)/lib/relay/viewer" "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 relay-engine "$(DESTDIR)$(PREFIX)/lib/relay/relay-engine"
	install -m 0644 dist/viewer/index.html dist/viewer/viewer.js "$(DESTDIR)$(PREFIX)/lib/relay/viewer/"
	ln -sfn ../lib/relay/relay-engine "$(DESTDIR)$(PREFIX)/bin/relay-engine"

build/options: export BUILD_OPTIONS = $(CC) $(CFLAGS) $(CXX) $(CPPFLAGS) $(CXXFLAGS)
build/options: FORCE
	mkdir -p build
	@printf '%s\n' "$$BUILD_OPTIONS" | cmp -s - $@ || printf '%s\n' "$$BUILD_OPTIONS" > $@

FORCE:

$(OBJDIR)/%.o: %.cpp build/options
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(OBJDIR)/%.o: %.mm build/options
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(ENCODER_PLATFORM_FLAGS) -MMD -MP -c $< -o $@

$(TEST_OBJDIR)/%.o: tests/%.cpp build/options
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) -Itests/unit $(TEST_CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

$(TEST_OBJDIR)/unit/backend-source-test.o: TEST_CPPFLAGS = $(BACKEND_TEST_CFLAGS)

$(TEST_OBJDIR)/src/engine/backends/windows/mix-converter.o: src/engine/backends/windows/mix-converter.cpp build/options
	@mkdir -p $(dir $@)
	$(CXX) $(CPPFLAGS) $(BACKEND_TEST_CFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@

relay-engine: $(ENGINE_OBJS) $(WAYLAND_PROTOCOL_OBJECTS) build/options
	$(CXX) $(CXXFLAGS) $(PLATFORM_LDFLAGS) $(ENGINE_OBJS) $(WAYLAND_PROTOCOL_OBJECTS) -o $@ $(LDLIBS)

build/color-test: tests/unit/color-test.cpp src/engine/core/color.cpp src/engine/core/color.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/color-test.cpp src/engine/core/color.cpp -o $@

test-color: build/color-test
	./build/color-test

build/flow-test: tests/unit/flow-test.cpp src/engine/core/flow.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/flow-test.cpp -o $@

test-flow: build/flow-test
	./build/flow-test

build/capture-bucket-test: tests/unit/capture-bucket-test.cpp src/engine/core/capture-bucket.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/capture-bucket-test.cpp -o $@

test-capture-bucket: build/capture-bucket-test
	./build/capture-bucket-test

build/cpu-budget-test: tests/unit/cpu-budget-test.cpp src/engine/core/cpu-budget.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/cpu-budget-test.cpp -o $@

test-cpu-budget: build/cpu-budget-test
	./build/cpu-budget-test

build/capture-telemetry-test: tests/unit/capture-telemetry-test.cpp src/engine/core/capture-telemetry.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/capture-telemetry-test.cpp -o $@

test-capture-telemetry: build/capture-telemetry-test
	./build/capture-telemetry-test

build/capture-errors-test: tests/unit/capture-errors-test.cpp src/engine/core/capture-errors.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/capture-errors-test.cpp -o $@

test-capture-errors: build/capture-errors-test
	./build/capture-errors-test

build/recovery-policy-test: tests/unit/recovery-policy-test.cpp src/engine/core/recovery-policy.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/recovery-policy-test.cpp -o $@

test-recovery-policy: build/recovery-policy-test
	./build/recovery-policy-test

build/surface-budget-test: tests/unit/surface-budget-test.cpp src/engine/core/surface-budget.hpp src/engine/core/image-scale.hpp src/engine/core/scaled-capture.hpp src/engine/core/capture-source.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/surface-budget-test.cpp -o $@

test-surface-budget: build/surface-budget-test
	./build/surface-budget-test

build/image-crop-test: tests/unit/image-crop-test.cpp src/engine/core/image-crop.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/image-crop-test.cpp -o $@

test-image-crop: build/image-crop-test
	./build/image-crop-test

build/image-scale-test: tests/unit/image-scale-test.cpp src/engine/core/image-scale.hpp src/engine/core/capture-source.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/image-scale-test.cpp -o $@

test-image-scale: build/image-scale-test
	./build/image-scale-test

build/screenshot-query-test: tests/unit/screenshot-query-test.cpp src/engine/core/screenshot-query.hpp src/engine/core/image-crop.hpp src/engine/core/jpeg-encode.hpp src/engine/core/image-scale.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/screenshot-query-test.cpp -o $@

test-screenshot-query: build/screenshot-query-test
	./build/screenshot-query-test

build/clip-request-test: tests/unit/clip-request-test.cpp src/engine/core/clip-request.hpp src/engine/core/image-crop.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/clip-request-test.cpp -o $@

test-clip-request: build/clip-request-test
	./build/clip-request-test

build/clip-id-test: tests/unit/clip-id-test.cpp src/engine/core/clip-id.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/clip-id-test.cpp -o $@

test-clip-id: build/clip-id-test
	./build/clip-id-test

build/virtual-display-spec-test: tests/unit/virtual-display-spec-test.cpp src/engine/core/virtual-display-spec.hpp src/engine/core/surface-budget.hpp src/engine/core/capture-source.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/virtual-display-spec-test.cpp -o $@

test-virtual-display-spec: build/virtual-display-spec-test
	./build/virtual-display-spec-test

build/png-fit-test: tests/unit/png-fit-test.cpp src/engine/core/png-fit.hpp src/engine/core/image-scale.hpp src/engine/core/capture-source.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/png-fit-test.cpp -o $@ $(shell pkg-config --cflags --libs zlib)

test-png-fit: build/png-fit-test
	./build/png-fit-test

build/jpeg-encode-test: tests/unit/jpeg-encode-test.cpp src/engine/core/jpeg-encode.hpp src/engine/core/image-scale.hpp src/engine/core/capture-source.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/jpeg-encode-test.cpp -o $@

test-jpeg-encode: build/jpeg-encode-test
	./build/jpeg-encode-test

build/input-test: tests/unit/input-test.cpp src/engine/core/input.cpp src/engine/core/input.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/input-test.cpp src/engine/core/input.cpp -o $@

test-input: build/input-test
	./build/input-test

build/encoder-state-test: $(TEST_OBJDIR)/unit/encoder-state-test.o $(CORE_OBJS) $(ENCODER_PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) $(PLATFORM_LDFLAGS) $^ -o $@ $(CODEC_LDLIBS) $(ENCODER_PLATFORM_LIBS)

test-encoder-state: build/encoder-state-test
	./build/encoder-state-test

build/stream-hub-test: $(TEST_OBJDIR)/unit/stream-hub-test.o $(OBJDIR)/src/engine/server/stream-hub.o $(CORE_OBJS) $(ENCODER_PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) $(PLATFORM_LDFLAGS) $^ -o $@ $(CODEC_LDLIBS) $(ENCODER_PLATFORM_LIBS)

test-stream-hub: build/stream-hub-test
	./build/stream-hub-test

build/damage-stream-test: tests/unit/damage-stream-test.cpp src/engine/server/damage-stream.hpp src/engine/core/capture-source.hpp src/engine/core/wait.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/damage-stream-test.cpp -o $@

test-damage-stream: build/damage-stream-test
	./build/damage-stream-test

build/audio-hub-test: $(TEST_OBJDIR)/unit/audio-hub-test.o $(OBJDIR)/src/engine/server/stream-hub.o $(CORE_OBJS) $(ENCODER_PLATFORM_OBJS)
	$(CXX) $(CXXFLAGS) $(PLATFORM_LDFLAGS) $^ -o $@ $(CODEC_LDLIBS) $(ENCODER_PLATFORM_LIBS)

test-audio-hub: build/audio-hub-test
	./build/audio-hub-test

build/backend-source-test: $(TEST_OBJDIR)/unit/backend-source-test.o $(CORE_OBJS) $(ENCODER_PLATFORM_OBJS) $(AUDIO_TEST_OBJS)
	$(CXX) $(CXXFLAGS) $(PLATFORM_LDFLAGS) $^ -o $@ $(BACKEND_TEST_LIBS) $(ENCODER_PLATFORM_LIBS)

test-backend: build/backend-source-test
	./build/backend-source-test

build/test-viewer/viewer.js:
	mkdir -p build/test-viewer
	: > build/test-viewer/index.html
	: > build/test-viewer/viewer.js

build/server-test: $(TEST_OBJDIR)/unit/server-test.o $(SERVER_TEST_OBJS) $(CORE_OBJS) $(BACKEND_OBJS) $(WAYLAND_PROTOCOL_OBJECTS) build/test-viewer/viewer.js
	$(CXX) $(CXXFLAGS) $(PLATFORM_LDFLAGS) $(filter %.o,$^) -o $@ $(shell pkg-config --libs $(BACKEND_PKGS) $(PLATFORM_PKGS) libwebsockets) $(BACKEND_LIBS) $(RTC_LDLIBS) $(CODEC_LDLIBS) $(ENCODER_PLATFORM_LIBS)

test-server: build/server-test
	./build/server-test

build/keymap-test: tests/unit/keymap-test.cpp src/engine/backends/linux/wayland/keymap.cpp
	mkdir -p build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(shell pkg-config --cflags xkbcommon) $^ -o $@ $(shell pkg-config --libs xkbcommon)

test-keymap: build/keymap-test
	./build/keymap-test

build/android-test: tests/unit/android-test.cpp src/engine/backends/linux/android/android.hpp src/engine/backends/linux/android/capture.cpp src/engine/backends/linux/android/damage.cpp src/engine/backends/linux/android/damage.hpp src/engine/backends/linux/android/input.cpp src/engine/core/input.cpp src/engine/core/input.hpp src/engine/core/capture-source.hpp src/engine/core/native-options.hpp src/engine/core/virtual-display-spec.hpp src/engine/core/surface-budget.hpp src/engine/core/wait.hpp src/engine/core/wait.cpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/android-test.cpp src/engine/backends/linux/android/capture.cpp src/engine/backends/linux/android/damage.cpp src/engine/backends/linux/android/input.cpp src/engine/core/input.cpp src/engine/core/wait.cpp -o $@

test-android: build/android-test
	./build/android-test

build/android-damage-test: tests/unit/android-damage-test.cpp src/engine/backends/linux/android/damage.cpp src/engine/backends/linux/android/damage.hpp src/engine/core/capture-source.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/android-damage-test.cpp src/engine/backends/linux/android/damage.cpp -o $@

test-android-damage: build/android-damage-test
	./build/android-damage-test

build/macos-keys-test: tests/unit/macos-keys-test.cpp src/engine/backends/macos/keys.hpp src/engine/backends/linux/keycodes.hpp
	mkdir -p build
	$(CXX) -Isrc/engine $(CXXFLAGS) tests/unit/macos-keys-test.cpp -o $@ -framework Carbon -framework CoreFoundation

test-macos-keys: build/macos-keys-test
	./build/macos-keys-test

test: test-color test-flow test-capture-bucket test-cpu-budget test-capture-errors test-capture-telemetry test-recovery-policy test-surface-budget test-image-crop test-image-scale test-screenshot-query test-clip-id test-clip-request test-virtual-display-spec test-png-fit test-jpeg-encode test-input test-encoder-state test-stream-hub test-damage-stream test-audio-hub test-backend test-server test-android-damage $(if $(HAS_WAYLAND),test-keymap) $(if $(HAS_ANDROID),test-android) $(if $(filter macos,$(BACKENDS)),test-macos-keys)

clean:
	rm -rf build relay-engine

-include $(OBJECT_DEPS:.o=.d)
