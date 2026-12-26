// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation.

#include <sof/audio/component.h>
#include <sof/audio/audio_stream.h>
#include <sof/math/auditory.h>
#include <sof/math/icomplex32.h>
#include <sof/math/matrix.h>
#include <sof/math/numbers.h>
#include <sof/math/sqrt.h>
#include <sof/math/trig.h>
#include <sof/math/window.h>
#include <zephyr/logging/log.h>

#include "phase_vocoder.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#if STFT_DEBUG
extern FILE *stft_debug_fft_in_fh;
extern FILE *stft_debug_fft_out_fh;
extern FILE *stft_debug_ifft_out_fh;

static void debug_print_to_file_real(FILE *fh, struct icomplex32 *c, int n)
{
	for (int i = 0; i < n; i++)
		fprintf(fh, "%d\n", c[i].real);
}

static void debug_print_to_file_complex(FILE *fh, struct icomplex32 *c, int n)
{
	for (int i = 0; i < n; i++)
		fprintf(fh, "%d %d\n", c[i].real, c[i].imag);
}
#endif

LOG_MODULE_REGISTER(phase_vocoder_common, CONFIG_SOF_LOG_LEVEL);

static int stft_get_num_ffts_avail(struct phase_vocoder_state *state, int channel)
{
	struct phase_vocoder_buffer *ibuf = &state->ibuf[channel];
	struct phase_vocoder_fft *fft = &state->fft;

	/* Wait for FFT hop size of new data */
	return ibuf->s_avail / fft->fft_hop_size;
}

static void stft_do_fft(struct phase_vocoder_state *state, int ch)
{
	struct phase_vocoder_fft *fft = &state->fft;

	/* Copy data to FFT input buffer from overlap buffer and from new samples buffer */
	phase_vocoder_fill_fft_buffer(state, ch);

	/* Window function */
	phase_vocoder_apply_window(state);

#if STFT_DEBUG
	debug_print_to_file_real(stft_debug_fft_in_fh, fft->fft_buf, fft->fft_size);
#endif

	/* Compute FFT. A full scale s16 sine input with 2^N samples period in low
	 * part of s32 real part and zero imaginary part gives to output about 0.5
	 * full scale 32 bit output to real and imaginary. The scaling is same for
	 * all FFT sizes.
	 */
	fft_execute_32(fft->fft_plan, false);

#if STFT_DEBUG
	debug_print_to_file_complex(stft_debug_fft_out_fh, fft->fft_out, fft->fft_size);
#endif
}

static int stft_do_ifft(struct phase_vocoder_state *state, int ch)
{
	struct phase_vocoder_fft *fft = &state->fft;

	/* Compute IFFT */
	fft_execute_32(fft->ifft_plan, true);

#if STFT_DEBUG
	debug_print_to_file_complex(stft_debug_ifft_out_fh, fft->fft_buf, fft->fft_size);
#endif

	/* Window function */
	phase_vocoder_apply_window(state);

	/* Copy to output buffer */
	return phase_vocoder_overlap_add_ifft_buffer(state, ch);
}

/**
 * stft_convert_to_polar() - Convert FFT output to polar format
 * @fft: FFT state containing the FFT output buffer and parameters as Q1.31.
 * @polar_data: Output buffer for polar data, size is half of FFT size.
 *              Magnitude is Q2.30 and phase is Q5.27.
 */
static void stft_convert_to_polar(struct phase_vocoder_fft *fft, struct ipolar32 *polar_data)
{
	int i;

	/* Get magnitude and phase, convert phase from Q3.29 to Q5.27. */
	for (i = 0; i < fft->half_fft_size; i++) {
		sofm_icomplex32_to_polar(&fft->fft_out[i], &polar_data[i]);
		polar_data[i].angle = Q_SHIFT_RND(polar_data[i].angle, 29, 27);
	}
}

