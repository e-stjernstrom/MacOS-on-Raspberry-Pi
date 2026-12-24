#!/usr/bin/env bash
# build-v3dv.sh DIR: the Raspberry Pi 5's Vulkan driver for the applications' Metal. DIR/mesa is a Mesa checkout at fea34854 with
# mesa-v3dv-metal.patch and mesa-v3d-compiler-speed.patch applied. Arm64 Linux with clang 19, llvm-strip-19, meson and ninja. Result: DIR/out/libvulkan_broadcom.so
set -e; cd "${1:?folder}"; mkdir -p out
[ -f build-vk/build.ninja ] || CC=clang CXX=clang++ meson setup build-vk mesa -Dbuildtype=release -Db_ndebug=true -Dc_args=-mcpu=cortex-a76 -Dcpp_args=-mcpu=cortex-a76 -Dgallium-drivers= -Dvulkan-drivers=broadcom -Dplatforms= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=disabled -Dvideo-codecs= -Dzstd=disabled -Dexpat=disabled -Dvalgrind=disabled -Dlibunwind=disabled > setup-vk.log 2>&1 || { tail -30 setup-vk.log; exit 1; }
ninja -j6 -C build-vk src/broadcom/vulkan/libvulkan_broadcom.so > ninja-vk.log 2>&1 || { grep -A12 -m4 -E "FAILED|error:" ninja-vk.log; exit 1; }
llvm-strip-19 --strip-debug -o out/libvulkan_broadcom.so build-vk/src/broadcom/vulkan/libvulkan_broadcom.so; echo VK-OK
