# Copyright (c) 2024 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0

# The DRC algorithm is in the aux1_drc library module, see ../lib_llext

sof_llext_build("drc"
	SOURCES ../drc.c
	LIB openmodules
)