/**
 * stft_convert_to_complex() - Convert polar data back to complex format for IFFT
 * @polar_data: Input polar data, size is half of FFT size.
 *              Magnitude is Q2.30 and phase is Q5.27.
 * @fft: FFT state containing the output buffer where complex data will
 *       be stored and parameters as Q1.31.
 */
static void stft_convert_to_complex(struct ipolar32 *polar_data, struct phase_vocoder_fft *fft)
{
	int i;

	/* Convert phase from Q5.27 to Q3.29, and then to (re, im) complex format as Q1.31*/
	for (i = 0; i < fft->half_fft_size; i++) {
		polar_data[i].angle = Q_SHIFT_LEFT(polar_data[i].angle, 27, 29);
		sofm_ipolar32_to_complex(&polar_data[i], &fft->fft_out[i]);
	}
}

static void stft_apply_fft_symmetry(struct phase_vocoder_fft *fft)
{
	int i, j, k;

	j = 2 * fft->half_fft_size - 2;
	for (i = fft->half_fft_size; i < fft->fft_size; i++) {
		k = j - i;
		fft->fft_out[i].real = fft->fft_out[k].real;
		fft->fft_out[i].imag = -fft->fft_out[k].imag;
	}
}

/**
 * phase_vocoder_normalize_counters - Prevent int32 overflow in frame counters
 *
 * The interpolation fraction depends on (num_output_ifft * speed) mod 2^29.
 * By subtracting a multiple of the fraction cycle period from num_output_ifft
 * (and the corresponding integer amount from num_input_fft), the fraction is
 * preserved exactly while keeping both counters small.
 */
static void phase_vocoder_normalize_counters(struct phase_vocoder_state *state, int32_t speed)
{
	int32_t g;
	int32_t output_period;
	int32_t delta_output;
	int64_t delta_input_scaled;

	if (state->num_output_ifft < (1 << 28))
		return;

	/* The fraction cycle repeats every (2^29 / gcd(speed, 2^29)) output IFFTs */
	g = gcd(speed, 1 << 29);
	output_period = (1 << 29) / g;

	/* Subtract the largest multiple of output_period that fits */
	delta_output = (state->num_output_ifft / output_period) * output_period;
	if (!delta_output)
		return;

	/* delta_output * speed is a multiple of 2^29 by construction,
	 * so the interpolation fraction is exactly preserved.
	 */
	delta_input_scaled = (int64_t)delta_output * speed;

	state->num_output_ifft -= delta_output;
	state->num_input_fft -= (int32_t)(delta_input_scaled >> 29);
}

static void phase_vocoder_interpolation_parameters(struct phase_vocoder_comp_data *cd)
{
	struct phase_vocoder_state *state = &cd->state;
	int64_t input_frame_num_frac;
	int32_t input_frame_num_floor;

	phase_vocoder_normalize_counters(state, cd->state.speed);

	input_frame_num_frac = (int64_t)state->num_output_ifft * cd->state.speed; /* Q31.29 */
	input_frame_num_floor = (int32_t)(input_frame_num_frac >> 29); /* Use floor, not round */
	state->num_input_fft_to_use = input_frame_num_floor + 1;
	state->interpolate_fraction = input_frame_num_frac - ((int64_t)input_frame_num_floor << 29);
}

#if 0
static int32_t unwrap_angle(int32_t angle)
{
	if (angle > PHASE_VOCODER_PI_Q28)
		return angle - PHASE_VOCODER_TWO_PI_Q28;
	else if (angle < -PHASE_VOCODER_PI_Q28)
		return angle + PHASE_VOCODER_TWO_PI_Q28;
	else
		return angle;
}
#endif

static int32_t unwrap_angle_q27(int32_t angle)
{
	while (angle > PHASE_VOCODER_PI_Q27)
		angle -= PHASE_VOCODER_TWO_PI_Q27;

	while (angle < -PHASE_VOCODER_PI_Q27)
		angle += PHASE_VOCODER_TWO_PI_Q27;

	return angle;
}

