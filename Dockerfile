# SPDX-License-Identifier: Apache-2.0
FROM ubuntu:26.04

RUN apt-get update && apt-get install -y \
    build-essential \
    ninja-build \
    cmake \
    sudo \
    ccache \
    wget \
    curl \
    jq \
    git \
    ca-certificates \
    python3 \
    python3-venv \
    software-properties-common \
    ripgrep \
    tmux \
    vim

RUN useradd -u 1001 -m pllvm
USER pllvm
WORKDIR /home/pllvm
