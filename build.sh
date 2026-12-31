#!/bin/sh
set -e

CC=${CC:-${NDK:+$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/}aarch64-linux-android26-clang}
CXX=${CXX:-${NDK:+$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/}aarch64-linux-android26-clang++}

# Kompilasi bagian C (ChunkSched core)
$CC -O3 -DNDEBUG -flto -fvisibility=hidden -ffunction-sections -fdata-sections \
  -fPIC -Wall -Wextra -c chunksched.c -o chunksched.o

# Kompilasi bagian C++ (ImGui + Overlay UI)
$CXX -std=c++17 -O3 -DNDEBUG -flto -fvisibility=hidden -ffunction-sections -fdata-sections \
  -fPIC -DIMGUI_IMPL_OPENGL_ES3 \
  -I. -Iimgui -Iimgui/backends -Idobby/include \
  -c overlay.cpp \
  imgui/imgui.cpp \
  imgui/imgui_draw.cpp \
  imgui/imgui_tables.cpp \
  imgui/imgui_widgets.cpp \
  imgui/backends/imgui_impl_opengl3.cpp \
  imgui/backends/imgui_impl_android.cpp

# Gabungkan menjadi libchunksched.so
# -z,defs: simbol yang hilang gagal di sini, bukan saat game memuat .so
$CXX -O3 -flto -shared -static-libstdc++ -Wl,--strip-all -Wl,--gc-sections \
  -Wl,--exclude-libs,ALL -Wl,-z,defs -Wl,-z,max-page-size=16384 \
  *.o dobby/lib/arm64-v8a/libdobby.a \
  -o libchunksched.so -llog -ldl -lEGL -lGLESv3 -landroid

ls -lh libchunksched.so
