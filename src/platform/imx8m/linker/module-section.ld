/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright 2025 NXP
 */
.module : ALIGN(4)
{
	KEEP(*(.module))
} >sdram0 :sdram0_phdr
