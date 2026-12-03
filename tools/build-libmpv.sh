#!/usr/bin/env bash
# Audio-only libmpv for the voice satellite (LVA plays TTS/media through
# python-mpv). Debian's libmpv2 pulls FFmpeg with every codec plus the Mesa GPU
# stack (~200 MB, more than the 1 GiB rootfs has); this builds a minimal FFmpeg
# (audio decoders, HTTP(S)/HLS, no video, no devices) and libmpv without any
# video output, installed under /data/freedonut/mpv on the device.
#
#   tools/build-libmpv.sh      -> out/libmpv-bundle.tar.gz (prefix /data/freedonut/mpv)
#
# Built in debian:trixie (arm64, same as the rootfs) so it links against the
# device's own libraries. Runtime packages on the device: libass9, libplacebo349
# (+ libvulkan1, the loader only), libpulse0, libssl3t64, zlib1g.
set -euo pipefail

FFMPEG=7.1.1
FFMPEG_SHA=733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1
MPV=0.40.0
MPV_SHA=10a0f4654f62140a6dd4d380dcf0bbdbdcf6e697556863dc499c296182f081a3
PREFIX=/data/freedonut/mpv
REPO=$(cd "$(dirname "$0")/.." && pwd)

if [[ "${1:-}" != "--inside" ]]; then
    mkdir -p "$REPO/out/libmpv"
    exec docker run --rm -t -v "$REPO":/freedonut debian:trixie /freedonut/tools/build-libmpv.sh --inside
fi

export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends build-essential meson ninja-build pkg-config \
    python3 wget ca-certificates xz-utils libpulse-dev libssl-dev zlib1g-dev \
    libass-dev libplacebo-dev >/dev/null

S=/freedonut/out/libmpv
cd "$S"
[[ -f ffmpeg-$FFMPEG.tar.xz ]] || wget -q https://ffmpeg.org/releases/ffmpeg-$FFMPEG.tar.xz
[[ -f mpv-$MPV.tar.gz ]] || wget -q -O mpv-$MPV.tar.gz https://github.com/mpv-player/mpv/archive/refs/tags/v$MPV.tar.gz
printf '%s  %s\n%s  %s\n' "$FFMPEG_SHA" "ffmpeg-$FFMPEG.tar.xz" "$MPV_SHA" "mpv-$MPV.tar.gz" | sha256sum -c -

W=/build; rm -rf $W; mkdir -p $W; cd $W
tar xf "$S/ffmpeg-$FFMPEG.tar.xz"; tar xf "$S/mpv-$MPV.tar.gz"
STAGE=$W/stage

# --- FFmpeg: audio only. Decoders for what HA sends (TTS mp3/flac/wav, media
#     mp3/aac/opus/vorbis/flac), demuxers/parsers to match, network protocols.
#     libavfilter stays (mpv's audio filter chain: aresample/aformat/volume...).
AUDIO_DEC=mp3,mp3float,mp2,flac,opus,vorbis,aac,aac_fixed,alac,pcm_s16le,pcm_s16be,pcm_s24le,pcm_s32le,pcm_f32le,pcm_u8,pcm_mulaw,pcm_alaw
DEMUX=mp3,flac,ogg,mov,aac,wav,matroska,hls,mpegts,concat,data,pcm_s16le
PARSE=mpegaudio,flac,opus,vorbis,aac,aac_latm
PROTO=file,pipe,http,https,tcp,tls,hls,crypto,data,httpproxy
FILTERS=aresample,aformat,anull,volume,atempo,scale,format,null,abuffer,abuffersink,buffer,buffersink,aconvert,asetnsamples
cd $W/ffmpeg-$FFMPEG
./configure --prefix=$PREFIX --enable-shared --disable-static --disable-programs --disable-doc \
    --disable-everything --disable-avdevice --disable-postproc --disable-network --enable-network \
    --enable-version3 --enable-openssl --enable-zlib \
    --enable-decoder=$AUDIO_DEC --enable-demuxer=$DEMUX --enable-parser=$PARSE \
    --enable-protocol=$PROTO --enable-filter=$FILTERS --enable-swresample \
    --disable-autodetect --enable-openssl --enable-zlib >/dev/null
make -s -j"$(nproc)"
make -s install DESTDIR=$STAGE

# --- libmpv: no video outputs, no scripting, PulseAudio output only ---
# FFmpeg's .pc files hardcode absolute libdir/includedir: point pkg-config at the
# staged install through a sysroot instead of rewriting them
export PKG_CONFIG_PATH=$STAGE$PREFIX/lib/pkgconfig PKG_CONFIG_SYSROOT_DIR=$STAGE
cd $W/mpv-$MPV
meson setup b --prefix=$PREFIX --buildtype=release -Dlibmpv=true -Dcplayer=false \
    -Dauto_features=disabled -Dpulse=enabled -Dlibavdevice=disabled \
    -Dlua=disabled -Djavascript=disabled -Dgl=disabled -Dvulkan=disabled \
    -Dx11=disabled -Dwayland=disabled -Ddrm=disabled -Dgbm=disabled -Degl=disabled \
    -Dmanpage-build=disabled -Dhtml-build=disabled -Dpdf-build=disabled \
    -Dc_link_args="-Wl,-rpath,$PREFIX/lib" > /tmp/meson.log 2>&1 || { tail -40 /tmp/meson.log; exit 1; }
ninja -C b > /tmp/ninja.log 2>&1 || { grep -E "error|FAILED" /tmp/ninja.log | head -20; exit 1; }
DESTDIR=$STAGE ninja -C b install >/dev/null

# --- bundle: shared libs only, stripped ---
cd $STAGE$PREFIX
rm -rf include share lib/pkgconfig
find lib -name '*.so*' -type f -exec strip --strip-unneeded {} +
tar czf /freedonut/out/libmpv-bundle.tar.gz -C $STAGE .
echo "bundle: $(du -sh $STAGE$PREFIX | cut -f1) under $PREFIX"
ls -l $STAGE$PREFIX/lib/ | awk '{print $5, $9}'
