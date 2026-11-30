FROM ghcr.io/sayarinu/dswt-rom-dp-base@sha256:f6046173c5fe792dad392e4bcdde79c5df504a7fe9335705302246bc13e13bfa
# pret/pokediamond builds with Metrowerks compilers and Nitro SDK 3.2 tools,
# which are Windows programs run under Wine. Its Ubuntu packages come from the
# dswt-rom-dp-base image (tools/builder-bases).

# The compilers and SDK tools upstream's own CI uses, from a fixed commit of its
# assets/workflow branch. They are copied into each workspace's ignored tools/
# at build time and never leave this local image.
ADD --checksum=sha256:dc386e37b2176e960954a733de928337d9b7e7620b9e94228008c31774339ace https://raw.githubusercontent.com/pret/pokediamond/2019dffc6455d29036d04c233abdfb0d9e7c5894/mwccarm.zip /opt/pokediamond/mwccarm.zip
ADD --checksum=sha256:0ee935e34237cb1954e657083cd80a31ec9de1aeddd9468cceef684cac75b491 https://raw.githubusercontent.com/pret/pokediamond/2019dffc6455d29036d04c233abdfb0d9e7c5894/NitroSDK-3_2-060901.7z /opt/pokediamond/NitroSDK-3_2-060901.7z
RUN --network=none cd /opt/pokediamond \
    && unzip -q mwccarm.zip \
    && 7z x -bd -y NitroSDK-3_2-060901.7z \
        NitroSDK-3_2-060901/tools/bin \
        NitroSDK-3_2-060901/include/nitro/specfiles/ARM7-TS.lcf.template \
        NitroSDK-3_2-060901/include/nitro/specfiles/ARM9-TS.lcf.template >/dev/null \
    && mv NitroSDK-3_2-060901/tools/bin sdk-bin \
    && mv NitroSDK-3_2-060901/include/nitro/specfiles/*.lcf.template . \
    && rm -rf NitroSDK-3_2-060901 mwccarm.zip NitroSDK-3_2-060901.7z \
    && chmod -R a+rX /opt/pokediamond

# pokediamond carries only the C library headers its own code needs. The
# Wonder Trade core and Mbed TLS compile against CodeWarrior's MSL C headers
# for the same 2.0/sp1 compiler, taken from the Metroskrew release that
# pokeplatinum pins. Only the headers are kept, inside this local image. 7-Zip
# unpacks the xz stream because the image has no xz tool.
ADD --checksum=sha256:2fec5ba308690a25157afc532ed87411a413501d43d85892ae4bfb9eb3975790 https://github.com/mid-kid/metroskrew/releases/download/0.1.3/metroskrew-linux.tar.xz /opt/pokediamond/metroskrew.tar.xz
RUN --network=none cd /opt/pokediamond \
    && 7z x -so metroskrew.tar.xz | tar x --strip-components=7 \
        metroskrew/lib/metroskrew/sdk/ds/2.0/sp1/msl/MSL_C/MSL_Common/Include \
        metroskrew/lib/metroskrew/sdk/ds/2.0/sp1/msl/MSL_C/MSL_ARM/Include \
    && rm metroskrew.tar.xz \
    && chmod -R a+rX /opt/pokediamond/msl

# Builds run as the invoking host user, who creates a Wine prefix per run.
ENV WINEDEBUG=-all WINEDLLOVERRIDES=mscoree,mshtml= HOME=/tmp
WORKDIR /workspace
