FROM ghcr.io/sayarinu/dswt-server-build-base@sha256:09a1ad373d6468268c4b06c3c4616ea55369b46d53ba55ceab7615d390563b91 AS build
RUN apt-get -o Acquire::Retries=8 -o APT::Update::Error-Mode=any update \
    && apt-get -o Acquire::Retries=8 install -y --no-install-recommends make patch \
    && rm -rf /var/lib/apt/lists/*

ADD --checksum=sha256:69ee2b237744036e61d24b836668aad3040dda461fe6f570f1787eab570c75aa https://nginx.org/download/nginx-1.26.3.tar.gz /tmp/nginx.tar.gz
ADD --checksum=sha256:cf3098950cb4d853ad95c0841f1f9c6d3dc102dccfcacd521d93925208b76ac8 https://github.com/openssl/openssl/releases/download/OpenSSL_1_1_1w/openssl-1.1.1w.tar.gz /tmp/openssl.tar.gz
COPY src/legacy-tls/nginx-proxy-protocol.patch /tmp/nginx-proxy-protocol.patch
RUN --network=none mkdir -p /src \
    && tar -xzf /tmp/nginx.tar.gz -C /src \
    && tar -xzf /tmp/openssl.tar.gz -C /src \
    && patch --directory=/src/nginx-1.26.3 --strip=1 < /tmp/nginx-proxy-protocol.patch

WORKDIR /src/nginx-1.26.3
RUN --network=none ./configure \
        --prefix=/usr/local \
        --sbin-path=/usr/local/sbin/nginx \
        --conf-path=/etc/nginx/nginx.conf \
        --error-log-path=/dev/stderr \
        --pid-path=/tmp/nginx.pid \
        --lock-path=/tmp/nginx.lock \
        --http-client-body-temp-path=/tmp/client-body \
        --http-proxy-temp-path=/tmp/proxy \
        --with-openssl=/src/openssl-1.1.1w \
        --with-openssl-opt="no-dso no-comp no-zlib no-tests enable-ssl3 enable-ssl3-method enable-weak-ssl-ciphers" \
        --with-http_ssl_module \
        --with-http_stub_status_module \
        --without-http-cache \
        --without-http_charset_module \
        --without-http_gzip_module \
        --without-http_ssi_module \
        --without-http_userid_module \
        --without-http_access_module \
        --without-http_auth_basic_module \
        --without-http_mirror_module \
        --without-http_autoindex_module \
        --without-http_status_module \
        --without-http_geo_module \
        --without-http_map_module \
        --without-http_split_clients_module \
        --without-http_referer_module \
        --without-http_rewrite_module \
        --without-http_fastcgi_module \
        --without-http_uwsgi_module \
        --without-http_scgi_module \
        --without-http_grpc_module \
        --without-http_memcached_module \
        --without-http_empty_gif_module \
        --without-http_browser_module \
        --without-http_upstream_hash_module \
        --without-http_upstream_ip_hash_module \
        --without-http_upstream_least_conn_module \
        --without-http_upstream_random_module \
        --without-http_upstream_keepalive_module \
        --without-http_upstream_zone_module \
        --without-pcre \
        --without-poll_module \
        --without-select_module \
    && make -j2 \
    && make install \
    && cp -a /src/openssl-1.1.1w/.openssl /opt/dswt-legacy-openssl
RUN --network=none /usr/local/sbin/nginx -V

FROM build AS legacy-tls-tests
# Nginx only builds the OpenSSL libraries, so the test gets its own client build
# to negotiate the legacy suite. Production never copies this client.
RUN --network=none mkdir -p /src/openssl-client \
    && tar -xzf /tmp/openssl.tar.gz -C /src/openssl-client --strip-components=1 \
    && cd /src/openssl-client \
    && ./config no-shared no-tests enable-ssl3 enable-ssl3-method enable-weak-ssl-ciphers \
    && make -j2 \
    && install -D apps/openssl /opt/dswt-legacy-openssl/bin/openssl
COPY src/legacy-tls/nginx.conf /etc/nginx/nginx.conf
COPY src/legacy-tls/__tests__/container_check.py /opt/dswt-legacy-tls/container_check.py
ENV DSWT_LEGACY_OPENSSL=/opt/dswt-legacy-openssl/bin/openssl
USER 65532:65532
ENTRYPOINT ["python3", "/opt/dswt-legacy-tls/container_check.py"]

FROM ghcr.io/sayarinu/dswt-server-runtime-base@sha256:26726743e7d32096c771e15aaf57be7701ab9f05cee8c2f05947ec4a3c4462b4 AS production
LABEL org.opencontainers.image.licenses="BSD-2-Clause AND OpenSSL"
COPY --from=build /usr/local/sbin/nginx /usr/local/sbin/nginx
COPY LICENSE NOTICE /usr/share/dswt/
COPY src/legacy-tls/LICENSE.openssl /usr/share/dswt-legacy-tls/LICENSE.openssl
COPY src/legacy-tls/LICENSE.nginx /usr/share/dswt-legacy-tls/LICENSE.nginx
COPY src/legacy-tls/nginx.conf /etc/nginx/nginx.conf
USER 65532:65532
EXPOSE 8080 8444
ENTRYPOINT ["/usr/local/sbin/nginx"]
