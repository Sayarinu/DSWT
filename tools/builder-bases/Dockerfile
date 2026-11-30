FROM ubuntu:24.04@sha256:68ee22004a9109b44973313b02ff7b1de250f1de0f5ecb628d73f579aaff33ac AS ubuntu-snapshot
ARG CA_CERTIFICATES_VERSION=20260816ubuntu0.24.04.1
ARG CA_CERTIFICATES_URL=https://snapshot.ubuntu.com/ubuntu/20261027T000000Z/pool/main/c/ca-certificates/ca-certificates_${CA_CERTIFICATES_VERSION}_all.deb
ARG CA_CERTIFICATES_SHA256=8a0a754aaafed72cc8efb8c1731808133284a84fbfc76a4fcc73fce9e01b4187
ENV DEBIAN_FRONTEND=noninteractive
LABEL org.opencontainers.image.source="https://github.com/Sayarinu/DSWT" \
      org.opencontainers.image.description="DSWT builder packages from Ubuntu Noble snapshot 20261027T000000Z"

ADD --checksum=sha256:${CA_CERTIFICATES_SHA256} ${CA_CERTIFICATES_URL} /tmp/ca.deb
RUN dpkg-deb --extract /tmp/ca.deb /tmp/ca \
    && mkdir -p /etc/ssl/certs \
    && cat /tmp/ca/usr/share/ca-certificates/mozilla/*.crt > /etc/ssl/certs/ca-certificates.crt \
    && rm -rf /tmp/ca /tmp/ca.deb

FROM ubuntu-snapshot AS flips
RUN printf '%s\n' \
        'Types: deb' \
        'URIs: https://snapshot.ubuntu.com/ubuntu/20261027T000000Z/' \
        'Suites: noble noble-updates noble-security' \
        'Components: main' \
        'Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg' \
        'Check-Valid-Until: no' \
        > /etc/apt/sources.list.d/ubuntu.sources
RUN apt-get -o Acquire::Retries=8 -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install --yes --no-install-recommends \
        g++ \
        make \
    && rm -rf /var/lib/apt/lists/*

FROM ubuntu-snapshot AS rom-snapshot
RUN printf '%s\n' \
        'Types: deb' \
        'URIs: https://snapshot.ubuntu.com/ubuntu/20261027T000000Z/' \
        'Suites: noble noble-updates noble-security' \
        'Components: main universe' \
        'Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg' \
        'Check-Valid-Until: no' \
        > /etc/apt/sources.list.d/ubuntu.sources

FROM rom-snapshot AS rom-gen4
RUN dpkg --add-architecture i386 \
    && apt-get -o Acquire::Retries=8 -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install --yes --no-install-recommends \
        ca-certificates \
        bison \
        flex \
        g++ \
        gcc-arm-none-eabi \
        git \
        lib32z1 \
        libpng-dev \
        make \
        nasm \
        ninja-build \
        p7zip-full \
        pkg-config \
        python3 \
        wget \
        xz-utils \
    && rm -rf /var/lib/apt/lists/*

FROM rom-snapshot AS rom-dp
RUN dpkg --add-architecture i386 \
    && apt-get -o Acquire::Retries=8 -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install --yes --no-install-recommends \
        binutils-arm-none-eabi \
        g++ \
        libpng-dev \
        libpugixml-dev \
        make \
        p7zip-full \
        pkg-config \
        python3 \
        unzip \
        wine \
        wine32:i386 \
    && rm -rf /var/lib/apt/lists/*

FROM rom-snapshot AS rom-bw
RUN dpkg --add-architecture i386 \
    && apt-get -o Acquire::Retries=8 -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install --yes --no-install-recommends \
        binutils-arm-none-eabi \
        git \
        patch \
        python3 \
        unzip \
        wine \
        wine32:i386 \
    && rm -rf /var/lib/apt/lists/*
RUN apt-get -o Acquire::Retries=8 -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install --yes --no-install-recommends \
        xz-utils \
    && rm -rf /var/lib/apt/lists/*

FROM rom-snapshot AS rom-bw2
RUN apt-get -o Acquire::Retries=8 -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install --yes --no-install-recommends \
        clang \
        llvm \
        ninja-build \
        python3 \
        unzip \
    && rm -rf /var/lib/apt/lists/*
RUN apt-get -o Acquire::Retries=8 -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install --yes --no-install-recommends \
        xz-utils \
    && rm -rf /var/lib/apt/lists/*

FROM rust:1.100-slim-bookworm@sha256:7c7d4eb4d05b7781187a327809466cfddf29753f6defdc3d19a0e291951b7a37 AS dsd
LABEL org.opencontainers.image.source="https://github.com/Sayarinu/DSWT" \
      org.opencontainers.image.description="DSWT dsd packages from Debian Bookworm snapshot 20261101T000000Z"
RUN printf '%s\n' 'deb https://snapshot.debian.org/archive/debian/20261101T000000Z bookworm main' \
        > /etc/apt/sources.list \
    && rm -f /etc/apt/sources.list.d/debian.sources
RUN apt-get -o Acquire::Retries=8 -o Acquire::Check-Valid-Until=false -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install --yes --no-install-recommends \
        patch \
    && rm -rf /var/lib/apt/lists/*

FROM skylyrac/blocksds:slim-v1.25.0@sha256:c5f19b95d9c2f312e6a68ea244d2ed5120203b4b82af9785937a349096f8e5e4 AS companion
ENV DEBIAN_FRONTEND=noninteractive
LABEL org.opencontainers.image.source="https://github.com/Sayarinu/DSWT" \
      org.opencontainers.image.description="DSWT Companion packages from Ubuntu Noble snapshot 20261106T000000Z"
RUN printf '%s\n' \
        'Types: deb' \
        'URIs: https://snapshot.ubuntu.com/ubuntu/20261106T000000Z/' \
        'Suites: noble noble-updates noble-security' \
        'Components: main' \
        'Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg' \
        'Check-Valid-Until: no' \
        > /etc/apt/sources.list.d/ubuntu.sources
RUN apt-get -o Acquire::Retries=8 -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install --yes --no-install-recommends \
        python3 \
    && rm -rf /var/lib/apt/lists/*
