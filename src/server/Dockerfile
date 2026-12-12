FROM ghcr.io/sayarinu/dswt-server-build-base@sha256:09a1ad373d6468268c4b06c3c4616ea55369b46d53ba55ceab7615d390563b91 AS build
WORKDIR /src
COPY src/server .
COPY src/client/core/src/wonder_trade/pokemon_codec.c /client/core/src/wonder_trade/pokemon_codec.c
COPY src/client/core/include/wonder_trade/pokemon_codec.h /client/core/include/wonder_trade/pokemon_codec.h
COPY src/client/core/include/wonder_trade/wire_layout.h /client/core/include/wonder_trade/wire_layout.h
RUN --network=none cmake -S . -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DDSWT_LINT=ON
RUN --network=none cmake --build /build --parallel 2
RUN --network=none ctest --test-dir /build --output-on-failure

FROM ghcr.io/sayarinu/dswt-server-runtime-base@sha256:26726743e7d32096c771e15aaf57be7701ab9f05cee8c2f05947ec4a3c4462b4 AS production
LABEL org.opencontainers.image.licenses="MIT"
COPY --from=build /build/dswt-server /usr/local/bin/dswt-server
COPY --from=build /build/dswt-gts /usr/local/bin/dswt-gts
COPY --from=build /build/dswt-backend /usr/local/bin/dswt-backend
COPY --from=build /build/dswt-match /usr/local/bin/dswt-match
COPY --from=build /build/dswt-matcher /usr/local/bin/dswt-matcher
COPY --from=build /build/dswt-wfc /usr/local/bin/dswt-wfc
COPY --from=build /build/dswt-dns /usr/local/bin/dswt-dns
COPY --from=build /build/dswt-ledger /usr/local/bin/dswt-ledger
COPY src/server/migrations /usr/local/share/dswt/migrations
COPY LICENSE NOTICE /usr/share/dswt/
USER 65532:65532
EXPOSE 8080
ENTRYPOINT ["/usr/local/bin/dswt-server"]
