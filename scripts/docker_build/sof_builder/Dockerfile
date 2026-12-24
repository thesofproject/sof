# Copyright 2018 The Chromium Authors. All rights reserved.
# Use of this source code is governed by a BSD-style license that can be
# found in the LICENSE file.
#
# Defines a docker image that can build sound open firmware
#
# Usage:
# check out sof
# build docker image:
# docker build --build-arg UID=$(id -u) -t sof .
# docker run -it  -v <insert sof dir here>:/home/sof/workdir --user `id -u` sof
#
# For incremental builds:
# docker run -it  -v <insert sof dir here>:/home/sof/work/sof.git --user `id -u` sof ./incremental.sh
#

FROM ubuntu:26.04

# for non-interactive package install
ARG DEBIAN_FRONTEND=noninteractive

# Match zephyr python venv to avoid confusion
ENV PYTHON_VENV="/opt/python/venv"

RUN dpkg --add-architecture i386 && \
	apt-get update && \
	apt-get install -yq \
		autoconf \
		automake \
		bison \
		build-essential \
		clang \
		cmake \
		cppcheck \
		default-jre \
		device-tree-compiler \
		dos2unix \
        doxygen \
		flex \
		g++-multilib \
		gawk \
		gcc-multilib \
		gettext \
		gettext \
		git \
		gperf \
		graphviz \
		libasan8:i386 \
		libasound2-dev \
		libc6-dbg:i386 \
		libfuse3-dev:i386 \
		libglib2.0-dev \
		libjpeg-dev \
		libncurses-dev \
		libsamplerate0-dev \
		libsdl2-dev:i386 \
		libssl-dev \
		libstdc++6 \
		libstdc++6:i386 \
		libtool \
		libtool-bin \
		libubsan1:i386 \
		llvm \
		make \
		ninja-build \
		octave \
		octave-signal \
		pkg-config \
		python3 \
		python3-dev \
		python3-pip \
		python3-venv \
		sudo \
		unzip \
		valgrind \
		wget \
		xz-utils \
		zlib1g \
		zlib1g-dev

ARG CLONE_DEFAULTS="--depth 5"

# Install python packages in venv
RUN python3 -m venv ${PYTHON_VENV} && \
	${PYTHON_VENV}/bin/pip install \
		setuptools \
        urllib3 \
		jsonschema \
		west \
		'cmake>=3.21' \
		pyelftools

# Set up sof user
RUN useradd -ms /bin/bash sof && \
	echo sof ' ALL = NOPASSWD: ALL' > /etc/sudoers.d/sof && \
	chmod 0440 /etc/sudoers.d/sof && \
    chown -R sof:sof /home/sof && \
    chown -R sof:sof ${PYTHON_VENV} && \
    usermod -a -G dialout,sudo sof

# allow others to read/traverse sof home
RUN chmod o+rx /home/sof
ENV HOME /home/sof

USER sof

# Use ToT alsa utils for the latest topology patches.
# Note: For alsa-lib, set default library directory to /usr/lib/x86_64-linux-gnu.
#       By default it goes to /usr/lib64, but Ubuntu 20.04's default shared library
#       path does not have this. Typical build error is like,
# alsatplg: error while loading shared libraries: libatopology.so.2: cannot open shared object file: No such file or directory
RUN mkdir -p "${HOME}/work/alsa" && cd "${HOME}/work/alsa" && \
	git clone $CLONE_DEFAULTS https://github.com/thesofproject/alsa-lib.git && \
	git clone $CLONE_DEFAULTS https://github.com/thesofproject/alsa-utils.git && \
	cd "${HOME}/work/alsa/alsa-lib" && ./gitcompile --prefix=/usr --libdir=/usr/lib/x86_64-linux-gnu/ && sudo make install && \
	cd "${HOME}/work/alsa/alsa-utils" && ./gitcompile &&  sudo make install && \
	sudo chown -R sof:sof "$HOME" && \
	echo "Stage1: alsa-lib, alsa-utils are done!"

# log all hashes for each repo to a file
ARG SOF_WORK="${HOME}/work"
# FIXME: this will fail when any whitespace in SOF_WORK. bash array probably good option to consider
ARG REPOS="${SOF_WORK}/alsa/alsa-lib ${SOF_WORK}/alsa/alsa-utils"
ARG HASH_LIST="${SOF_WORK}/sof_docker_hash.txt"
RUN echo "Build date: $(date +%Y%m%d)" > "$HASH_LIST" && set -e && \
	for repo in $REPOS; do \
		cd "$repo"; pwd; git log --oneline -5; \
	done >> "$HASH_LIST" && \
	echo "Stage2: git versions saved."

# Create direcroties for the host machines sof directories to be mounted.
RUN mkdir -p $HOME/work/sof.git

ENV PATH="${PYTHON_VENV}/bin/:$PATH"
WORKDIR /home/sof/work/sof.git/

CMD ["/bin/bash", "-l"]
