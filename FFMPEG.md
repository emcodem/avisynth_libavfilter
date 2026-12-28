# The FFmpeg in avslavfi.dll

`avslavfi.dll` contains [FFmpeg](https://ffmpeg.org) and the libraries it uses, unchanged, under the GNU GPL version 3 (see LICENSE).

| | |
|---|---|
| FFmpeg | N-130772, commit [8f210b5753](https://github.com/FFmpeg/FFmpeg/tree/8f210b5753b1dc43261f8e0734381f7ee0bf868e) of 2026-12-25 |
| Libraries (x264, x265, libplacebo, libass, ...) | from the build image of [BtbN/FFmpeg-Builds](https://github.com/BtbN/FFmpeg-Builds) of 2026-12-27; the scripts in its `scripts.d` name the source and version of each one |
| Image | `ghcr.io/btbn/ffmpeg-builds/win64-gpl@sha256:5bba0b6c56813c2be53dbe5179a58944d6ccb7c12df9b585c985f8088db57734` |
| Build | [tools/ffmpeg/build.sh](https://github.com/emcodem/avisynth_libavfilter/blob/main/tools/ffmpeg/build.sh), then `build.cmd` |
