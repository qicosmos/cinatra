FROM ubuntu:24.04 AS build

RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates cmake ninja-build git g++-14 libssl-dev zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*
RUN apt-get update && apt-get install -y --no-install-recommends liburing-dev libisal-dev python3 openssl \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src/cinatra
COPY include/ include/
COPY iguana/ iguana/
COPY benchmark/httparena/ benchmark/httparena/
ARG HTTPARENA_X86_64_V3=OFF
ARG HTTPARENA_FILE_IO_URING=ON
ARG HTTPARENA_LIBDEFLATE=ON
ARG HTTPARENA_ISAL=${HTTPARENA_LIBDEFLATE}
ARG HTTPARENA_OPENSSL_SOCKET_BIO=ON
ARG HTTPARENA_PICOTLS_TLS=OFF
ARG HTTPARENA_TLS_BUFFERING=OFF
RUN cmake -S benchmark/httparena -B build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_COMPILER=g++-14 \
        -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=ON \
        -DHTTPARENA_X86_64_V3=${HTTPARENA_X86_64_V3} \
        -DHTTPARENA_FILE_IO_URING=${HTTPARENA_FILE_IO_URING} \
        -DHTTPARENA_ISAL=${HTTPARENA_ISAL} \
        -DHTTPARENA_LIBDEFLATE=${HTTPARENA_LIBDEFLATE} \
        -DHTTPARENA_OPENSSL_SOCKET_BIO=${HTTPARENA_OPENSSL_SOCKET_BIO} \
        -DHTTPARENA_PICOTLS_TLS=${HTTPARENA_PICOTLS_TLS} \
        -DHTTPARENA_TLS_BUFFERING=${HTTPARENA_TLS_BUFFERING} \
        "-DCMAKE_CXX_FLAGS=-fprofile-generate=/tmp/cinatra-pgo -fprofile-update=atomic" \
    && cmake --build build -j3 \
    && python3 benchmark/httparena/train.py build/bin/httparena_server \
    && cmake -S benchmark/httparena -B build \
        "-DCMAKE_CXX_FLAGS=-fprofile-use=/tmp/cinatra-pgo -fprofile-correction" \
    && cmake --build build -j3 \
    && strip build/bin/httparena_server

FROM ubuntu:24.04
RUN apt-get update && apt-get install -y --no-install-recommends \
        libstdc++6 libssl3t64 zlib1g \
    && rm -rf /var/lib/apt/lists/*
RUN apt-get update && apt-get install -y --no-install-recommends liburing2 libisal2 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /src/cinatra/build/bin/httparena_server /server
EXPOSE 8080 8081
ENTRYPOINT ["/server"]
