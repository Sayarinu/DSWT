FROM ghcr.io/sayarinu/dswt-dsd-base@sha256:54cfcc440f050d9edf08bce9e47bff6c8f26a67623a67c2d9f0015087a8caf92 AS dsd

ARG DS_DECOMP_VERSION=0.12.1-dsi.10
ARG DS_DECOMP_URL=https://codeload.github.com/fuddlesworth/ds-decomp/tar.gz/refs/tags/v${DS_DECOMP_VERSION}
ARG DS_DECOMP_SHA256=41dfddf8ee8ae9153459403ae522db2993724e675c41768132e1a93bd65db3e3
ARG DS_ROM_REVISION=66e83ef467b1e7a4816e667bf3b86572b1f8072d
ARG DS_ROM_URL=https://codeload.github.com/fuddlesworth/ds-rom/tar.gz/${DS_ROM_REVISION}
ARG DS_ROM_SHA256=148bd6cc6628fa36ec5e4420a59b9f7276f39a3c35a9f16f3bf489331fd45b49

ADD --checksum=sha256:${DS_DECOMP_SHA256} ${DS_DECOMP_URL} /src/ds-decomp.tar.gz
ADD --checksum=sha256:${DS_ROM_SHA256} ${DS_ROM_URL} /src/ds-rom.tar.gz
COPY ds-rom-stale-secure-area.patch /src/

WORKDIR /src

RUN --network=none tar xzf ds-decomp.tar.gz \
    && mv "ds-decomp-${DS_DECOMP_VERSION}" ds-decomp \
    && tar xzf ds-rom.tar.gz \
    && mv "ds-rom-${DS_ROM_REVISION}" ds-rom

RUN --network=none patch -d ds-rom -p1 < ds-rom-stale-secure-area.patch \
    && grep -Fxq "ds-rom = { git = \"https://github.com/fuddlesworth/ds-rom\", rev = \"$DS_ROM_REVISION\" }" ds-decomp/Cargo.toml \
    && sed -i '/^ds-rom = { git = /c\ds-rom = { path = "../ds-rom/lib" }' ds-decomp/Cargo.toml

WORKDIR /src/ds-decomp

RUN cargo build --release --bin dsd \
    && install -m 0755 target/release/dsd /dsd \
    && printf 'v%s\n' "$DS_DECOMP_VERSION" > /dsd.rev

FROM ghcr.io/sayarinu/dswt-rom-bw2-base@sha256:9a73956323e8d50735180472375711e71fee9ef7aac171c9ecb8cbafbde6f7d2 AS pokebw2-tools

ARG WIBO_VERSION=pokebw2-sjis-1
ARG WIBO_URL=https://github.com/fuddlesworth/wibo/releases/download/${WIBO_VERSION}/wibo-x86_64
ARG WIBO_SHA256=d708570bd64cc8c176273a2bb7b5082f4fa849139d0ffe6cd0b96e26f3bc1ef2
ARG SJISWRAP_VERSION=v1.2.2-pokebw2.1
ARG SJISWRAP_URL=https://github.com/fuddlesworth/sjiswrap/releases/download/${SJISWRAP_VERSION}/sjiswrap-windows-x86.exe
ARG SJISWRAP_SHA256=4e9c917ba3f245da74a5a48ec91b459e956189cc1411233aa40046e0f7ac294f
ARG MWCCARM_URL=https://decomp.aetias.com/files/mwccarm.zip
ARG MWCCARM_SHA256=6f7b16098d2b1bc9b45b278f6e6e24327c4da9b3ebf7924be1afd4a721d83976
ARG METROSKREW_VERSION=0.1.3
ARG METROSKREW_URL=https://github.com/mid-kid/metroskrew/releases/download/${METROSKREW_VERSION}/metroskrew-linux.tar.xz
ARG METROSKREW_SHA256=2fec5ba308690a25157afc532ed87411a413501d43d85892ae4bfb9eb3975790

ENV HOME=/tmp

ADD --checksum=sha256:${WIBO_SHA256} ${WIBO_URL} /opt/pokebw2/tools/wibo
ADD --checksum=sha256:${SJISWRAP_SHA256} ${SJISWRAP_URL} /opt/pokebw2/tools/sjiswrap.exe
ADD --checksum=sha256:${MWCCARM_SHA256} ${MWCCARM_URL} /opt/pokebw2/mwccarm.zip
ADD --checksum=sha256:${METROSKREW_SHA256} ${METROSKREW_URL} /opt/pokebw2/metroskrew.tar.xz

WORKDIR /opt/pokebw2

RUN --network=none unzip -q mwccarm.zip -d tools \
    && rm mwccarm.zip \
    && touch tools/mwccarm/dswt-rom-builder-bw2 \
    && chmod a+x tools/wibo

RUN --network=none tar xJf metroskrew.tar.xz --strip-components=7 \
        metroskrew/lib/metroskrew/sdk/ds/2.0/sp1/msl/MSL_C/MSL_Common/Include \
        metroskrew/lib/metroskrew/sdk/ds/2.0/sp1/msl/MSL_C/MSL_ARM/Include \
    && rm metroskrew.tar.xz \
    && chmod -R a+rX .

COPY --from=dsd /dsd /dsd.rev /opt/pokebw2/tools/

WORKDIR /workspace
