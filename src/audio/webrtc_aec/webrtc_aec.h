/* SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright(c) 2026 Intel Corporation.
 *
 * WebRTC Acoustic Echo Canceller (AEC) module for SOF (IPC4).
 *
 * Two input pins (resolved via IPC4 sink queue IDs):
 *   queue 0 (mic_src) — microphone capture (same pipeline as the sink)
 *   queue 1 (ref_src) — playback echo reference (from the render pipeline)
 * One output pin:
 *   sinks[0]          — echo-cancelled microphone
 *
 * Processing is delegated to a pluggable backend. Several backends can be
 * built in, the backend of an instance is selected in prepare():
 *   - Modern C++17 WebRTC AEC3 (webrtc_aec-aec3.c + webrtc_aec3_wrapper.cpp)
 *   - Classic Float MDF AEC    (webrtc_aec-aec.c)
 *   - Fixed-point AECm         (webrtc_aec-aecm.c)
 *   - Dependency-free stub     (webrtc_aec-stub.c)
 */
#ifndef __SOF_AUDIO_WEBRTC_AEC_H__
#define __SOF_AUDIO_WEBRTC_AEC_H__

#include <sof/audio/module_adapter/module/generic.h>
#include <zephyr/kernel.h>
#include <stdbool.h>
#include <stdint.h>

/* WebRTC AEC operates on 10 ms frames.
 * At 16 kHz: 160 samples/channel.
 * At 32 kHz: 320 samples/channel (resampled to/from 16 kHz).
 * At 48 kHz: 480 samples/channel (resampled to/from 16 kHz).
 */
#define WEBRTC_AEC_FRAME_SAMPLES_16K	160
#define WEBRTC_AEC_FRAME_SAMPLES_32K	320
#define WEBRTC_AEC_FRAME_SAMPLES_48K	480
#define WEBRTC_AEC_FRAME_SAMPLES_MAX	WEBRTC_AEC_FRAME_SAMPLES_48K

/* Minimum input and output FIFO capacity in 10 ms frames at the pipeline rate. */
#define WEBRTC_AEC_FIFO_BLOCKS		2

/* Alignment of the buffers carved from the prepare() allocation. */
#define WEBRTC_AEC_BUF_ALIGN		8

/* Maximum supported channel count per stream (mic or ref). */
#define WEBRTC_AEC_CHANNELS_MAX		4

/* Maximum DMA buffer alignment. */
#define WEBRTC_AEC_MEM_ALIGN		64

/*
 * IPC4 SOF_IPC4_SWITCH_CONTROL_PARAM_ID switch control IDs.
 * These match the 0-based order of Object.Control.mixer instances defined in
 * tools/topology/topology2/include/components/webrtc-aec.conf:
 *   mixer."1" (enable switch)           -> WEBRTC_AEC_CTL_ID_ENABLE
 *   mixer."2" (high suppression switch) -> WEBRTC_AEC_CTL_ID_HIGH_SUPPRESSION
 */
#define WEBRTC_AEC_CTL_ID_ENABLE		0
#define WEBRTC_AEC_CTL_ID_HIGH_SUPPRESSION	1
#define WEBRTC_AEC_CTL_NUM_ELEMS		1

/* Maximum microphone delay in webrtc_aec_config.mic_delay_ms */
#define WEBRTC_AEC_MIC_DELAY_MAX_MS		20

/* IPC4 param_id of the bytes control with struct webrtc_aec_config */
#define WEBRTC_AEC_CONFIG_PARAM_ID		1

/** \brief Backend identifiers, also the values of webrtc_aec_config.backend. */
enum webrtc_aec_backend_id {
	WEBRTC_AEC_ID_AUTO = 0,		/**< Select by the echo reference channel count */
	WEBRTC_AEC_ID_FLOAT = 1,	/**< Classic Float AEC */
	WEBRTC_AEC_ID_AEC3 = 2,		/**< AEC3 */
	WEBRTC_AEC_ID_AECM = 3,		/**< Fixed-point AECm */
	WEBRTC_AEC_ID_STUB = 4,		/**< Pass-through stub, not selectable */
};

/**
 * \brief Configuration of an instance, the payload of the bytes control.
 *
 * All fields are 32-bit little endian integers. Without a blob the
 * defaults come from Kconfig. A blob shorter than this struct sets only the
 * fields it contains, the rest keep the Kconfig defaults. The settings take
 * effect in the next prepare(), i.e. at the next stream start. Boolean
 * fields are zero for false and one for true. See tune/sof_webrtc_aec_blobs.m
 * for the blob generator.
 */
