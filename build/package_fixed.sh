#!/bin/bash
# Stage a fixed package from the 1.0.26340.12530 release: unchanged components come from the release zip,
# rebuilt ones (kernel driver, Venus ICDs, install script) from this tree.  Then build the installer.
#   build/package_fixed.sh <release vgpu3d-m1.zip>
set -euo pipefail
R=/workspace/driver; Z=$1; P=$R/out/package-kmd3d/vgpu3d
bash $R/build/build_kmd3d.sh release $R/src/kmd3d | tail -1
VGPU_RELEASE=1 bash $R/build/build_triton_venus.sh 64 | tail -1
VGPU_RELEASE=1 bash $R/build/build_triton_venus.sh 32 | tail -1
rm -rf $R/out/package-kmd3d; mkdir -p $R/out/package-kmd3d
( cd $R/out/package-kmd3d && unzip -q "$Z" )
cp $R/out/kmd3d/viogpu3d.sys $R/out/kmd3d/viogpu3d.pdb $P/
cp $R/out/triton-venus-rel/vulkan_virtio.dll $P/
cp $R/out/triton-venus32-rel/vulkan_virtio32.dll $P/
cp $R/tools/windows/install.ps1 $P/install.ps1
sed -i "s/'vgpu.sys'/'viogpu3d.sys'/; s/'vgpu.inf'/'vgpu3d.inf'/; s/'vgpu.cat'/'vgpu3d.cat'/" $P/install.ps1
sed -i "s#^DriverVer=.*#DriverVer=$(date -u -d yesterday +%m/%d/%Y),1.0.$(date -u +%y%j).$(( $(date -u +%s) % 86400 / 2 ))\r#" $P/vgpu3d.inf
grep -a '^DriverVer' $P/vgpu3d.inf
( cd $R/out/package-kmd3d && rm -f ../vgpu3d-m1-fixed.zip && 7z a -tzip -bso0 -bsp0 ../vgpu3d-m1-fixed.zip vgpu3d )
bash $R/build/build_installer.sh | tail -1
