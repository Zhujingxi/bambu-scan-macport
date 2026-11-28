# OpenGL on the GPU: Mesa's zink (GL on Vulkan) built for Windows x64, reaching MoltenVK through Wine.
# mesa-zink.patch makes zink's MoltenVK workarounds runtime checks (upstream only compiles them into
# native macOS builds) and adds gs_emul.c, which runs SceneRenderer's geometry shaders as tessellation
# shaders because Metal has no geometry stage.
#
# Output goes to build/mesa/ (not build/x86_64-windows/): build_all.sh copies that directory into Wine's
# builtin DLLs, and this opengl32.dll must only ever sit next to Bambu Scan.exe.
# Needs: x86_64-w64-mingw32-gcc, uv (for Python >= 3.10 with meson/ninja/mako), bison >= 3 (Homebrew).

MESA_VER    := 26.3.1
MESA_SHA256 := 4e4e438eac7b840a9383988cbb7c08dad8041da544b9319fc26d319fa7348961
TARBALL     := build/mesa-$(MESA_VER).tar.xz
SRC         := build/mesa-$(MESA_VER)
BUILD       := build/meson
OUT         := build/mesa
VENV        := build/venv
BISON_DIR   ?= $(firstword $(wildcard /opt/homebrew/opt/bison/bin /usr/local/opt/bison/bin))
TOOLS_PATH  := $(CURDIR)/$(VENV)/bin:$(BISON_DIR):$(PATH)

MESON_OPTS := --cross-file $(CURDIR)/mingw64.cross --buildtype=release -Db_ndebug=true \
	-Dplatforms=windows -Dgallium-drivers=zink -Dvulkan-drivers= -Dllvm=disabled -Dopengl=true \
	-Dgles1=disabled -Dgles2=disabled -Degl=disabled -Dglx=disabled -Dzlib=disabled -Dzstd=disabled \
	-Dexpat=disabled -Dxmlconfig=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dbuild-tests=false \
	-Dtools= -Dmicrosoft-clc=disabled -Dspirv-tools=disabled -Dgallium-rusticl=false -Dgallium-va=disabled \
	-Dgallium-mediafoundation=disabled -Dvideo-codecs= -Dperfetto=false -Dhtml-docs=disabled

.PHONY: all clean

all: $(OUT)/libgallium_wgl.dll

$(TARBALL):
	mkdir -p build
	curl -sSfL -o $@.tmp https://archive.mesa3d.org/mesa-$(MESA_VER).tar.xz
	echo "$(MESA_SHA256)  $@.tmp" | shasum -a 256 -c -
	mv $@.tmp $@

$(VENV)/bin/meson:
	uv venv -q --python 3.12 $(VENV)
	uv pip install -q --python $(VENV)/bin/python meson ninja mako pyyaml packaging

$(SRC)/.patched: $(TARBALL) mesa-zink.patch
	rm -rf $(SRC)
	tar xf $(TARBALL) -C build
	patch -d $(SRC) -p1 --quiet < mesa-zink.patch
	cp gs_emul.c $(SRC)/src/mesa/main/gs_emul.c
	touch $@

$(BUILD)/build.ninja: $(SRC)/.patched mingw64.cross | $(VENV)/bin/meson
	rm -rf $(BUILD)
	PATH="$(TOOLS_PATH)" meson setup $(BUILD) $(SRC) $(MESON_OPTS)

$(OUT)/libgallium_wgl.dll: $(BUILD)/build.ninja gs_emul.c
	cp gs_emul.c $(SRC)/src/mesa/main/gs_emul.c
	PATH="$(TOOLS_PATH)" ninja -C $(BUILD)
	mkdir -p $(OUT)
	cp $(BUILD)/src/gallium/targets/wgl/libgallium_wgl.dll $(BUILD)/src/gallium/targets/libgl-gdi/opengl32.dll $(OUT)/

clean:
	rm -rf build
