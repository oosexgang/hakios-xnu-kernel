# arcturus-engine: the Metal driver's core, and its tests.
#
#   make test            build and run the tests on this machine (macOS or Linux, any C++17 compiler), against the
#                        fake GPU (include/arcturus-engine/fake_gpu.hpp), which runs the command streams it is given
#   make tsan            the same under ThreadSanitizer (out/host-thread/)
#   make asan            the same under AddressSanitizer (out/host-address/)
#   make compare MESA=1  the processor's executor against this Mac's GPU: shaders, textures and pictures (macOS only;
#                        $(HOSTOUT)/compare --speed: how long a phone's full-screen layers take)
#   make compare-pvrtc   the PVRTC decoder against this Mac's GPU (Apple silicon)
#   make compare-texels  the executor's texel formats against this Mac's GPU, bit for bit (Apple silicon)
#   make check           the tests, then the Metal plug-in (runtime/plugin/) on this Mac, over the fake GPU and over the
#                        processor (runtime/validation/arcturus-plugin-test.sh; macOS only)
#   make ios             the library and the probe for iOS 16.5 on the phone (needs the iPhoneOS 16.5 SDK; THEOS
#                        or SDK= says where), into out/ios/ (make darwin: the same)
#   make ... RUST=1      any of these with the parts of the core that are in Rust so far (rust/, its README.md) in place of
#                        the C++ they came from; the tests then hold each to the other
#   make rust-test       the Rust parts' own tests, and clippy over them
#   make clean

CXX       ?= c++
CXXFLAGS  ?= -O2 -g
# `override`: a CXXFLAGS given on the command line replaces the variable, and the flags below used to go with it
# (make test CXXFLAGS=-O1 then found no headers)
override CXXFLAGS += -std=c++17 -Wall -Wextra -Werror -Iinclude
SAN       ?=
ifneq ($(SAN),)
override CXXFLAGS += -fsanitize=$(SAN) -fno-omit-frame-pointer
endif
HOSTOUT   = out/host$(if $(SAN),-$(SAN))
.DEFAULT_GOAL := test

