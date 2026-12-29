# Cross-compiler image for the Verta build: the same as the SDK's own builder
# (third_party/pocketbook-sdk-qt6/tools/Dockerfile), with Debian's hard-float
# packages in place of the soft-float ones. Debian 13 carries Qt 6.8.2, the
# oldest Qt the app supports.
FROM debian:trixie-slim

RUN dpkg --add-architecture armhf && \
    apt-get update && \
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      crossbuild-essential-armhf \
      qt6-base-dev:armhf \
      qt6-declarative-dev:armhf \
      qt6-base-dev-tools \
      zlib1g-dev:armhf \
      clang make cmake file && \
    rm -rf /var/lib/apt/lists/*
