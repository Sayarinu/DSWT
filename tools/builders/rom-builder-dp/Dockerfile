FROM ghcr.io/sayarinu/dswt-rom-dp-base@sha256:f6046173c5fe792dad392e4bcdde79c5df504a7fe9335705302246bc13e13bfa AS pokediamond-tools

ARG POKEDIAMOND_TOOLS_REVISION=2019dffc6455d29036d04c233abdfb0d9e7c5894
ARG POKEDIAMOND_TOOLS_URL=https://raw.githubusercontent.com/pret/pokediamond/${POKEDIAMOND_TOOLS_REVISION}
ARG MWCCARM_URL=${POKEDIAMOND_TOOLS_URL}/mwccarm.zip
ARG MWCCARM_SHA256=dc386e37b2176e960954a733de928337d9b7e7620b9e94228008c31774339ace
ARG NITRO_SDK_VERSION=3_2-060901
ARG NITRO_SDK_URL=${POKEDIAMOND_TOOLS_URL}/NitroSDK-${NITRO_SDK_VERSION}.7z
ARG NITRO_SDK_SHA256=0ee935e34237cb1954e657083cd80a31ec9de1aeddd9468cceef684cac75b491
ARG METROSKREW_VERSION=0.1.3
ARG METROSKREW_URL=https://github.com/mid-kid/metroskrew/releases/download/${METROSKREW_VERSION}/metroskrew-linux.tar.xz
ARG METROSKREW_SHA256=2fec5ba308690a25157afc532ed87411a413501d43d85892ae4bfb9eb3975790

ENV WINEDEBUG=-all \
    WINEDLLOVERRIDES=mscoree,mshtml= \
    HOME=/tmp

ADD --checksum=sha256:${MWCCARM_SHA256} ${MWCCARM_URL} /opt/pokediamond/mwccarm.zip
ADD --checksum=sha256:${NITRO_SDK_SHA256} ${NITRO_SDK_URL} /opt/pokediamond/NitroSDK-${NITRO_SDK_VERSION}.7z
ADD --checksum=sha256:${METROSKREW_SHA256} ${METROSKREW_URL} /opt/pokediamond/metroskrew.tar.xz

WORKDIR /opt/pokediamond

RUN --network=none unzip -q mwccarm.zip \
    && rm mwccarm.zip

RUN --network=none 7z x -bd -y "NitroSDK-${NITRO_SDK_VERSION}.7z" \
        "NitroSDK-${NITRO_SDK_VERSION}/tools/bin" \
        "NitroSDK-${NITRO_SDK_VERSION}/include/nitro/specfiles/ARM7-TS.lcf.template" \
        "NitroSDK-${NITRO_SDK_VERSION}/include/nitro/specfiles/ARM9-TS.lcf.template" >/dev/null \
    && mv "NitroSDK-${NITRO_SDK_VERSION}/tools/bin" sdk-bin \
    && mv "NitroSDK-${NITRO_SDK_VERSION}/include/nitro/specfiles/"*.lcf.template . \
    && rm -rf "NitroSDK-${NITRO_SDK_VERSION}" "NitroSDK-${NITRO_SDK_VERSION}.7z"

RUN --network=none 7z x -so metroskrew.tar.xz | tar x --strip-components=7 \
        metroskrew/lib/metroskrew/sdk/ds/2.0/sp1/msl/MSL_C/MSL_Common/Include \
        metroskrew/lib/metroskrew/sdk/ds/2.0/sp1/msl/MSL_C/MSL_ARM/Include \
    && rm metroskrew.tar.xz \
    && chmod -R a+rX .

WORKDIR /workspace
