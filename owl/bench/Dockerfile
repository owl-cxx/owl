# syntax=docker/dockerfile:1
#
# The benches, built for Linux. Context is the repository root. Two ways out:
#
#   sh owl/bench/run.sh
#       owl, raw h2o and drogon under the same wrk, here (the `run` stage)
#
#   docker build --platform linux/arm64 -f owl/bench/Dockerfile -o owl/bench/out .
#       the binaries, for a machine that is not the build host (`export`,
#       the last stage, so the default target)
#
# Same toolchain as examples/rest/Dockerfile: Ubuntu 24.04, GCC 14, CMake 4.3,
# libh2o-evloop at the same pinned commit.

FROM ubuntu:24.04 AS toolchain
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates curl git pkg-config ninja-build \
        gcc-14 g++-14 \
        libssl-dev zlib1g-dev libwslay-dev \
    && rm -rf /var/lib/apt/lists/*

ARG CMAKE_VERSION=4.3.0
RUN arch="$(uname -m)" \
    && curl -fsSL "https://github.com/Kitware/CMake/releases/download/v${CMAKE_VERSION}/cmake-${CMAKE_VERSION}-linux-${arch}.tar.gz" \
       | tar -xz -C /opt \
    && ln -s "/opt/cmake-${CMAKE_VERSION}-linux-${arch}/bin/"* /usr/local/bin/

ENV CC=gcc-14 CXX=g++-14

# Same pin as docker/dev.Dockerfile: tracking master lets an upstream commit
# change the numbers with no change in this repository.
ARG H2O_REF=cac7e6568ad98a848f099ecd0a18b881f632479a
RUN git init /tmp/h2o \
    && git -C /tmp/h2o remote add origin https://github.com/h2o/h2o.git \
    && git -C /tmp/h2o fetch --depth 1 origin "${H2O_REF}" \
    && git -C /tmp/h2o checkout FETCH_HEAD \
    && git -C /tmp/h2o submodule update --init --recursive --depth 1 \
    && cmake -S /tmp/h2o -B /tmp/h2o/build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_SHARED_LIBS=ON \
        -DWITH_MRUBY=OFF \
    && cmake --build /tmp/h2o/build \
    && cmake --install /tmp/h2o/build \
    && echo /usr/local/lib > /etc/ld.so.conf.d/usr-local.conf \
    && ldconfig \
    && rm -rf /tmp/h2o

FROM toolchain AS build
WORKDIR /src
COPY . /src
# Ubuntu's libwslay-dev ships a cmake config, not libwslay.pc. owl looks it
# up through pkg-config under Homebrew's name.
# No C++ modules here: scanning for them would need clang-scan-deps.
#
# Two trees, because OWL_ENABLE_PROMETHEUS is a compile-time switch for all of
# owl: built with it, every owl binary records HTTP RED on every request. The
# plain bench is what an application gets by default, so it is built without.
RUN mkdir -p /usr/share/pkgconfig \
    && printf '%s\n' \
        'Name: libwslay' \
        'Description: WebSocket library' \
        'Version: 1.1.1' \
        'Libs: -lwslay' \
        'Cflags:' \
        > /usr/share/pkgconfig/libwslay.pc \
    && for prom in OFF ON; do \
        cmake -S . -B "/build-${prom}" -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_CXX_SCAN_FOR_MODULES=OFF \
            -DBUILD_TESTING=OFF \
            -DOWL_ENABLE_SQLITE=OFF \
            -DOWL_ENABLE_PROMETHEUS="${prom}" || exit 1; \
       done \
    && cmake --build /build-OFF --target owl_bench raw_h2o_bench \
    && cmake --build /build-ON --target owl_bench_prometheus \
    && mkdir -p /opt/bench \
    && cp /build-OFF/owl/owl_bench /build-OFF/owl/raw_h2o_bench /build-ON/owl/owl_bench_prometheus /opt/bench/ \
    && find /usr/local -name 'libh2o-evloop.so*' -exec cp -a {} /opt/bench/ \;

# drogon from a release tag, with its own trantor; no ORM, so no database
# client is linked in. Copies only its own sources, so an edit elsewhere in
# the repository does not rebuild it.
FROM toolchain AS drogon
RUN apt-get update && apt-get install -y --no-install-recommends libjsoncpp-dev uuid-dev \
    && rm -rf /var/lib/apt/lists/*
ARG DROGON_REF=v1.9.14
RUN git clone --depth 1 --branch "${DROGON_REF}" --recurse-submodules --shallow-submodules \
        https://github.com/drogonframework/drogon.git /tmp/drogon \
    && cmake -S /tmp/drogon -B /tmp/drogon/build -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_EXAMPLES=OFF \
        -DBUILD_CTL=OFF \
        -DBUILD_ORM=OFF \
        -DBUILD_TESTING=OFF \
    && cmake --build /tmp/drogon/build \
    && cmake --install /tmp/drogon/build \
    && rm -rf /tmp/drogon
COPY owl/bench/drogon /src/drogon
RUN cmake -S /src/drogon -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    && cmake --build /build \
    && mkdir -p /opt/bench \
    && cp /build/drogon_bench /opt/bench/

FROM ubuntu:24.04 AS run
RUN apt-get update && apt-get install -y --no-install-recommends \
        libssl3t64 zlib1g libwslay1 libjsoncpp25 libuuid1 curl wrk \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /opt/bench/ /opt/bench/
COPY --from=drogon /opt/bench/drogon_bench /opt/bench/
RUN mv /opt/bench/libh2o-evloop.so* /usr/local/lib/ \
    && ldconfig \
    && mv /opt/bench/* /usr/local/bin/

FROM scratch AS export
COPY --from=build /opt/bench/ /