void phase_vocoder_reset_for_new_speed(struct phase_vocoder_comp_data *cd)
{
	struct phase_vocoder_state *state = &cd->state;
	struct phase_vocoder_polar *polar = &state->polar;
	struct phase_vocoder_fft *fft = &state->fft;
	struct ipolar32 *polar_prev_ch;
	int32_t *angle_delta_prev_ch;
	int32_t *output_phase_ch;
	int ch, i;

	state->speed = cd->speed_ctrl;

	/* Keep num_input_fft at 1, not 0, to avoid re-entering the first
	 * analysis FFT cold-start path. That path sets angle_delta to the
	 * absolute phase angle (not a delta between frames). For non-unity
	 * speeds, multiple IFFTs are produced per input FFT, and the
	 * absolute angle gets repeatedly accumulated into output_phase
	 * causing random inter-bin phase incoherence and gain variation.
	 *
	 * By setting num_input_fft = 1 the existing polar, angle_delta,
	 * and output_phase state from the last processing step is preserved.
	 * These contain proper phase deltas, so interpolation continues
	 * correctly at the new speed.
	 */
	state->num_input_fft = 1;
	state->num_output_ifft = 0;

	/* Re-anchor synthesis phase so the first post-reset IFFT lands
	 * output_phase back on polar_prev.angle (the steady-state invariant).
	 * Between speed changes output_phase advances by one analysis-hop
	 * delta per output IFFT regardless of speed, so at speed != 1 it
	 * drifts away from the true polar angle; and each reset also adds
	 * one extra angle_delta_prev on the first no-consume IFFT. If not done,
	 * both accumulate across interactive speed changes as a per-bin
	 * phase offset that smears transients and dulls the sound.
	 */
	for (ch = 0; ch < cd->process_channels; ch++) {
		polar_prev_ch = polar->polar_prev[ch];
		angle_delta_prev_ch = polar->angle_delta_prev[ch];
		output_phase_ch = polar->output_phase[ch];
		if (!polar_prev_ch || !angle_delta_prev_ch || !output_phase_ch)
			continue;

		for (i = 0; i < fft->half_fft_size; i++)
			output_phase_ch[i] =
				unwrap_angle_q27(polar_prev_ch[i].angle - angle_delta_prev_ch[i]);
	}
}

static void copy_polar_angles(int32_t *angle_delta_ch, struct ipolar32 *polar_data_ch,
			      int num_angles)
{
	int i;

	for (i = 0; i < num_angles; i++)
		angle_delta_ch[i] = polar_data_ch[i].angle;
}

