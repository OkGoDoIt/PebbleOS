# SPDX-FileCopyrightText: 2026 Core Devices LLC
# SPDX-License-Identifier: Apache-2.0

set(speex_sources
  speex/libspeex/bits.c
  speex/libspeex/cb_search.c
  speex/libspeex/exc_10_16_table.c
  speex/libspeex/exc_10_32_table.c
  speex/libspeex/exc_20_32_table.c
  speex/libspeex/exc_5_256_table.c
  speex/libspeex/exc_5_64_table.c
  speex/libspeex/exc_8_128_table.c
  speex/libspeex/filters.c
  speex/libspeex/gain_table.c
  speex/libspeex/gain_table_lbr.c
  speex/libspeex/hexc_10_32_table.c
  speex/libspeex/hexc_table.c
  speex/libspeex/high_lsp_tables.c
  speex/libspeex/kiss_fft.c
  speex/libspeex/kiss_fftr.c
  speex/libspeex/lpc.c
  speex/libspeex/lsp.c
  speex/libspeex/lsp_tables_nb.c
  speex/libspeex/ltp.c
  speex/libspeex/modes.c
  speex/libspeex/modes_wb.c
  speex/libspeex/nb_celp.c
  speex/libspeex/quant_lsp.c
  speex/libspeex/sb_celp.c
  speex/libspeex/smallft.c
  speex/libspeex/speex.c
  speex/libspeex/speex_callbacks.c
  speex/libspeex/speex_header.c
  speex/libspeex/stereo.c
  speex/libspeex/vbr.c
  speex/libspeex/vorbis_psy.c
  speex/libspeex/vq.c
  speex/libspeex/window.c
)
# Use Speex's override points without changing the pinned submodule. Keep the speed/size
# tradeoff local to the encoder's hot translation units, with fixed-point wraparound.
if(CONFIG_SERVICE_AUDIO_COMPANION AND CONFIG_SOC_SF32LB52)
  foreach(kernel cb_search filters ltp vq)
    list(REMOVE_ITEM speex_sources speex/libspeex/${kernel}.c)
    list(APPEND speex_sources arm/${kernel}.c)
    set_property(SOURCE arm/${kernel}.c APPEND PROPERTY COMPILE_OPTIONS -O3 -fwrapv)
  endforeach()
endif()

set(speex_includes
  .
  speex/include
  speex/libspeex
)
set(speex_defines
  HAVE_CONFIG_H
  OS_SUPPORT_CUSTOM
  FIXED_POINT
  DISABLE_FLOAT_API
  DISABLE_VBR
  DISABLE_WARNINGS
  DISABLE_NOTIFICATIONS
)
# Wideband at 9800 or 16800 bit/s, complexity 1: both use 2388 bytes on a 32-bit target. Other modes
# take more (3940 at 12800 bit/s, 4958 at 27800), and Speex does not check the bound.
list(APPEND speex_defines
  "NB_ENC_STACK=3000"
  "NB_DEC_STACK=(1500*sizeof(spx_sig_t))"
)
set(speex_cflags
  -Wno-unused-but-set-variable
  -Wno-unused-variable
)
pbl_include_directories(${speex_includes})
pbl_library_named(speex)
pbl_library_kind(stlib)
pbl_library_sources(${speex_sources})
pbl_library_compile_definitions(${speex_defines})
pbl_library_compile_options(${speex_cflags})
