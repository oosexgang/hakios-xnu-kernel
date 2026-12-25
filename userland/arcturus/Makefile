# arcturus-engine: the Metal driver's core, and its tests.
#
#   make test            build and run the tests on this machine (macOS or Linux, any C++17 compiler), against the
#                        fake GPU (adreno/fake_gpu.hpp), which runs the command streams it is given
#   make tsan            the same under ThreadSanitizer (out/host-thread/)
#   make asan            the same under AddressSanitizer (out/host-address/)
#   make compare MESA=1  the processor's executor against this Mac's GPU: shaders, textures and pictures (macOS only;
#                        $(HOSTOUT)/compare --speed: how long a phone's full-screen layers take)
#   make compare-pvrtc   the PVRTC decoder against this Mac's GPU (Apple silicon)
#   make compare-texels  the executor's texel formats against this Mac's GPU, bit for bit (Apple silicon)
#   make check           the tests, then the Metal plug-in (metal/plugin/) on this Mac, over the fake GPU and over the
#                        processor (tests/plugin/arcturus-plugin-test.sh; macOS only)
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
override CXXFLAGS += -std=c++17 -Wall -Wextra -Werror -Iinclude -I.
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
# an unset one would turn into a silent empty set. As userland/arcturus/ of the kernel's tree, that tree, and XNUDEPS as its
# makedefs/env.sh sets it (source that first); anywhere else DARWIN_TREE= says where the tree is
DARWIN_TREE    ?= $(if $(wildcard ../../makedefs/env.sh),../..,../../workspace)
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
RUST_SOURCES = $(wildcard rust/src/*.rs rust/src/*/*.rs) rust/Cargo.toml rust/Cargo.lock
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

# The sources by what they are for: core/ is the same whoever does the work, compiler/ takes Apple's shaders in, and adreno/
# and cpu/ are the two that can do it. FakeGpu, a stand-in for the Adreno, is a test's; the transport to the kernel, iOS's.
CORE      = $(wildcard core/*.cpp compiler/*.cpp cpu/*.cpp vulkan/*.cpp) $(filter-out adreno/fake_gpu.cpp adreno/iokit_transport.cpp,$(wildcard adreno/*.cpp))
INTERNAL  = $(wildcard core/*.hpp compiler/*.hpp cpu/*.hpp adreno/*.hpp vulkan/*.hpp include/arcturus-engine/*.h)
HOST      = $(CORE) adreno/fake_gpu.cpp
# (what reads SPIR-V back, for the comparisons with a Mac's GPU too)
READ_BACK = tests/spirv/read_back.cpp
# The other side of vulkan/, which speaks to a Vulkan driver, and a driver to test it with (tests/vulkan/driver.hpp)
ifneq ($(and $(strip $(MESA)),$(strip $(RUST))),)
READ_BACK += $(wildcard vulkan/driver/*.cpp tests/vulkan/*.cpp)
ifeq ($(shell uname),Darwin)
HOSTLIBS  += -framework IOSurface -framework CoreFoundation   # (a surface to draw into: tests/vulkan_test.cpp)
endif
endif
TESTS     = $(wildcard tests/*_test.cpp) tests/main.cpp $(READ_BACK)

# (what a build of the core for this machine takes, for a script that makes its own: tests/plugin/arcturus-plugin-test.sh)
sources:
	@echo $(HOST)

# (and what one with the compiler in it adds: its flags, then its libraries)
.PHONY: mesa-flags
mesa-flags:
	@echo -DARCTURUS_ENGINE_MESA $(ARCTURUS_ENGINE_MESA_CXXFLAGS) $(ARCTURUS_ENGINE_MESA_LIBS)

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

# Each source into its own object, made again when it, a header it reads or the flags change (-MMD; $(HOSTOUT)/options).
# A .mm is Objective-C++ of the comparisons with a Mac's GPU.
objects  = $(patsubst %,$(HOSTOUT)/obj/%.o,$(1))
LINK      = $(CXX) $(CXXFLAGS) -pthread -o $@ $(filter %.o,$^) $(HOSTLIBS)
# (the front end's archive: a test binary linked before the front end changed passed or failed for the old one)
LIBRARIES = $(RUST_LIB) $(if $(strip $(MESA)),$(MESA_BUILD)/src/compiler/air/libair.a)

# (what a build was made with, written when it changes)
SAME = @mkdir -p $(dir $@); echo '$(subst ','\'',$(1))' | cmp -s - $@ || echo '$(subst ','\'',$(1))' > $@
$(HOSTOUT)/options: FORCE
	$(call SAME,$(CXX) $(CXXFLAGS))
$(HOSTOUT)/obj/%.cpp.o: %.cpp $(HOSTOUT)/options
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -MMD -MP -pthread -c -o $@ $<
$(HOSTOUT)/obj/%.mm.o: %.mm $(HOSTOUT)/options
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -MMD -MP -fobjc-arc -pthread -c -o $@ $<
-include $(wildcard $(HOSTOUT)/obj/*/*.d $(HOSTOUT)/obj/*/*/*.d)