// TODO: Civilized input and output counters reset to prevent int32_t wrap
static int stft_do_fft_ifft(const struct processing_module *mod)
{
	struct phase_vocoder_comp_data *cd = module_get_private_data(mod);
	struct phase_vocoder_state *state = &cd->state;
	struct phase_vocoder_polar *polar = &state->polar;
	struct phase_vocoder_fft *fft = &state->fft;
	struct ipolar32 *polar_data_prev_ch;
	struct ipolar32 *polar_data_ch;
	int32_t *angle_delta_prev_ch;
	int32_t *angle_delta_ch;
	int32_t *output_phase_ch;
	int32_t one_minus_frac;
	int32_t frac;
	int32_t p1, p2;
	int32_t a;
	const size_t polar_fft_half_bytes = sizeof(struct ipolar32) * fft->half_fft_size;
	const size_t int32_fft_half_bytes = sizeof(int32_t) * fft->half_fft_size;
	int num_fft;
	int ret = 0;
	int ch;
	int i;

	num_fft = stft_get_num_ffts_avail(state, 0);
	if (!num_fft)
		return 0;

	/* First analysis FFT */
	if (!state->num_input_fft) {
		for (ch = 0; ch < cd->process_channels; ch++) {
			stft_do_fft(state, ch);

			/* Convert half-FFT to polar. Magnitude is Q2.30 and phase
			 * angle is Q5.27.
			 */
			polar_data_ch = polar->polar[ch]; /* struct ipolar32 */
			stft_convert_to_polar(&state->fft, polar_data_ch);

			/* Initialize output phase directly to the absolute phase
			 * of the first frame. This avoids the accumulation path
			 * which would double-count the initial phase when it
			 * later moves from angle_delta to angle_delta_prev.
			 */
			output_phase_ch = polar->output_phase[ch];
			copy_polar_angles(output_phase_ch, polar_data_ch, fft->half_fft_size);

			/* Initialize prev polar to same data so magnitude
			 * interpolation works before second FFT is consumed.
			 * Leave angle_delta and angle_delta_prev at zero so the
			 * phase does not advance until real deltas are computed.
			 */
			memcpy(polar->polar_prev[ch], polar_data_ch, polar_fft_half_bytes);
		}
		state->num_input_fft++;
		num_fft--;
	}

	phase_vocoder_interpolation_parameters(cd);
	while (state->num_input_fft < state->num_input_fft_to_use && num_fft > 0) {
		for (ch = 0; ch < cd->process_channels; ch++) {
			stft_do_fft(state, ch);

			/* Update previous polar data.
			 * Note: Not using memcpy_s() since this is hot algorithm code.
			 */
			polar_data_prev_ch = polar->polar_prev[ch];
			polar_data_ch = polar->polar[ch];
			memcpy(polar_data_prev_ch, polar_data_ch, polar_fft_half_bytes);

			/* Convert half-FFT to polar. Magnitude is Q2.30 and phase
			 * angle is Q5.27.
			 */
			stft_convert_to_polar(&state->fft, polar_data_ch);

			/* Update previous delta phase data */
			angle_delta_ch = polar->angle_delta[ch];
			angle_delta_prev_ch = polar->angle_delta_prev[ch];
			memcpy(angle_delta_prev_ch, angle_delta_ch, int32_fft_half_bytes);

			/* Calculate new delta phase */
			for (i = 0; i < fft->half_fft_size; i++) {
				a = polar_data_ch[i].angle - polar_data_prev_ch[i].angle;
				angle_delta_ch[i] = unwrap_angle_q27(a);
			}
		}
		state->num_input_fft++;
		num_fft--;
	}

	if (state->num_input_fft < state->num_input_fft_to_use)
		return 0;

	/* Interpolate IFFT frame */
	frac = state->interpolate_fraction;
	one_minus_frac = PHASE_VOCODER_ONE_Q29 - frac;

	for (ch = 0; ch < cd->process_channels; ch++) {
		polar_data_prev_ch = polar->polar_prev[ch];
		polar_data_ch = polar->polar[ch];
		angle_delta_ch = polar->angle_delta[ch];
		angle_delta_prev_ch = polar->angle_delta_prev[ch];
		output_phase_ch = polar->output_phase[ch];

		for (i = 0; i < fft->half_fft_size; i++) {
			p1 = Q_MULTSR_32X32((int64_t)one_minus_frac,
					    polar_data_prev_ch[i].magnitude, 29, 30, 30);
			p2 = Q_MULTSR_32X32((int64_t)frac, polar_data_ch[i].magnitude, 29, 30, 30);
			polar->polar_tmp[i].magnitude = p1 + p2;

			a = output_phase_ch[i];
			p1 = Q_MULTSR_32X32((int64_t)one_minus_frac, angle_delta_prev_ch[i], 29, 27,
					    27);
			p2 = Q_MULTSR_32X32((int64_t)frac, angle_delta_ch[i], 29, 27, 27);
			a = output_phase_ch[i] + p1 + p2;
			output_phase_ch[i] = unwrap_angle_q27(a);
			polar->polar_tmp[i].angle = output_phase_ch[i];
		}

		/* Convert back to (re, im) complex, and fix upper part */
		stft_convert_to_complex(polar->polar_tmp, &state->fft);
		stft_apply_fft_symmetry(&state->fft);
		ret = stft_do_ifft(state, ch);
		if (ret) {
			LOG_ERR_COMP(mod->dev, "IFFT failure, check output overlap-add buffer size");
			return ret;
		}
	}

	LOG_DBG_COMP(mod->dev, "no = %d, ni = %d, frac = %d", state->num_output_ifft,
		 state->num_input_fft, frac);
	state->num_output_ifft++;
	state->first_output_ifft_done = true;
	return 0;
}

