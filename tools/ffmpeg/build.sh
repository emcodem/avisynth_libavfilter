#!/bin/bash
# Makes the static FFmpeg that the plugin is linked with, as ffmpeg-static-win64.zip. Needed for a new FFmpeg only: build.cmd
# downloads the finished zip. Linux with podman or docker:
#
#   tools/ffmpeg/build.sh [FFmpeg commit]
#
# The libraries FFmpeg uses (x264, libplacebo, libass, ...) and the compiler come from BtbN's build image. The gcc in build.cmd
# has to be of the same version as the one in the image.
set -e
commit=${1:-8f210b5753b1dc43261f8e0734381f7ee0bf868e}
image=${IMAGE:-ghcr.io/btbn/ffmpeg-builds/win64-gpl@sha256:5bba0b6c56813c2be53dbe5179a58944d6ccb7c12df9b585c985f8088db57734}
run=$(command -v podman || command -v docker)
out=$PWD/ffmpeg-static-win64
rm -rf "$out"; mkdir "$out"

"$run" run --rm -i -e COMMIT="$commit" -v "$out:/out" "$image" bash -s <<'IN'
set -e
git init -q /work && cd /work
git fetch -q --depth 1 https://github.com/FFmpeg/FFmpeg.git "$COMMIT"
git checkout -q FETCH_HEAD
./configure --prefix=/tmp/ff --pkg-config-flags=--static $FFBUILD_TARGET_FLAGS $FF_CONFIGURE \
  --disable-programs --disable-doc --disable-avdevice \
  --extra-cflags="$FF_CFLAGS" --extra-cxxflags="$FF_CXXFLAGS" --extra-libs="$FF_LIBS" --extra-ldflags="$FF_LDFLAGS" \
  --cc="$CC" --cxx="$CXX" --ar="$AR" --ranlib="$RANLIB" --nm="$NM"
make -j"$(nproc)"
make install
mkdir -p /out/lib /out/runtime
cp -r /tmp/ff/include /out/
cp -r /opt/ffbuild/include/vulkan /opt/ffbuild/include/vk_video /out/include/
cp COPYING.GPLv3 /out/LICENSE.txt

# what the static libraries need, in the order of the linker
libs=$(PKG_CONFIG_LIBDIR=/tmp/ff/lib/pkgconfig:$PKG_CONFIG_LIBDIR pkg-config --static --libs \
  libavfilter libavcodec libavutil libswresample)
for l in $libs; do
  case $l in
    -L*) ;;
    /*libstdc++.a) echo -lstdc++ ;;
    *) echo "$l" ;;
  esac
  case $l in
    -l:*) f=${l#-l:} ;;
    -l*) f=lib${l#-l}.a ;;
    *) continue ;;
  esac
  for d in /tmp/ff/lib /opt/ffbuild/lib; do [ -f "$d/$f" ] && cp "$d/$f" /out/lib/; done
done | tr '\n' ' ' > /out/libs.txt
echo -lgomp >> /out/libs.txt

# the compiler's own libraries: those of another mingw-w64 may lack functions
for f in libmingw32.a libmingwex.a libmoldname.a libmsvcrt.a libucrt.a libwinpthread.a libpthread.a dllcrt2.o \
  crtbegin.o crtend.o libgcc.a libgcc_eh.a libstdc++.a libgomp.a libatomic.a; do
  cp -L "$($CC -print-file-name=$f)" /out/runtime/
done
IN
(cd "$out" && zip -q -9 -r ../ffmpeg-static-win64.zip .)
sha256sum ffmpeg-static-win64.zip
