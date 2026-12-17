# What Dockerfile.dev needs of matte-web-dev to build Cobalt, for a runner
# without the matte-web checkout: .github/workflows/release.yml tags it matte-web-dev.
FROM debian:trixie-slim

ENV DEBIAN_FRONTEND=noninteractive
ENV RUSTUP_HOME=/usr/local/rustup
ENV CARGO_HOME=/usr/local/cargo
ENV PATH=/usr/local/cargo/bin:$PATH

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential \
    pkg-config \
    ca-certificates \
    curl \
    git \
    python3 \
    libegl-dev \
    libgles-dev \
    && rm -rf /var/lib/apt/lists/* \
    && curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --default-toolchain 1.96.0 --profile minimal

WORKDIR /work