static int phase_vocoder_check_fft_run_need(struct phase_vocoder_comp_data *cd)
{
	return cd->state.obuf[0].s_avail < cd->state.fft.fft_hop_size;
}

#if CONFIG_FORMAT_S32LE || CONFIG_FORMAT_S24LE
static int phase_vocoder_output_zeros_s32(struct phase_vocoder_comp_data *cd, struct sof_sink *sink,
					  int frames)
{
	int32_t *y, *y_start, *y_end;
	int samples = frames * cd->stream_channels;
	size_t bytes = samples * sizeof(int32_t);
	int samples_without_wrap;
	size_t y_size;
	int ret;

	/* Get pointer to sink data in circular buffer, buffer start and size. */
	ret = sink_get_buffer_s32(sink, bytes, &y, &y_start, &y_size);
	if (ret)
		return ret;

	/* Set helper pointers to buffer end for wrap check. Then loop until all
	 * samples are processed.
	 */
	y_end = y_start + y_size;
	while (samples) {
		/* Find out samples to process before first wrap or end of data. */
		samples_without_wrap = y_end - y;
		samples_without_wrap = MIN(samples_without_wrap, samples);
		memset(y, 0, samples_without_wrap * sizeof(int32_t));
		y += samples_without_wrap;

		/* Check for wrap */
		if (y >= y_end)
			y -= y_size;

		/* Update processed samples count for next loop iteration. */
		samples -= samples_without_wrap;
	}

	/* Update the source and sink for bytes consumed and produced. Return success. */
	sink_commit_buffer(sink, bytes);
	return 0;
}
#endif

#if CONFIG_FORMAT_S32LE
static int phase_vocoder_s32(const struct processing_module *mod, struct sof_source *source,
			     struct sof_sink *sink, uint32_t source_frames, uint32_t sink_frames)
{
	struct phase_vocoder_comp_data *cd = module_get_private_data(mod);
	int ret;

	if (phase_vocoder_check_fft_run_need(cd)) {
		/* Get samples from source buffer */
		ret = phase_vocoder_source_s32(cd, source, source_frames);
		if (ret)
			return ret;

		/* Do STFT, processing and inverse STFT */
		ret = stft_do_fft_ifft(mod);
		if (ret)
			return ret;
	}

	/* Get samples from source buffer */
	if (cd->state.first_output_ifft_done)
		ret = phase_vocoder_sink_s32(cd, sink, sink_frames);
	else
		ret = phase_vocoder_output_zeros_s32(cd, sink, sink_frames);

	return ret;
}
#endif /* CONFIG_FORMAT_S32LE */

#if CONFIG_FORMAT_S24LE
static int phase_vocoder_s24(const struct processing_module *mod, struct sof_source *source,
			     struct sof_sink *sink, uint32_t source_frames, uint32_t sink_frames)
{
	struct phase_vocoder_comp_data *cd = module_get_private_data(mod);
	int ret;

	if (phase_vocoder_check_fft_run_need(cd)) {
		/* Get samples from source buffer */
		ret = phase_vocoder_source_s24(cd, source, source_frames);
		if (ret)
			return ret;

		/* Do STFT, processing and inverse STFT */
		ret = stft_do_fft_ifft(mod);
		if (ret)
			return ret;
	}

