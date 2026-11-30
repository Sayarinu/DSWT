FROM ghcr.io/sayarinu/dswt-flips-base@sha256:17cea282c0a1cfa61b8bd3bf74ac4121294c2f5e0afd0d2883d92b55cbecf28f AS build

COPY source/ /src/
WORKDIR /src
# Upstream's CLI Makefile target, optimized and statically linked without network access.
RUN --network=none make TARGET=cli CFLAGS="-O2 -ffile-prefix-map=/src=." LFLAGS=-static \
    && dpkg-query -W -f='${Package}=${Version}\n' g++ g++-13 libstdc++-13-dev libc6-dev binutils make > /toolchain.txt

FROM scratch
COPY --from=build /src/flips /flips
COPY --from=build /toolchain.txt /provenance/toolchain.txt
COPY source/COPYING source/COPYING.gpl3 /licenses/flips/
COPY source/libdivsufsort-2.0.1/COPYING /licenses/libdivsufsort/
ENTRYPOINT ["/flips"]