# The host tools that make shader kernels into fixtures (tools/kernels.mk), and the link of Mesa's compiler libraries
# (tools/compiler.mk). `make test MESA=1` puts the compiler into the test binary (against MESA_SRC/MESA_BUILD, a Mesa
# host build with darwin's AIR front end in it) and compiler_test compares it with the fixture; without MESA=1 the
# tests build on any C++17 and compileAir() is a refusal by name. Included here, before the rules, so that HOSTOUT and
# the flags are settled when the rules are read.
# the darwin tree (DARWIN_TREE=) and what its builds put beside it (XNUDEPS=: the cross compiler, the Mesa builds), named
# before the fragments: compiler.mk reads the iOS Mesa build's -D set from $(XNUDEPS)/build/mesa at parse time, which
# an unset one would turn into a silent empty set. As graphics/arcturus/ of a tree with makedefs/env.sh, that tree, and XNUDEPS as
# that file sets it (export it, or source makedefs/env.sh first); as arcturus-engine/ of the older tree, that tree and its
# xnu-deps/; beside it, DARWIN_TREE= or the workspace of old
DARWIN_TREE    ?= $(if $(wildcard ../../makedefs/env.sh),../..,$(if $(wildcard ../makedefs/env.sh),..,$(if $(wildcard ../../../makedefs/env.sh),../../..,$(if $(wildcard ../xnu/apply.sh),..,../workspace))))
XNUDEPS   ?= $(abspath $(DARWIN_TREE))/xnu-deps
# arm64 for iOS 16.5; arm64e for iOS 26 and 27, whose processes load no other (userland/darwin/userland/arcturus.sh)
IOS_ARCH  ?= arm64
-include tools/kernels.mk
-include tools/compiler.mk
ifneq ($(strip $(MESA)),)
override CXXFLAGS += -DARCTURUS_ENGINE_MESA $(ARCTURUS_ENGINE_MESA_CXXFLAGS)
HOSTLIBS  += $(ARCTURUS_ENGINE_MESA_LIBS)
HOSTOUT   = out/host-mesa$(if $(SAN),-$(SAN))
endif
# The core's parts in Rust (rust/README.md). For this machine any cargo does; for iOS's arm64e, which has no library built
# beforehand, it is a nightly one with the rust-src component, whose own copy of the sources is used: no network.
CARGO     ?= $(or $(shell command -v cargo 2>/dev/null),$(firstword $(wildcard $(HOME)/.rustup/toolchains/*/bin/cargo)))
RUSTC     ?= $(or $(shell command -v rustc 2>/dev/null),$(patsubst %/cargo,%/rustc,$(CARGO)))
RUST_SOURCES = $(wildcard rust/src/*.rs) rust/Cargo.toml rust/Cargo.lock
RUN_CARGO = @test -n "$(CARGO)" || { echo "arcturus: cargo not found on PATH or ~/.rustup" >&2; exit 1; }; \
	PATH="$(dir $(CARGO)):$(PATH)" RUSTC="$(RUSTC)" $(CARGO)
ifneq ($(strip $(RUST)),)
override CXXFLAGS += -DARCTURUS_ENGINE_RUST
HOSTOUT  := $(HOSTOUT)-rust
RUST_LIB  = out/rust/release/libarcturus_core.a
HOSTLIBS += $(RUST_LIB)
IOS_RUST_TARGET = $(IOS_ARCH:arm64=aarch64)-apple-ios
IOS_RUST_LIB = out/rust/$(IOS_RUST_TARGET)/release/libarcturus_core.a
endif
# the SDK: DARWIN_SDK (as makedefs/build.sh takes it), or as darwin lays it out: theos, or on macOS xnu-deps/theos-mac
SDK       ?= $(abspath $(firstword $(wildcard $(DARWIN_SDK) $(THEOS)/sdks/iPhoneOS16.5.sdk $(DARWIN_TREE)/xnu-deps/theos-mac/sdks/iPhoneOS16.5.sdk $(HOME)/theos/sdks/iPhoneOS16.5.sdk)))
ifeq ($(shell uname),Darwin)
# (IOS_ARCH as on Linux: arm64e for iOS 26 and 27, whose processes load nothing else)
IOS_CXX   ?= xcrun clang++ -arch $(IOS_ARCH) -isysroot $(SDK) -miphoneos-version-min=16.0
IOS_AR    ?= ar rcs
# (render_test's darwin_bench_mark is a weak import a sampler may give: Apple's linker wants it named as left undefined,
# where Linux's takes a weak symbol that is not there as it is)
HOSTLIBS  += -Wl,-U,_darwin_bench_mark
else
# On Linux the cross compiler is darwin's wrapper around clang and the cctools linker (xnu-deps/host/bin, laid out by
# xnu-deps/setup.sh), and the archive must be in the form Apple's ld reads: with GNU ar's symbol table the probe failed
# to link against every symbol of the library.
IOS_CXX   ?= $(XNUDEPS)/host/bin/xnu-clang++ -arch $(IOS_ARCH) -isysroot $(SDK) -miphoneos-version-min=16.0
IOS_AR    ?= llvm-ar --format=darwin rcs
endif

CORE      = src/pm4.cpp src/gpu.cpp src/gpu_lists.cpp src/command.cpp src/compute.cpp src/texture.cpp src/layout.cpp src/pvrtc.cpp src/render.cpp src/render_pass.cpp src/render_gmem.cpp src/command_render.cpp src/command_copy.cpp src/rows.cpp src/pass_packets.cpp src/link.cpp src/compiler.cpp src/shader_cache.cpp src/metallib.cpp src/core_rs.cpp src/c_api.cpp \
	    src/compile_adreno.cpp src/cpu_compile.cpp src/cpu_exec.cpp src/cpu_texture.cpp src/cpu_device.cpp src/cpu_render.cpp
INTERNAL  = $(wildcard src/*.hpp)
HOST      = $(CORE) src/fake_gpu.cpp
TESTS     = $(wildcard validation/*_test.cpp) validation/main.cpp

# (what a build of the core for this machine takes, for a script that makes its own: runtime/validation/arcturus-plugin-test.sh)
sources:
	@echo $(HOST)

.PHONY: FORCE sources rust-test test tsan asan check compare compare-pvrtc compare-texels ios darwin clean sweep helper helper-test

out/rust/release/libarcturus_core.a: $(RUST_SOURCES)
	$(RUN_CARGO) build --locked --offline --release --manifest-path rust/Cargo.toml --target-dir out/rust
	@touch $@

# (arm64e has no core library built beforehand, and arm64 is built the same way: one road to the phone. rust-src brings
# what the library itself is made of in library/vendor, which stands in for crates.io)
out/rust/%-apple-ios/release/libarcturus_core.a: $(RUST_SOURCES)
	@vendor=$$("$(RUSTC)" --print sysroot)/lib/rustlib/src/rust/library/vendor; \
	test -d "$$vendor" || { echo "arcturus: RUST=1 for iOS needs a nightly Rust with the rust-src component ($$vendor is not there)" >&2; exit 1; }; \
	IPHONEOS_DEPLOYMENT_TARGET=16.0 PATH="$(dir $(CARGO)):$(PATH)" RUSTC="$(RUSTC)" $(CARGO) build --locked --offline --release \
		--manifest-path rust/Cargo.toml --target-dir out/rust --target $*-apple-ios -Zbuild-std=core \
		--config 'source.crates-io.replace-with="rust-src"' --config "source.rust-src.directory=\"$$vendor\""
	@touch $@

rust-test:
	$(RUN_CARGO) test --locked --offline --manifest-path rust/Cargo.toml --target-dir out/rust
	$(RUN_CARGO) clippy --locked --offline --all-targets --manifest-path rust/Cargo.toml --target-dir out/rust -- -D warnings

# (and the front end's archive: a test binary linked before the front end changed passed or failed for the old one)
$(HOSTOUT)/tests: $(HOST) $(INTERNAL) $(RUST_LIB) $(TESTS) $(wildcard include/arcturus-engine/*.hpp) $(wildcard validation/fixtures/*.hpp) validation/test.hpp runtime/ca_paths.c runtime/ca_paths.h \
		$(if $(strip $(MESA)),$(MESA_BUILD)/src/compiler/air/libair.a)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -pthread -o $@ $(HOST) $(TESTS) $(HOSTLIBS)

# the metallib sweep (tools/sweep.cpp): every function of the libraries given through the compiler, the refusals counted;
# `make sweep MESA=1` builds $(HOSTOUT)/sweep, then run it on the libraries where they lie (relinked when the front end's
# archive changes, as the tests are: a sweep of the old front end reports refusals the new one does not make)
$(HOSTOUT)/sweep: tools/sweep.cpp $(HOST) $(INTERNAL) $(RUST_LIB) $(wildcard include/arcturus-engine/*.hpp) \
		$(if $(strip $(MESA)),$(MESA_BUILD)/src/compiler/air/libair.a)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -pthread -o $@ tools/sweep.cpp $(HOST) $(HOSTLIBS)

sweep: $(HOSTOUT)/sweep

# (with the compiler in, compiler_test compiles every tools/kernels/*.ll against its fixture: their bitcode must be there)
test: $(HOSTOUT)/tests $(if $(strip $(MESA)),$(KERNEL_BC))
	$(HOSTOUT)/tests

# (what the processor draws held to what a real GPU draws: validation/metal/compare.mm)
$(HOSTOUT)/compare: validation/metal/compare.mm $(HOST) $(INTERNAL) $(RUST_LIB) $(wildcard include/arcturus-engine/*.hpp include/arcturus-engine/*.h) \
		$(if $(strip $(MESA)),$(MESA_BUILD)/src/compiler/air/libair.a)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -fobjc-arc -pthread -o $@ validation/metal/compare.mm $(HOST) $(HOSTLIBS) -framework Metal -framework Foundation

# (the PVRTC decoder held to this Mac's GPU, which reads the format: validation/metal/pvrtc.mm; no compiler is needed)
$(HOSTOUT)/pvrtc: validation/metal/pvrtc.mm validation/pvrtc_blocks.hpp $(HOST) $(INTERNAL) $(RUST_LIB)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -fobjc-arc -pthread -o $@ validation/metal/pvrtc.mm $(HOST) $(HOSTLIBS) -framework Metal -framework Foundation

compare-pvrtc: $(HOSTOUT)/pvrtc
	$(HOSTOUT)/pvrtc

# (the executor's texels held to this Mac's GPU, bit for bit: validation/metal/texels.mm; no compiler is needed)
$(HOSTOUT)/texels: validation/metal/texels.mm $(HOST) $(INTERNAL) $(RUST_LIB)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -fobjc-arc -pthread -o $@ validation/metal/texels.mm $(HOST) $(HOSTLIBS) -framework Metal -framework Foundation

compare-texels: $(HOSTOUT)/texels
	$(HOSTOUT)/texels

compare: $(HOSTOUT)/compare
	$(HOSTOUT)/compare

tsan:
	$(MAKE) test SAN=thread

asan:
	$(MAKE) test SAN=address

check: test
	RUST="$(strip $(RUST))" runtime/validation/arcturus-plugin-test.sh

# (the probe compiles in the fixtures as they are in the repository; a host build of Mesa is needed only to make them again)
ios: out/ios/libarcturus-engine.a out/ios/arcturus-engine-probe

darwin: ios

# with MESA=1 the compiler goes to the phone too, against the iOS build of Mesa's libraries (IOS_MESA_BUILD, tools/compiler.mk)
IOS_CXXFLAGS = -std=c++17 -O2 -Wall -Wextra -Werror
IOS_LIBS     =
ifneq ($(strip $(RUST)),)
IOS_CXXFLAGS += -DARCTURUS_ENGINE_RUST
endif
ifneq ($(strip $(MESA)),)
IOS_CXXFLAGS += -DARCTURUS_ENGINE_MESA $(ARCTURUS_ENGINE_IOS_MESA_CXXFLAGS)
IOS_LIBS     += $(ARCTURUS_ENGINE_IOS_MESA_LIBS)
# the compiled-stage cache's key (src/compiler.cpp: kCacheBuild): what the compiler is made of -- its source, the
# driver's headers and the Mesa archives linked in -- and not when it was built, so that a cache kept on the phone
# across boots (var_store) outlives a rebuild of the plug-in that changed nothing of the compiler
# (not the headers the compiler does not use: command.hpp, gpu.hpp, pm4.hpp, fake_gpu.hpp and metallib.hpp are the
# command buffers', the device's and the library reader's, and an edit of a pass's bookkeeping in command.hpp emptied
# the window server's cache as a compiler change would: 361 stages compiled again on the next boot)
IOS_CACHE_HEADERS := $(filter-out %/command.hpp %/gpu.hpp %/pm4.hpp %/fake_gpu.hpp %/metallib.hpp,$(wildcard include/arcturus-engine/*.hpp))
IOS_CACHE_BUILD := $(shell cat src/compiler.cpp src/shader_cache.cpp src/compile.hpp src/compile_adreno.cpp src/cpu_compile.cpp $(IOS_CACHE_HEADERS) $(wildcard $(filter %.a,$(ARCTURUS_ENGINE_IOS_MESA_LIBS))) 2>/dev/null \
	| (sha256sum 2>/dev/null || shasum -a 256) | cut -c1-24)
ifneq ($(strip $(IOS_CACHE_BUILD)),)
IOS_CXXFLAGS += -DARCTURUS_ENGINE_CACHE_BUILD='"$(IOS_CACHE_BUILD)"'
endif
endif

# (what the archive is made with: written when it changes, so that RUST=1 after a build without it is not that build again)
out/ios/options: FORCE
	@mkdir -p $(dir $@)
	@echo "IOS_ARCH=$(IOS_ARCH) MESA=$(strip $(MESA)) RUST=$(strip $(RUST))" | cmp -s - $@ || \
		echo "IOS_ARCH=$(IOS_ARCH) MESA=$(strip $(MESA)) RUST=$(strip $(RUST))" > $@
FORCE:

# (Rust's objects go into the same archive, so that whoever links the engine links one file as before)
out/ios/libarcturus-engine.a: out/ios/options $(IOS_RUST_LIB) $(CORE) src/fake_gpu.cpp src/iokit_transport.cpp $(INTERNAL) $(wildcard include/arcturus-engine/*.hpp)
	@mkdir -p out/ios/obj
	cd out/ios/obj && for f in $(CORE) src/fake_gpu.cpp src/iokit_transport.cpp; do \
		$(IOS_CXX) $(IOS_CXXFLAGS) -I../../../include -c ../../../$$f || exit 1; done
	rm -f $@ out/ios/obj/rust-*.o
ifneq ($(strip $(RUST)),)
	rm -rf out/ios/rust && mkdir -p out/ios/rust && cd out/ios/rust && $(firstword $(IOS_AR)) x ../../../$(IOS_RUST_LIB) && \
		for f in *.o; do mv "$$f" "../obj/rust-$$f" || exit 1; done
endif
	$(IOS_AR) $@ out/ios/obj/*.o

# (and the front end's archive, as the host tests: a probe linked before the front end changed tests the old one)
out/ios/arcturus-engine-probe: tools/probe.cpp out/ios/libarcturus-engine.a $(wildcard validation/fixtures/*.hpp) \
		$(if $(strip $(MESA)),$(IOS_MESA_BUILD)/src/compiler/air/libair.a)
	$(IOS_CXX) $(IOS_CXXFLAGS) -Iinclude -o $@ tools/probe.cpp out/ios/libarcturus-engine.a $(IOS_LIBS) \
		-framework IOKit -framework CoreFoundation -framework IOSurface

# render_test on the phone, the fake GPU as on the host: the same encoding timed on both processors
# (ARCTURUS_ENGINE_BENCH=N out/ios/arcturus-engine-tests the_cost_of_a_draw; darwin_bench_mark, the bracket a sampler may give
# the timed loop, left undefined: a weak import)
out/ios/arcturus-engine-tests: validation/main.cpp validation/render_test.cpp validation/test.hpp out/ios/libarcturus-engine.a $(wildcard validation/fixtures/*.hpp)
	$(IOS_CXX) $(IOS_CXXFLAGS) -Iinclude -Ivalidation -o $@ validation/main.cpp validation/render_test.cpp out/ios/libarcturus-engine.a $(IOS_LIBS) \
		-framework IOKit -framework CoreFoundation -framework IOSurface -Wl,-U,_darwin_bench_mark

# a kernel's bitcode as a header, for a probe that compiles it on the phone (our own kernels only: tools/kernels/*.ll)
ifneq ($(FIXTURES_WANTED),)
validation/fixtures/%_bc.hpp: out/host/kernels/%.bc tools/bc-header.py
	python3 -I tools/bc-header.py $< $* > $@
endif
bc-fixtures: $(wildcard validation/fixtures/*_bc.hpp)

helper:
	$(RUN_CARGO) build --manifest-path helper/Cargo.toml --release

helper-test:
	$(RUN_CARGO) test --manifest-path helper/Cargo.toml

clean:
	rm -rf out helper/target rust/target