	/* Get samples from source buffer */
	if (cd->state.first_output_ifft_done)
		ret = phase_vocoder_sink_s24(cd, sink, sink_frames);
	else
		/* Use the s32 function */
		ret = phase_vocoder_output_zeros_s32(cd, sink, sink_frames);

	return ret;
}
#endif /* CONFIG_FORMAT_S24LE */

#if CONFIG_FORMAT_S16LE
static int phase_vocoder_output_zeros_s16(struct phase_vocoder_comp_data *cd, struct sof_sink *sink,
					  int frames)
{
	int16_t *y, *y_start, *y_end;
	int samples = frames * cd->stream_channels;
	size_t bytes = samples * sizeof(int16_t);
	int samples_without_wrap;
	size_t y_size;
	int ret;

	/* Get pointer to sink data in circular buffer, buffer start and size. */
	ret = sink_get_buffer_s16(sink, bytes, &y, &y_start, &y_size);
	if (ret)
		return ret;

	/* Set helper pointers to buffer end for wrap check. Then loop until all
	 * samples are processed.
	 */
	y_end = y_start + y_size;
	while (samples) {
		/* Find out samples to process before first wrap or end of data. */
		samples_without_wrap = y_end - y;
		samples_without_wrap = MIN(samples_without_wrap, samples);
		memset(y, 0, samples_without_wrap * sizeof(int16_t));
		y += samples_without_wrap;

		/* Check for wrap */
		if (y >= y_end)
			y -= y_size;

		/* Update processed samples count for next loop iteration. */
		samples -= samples_without_wrap;
	}

	/* Update the source and sink for bytes consumed and produced. Return success. */
	sink_commit_buffer(sink, bytes);
	return 0;
}

static int phase_vocoder_s16(const struct processing_module *mod, struct sof_source *source,
			     struct sof_sink *sink, uint32_t source_frames, uint32_t sink_frames)
{
	struct phase_vocoder_comp_data *cd = module_get_private_data(mod);
	int ret;

	if (phase_vocoder_check_fft_run_need(cd)) {
		/* Get samples from source buffer */
		ret = phase_vocoder_source_s16(cd, source, source_frames);
		if (ret)
			return ret;

		/* Do STFT, processing and inverse STFT */
		ret = stft_do_fft_ifft(mod);
		if (ret)
			return ret;
	}

	/* Get samples from source buffer */
	if (cd->state.first_output_ifft_done)
		ret = phase_vocoder_sink_s16(cd, sink, sink_frames);
	else
		ret = phase_vocoder_output_zeros_s16(cd, sink, sink_frames);

	return ret;
}
#endif /* CONFIG_FORMAT_S16LE */

/* This struct array defines the used processing functions for
 * the PCM formats.
 */
const struct phase_vocoder_proc_fnmap phase_vocoder_functions[] = {
#if CONFIG_FORMAT_S16LE
	{SOF_IPC_FRAME_S16_LE, phase_vocoder_s16},
#endif
#if CONFIG_FORMAT_S24LE
	{SOF_IPC_FRAME_S24_4LE, phase_vocoder_s24},
#endif
#if CONFIG_FORMAT_S32LE
	{SOF_IPC_FRAME_S32_LE, phase_vocoder_s32},
#endif
};

/**
 * phase_vocoder_find_proc_func() - Find suitable processing function.
 * @src_fmt: Enum value for PCM format.
 *
 * This function finds the suitable processing function to use for
 * the used PCM format. If not found, return NULL.
 *
 * Return: Pointer to processing function for the requested PCM format.
 */
phase_vocoder_func phase_vocoder_find_proc_func(enum sof_ipc_frame src_fmt)
{
	int i;

	/* Find suitable processing function from map */
	for (i = 0; i < ARRAY_SIZE(phase_vocoder_functions); i++)
		if (src_fmt == phase_vocoder_functions[i].frame_fmt)
			return phase_vocoder_functions[i].phase_vocoder_function;

	return NULL;
}
