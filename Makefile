.DEFAULT_GOAL := all
CXX ?= c++
PREFIX ?= /opt/homebrew
ICU_PREFIX ?= $(PREFIX)/opt/icu4c
CPPFLAGS += -isystem $(ICU_PREFIX)/include
CPPFLAGS += -isystem third_party/mcl/include
CPPFLAGS += -Iinclude -Ithird_party -isystem $(PREFIX)/include
CXXFLAGS ?= -O2 -g
CXXFLAGS += -std=c++20 -Wall -Wextra -Wpedantic
LDFLAGS += -L$(PREFIX)/lib -Wl,-rpath,$(PREFIX)/lib
LDFLAGS += -L$(ICU_PREFIX)/lib -Wl,-rpath,$(ICU_PREFIX)/lib
LDLIBS += -licuuc -lgmpxx -lgmp -lssl -lcrypto -lrocksdb -pthread
SOURCES := $(wildcard src/*.cpp)
LIBSOURCES := $(filter-out src/main.cpp,$(SOURCES))
OBJECTS := $(patsubst src/%.cpp,build/%.o,$(LIBSOURCES))
MCL_ARCHIVE := build-mcl/lib/libmcl.a
OBJECTS += $(MCL_ARCHIVE)
CKZG_ARCHIVE := build-ckzg/libnano_ckzg.a
BLST_ARCHIVE := build-ckzg/libnano_blst.a
CPPFLAGS += -Ithird_party/ckzg/src -Ithird_party/ckzg/blst/bindings -Ibuild-ckzg/include
OBJECTS += $(CKZG_ARCHIVE) $(BLST_ARCHIVE)
$(CKZG_ARCHIVE): third_party/ckzg/CMakeLists.txt third_party/ckzg/src/trusted_setup.txt
	$(CMAKE) -S third_party/ckzg -B build-ckzg -DCMAKE_BUILD_TYPE=Release
	$(CMAKE) --build build-ckzg --target nano_ckzg -j 4
$(BLST_ARCHIVE): $(CKZG_ARCHIVE)
	test -f $@
build/kzg.o: $(CKZG_ARCHIVE)
SECP_ARCHIVE := build-secp256k1/lib/libsecp256k1.a
CPPFLAGS += -Ithird_party/secp256k1/include
OBJECTS += $(SECP_ARCHIVE)
$(SECP_ARCHIVE): third_party/secp256k1/CMakeLists.txt $(wildcard third_party/secp256k1/src/*.h) third_party/secp256k1/src/secp256k1.c
	$(CMAKE) -S third_party/secp256k1 -B build-secp256k1 -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DSECP256K1_ENABLE_MODULE_RECOVERY=ON -DSECP256K1_BUILD_TESTS=OFF -DSECP256K1_BUILD_EXHAUSTIVE_TESTS=OFF -DSECP256K1_BUILD_BENCHMARK=OFF -DSECP256K1_BUILD_CTIME_TESTS=OFF -DSECP256K1_INSTALL=OFF
	$(CMAKE) --build build-secp256k1 --target secp256k1 -j 4
CMAKE ?= cmake
$(MCL_ARCHIVE):
	$(CMAKE) -S third_party/mcl -B build-mcl -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_NO_PACKAGE_REGISTRY=ON -DMCL_BUILD_TESTING=OFF -DMCL_BUILD_SAMPLE=OFF
	$(CMAKE) --build build-mcl --target mcl_st -j 4
.PHONY: all clean
all: build/nano
build:
	mkdir -p build
build/%.o: src/%.cpp | build
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c $< -o $@
build/nano: src/main.cpp $(OBJECTS)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $^ $(LDFLAGS) $(LDLIBS) -o $@
clean:
	rm -rf build
-include $(filter %.d,$(OBJECTS:.o=.d))
# ---- C++ lint (clang-format / clang-tidy); third_party/ is never touched ----
CLANG_FORMAT ?= $(shell command -v clang-format 2>/dev/null || echo /opt/homebrew/opt/llvm/bin/clang-format)
CLANG_TIDY ?= $(shell command -v clang-tidy 2>/dev/null || echo /opt/homebrew/opt/llvm/bin/clang-tidy)
LINT_FILES := $(shell find src include network -type f \( -name '*.cpp' -o -name '*.hpp' -o -name '*.h' \))
# nano-p2p (network/) needs the libp2p tree, so clang-tidy covers the node sources only.
TIDY_FILES ?= $(SOURCES) $(wildcard src/maintenance/*.cpp)
TIDY_JOBS ?= 8
.PHONY: format format-check tidy lint
format:
	$(CLANG_FORMAT) -i $(LINT_FILES)
format-check:
	$(CLANG_FORMAT) --dry-run -Werror $(LINT_FILES)
tidy: $(SECP_ARCHIVE) $(CKZG_ARCHIVE) $(MCL_ARCHIVE)
	printf '%s\n' $(TIDY_FILES) | xargs -P $(TIDY_JOBS) -I{} $(CLANG_TIDY) --quiet {} -- $(CPPFLAGS) -std=c++20
lint: format-check tidy
