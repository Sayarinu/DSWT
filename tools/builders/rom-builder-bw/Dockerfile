FROM ghcr.io/sayarinu/dswt-rom-bw-base@sha256:19faa10dbfcde2aa0a65324254795c29211e8dcc0ec14e0b4d72cee9f9f92d49
# Project-Holon/aletheia builds Black and White with its Python tools, GNU ARM
# binutils and the CodeWarrior compilers and linker, Windows programs run
# under Wine. Its Ubuntu packages come from the dswt-rom-bw-base image
# (tools/builder-bases).

# aletheia's disassembler needs Capstone (its README); the wheel is fetched by
# checksum.
ADD --checksum=sha256:b809a9654844ce0d35099121a851ddd2ab2689df1ff6687037babcedcaae6391 https://files.pythonhosted.org/packages/py3/c/capstone/capstone-5.0.7-py3-none-manylinux_2_17_x86_64.manylinux2014_x86_64.whl /opt/aletheia/capstone-5.0.7-py3-none-manylinux_2_17_x86_64.manylinux2014_x86_64.whl
RUN --network=none python3 -m zipfile -e /opt/aletheia/capstone-5.0.7-py3-none-manylinux_2_17_x86_64.manylinux2014_x86_64.whl /opt/aletheia/python \
    && rm /opt/aletheia/capstone-*.whl
ENV PYTHONPATH=/opt/aletheia/python

# The CodeWarrior releases aletheia's README lists (dsi/1.1p1, 2.0/sp2,
# 2.0/sp1p2, 2.0/sp2p2, 1.2/sp2 and 1.2, the 1.2 base release), by checksum
# from the same archive pokebw2 downloads. They are copied into each
# workspace's ignored tools/mwccarm/ at build time and never leave this local
# image.
ADD --checksum=sha256:6f7b16098d2b1bc9b45b278f6e6e24327c4da9b3ebf7924be1afd4a721d83976 https://decomp.aetias.com/files/mwccarm.zip /opt/aletheia/mwccarm.zip
RUN --network=none cd /opt/aletheia \
    && unzip -q mwccarm.zip -d tools \
    && rm mwccarm.zip \
    && cp -R tools/mwccarm/1.2/base/. tools/mwccarm/1.2/ \
    && chmod -R a+rX /opt/aletheia

# Wonder Trade's core and Mbed TLS compile against CodeWarrior's MSL C headers,
# which aletheia's partial C library lacks, from the Metroskrew release
# pokeplatinum pins (as tools/builders/rom-builder-bw2). Only the headers are kept,
# inside this local image.
ADD --checksum=sha256:2fec5ba308690a25157afc532ed87411a413501d43d85892ae4bfb9eb3975790 https://github.com/mid-kid/metroskrew/releases/download/0.1.3/metroskrew-linux.tar.xz /opt/aletheia/metroskrew.tar.xz
RUN --network=none cd /opt/aletheia \
    && tar xJf metroskrew.tar.xz --strip-components=7 \
        metroskrew/lib/metroskrew/sdk/ds/2.0/sp1/msl/MSL_C/MSL_Common/Include \
        metroskrew/lib/metroskrew/sdk/ds/2.0/sp1/msl/MSL_C/MSL_ARM/Include \
    && rm metroskrew.tar.xz \
    && chmod -R a+rX /opt/aletheia/msl

# Builds run as the invoking host user, who creates a Wine prefix per run.
ENV WINEDEBUG=-all WINEDLLOVERRIDES=mscoree,mshtml= HOME=/tmp
WORKDIR /workspace