struct webrtc_aec_config {
	int32_t backend;		/**< enum webrtc_aec_backend_id */
	int32_t suppression;		/**< 0 - 2, AECm comfort noise, Float NLP mode, 2 AEC3 high */
	int32_t mic_delay_ms;		/**< 0 - 20, Float AEC and AEC3 microphone delay */
	int32_t downmix_ref;		/**< Downmix a multi-channel reference to mono */
	int32_t float_delay_ms;		/**< 0 - 15, Float AEC reference to echo delay */
	int32_t float_ref_gain;		/**< 1 - 256, Float AEC linear reference gain */
	int32_t float_linear_output;	/**< Float AEC without residual echo suppression */
	int32_t float_mu_permille;	/**< 0 - 1000, Float AEC step size, 0 for the default */
	int32_t float_delay_agnostic;	/**< Float AEC signal based delay estimation */
	int32_t aec3_delay_ms;		/**< 0 - 500, AEC3 nominal echo path delay */
	int32_t aec3_external_delay_est; /**< AEC3 uses aec3_delay_ms, no delay search */
	int32_t aec3_filter_blocks;	/**< 1 - 30, AEC3 refined filter length in 4 ms blocks */
	int32_t aec3_coarse_filter;	/**< AEC3 coarse filter output fallback */
	int32_t aec3_coarse_filter_blocks; /**< 0 - 30, coarse filter length, 0 for refined */
	int32_t aec3_linear_output;	/**< AEC3 without residual echo suppression */
	int32_t aec3_adapt_rate_pct;	/**< 10 - 100, AEC3 converged state adaptation speed */
	int32_t aec3_stereo_content_detect; /**< AEC3 stereo vs. dual mono content detector */
	int32_t aec3_arena_kb;		/**< 0 - 4096, AEC3 arena size in kB, 0 for the heap */
	int32_t aecm_delay_ms;		/**< 0 - 500, AECm nominal echo path delay */
	int32_t aecm_filter_len_ms;	/**< 32, 64 or 128, AECm filter length */
};

enum webrtc_aec_resamp_mode {
	WEBRTC_AEC_RESAMP_NONE = 0,
	WEBRTC_AEC_RESAMP_32_TO_16,
	WEBRTC_AEC_RESAMP_48_TO_16,
};

/* Fixed-point 48kHz <-> 16kHz resampler states (WebRTC APM SPL). */
struct webrtc_aec_state_48_to_16 {
	int32_t s_48_48[16];
	int32_t s_48_32[8];
	int32_t s_32_16[8];
};

struct webrtc_aec_state_16_to_48 {
	int32_t s_16_32[8];
	int32_t s_32_24[8];
	int32_t s_24_48[8];
};

/** \brief Per-channel downsampler state, 48 or 32 kHz to 16 kHz. */
union webrtc_aec_down_state {
	struct webrtc_aec_state_48_to_16 s48;	/**< WebRtcSpl_Resample48khzTo16khz() */
	int32_t s32[8];				/**< WebRtcSpl_DownsampleBy2() */
};

/** \brief Per-channel upsampler state, 16 kHz to 48 or 32 kHz. */
union webrtc_aec_up_state {
	struct webrtc_aec_state_16_to_48 s48;	/**< WebRtcSpl_Resample16khzTo48khz() */
	int32_t s32[8];				/**< WebRtcSpl_UpsampleBy2() */
};

/* Temporary buffer length of WebRtcSpl_Resample48khzTo16khz() and back. */
#define WEBRTC_AEC_RESAMP_TMP_LEN	512

#if CONFIG_WEBRTC_AEC_BACKEND_AEC3
#define WEBRTC_AEC_HAVE_ARENA 1
#else
#define WEBRTC_AEC_HAVE_ARENA 0
#endif

/* Maximum number of AEC3 instances with an arena at the same time. */
#define WEBRTC_AEC_ARENAS_MAX		4

/**
 * \brief Bump allocator arena for one AEC3 instance.
 *
 * The WebRTC C++ code cannot report an allocation failure without
 * exceptions, so a failed new panics the DSP. To fail gracefully the AEC3
 * backend allocates the whole instance memory as one block in prepare, where
 * a failure is returned as -ENOMEM, and builds the instance into it. Frees of
 * arena memory are ignored, the arena is rewound when the instance is
 * destroyed.
 */
struct webrtc_aec_arena {
	char *base;		/**< Arena start, NULL if not allocated */
	size_t size;		/**< Arena size in bytes */
	size_t used;		/**< Bytes used since the last rewind */
	size_t overflow;	/**< Bytes that did not fit and came from the heap */
	bool open;		/**< Allocations of the instance thread are served */
};

/**
 * \brief Memory context of one webrtc_aec instance.
 *
 * The WebRTC libraries call malloc() and free() without a context, so the
 * module enters its memory context around every backend call that may
 * allocate or free, see webrtc_aec_mem_enter(). The C library allocations
 * then go to the module allocator of this instance and are accounted here.
 */
