# OpenGL on the GPU: Mesa's zink (GL on Vulkan) built for Windows x64, reaching Mesa's KosmicKrisp Vulkan
# driver (Vulkan on Metal 4, macOS 26+) through Wine's winevulkan. KosmicKrisp has geometry shaders, so no
# shader emulation is needed. It is built as an x86_64 dylib because Wine runs under Rosetta; kk_shim.c makes
# it loadable under the libMoltenVK.dylib name Wine 11 looks for. The launcher selects it with
# DYLD_LIBRARY_PATH, so the stock MoltenVK in Wine's lib/ stays in place for everything else.
#
# No Mesa release has KosmicKrisp geometry shaders yet (main since 2026-10-29), so this pins a main commit.
# kk-residency.patch: KosmicKrisp kept one residency set per swapchain on its single Metal 4 queue, and Metal
# aborts past 32; Bambu Scan's Qt UI has more GL windows than that. The patch makes each layer resident only
# for the commit that presents to it.
# Outputs: build/mesa/ (opengl32.dll + libgallium_wgl.dll, only ever placed next to Bambu Scan.exe) and
# build/vulkan/ (libMoltenVK.dylib shim + libvulkan_kosmickrisp.dylib). Neither is under build/x86_64-*,
# so build_all.sh does not copy them into Wine's builtin DLLs.
# Needs: x86_64-w64-mingw32-gcc, uv, bison >= 3, and for the arm64 build-time compilers (mesa_clc, kk_clc):
#   brew install llvm spirv-llvm-translator libclc spirv-tools pkgconf

MESA_COMMIT := 674c54fd70e3c9b969075da767601254f826a447
MESA_SHA256 := 9ca2dfb7c4d74c802eb2e6bd0a26f180352aa967f832dce5c1dccb4396cecdb1
TARBALL     := build/mesa-$(MESA_COMMIT).tar.gz
SRC         := build/mesa-$(MESA_COMMIT)
VENV        := build/venv
BREW        ?= $(firstword $(wildcard /opt/homebrew /usr/local))
BISON_DIR   ?= $(BREW)/opt/bison/bin
TOOLS_PATH  := $(CURDIR)/$(VENV)/bin:$(BISON_DIR):$(PATH)
HOST_PATH   := $(BREW)/opt/llvm/bin:$(BREW)/bin:$(TOOLS_PATH)
CLC_DIR     := $(CURDIR)/build/tools/src
CLC_PATH    := $(CLC_DIR)/compiler/clc:$(CLC_DIR)/compiler/spirv:$(CLC_DIR)/kosmickrisp/clc:$(TOOLS_PATH)
CLC_TOOLS   := src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2 src/kosmickrisp/clc/kk_clc
KK_DYLIB    := build/kk/src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib

COMMON_OPTS := --buildtype=release -Db_ndebug=true -Dgles1=disabled -Dgles2=disabled -Degl=disabled \
	-Dglx=disabled -Dzstd=disabled -Dbuild-tests=false -Dvideo-codecs= -Dperfetto=false -Dhtml-docs=disabled
KK_OPTS     := $(COMMON_OPTS) -Dplatforms=macos -Dvulkan-drivers=kosmickrisp -Dgallium-drivers= -Dopengl=false \
	-Dllvm=disabled -Dmesa-clc=system -Dprecomp-compiler=system -Dspirv-tools=disabled -Dexpat=disabled \
	-Dxmlconfig=disabled
ZINK_OPTS   := $(COMMON_OPTS) -Dplatforms=windows -Dgallium-drivers=zink -Dvulkan-drivers= -Dllvm=disabled \
	-Dopengl=true -Dzlib=disabled -Dexpat=disabled -Dxmlconfig=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
	-Dtools= -Dmicrosoft-clc=disabled -Dspirv-tools=disabled -Dgallium-rusticl=false -Dgallium-va=disabled \
	-Dgallium-mediafoundation=disabled -Dmesa-clc=system -Dprecomp-compiler=system

.PHONY: all clean

all: build/mesa/libgallium_wgl.dll build/vulkan/libMoltenVK.dylib

$(TARBALL):
	mkdir -p build
	curl -sSfL -o $@.tmp https://gitlab.freedesktop.org/mesa/mesa/-/archive/$(MESA_COMMIT)/mesa-$(MESA_COMMIT).tar.gz
	echo "$(MESA_SHA256)  $@.tmp" | shasum -a 256 -c -
	mv $@.tmp $@

$(SRC)/.extracted: $(TARBALL) kk-residency.patch shaderimage-unsized.patch win32-swapchain-extent.patch
	rm -rf $(SRC)
	tar xzf $(TARBALL) -C build
	patch -d $(SRC) -p1 --quiet < kk-residency.patch
	patch -d $(SRC) -p1 --quiet < shaderimage-unsized.patch
	patch -d $(SRC) -p1 --quiet < win32-swapchain-extent.patch
	touch $@

$(VENV)/bin/meson:
	uv venv -q --python 3.12 $(VENV)
	uv pip install -q --python $(VENV)/bin/python meson ninja mako pyyaml packaging

# arm64 host compilers for Mesa's precompiled OpenCL kernels (need LLVM); the shipped builds use them as "system"
build/tools/.built: $(SRC)/.extracted | $(VENV)/bin/meson
	@test -x $(BREW)/opt/llvm/bin/llvm-config || { echo "mesa-kk: brew install llvm spirv-llvm-translator libclc spirv-tools pkgconf" >&2; exit 1; }
	rm -rf build/tools
	PATH="$(HOST_PATH)" PKG_CONFIG_PATH="$(BREW)/lib/pkgconfig" \
	  meson setup build/tools $(SRC) $(COMMON_OPTS) -Dplatforms= -Dvulkan-drivers=kosmickrisp -Dgallium-drivers= \
	  -Dopengl=false -Dmesa-clc=enabled -Dprecomp-compiler=enabled
	PATH="$(HOST_PATH)" ninja -C build/tools $(CLC_TOOLS)
	touch $@

$(KK_DYLIB): build/tools/.built $(SRC)/.extracted x86_64-darwin.cross
	rm -rf build/kk
	PATH="$(CLC_PATH)" meson setup build/kk $(SRC) --cross-file $(CURDIR)/x86_64-darwin.cross $(KK_OPTS)
	PATH="$(CLC_PATH)" ninja -C build/kk src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib

build/vulkan/libMoltenVK.dylib: $(KK_DYLIB) kk_shim.c
	mkdir -p build/vulkan
	cp $(KK_DYLIB) build/vulkan/
	install_name_tool -id @rpath/libvulkan_kosmickrisp.dylib build/vulkan/libvulkan_kosmickrisp.dylib
	clang -arch x86_64 -mmacosx-version-min=26.0 -dynamiclib -O2 -Wall kk_shim.c -o $@ \
	  -install_name @rpath/libMoltenVK.dylib -Lbuild/vulkan -lvulkan_kosmickrisp -Wl,-rpath,@loader_path

build/mesa/libgallium_wgl.dll: build/tools/.built mingw64.cross
	rm -rf build/zink
	PATH="$(CLC_PATH)" meson setup build/zink $(SRC) --cross-file $(CURDIR)/mingw64.cross $(ZINK_OPTS)
	PATH="$(CLC_PATH)" ninja -C build/zink
	mkdir -p build/mesa
	cp build/zink/src/gallium/targets/wgl/libgallium_wgl.dll build/zink/src/gallium/targets/libgl-gdi/opengl32.dll build/mesa/

clean:
	rm -rf build
