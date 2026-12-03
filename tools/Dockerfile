# Build environment for the donut mainline kernel (arm64 host -> native gcc, no cross toolchain).
#   docker build -t freedonut-build tools/
#   tools/build-kernel.sh   (wraps docker run; see there)
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential bc bison flex libssl-dev libelf-dev libncurses-dev \
        cpio kmod python3 rsync xz-utils gzip wget ca-certificates gnupg \
        device-tree-compiler mkbootimg busybox-static file \
        libbsd-dev libpcre3-dev libcap-dev git \
        mmdebstrap debian-archive-keyring android-sdk-libsparse-utils e2fsprogs \
    && rm -rf /var/lib/apt/lists/*

# Ubuntu's mkbootimg imports AOSP's gki module (only used to sign v4 boot images) but
# doesn't ship it. We only build header v0, so a stub is enough.
RUN d=/usr/lib/python3/dist-packages/gki && mkdir -p $d && touch $d/__init__.py && \
    printf 'def generate_gki_certificate(*a, **k):\n    raise NotImplementedError("GKI signing not available")\n' \
        > $d/generate_gki_certificate.py && mkbootimg --help >/dev/null

WORKDIR /build
