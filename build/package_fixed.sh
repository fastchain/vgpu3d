#!/bin/bash
# Stage a fixed package from the 1.0.26340.12530 release: unchanged components come from the release zip,
# rebuilt ones (kernel driver, Venus ICDs, D3D drivers, vkd3d-proton, install script) from this tree.  Then build the installer.
#   build/package_fixed.sh <release vgpu3d-m1.zip>
set -euo pipefail
R=/workspace/driver; Z=$1; P=$R/out/package-kmd3d/vgpu3d
bash $R/build/build_kmd3d.sh release $R/src/kmd3d | tail -1
VGPU_RELEASE=1 bash $R/build/build_triton_venus.sh 64 | tail -1
VGPU_RELEASE=1 bash $R/build/build_triton_venus.sh 32 | tail -1
bash $R/build/build_umd.sh 64 | grep -E 'vgpu_d3d11.dll$'
bash $R/build/build_umd.sh 32 | grep -E 'vgpu_d3d11_32.dll$'
bash $R/build/build_vkd3d.sh | grep -E 'd3d12core.dll$'
bash $R/build/build_vkd3d.sh 32 | grep -E 'd3d12core.dll$'
rm -rf $R/out/package-kmd3d; mkdir -p $R/out/package-kmd3d
( cd $R/out/package-kmd3d && unzip -q "$Z" )
cp $R/out/kmd3d/viogpu3d.sys $R/out/kmd3d/viogpu3d.pdb $P/
cp $R/out/triton-venus-rel/vulkan_virtio.dll $P/
cp $R/out/triton-venus32-rel/vulkan_virtio32.dll $P/
cp $R/out/umd3d/vgpu_d3d11.dll $R/out/umd3d/vgpu_d3d11_32.dll $P/
cp $R/out/vkd3d/vkd3d_d3d12core.dll $R/out/vkd3d32/vkd3d32_d3d12core.dll $P/
# host probe for install.ps1 (video memory, Intel-host PAT check)
x86_64-w64-mingw32-gcc-posix -O2 -I${VKINC:?set VKINC to a directory holding the vulkan/ headers} -o $R/out/vgpuvram.exe $R/src/umd/vgpuvram/vgpuvram.c ${VKLIB:?set VKLIB to a 64-bit libvulkan-1.dll.a}
cp $R/out/vgpuvram.exe $P/tools/vgpuvram.exe
cp $R/tools/windows/install.ps1 $P/install.ps1
sed -i "s/'vgpu.sys'/'viogpu3d.sys'/; s/'vgpu.inf'/'vgpu3d.inf'/; s/'vgpu.cat'/'vgpu3d.cat'/" $P/install.ps1
sed -i "s#^DriverVer=.*#DriverVer=$(date -u -d yesterday +%m/%d/%Y),1.0.$(date -u +%y%j).$(/workspace/vgpu3d-test/bin/ver.sh)\r#" $P/vgpu3d.inf
grep -a '^DriverVer' $P/vgpu3d.inf
( cd $R/out/package-kmd3d && rm -f ../vgpu3d-m1-fixed.zip && 7z a -tzip -bso0 -bsp0 ../vgpu3d-m1-fixed.zip vgpu3d )
bash $R/build/build_installer.sh | tail -1
