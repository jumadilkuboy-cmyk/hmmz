#!/bin/sh
# NDK: export NDK=/path/ndk (atau set CC langsung ke aarch64-linux-android26-clang)
set -e
CC=${CC:-${NDK:+$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/}aarch64-linux-android26-clang}
$CC -O3 -flto -fvisibility=hidden -ffunction-sections -fdata-sections \
  -shared -fPIC -Wall -Wextra \
  -Wl,--strip-all -Wl,--gc-sections -Wl,-z,max-page-size=16384 \
  chunksched.c -o libchunksched.so -llog -ldl
ls -l libchunksched.so