$(HOSTOUT)/tests: $(call objects,$(HOST) $(TESTS)) $(LIBRARIES)
	$(LINK)
# the metallib sweep (tools/sweep.cpp): every function of the libraries given through the compiler, the refusals counted;
# `make sweep MESA=1` builds $(HOSTOUT)/sweep, then run it on the libraries where they lie (relinked when the front end's
# archive changes, as the tests are: a sweep of the old front end reports refusals the new one does not make)
$(HOSTOUT)/sweep: $(call objects,tools/sweep.cpp $(HOST)) $(LIBRARIES)
	$(LINK)

sweep: $(HOSTOUT)/sweep

# (with the compiler in, compiler_test compiles every tests/shaders/*.ll against its fixture: their bitcode must be there)
test: $(HOSTOUT)/tests $(if $(strip $(MESA)),$(KERNEL_BC))
	$(HOSTOUT)/tests

# (what the processor draws held to what a real GPU draws: tests/metal/compare.mm)
$(HOSTOUT)/compare: $(call objects,tests/metal/compare.mm $(READ_BACK) $(HOST)) $(LIBRARIES)
	$(LINK) -framework Metal -framework Foundation

# (the PVRTC decoder held to this Mac's GPU, which reads the format: tests/metal/pvrtc.mm; no compiler is needed)
$(HOSTOUT)/pvrtc: $(call objects,tests/metal/pvrtc.mm $(HOST)) $(LIBRARIES)
	$(LINK) -framework Metal -framework Foundation

compare-pvrtc: $(HOSTOUT)/pvrtc
	$(HOSTOUT)/pvrtc

# (the executor's texels held to this Mac's GPU, bit for bit: tests/metal/texels.mm; no compiler is needed)
$(HOSTOUT)/texels: $(call objects,tests/metal/texels.mm $(HOST)) $(LIBRARIES)
	$(LINK) -framework Metal -framework Foundation

compare-texels: $(HOSTOUT)/texels
	$(HOSTOUT)/texels

# (with the parts in Rust a second time, every shader by way of SPIR-V, and a third, everything by way of Vulkan)
compare: $(HOSTOUT)/compare
	$(HOSTOUT)/compare
	$(if $(strip $(RUST)),ARCTURUS_ENGINE_THROUGH_SPIRV=1 $(HOSTOUT)/compare)
	$(if $(strip $(RUST)),ARCTURUS_ENGINE_THROUGH_VULKAN=1 $(HOSTOUT)/compare)

tsan:
	$(MAKE) test SAN=thread

asan:
	$(MAKE) test SAN=address

check: test
	RUST="$(strip $(RUST))" MESA="$(strip $(MESA))" tests/plugin/arcturus-plugin-test.sh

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
# the compiled-stage cache's key (compiler/compiler.cpp: kCacheBuild): what the compiler is made of -- its source, the
# driver's headers and the Mesa archives linked in -- and not when it was built, so that a cache kept on the phone
# across boots (var_store) outlives a rebuild of the plug-in that changed nothing of the compiler
# (only the headers the compiler uses: with command.hpp, the command buffers', among them, an edit of a pass's bookkeeping
# emptied the window server's cache as a compiler change would: 361 stages compiled again on the next boot)
IOS_CACHE_HEADERS := adreno/a6xx.hpp compiler/compiler.hpp core/compute.hpp cpu/cpu.hpp core/kernel.hpp core/render.hpp core/target.hpp core/texture.hpp
IOS_CACHE_BUILD := $(shell cat compiler/compiler.cpp compiler/shader_cache.cpp compiler/compile.hpp adreno/compile.cpp cpu/compile.cpp $(IOS_CACHE_HEADERS) $(wildcard $(filter %.a,$(ARCTURUS_ENGINE_IOS_MESA_LIBS))) 2>/dev/null \
	| (sha256sum 2>/dev/null || shasum -a 256) | cut -c1-24)
