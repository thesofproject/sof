/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright 2025 NXP
 */
SECTION_PROLOGUE(.module,,)
{
	/* no trailing ALIGN(), rimage needs a whole number of table entries */
	KEEP (*(.module))
} GROUP_ROM_LINK_IN(RAMABLE_REGION, ROMABLE_REGION)
