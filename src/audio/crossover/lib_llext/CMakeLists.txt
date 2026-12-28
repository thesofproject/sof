# Copyright (c) 2026 Intel Corporation.
# SPDX-License-Identifier: Apache-2.0

# Crossover filter library, shared by the crossover and multiband DRC
# modules. It depends on the aux2_iir library module.

sof_llext_build("aux1_crossover"
	SOURCES crossover_lib.c
		../crossover_common.c
	LIB openmodules
)
