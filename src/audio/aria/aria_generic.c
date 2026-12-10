// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2023 Intel Corporation. All rights reserved.

#include "aria.h"

#if SOF_USE_HIFI(NONE, ARIA) && !SOF_USE_ARM_SIMD(ARIA) && !SOF_USE_RISCV_SIMD(ARIA)

extern const int32_t sof_aria_index_tab[];

inline void aria_algo_calc_gain(struct aria_data *cd, size_t gain_idx,
				struct cir_buf_source *source, size_t frames)
{
	int32_t max_data = 0;
	int32_t sample_abs;
	uint32_t att = cd->att;
	int64_t gain = (1ULL << (att + 32)) - 1;
	size_t samples = frames * cd->chan_cnt;
	const int32_t *src = source->ptr;
	size_t i, n;

	while (samples) {
		n = cir_buf_samples_without_wrap_s32(src, source->buf_end);
		n = MIN(samples, n);
		for (i = 0; i < n; i++) {
			sample_abs = ABS(sign_extend_s24(src[i]));
			max_data = MAX(max_data, sample_abs);
		}

		src = source_cir_buf_wrap(src + n, source->buf_start, source->buf_end);
		samples -= n;
	}
	/*zero check for maxis not needed since att is in range <0;3>*/
	if (max_data > (0x007fffff >> att))
		gain = (0x007fffffULL << 32) / max_data;

	cd->gains[gain_idx] = (int32_t)(gain >> (att + 1));
}

static void aria_algo_get_data(struct processing_module *mod,
			       struct cir_buf_sink *sink, size_t frames)
{
	struct aria_data *cd = module_get_private_data(mod);
	int32_t step, in_sample;
	int32_t gain_state_add_2 = cd->gain_state + 2;
	int32_t gain_state_add_3 = cd->gain_state + 3;
	int32_t gain_begin = cd->gains[sof_aria_index_tab[gain_state_add_2]];
	/* do linear approximation between points gain_begin and gain_end */
	int32_t gain_end = cd->gains[sof_aria_index_tab[gain_state_add_3]];
	size_t m, n, i;
	unsigned int ch;
	int idx;
	size_t samples = frames * cd->chan_cnt;
	int32_t *out = sink->ptr;
	const int32_t *in = cd->data_ptr;
	int32_t gain;
	const unsigned int ch_n = cd->chan_cnt;
	const int shift = 31 - cd->att;

	for (idx = 1; idx < ARIA_MAX_GAIN_STATES - 1; idx++) {
		if (cd->gains[sof_aria_index_tab[gain_state_add_2 + idx]] < gain_begin)
			gain_begin = cd->gains[sof_aria_index_tab[gain_state_add_2 + idx]];
		if (cd->gains[sof_aria_index_tab[gain_state_add_3 + idx]] < gain_end)
			gain_end = cd->gains[sof_aria_index_tab[gain_state_add_3 + idx]];
	}
	step = (gain_end - gain_begin) / (int32_t)frames;
	gain = gain_begin;

	while (samples) {
		m = cir_buf_samples_without_wrap_s32(out, sink->buf_end);
		n = MIN(m, samples);
		m = cir_buf_samples_without_wrap_s32(in, cd->data_end);
		n = MIN(m, n);
		for (i = 0; i < n; i += ch_n) {
			for (ch = 0; ch < ch_n; ch++) {
				in_sample = sign_extend_s24(*in++);
				out[ch] = q_multsr_sat_32x32_24(in_sample, gain, shift);
			}
			gain += step;
			out += ch_n;
		}
		samples -= n;
		in = cir_buf_wrap(in, cd->data_addr, cd->data_end);
		out = cir_buf_wrap(out, sink->buf_start, sink->buf_end);
	}
	cd->gain_state = sof_aria_index_tab[cd->gain_state + 1];
}

aria_get_data_func aria_algo_get_data_func(struct processing_module *mod)
{
	return aria_algo_get_data;
}
#endif