struct webrtc_aec_mem {
	struct processing_module *mod;	/**< Module that owns the allocations */
	struct k_thread *prev_owner;	/**< Owner of the context entered before */
	size_t alloc_bytes;		/**< Bytes allocated since the last reset */
	struct webrtc_aec_arena arena;	/**< AEC3 arena, unused without one */
};

/**
 * struct webrtc_aec_backend - AEC backend operations.
 */
struct webrtc_aec_backend {
	const char *name;
	enum webrtc_aec_backend_id id;

	/* Allocate the backend data. Called from prepare(), before configure(). */
	int (*init)(struct processing_module *mod);

	/**
	 * Open/configure AEC state. Called from prepare() after init().
	 * @sample_rate_hz:    8000 or 16000
	 * @filter_len_ms:     adaptive filter length (32/64/128)
	 * @suppression:       CNG/NLP level 0..2
	 * @num_mic_channels:  capture microphone channel count (1..MAX)
	 * @num_ref_channels:  playback echo reference channel count (1..MAX)
	 */
	int (*configure)(struct processing_module *mod, int sample_rate_hz,
			 int filter_len_ms, int suppression,
			 int num_mic_channels, int num_ref_channels);

	/* Runtime update of suppression / echo mode. */
	int (*set_suppression)(struct processing_module *mod, bool high_suppression);

	/* Runtime update of nominal echo path delay (ms). */
	int (*set_delay)(struct processing_module *mod, int delay_ms);

	/* Optional metrics readback (ERL, ERLE in dB, estimated delay in ms). */
	int (*get_metrics)(struct processing_module *mod,
			   int *erl_db, int *erle_db, int *delay_ms);

	/**
	 * Process one 10 ms frame (per-channel S16 mic + ref -> S16 out).
	 * All arrays are mono; caller provides per-channel slices.
	 * @mic:  mic input S16 samples (frame_samples)
	 * @ref:  echo reference S16 samples (frame_samples)
	 * @out:  denoised output S16 samples (frame_samples)
	 * @ch:   mic channel index (for multi-channel instances)
	 */
	int (*process_ch)(struct processing_module *mod,
			  const int16_t *mic, const int16_t *ref, int16_t *out,
			  int frame_samples, int ch);

	/**
	 * Process complete multi-channel 10 ms frame (supports asymmetric R x C).
	 * If provided, called instead of per-channel process_ch loop.
	 * @mic:               array of mic channel pointers (num_mic_channels)
	 * @ref:               array of echo reference channel pointers (num_ref_channels)
	 * @out:               array of output channel pointers (num_mic_channels)
	 * @frame_samples:     samples per channel at proc_rate
	 * @num_mic_channels:  number of mic/output channels
	 * @num_ref_channels:  number of echo reference channels
	 */
	int (*process_frame)(struct processing_module *mod,
			     const int16_t *const *mic,
			     const int16_t *const *ref,
			     int16_t *const *out,
			     int frame_samples,
			     int num_mic_channels, int num_ref_channels);

	/*
	 * Tear down all state from init() and configure(). Called from reset()
	 * and free(), the next prepare() calls init() and configure() again.
	 */
	int (*free)(struct processing_module *mod);
};

/**
 * struct webrtc_aec_comp_data - webrtc_aec module private data.
 */
struct webrtc_aec_comp_data {
	const struct webrtc_aec_backend *backend;
	void *backend_data;

	/* Runtime ALSA mixer controls */
	bool enabled;          /* master bypass switch (WEBRTC_AEC_CTL_ID_ENABLE) */
	bool high_suppression; /* suppression switch (WEBRTC_AEC_CTL_ID_HIGH_SUPPRESSION) */
	struct webrtc_aec_config config; /* bytes control, used in prepare() */
	int delay_ms;          /* echo path delay (ms) of the backend, set in prepare */
	bool downmix_ref;      /* downmix multi-ch ref to mono before backend */
	bool downmix_mic;      /* average multi-ch mic to mono for a mono output */

	/* Source routing (resolved in prepare / process). */
	int mic_src;          /* index into sources[] for microphone */
	int ref_src;          /* index into sources[] for echo reference */

	/* Negotiated format. */
	int rate;             /* pipeline sample rate (Hz) */
	int proc_rate;        /* AEC processing rate (8000 or 16000 Hz) */
	int mic_in_channels;  /* microphone source channel count */
	int mic_channels;     /* processed microphone / output channel count */
	int ref_channels;     /* playback reference channel count */
	int effective_ref_ch; /* ref channels fed to backend (1 if downmixed) */
	int mic_frame_bytes;  /* bytes per pipeline frame on mic input */
	int ref_frame_bytes;  /* bytes per pipeline frame on ref input */
	int out_frame_bytes;
	bool mic_is_s32;      /* true for S32_LE mic input */
	bool ref_is_s32;      /* true for S32_LE ref input */
	bool out_is_s32;      /* true for S32_LE sink output */
	enum webrtc_aec_resamp_mode resamp_mode;

