# SPDX-License-Identifier: BSD-3-Clause

if(CONFIG_COMP_ULTRASOUND_TX OR CONFIG_COMP_ULTRASOUND_RX)
	add_local_sources(sof ultrasound_common.c)
endif()

if(CONFIG_COMP_ULTRASOUND_TX STREQUAL "m" AND DEFINED CONFIG_LLEXT)
	add_subdirectory(llext_tx ${PROJECT_BINARY_DIR}/ultrasound_tx_llext)
	add_dependencies(app ultrasound_tx)
elseif(CONFIG_COMP_ULTRASOUND_TX)
	add_local_sources(sof ultrasound_tx.c)
endif()

if(CONFIG_COMP_ULTRASOUND_RX STREQUAL "m" AND DEFINED CONFIG_LLEXT)
	add_subdirectory(llext_rx ${PROJECT_BINARY_DIR}/ultrasound_rx_llext)
	add_dependencies(app ultrasound_rx)
elseif(CONFIG_COMP_ULTRASOUND_RX)
	add_local_sources(sof ultrasound_rx.c)
endif()