endif

# (what the archive is made with: written when it changes, so that RUST=1 after a build without it is not that build again;
# of the key, only the file that has it in it is made again)
out/ios/options: FORCE
	$(call SAME,$(IOS_CXX) $(IOS_CXXFLAGS) RUST=$(strip $(RUST)))
out/ios/key: FORCE
	$(call SAME,$(IOS_CACHE_BUILD))
FORCE:

# An object a source, named by its whole path: cpu/render.cpp and adreno/render.cpp would be one member of the archive.
IOS_SOURCES = $(CORE) adreno/fake_gpu.cpp adreno/iokit_transport.cpp
ios_object = out/ios/obj/$(subst /,-,$(1)).o
define ios_rule
$(call ios_object,$(1)): $(1) out/ios/options $(if $(filter compiler/compiler.cpp,$(1)),out/ios/key)
	@mkdir -p out/ios/obj
	$$(IOS_CXX) $$(IOS_CXXFLAGS) $(if $(filter compiler/compiler.cpp,$(1)),$$(if $$(strip $$(IOS_CACHE_BUILD)),-DARCTURUS_ENGINE_CACHE_BUILD='"$$(IOS_CACHE_BUILD)"')) \
		-Iinclude -I. -MMD -MP -c -o $$@ $(1)
endef
$(foreach f,$(IOS_SOURCES),$(eval $(call ios_rule,$(f))))
-include $(wildcard out/ios/obj/*.d)

# (Rust's own archive goes into this one whole, so that whoever links the engine links one file as before)
out/ios/libarcturus-engine.a: $(foreach f,$(IOS_SOURCES),$(call ios_object,$(f))) $(IOS_RUST_LIB)
	@mkdir -p $(dir $@)
ifneq ($(strip $(RUST)),)
	python3 -I tools/archive.py $@.objects $(IOS_RUST_LIB)
endif
	$(IOS_AR) $@.new $(filter %.o,$^) $(if $(strip $(RUST)),$$(cat $@.objects/list))
	mv $@.new $@

# (and the front end's archive, as the host tests: a probe linked before the front end changed tests the old one)
out/ios/arcturus-engine-probe: tools/probe.cpp out/ios/libarcturus-engine.a $(wildcard tests/fixtures/*.hpp) \
		$(if $(strip $(MESA)),$(IOS_MESA_BUILD)/src/compiler/air/libair.a)
	$(IOS_CXX) $(IOS_CXXFLAGS) -Iinclude -I. -o $@ tools/probe.cpp out/ios/libarcturus-engine.a $(IOS_LIBS) \
		-framework IOKit -framework CoreFoundation -framework IOSurface

# render_test on the phone, the fake GPU as on the host: the same encoding timed on both processors
# (ARCTURUS_ENGINE_BENCH=N out/ios/arcturus-engine-tests the_cost_of_a_draw; darwin_bench_mark, the bracket a sampler may give
# the timed loop, left undefined: a weak import)
out/ios/arcturus-engine-tests: tests/main.cpp tests/render_test.cpp tests/test.hpp out/ios/libarcturus-engine.a $(wildcard tests/fixtures/*.hpp)
	$(IOS_CXX) $(IOS_CXXFLAGS) -Iinclude -I. -Itests -o $@ tests/main.cpp tests/render_test.cpp out/ios/libarcturus-engine.a $(IOS_LIBS) \
		-framework IOKit -framework CoreFoundation -framework IOSurface -Wl,-U,_darwin_bench_mark

# a kernel's bitcode as a header, for a probe that compiles it on the phone (our own kernels only: tests/shaders/*.ll)
ifneq ($(FIXTURES_WANTED),)
tests/fixtures/%_bc.hpp: out/host/kernels/%.bc tools/bc-header.py
	python3 -I tools/bc-header.py $< $* > $@
endif
bc-fixtures: $(wildcard tests/fixtures/*_bc.hpp)

helper:
	$(RUN_CARGO) build --manifest-path helper/Cargo.toml --release

helper-test:
	$(RUN_CARGO) test --manifest-path helper/Cargo.toml

clean:
	rm -rf out helper/target rust/target
