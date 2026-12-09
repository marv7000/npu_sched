# XRT + XDNA userspace plugin built from amd/xdna-driver.
# We need this for the userspace side only.
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    sudo git git-lfs jq ca-certificates build-essential cmake ninja-build \
    python3 python3-pip python3-venv pkg-config file xxd \
    && rm -rf /var/lib/apt/lists/*

ARG XDNA_DRIVER_COMMIT=131e00922d8344a7ca05b779fd6aca5f11418ca5
RUN git init -q /src/xdna-driver && cd /src/xdna-driver \
    && git remote add origin https://github.com/amd/xdna-driver.git \
    && git fetch -q --depth 1 origin ${XDNA_DRIVER_COMMIT} \
    && git checkout -q FETCH_HEAD \
    && git submodule update -q --init --recursive --depth 1

RUN apt-get update \
    && /src/xdna-driver/xrt/src/runtime_src/tools/scripts/xrtdeps.sh -docker \
    && rm -rf /var/lib/apt/lists/*
RUN cd /src/xdna-driver/xrt/build && ./build.sh -npu -opt -noctest \
    && apt-get update && apt-get install -y $(find /src/xdna-driver/xrt/build/Release -maxdepth 1 -name 'xrt_*base.deb' ! -name '*dev*') \
    && rm -rf /var/lib/apt/lists/*

RUN cd /src/xdna-driver/build && ./build.sh -release -nokmod -novxdna \
    && apt-get update && apt-get install -y $(find /src/xdna-driver/build/Release -maxdepth 1 -name 'xrt_plugin*.deb') \
    && rm -rf /var/lib/apt/lists/*

ENV XILINX_XRT=/opt/xilinx/xrt
ENV PATH=/opt/xilinx/xrt/bin:$PATH
ENV LD_LIBRARY_PATH=/opt/xilinx/xrt/lib
WORKDIR /work
