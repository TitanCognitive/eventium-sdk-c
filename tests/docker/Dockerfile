# Build and test environment for the Eventium C SDK.
#
# Copyright 2026 Titan Virtual Corp.
# SPDX-License-Identifier: Apache-2.0
#
# Why a container rather than the host: the network tests need a reachable
# loopback interface. On a WSL2 instance with networkingMode=mirrored, all of
# 127.0.0.0/8 is handed to the Windows host, so a listener bound inside WSL to
# a specific 127.x address is never reached and every network test fails as a
# timeout. A container has its own network namespace, where loopback behaves
# normally -- so the tests run as written, against 127.0.0.1, with no
# environment override and with no security control relaxed.
#
# It also pins the toolchain, which makes a local run and a CI run comparable.

FROM ubuntu:24.04

# No recommends: this image exists to compile and run tests, and a smaller
# image is a smaller thing to audit.
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        ca-certificates \
        cmake \
        gcc \
        libc6-dev \
        libcurl4-openssl-dev \
        make \
        pkg-config \
        python3 \
        valgrind \
    && rm -rf /var/lib/apt/lists/*

# The source is mounted read-only at /src and everything is built in /build, so
# a container run cannot modify the working tree.
WORKDIR /build

CMD ["/bin/bash"]
