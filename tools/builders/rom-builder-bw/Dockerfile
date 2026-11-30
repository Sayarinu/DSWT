FROM ghcr.io/sayarinu/dswt-rom-bw-base@sha256:19faa10dbfcde2aa0a65324254795c29211e8dcc0ec14e0b4d72cee9f9f92d49 AS aletheia-tools

ARG CAPSTONE_VERSION=5.0.7
ARG CAPSTONE_URL=https://files.pythonhosted.org/packages/py3/c/capstone/capstone-${CAPSTONE_VERSION}-py3-none-manylinux_2_17_x86_64.manylinux2014_x86_64.whl
ARG CAPSTONE_SHA256=b809a9654844ce0d35099121a851ddd2ab2689df1ff6687037babcedcaae6391
ARG MWCCARM_URL=https://decomp.aetias.com/files/mwccarm.zip
ARG MWCCARM_SHA256=6f7b16098d2b1bc9b45b278f6e6e24327c4da9b3ebf7924be1afd4a721d83976
ARG METROSKREW_VERSION=0.1.3
ARG METROSKREW_URL=https://github.com/mid-kid/metroskrew/releases/download/${METROSKREW_VERSION}/metroskrew-linux.tar.xz
ARG METROSKREW_SHA256=2fec5ba308690a25157afc532ed87411a413501d43d85892ae4bfb9eb3975790

ENV PYTHONPATH=/opt/aletheia/python \
    WINEDEBUG=-all \
    WINEDLLOVERRIDES=mscoree,mshtml= \
    HOME=/tmp

ADD --checksum=sha256:${CAPSTONE_SHA256} ${CAPSTONE_URL} /opt/aletheia/capstone.whl
ADD --checksum=sha256:${MWCCARM_SHA256} ${MWCCARM_URL} /opt/aletheia/mwccarm.zip
ADD --checksum=sha256:${METROSKREW_SHA256} ${METROSKREW_URL} /opt/aletheia/metroskrew.tar.xz

WORKDIR /opt/aletheia

RUN --network=none python3 -m zipfile -e capstone.whl python \
    && rm capstone.whl

RUN --network=none unzip -q mwccarm.zip -d tools \
    && cp -R tools/mwccarm/1.2/base/. tools/mwccarm/1.2/ \
    && rm mwccarm.zip

RUN --network=none tar xJf metroskrew.tar.xz --strip-components=7 \
        metroskrew/lib/metroskrew/sdk/ds/2.0/sp1/msl/MSL_C/MSL_Common/Include \
        metroskrew/lib/metroskrew/sdk/ds/2.0/sp1/msl/MSL_C/MSL_ARM/Include \
    && rm metroskrew.tar.xz \
    && chmod -R a+rX .

WORKDIR /workspace
