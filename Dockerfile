# Known-good build and test environment. Optional: the three scripts also run on a plain Linux host.
# The toolchain, Bouffalo SDK and Muse SDK are NOT in this image; ./bootstrap.sh downloads them into ./_deps.
FROM ubuntu:22.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        bash ca-certificates curl tar git make cmake ninja-build gcc g++ binutils coreutils libc6-dev patch \
        python3 python3-cryptography xz-utils pkg-config libssl-dev \
    && rm -rf /var/lib/apt/lists/*
# git refuses to work in a bind-mounted tree owned by another uid unless told it is safe.
RUN git config --system --add safe.directory '*'
WORKDIR /work