	/* Processing frame size at pipeline rate. */
	int frame_samples;    /* pipeline frames per 10 ms */

	/* Accumulation and lookahead FIFO state. */
	int buffered_in_frames;
	int buffered_out_frames;

	/*
	 * Buffers allocated in prepare() as one block for the negotiated channel
	 * counts and rate, freed in reset(). The FIFOs hold fifo_frames frames
	 * at the pipeline rate, the 16 kHz buffers and the resampler states
	 * exist only when resampling.
	 */
	void *bufs;           /* the single allocation that holds all below */
	int fifo_frames;      /* per-channel capacity of mic_buf, ref_buf, out_fifo */
	int16_t *mic_buf[WEBRTC_AEC_CHANNELS_MAX];  /* mic_channels */
	int16_t *ref_buf[WEBRTC_AEC_CHANNELS_MAX];  /* ref_channels */
	int16_t *out_fifo[WEBRTC_AEC_CHANNELS_MAX]; /* mic_channels */
	int16_t *mic16[WEBRTC_AEC_CHANNELS_MAX];    /* mic_channels */
	int16_t *ref16[WEBRTC_AEC_CHANNELS_MAX];    /* ref_channels */
	int16_t *out16[WEBRTC_AEC_CHANNELS_MAX];    /* mic_channels */
	union webrtc_aec_down_state *mic_down;      /* mic_channels */
	union webrtc_aec_down_state *ref_down;      /* ref_channels */
	union webrtc_aec_up_state *out_up;          /* mic_channels */
	int32_t *resamp_tmpmem;   /* WEBRTC_AEC_RESAMP_TMP_LEN, 48 kHz only */

	/* Memory context for the backend allocations. */
	struct webrtc_aec_mem mem;

	/* Ref stream liveness. */
	bool last_ref_ok;
	bool ref_mismatch_warned;

	bool configured;
};

/* Backends exported by the built backend translation units. */
extern const struct webrtc_aec_backend webrtc_aec_backend_float;
extern const struct webrtc_aec_backend webrtc_aec_backend_aec3;
extern const struct webrtc_aec_backend webrtc_aec_backend_aecm;
extern const struct webrtc_aec_backend webrtc_aec_backend_stub;

#if !defined(CONFIG_COMP_WEBRTC_AEC_STUB)
/**
 * \brief Enter the memory context of an instance in the current thread.
 *
 * Until webrtc_aec_mem_exit(), the WebRTC library allocations of this
 * thread go to the instance. The calls are serialized by IPC, the thread
 * check keeps other threads, e.g. processing of other instances, from using
 * the context.
 *
 * \param[in] mem Memory context of the instance
 * \return The previous context, pass it to webrtc_aec_mem_exit()
 */
struct webrtc_aec_mem *webrtc_aec_mem_enter(struct webrtc_aec_mem *mem);

/**
 * \brief Restore the memory context that was current before entering.
 * \param[in] prev Return value of the matching webrtc_aec_mem_enter()
 */
void webrtc_aec_mem_exit(struct webrtc_aec_mem *prev);
#else
static inline struct webrtc_aec_mem *webrtc_aec_mem_enter(struct webrtc_aec_mem *mem)
{
	(void)mem;
	return NULL;
}

static inline void webrtc_aec_mem_exit(struct webrtc_aec_mem *prev) { (void)prev; }
#endif

#if WEBRTC_AEC_HAVE_ARENA
/**
 * \brief Allocate the AEC3 arena, keeps an existing arena of the same size.
 * \param[in] mem  Memory context of the instance
 * \param[in] size Arena size in bytes
 * \return 0 on success, -ENOMEM if the heap has no room for the arena or
 *         WEBRTC_AEC_ARENAS_MAX arenas exist already
 */
int webrtc_aec_arena_alloc(struct webrtc_aec_mem *mem, size_t size);

/**
 * \brief Free the AEC3 arena. Destroy the instance in it first.
 * \param[in] mem Memory context of the instance
 */
void webrtc_aec_arena_free(struct webrtc_aec_mem *mem);

/**
 * \brief Rewind the arena and serve the context allocations from it.
 * The previous instance in the arena must have been destroyed. The context
 * must have been entered.
 * \param[in] mem Memory context of the instance
 */
void webrtc_aec_arena_open(struct webrtc_aec_mem *mem);

/**
 * \brief Stop serving allocations from the arena.
 * \param[in] mem Memory context of the instance
 */
void webrtc_aec_arena_close(struct webrtc_aec_mem *mem);
#endif

#endif /* __SOF_AUDIO_WEBRTC_AEC_H__ */
