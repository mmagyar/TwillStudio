FROM debian:trixie-slim@sha256:8aa5a7bf5a1955bddbe7d74fcdd0b91ab30e74362a8b73af672b0481b35b44a0

RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates=20250419+deb13u1 \
      g++=4:14.2.0-1 \
      g++-arm-linux-gnueabihf=4:14.2.0-1 \
      gcc-arm-linux-gnueabihf=4:14.2.0-1 \
      cmake=3.31.6-2 \
      ninja-build=1.12.1-1 \
      libglib2.0-dev=2.84.4-3~deb13u5 \
      qemu-system-arm=1:10.0.13+ds-0+deb13u1 \
      qemu-system-data=1:10.0.13+ds-0+deb13u1 \
      libsdl2-dev=2.32.4+dfsg-1 \
 && rm -rf /var/lib/apt/lists/*
