#!/bin/sh
# Build Intel's Vulkan driver (ANV) with tools/host/mesa-anv-vgpu-export.patch for a vgpu3d host:
# a private libvulkan_intel.so + ICD manifest that only QEMU's Venus render server loads.  Nothing is
# installed system-wide; the host's own Mesa stays as it is.  See docs/SETUP.md, "Intel hosts".
#
#   tools/host/build-anv.sh <mesa-X.Y.Z.tar.xz> <output dir>
#
# Use the Mesa version the host runs (pacman -Q mesa / apt policy libgl1-mesa-dri).  Needs meson, ninja,
# python3-mako, python3-yaml, bison, flex, glslang, libdrm, zlib, zstd, expat, libudev and the LLVM/clang,
# SPIRV-LLVM-Translator and libclc development packages (the driver itself does not link LLVM).
set -eu
T=$(readlink -f "$1"); O=$(readlink -f "$2"); H=$(dirname "$(readlink -f "$0")")
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
tar xf "$T" -C "$W"
S=$(echo "$W"/mesa-*)
patch -d "$S" -p1 < "$H/mesa-anv-vgpu-export.patch"
meson setup "$W/build" "$S" --buildtype=release -Dvulkan-drivers=intel -Dgallium-drivers= -Dplatforms= \
  -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dgles1=disabled -Dgles2=disabled -Dopengl=false \
  -Dllvm=enabled -Dintel-rt=enabled -Dvideo-codecs= -Dtools= -Dbuild-tests=false >/dev/null
ninja -C "$W/build" src/intel/vulkan/libvulkan_intel.so
mkdir -p "$O"
strip -o "$O/libvulkan_intel_vgpu.so" "$W/build/src/intel/vulkan/libvulkan_intel.so"
V=$(sed -n 's/.*"api_version": *"\([^"]*\)".*/\1/p' "$W/build/src/intel/vulkan/intel_icd.x86_64.json" 2>/dev/null | head -1)
printf '{\n    "ICD": {\n        "api_version": "%s",\n        "library_path": "%s/libvulkan_intel_vgpu.so"\n    },\n    "file_format_version": "1.0.1"\n}\n' \
  "${V:-1.4.0}" "$O" > "$O/intel_icd_vgpu.json"
echo "built $O/libvulkan_intel_vgpu.so; in the domain XML set"
echo "  <qemu:env name='VK_DRIVER_FILES' value='$O/intel_icd_vgpu.json'/>"
echo "  <qemu:env name='ANV_VGPU_EXPORT' value='mocs,pat'/>"
