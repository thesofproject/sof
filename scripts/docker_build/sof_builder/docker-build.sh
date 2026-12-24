#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2026 Intel Corporation. All rights reserved.

tag="${1}"

if [ -z "${tag}" ]; then
    docker build --build-arg UID=$(id -u) -t thesofproject/sof-builder .
else
    docker build --build-arg UID=$(id -u) -t thesofproject/sof-builder:${tag} .
fi
