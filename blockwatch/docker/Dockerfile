# SPDX-License-Identifier: Apache-2.0
#
# A slim x86_64 Linux environment for the QNX SDP 8.0 host tools, for
# developers on macOS (including Apple silicon, via Rosetta) or Windows.
# The SDP itself is NOT in the image: it is mounted from the host at /qnx800,
# installed there by the QNX Software Center under your own licence.
#
#   docker build --platform linux/amd64 -t blockwatch-qnx-build docker/
#   scripts/qnx-docker.sh make TARGET=qnx
#
# Modelled on github.com/qnx-ports/build-files/tree/main/docker, minus the
# ROS 2 toolchain that this project does not need.
FROM --platform=linux/amd64 ubuntu:22.04

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        make python3 file bc ca-certificates openssh-client qemu-utils locales \
    && locale-gen en_US.UTF-8

ENV LANG=en_US.UTF-8 LC_ALL=en_US.UTF-8 QNX_SDP=/qnx800
WORKDIR /work
CMD ["bash"]
