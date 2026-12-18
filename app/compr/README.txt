Cadence Codec Configuration Overlays
=====================================

This directory contains Kconfig overlay files for enabling Cadence codec support
in SOF firmware builds.

Prerequisites
-------------
The Cadence codec libraries are built for a specific HiFi version and are not
binary compatible between HiFi versions. They must be placed in the cadence_libs
directory, one level up from the SOF project directory, in a subdirectory
matching the HiFi version of the DSP:
  sof/../cadence_libs/hifi4/   - ACE1.x (MTL), ACE2.x (LNL), ACE3.x (PTL, WCL)
  sof/../cadence_libs/hifi5/   - ACE4.x (NVL, NVL-S)

The directory is selected by CONFIG_CADENCE_CODEC_LIB_DIR based on the platform
and can be overridden, for example:
  CONFIG_CADENCE_CODEC_LIB_DIR="/path/to/my/libs"

The libraries are looked up by their default names (xa_aac_dec.a, xa_flac_dec.a,
xa_mp3_dec.a, xa_mp3_enc.a, xa_vorbis_dec.a). A library can also be given with a
full path, for example:
  CONFIG_CADENCE_CODEC_AAC_DEC_LIB="/path/to/xa_aac_dec.a"

Available Overlay Files
-----------------------
cadence.conf      - Base Cadence codec module only (no individual codecs)
mp3.conf          - MP3 decoder and encoder
aac.conf          - AAC decoder
vorbis.conf       - Vorbis decoder
pcm.conf          - PCM (WAV) decoder
flac.conf         - FLAC decoder
all_codecs.conf   - All supported codecs (MP3, AAC, Vorbis, FLAC, PCM)

Usage Examples
--------------
Use with scripts/xtensa-build-zephyr.py via -o parameter:

# Base module only (e.g., for Tiger Lake)
scripts/xtensa-build-zephyr.py tgl -o app/compr/cadence.conf

# Single codec
scripts/xtensa-build-zephyr.py mtl -o app/compr/mp3.conf

# Multiple codecs (use separate -o for each)
scripts/xtensa-build-zephyr.py mtl -o app/compr/mp3.conf -o app/compr/aac.conf

# All codecs
scripts/xtensa-build-zephyr.py mtl -o app/compr/all_codecs.conf

For more information about Cadence codecs, see the SOF documentation.
