FROM ubuntu:24.04@sha256:24737cef17f4e22b1977df7d9a05e77c4e28b7da5b8911f8d8ccda136bf3573c AS certificates
ARG CA_CERTIFICATES_VERSION=20260816ubuntu0.24.04.1
ARG CA_CERTIFICATES_URL=https://snapshot.ubuntu.com/ubuntu/20261027T000000Z/pool/main/c/ca-certificates/ca-certificates_${CA_CERTIFICATES_VERSION}_all.deb
ARG CA_CERTIFICATES_SHA256=8a0a754aaafed72cc8efb8c1731808133284a84fbfc76a4fcc73fce9e01b4187
ADD --checksum=sha256:${CA_CERTIFICATES_SHA256} ${CA_CERTIFICATES_URL} /tmp/ca.deb
RUN dpkg-deb --extract /tmp/ca.deb /tmp/ca \
    && cat /tmp/ca/usr/share/ca-certificates/mozilla/*.crt > /tmp/ca-certificates.crt

FROM ubuntu:24.04@sha256:24737cef17f4e22b1977df7d9a05e77c4e28b7da5b8911f8d8ccda136bf3573c AS base
LABEL org.opencontainers.image.source="https://github.com/Sayarinu/DSWT" \
      org.opencontainers.image.description="DSWT server base with Ubuntu 24.04 packages from the 20261027T000000Z snapshot"
COPY --from=certificates /tmp/ca-certificates.crt /etc/ssl/certs/ca-certificates.crt
COPY src/server/ubuntu.sources /etc/apt/sources.list.d/ubuntu.sources

FROM base AS build-base
RUN apt-get -o Acquire::Retries=8 -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install -y --no-install-recommends \
        ca-certificates \
        cmake \
        clang-tidy \
        ninja-build \
        g++ \
        pkg-config \
        libgrpc++-dev \
        protobuf-compiler-grpc \
        libprotobuf-dev \
        libboost-system-dev \
        libgtest-dev \
        python3 \
        libpq-dev \
        postgresql-16 \
        libssl-dev \
        openssl \
    && rm -rf /var/lib/apt/lists/*

FROM base AS runtime-base
RUN apt-get -o Acquire::Retries=8 -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install -y --no-install-recommends \
        ca-certificates \
        libgrpc++1.51t64 \
        libprotobuf32t64 \
        libboost-system1.83.0 \
        libpq5 \
    && rm -rf /var/lib/apt/lists/*
