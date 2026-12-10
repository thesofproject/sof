// SPDX-License-Identifier: BSD-3-Clause
//
// Copyright(c) 2026 Intel Corporation. All rights reserved.

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <new>

#include "tensorflow/lite/core/c/common.h"
#include "tensorflow/lite/micro/micro_allocator.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_log.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "mww_model.h"

#if CONFIG_COMP_MWW_MODEL_HI_INTEL
#include "mww_model_data_hi_intel.h"
#elif CONFIG_COMP_MWW_MODEL_HEY_JARVIS
#include "mww_model_data_hey_jarvis.h"
#elif CONFIG_COMP_MWW_MODEL_STRAWBERRY
#include "mww_model_data_strawberry.h"
#elif CONFIG_COMP_MWW_MODEL_ORANGE
#include "mww_model_data_orange.h"
#elif CONFIG_COMP_MWW_MODEL_BANANA
#include "mww_model_data_banana.h"
#else
#include "mww_model_data_strawberry.h"
#include "mww_model_data_hi_intel.h"
#include "mww_model_data_orange.h"
#endif

static constexpr int kFeatureSize = MWW_FEATURE_SIZE;
static constexpr int kFeatureElementCount = MWW_FEATURE_ELEM_COUNT;
static constexpr int kMaxSlots = 3;
static constexpr int kNumResourceVariables = 6;

// Tensor arena per slot, see CONFIG_COMP_MWW_ARENA_SIZE. The built-in streaming
// MixConv models use 16988 bytes (12 ops incl. Conv2D/DepthwiseConv2D/FullyConnected
// plus 6 persistent ring buffers); the use is logged at stream close.
#ifdef CONFIG_COMP_MWW_ARENA_SIZE
static constexpr size_t kArenaSize = CONFIG_COMP_MWW_ARENA_SIZE;
#else
static constexpr size_t kArenaSize = 24576;
#endif
alignas(16) static uint8_t g_arenas[kMaxSlots][kArenaSize];

using MwwOpResolver = tflite::MicroMutableOpResolver<14>;
alignas(alignof(MwwOpResolver)) static uint8_t g_op_resolver_storage[kMaxSlots][sizeof(MwwOpResolver)];
alignas(alignof(tflite::MicroInterpreter)) static uint8_t g_interpreter_storage[kMaxSlots][sizeof(tflite::MicroInterpreter)];

#ifdef MWW_PROFILE
#include "tensorflow/lite/micro/micro_profiler_interface.h"

static inline uint32_t mww_ccount(void)
{
	uint32_t c;

	__asm__ volatile("rsr.ccount %0" : "=a"(c));
	return c;
}

/* Accumulates cycles per operator invoke-order index. The first inference
 * after a reset also runs the CALL_ONCE init subgraph, which shifts the
 * indices, so it is discarded.
 */
class MwwProfiler : public tflite::MicroProfilerInterface {
public:
	static constexpr int kMaxEvents = 64;

	uint32_t BeginEvent(const char *tag) override
	{
		if (idx_ >= kMaxEvents)
			return kMaxEvents;
		tags_[idx_] = tag;
		start_[idx_] = mww_ccount();
		return idx_++;
	}

	void EndEvent(uint32_t handle) override
	{
		if (handle < kMaxEvents)
			cur_[handle] = mww_ccount() - start_[handle];
	}

	void InvokeDone()
	{
		if (warm_) {
			for (int i = 0; i < idx_; i++)
				sum_[i] += cur_[i];
			num_events_ = idx_;
			invokes_++;
		}
		warm_ = true;
		idx_ = 0;
	}

	void Reset()
	{
		for (int i = 0; i < kMaxEvents; i++)
			sum_[i] = 0;
		idx_ = 0;
		num_events_ = 0;
		invokes_ = 0;
		warm_ = false;
	}

	uint32_t Get(int i, const char **tag, uint32_t *avg) const
	{
		if (i < 0 || i >= num_events_ || !invokes_)
			return 0;
		*tag = tags_[i];
		*avg = (uint32_t)(sum_[i] / invokes_);
		return invokes_;
	}

private:
	const char *tags_[kMaxEvents] = {};
	uint32_t start_[kMaxEvents] = {};
	uint32_t cur_[kMaxEvents] = {};
	uint64_t sum_[kMaxEvents] = {};
	int idx_ = 0;
	int num_events_ = 0;
	uint32_t invokes_ = 0;
	bool warm_ = false;
};

/* Placement storage: a static object with a destructor would need atexit(). */
alignas(MwwProfiler) static uint8_t g_profiler_storage[kMaxSlots][sizeof(MwwProfiler)];
static MwwProfiler *g_profilers[kMaxSlots];
#endif

struct mww_instance {
	uint8_t slot_id;
	uint8_t *arena;
	size_t arena_size;
	const tflite::Model *model;
	TfLiteTensor *input;
	TfLiteTensor *output;
	tflite::MicroInterpreter *interpreter;
	tflite::MicroAllocator *allocator;
	tflite::MicroResourceVariables *resource_variables;
	MwwOpResolver *op_resolver;

	mww_instance() :
		slot_id(0), arena(nullptr), arena_size(kArenaSize),
		model(nullptr), input(nullptr), output(nullptr),
		interpreter(nullptr), allocator(nullptr),
		resource_variables(nullptr), op_resolver(nullptr)
	{
	}
};

static struct mww_instance g_instances[kMaxSlots];

static int RegisterOps(MwwOpResolver *op_resolver) {
	TF_LITE_ENSURE_STATUS(op_resolver->AddCallOnce());
	TF_LITE_ENSURE_STATUS(op_resolver->AddVarHandle());
	TF_LITE_ENSURE_STATUS(op_resolver->AddReadVariable());
	TF_LITE_ENSURE_STATUS(op_resolver->AddAssignVariable());
	TF_LITE_ENSURE_STATUS(op_resolver->AddReshape());
	TF_LITE_ENSURE_STATUS(op_resolver->AddConcatenation());
	TF_LITE_ENSURE_STATUS(op_resolver->AddStridedSlice());
	TF_LITE_ENSURE_STATUS(op_resolver->AddConv2D());
	TF_LITE_ENSURE_STATUS(op_resolver->AddDepthwiseConv2D());
	TF_LITE_ENSURE_STATUS(op_resolver->AddFullyConnected());
	TF_LITE_ENSURE_STATUS(op_resolver->AddLogistic());
	TF_LITE_ENSURE_STATUS(op_resolver->AddQuantize());
	TF_LITE_ENSURE_STATUS(op_resolver->AddDequantize());
	return 0;
}

const unsigned char *MWW_GetDefaultModel(uint8_t slot_id, size_t *size)
{
#if CONFIG_COMP_MWW_MODEL_HI_INTEL
	(void)slot_id;
	if (size)
		*size = mww_model_data_hi_intel_size;
	return mww_model_data_hi_intel;
#elif CONFIG_COMP_MWW_MODEL_HEY_JARVIS
	(void)slot_id;
	if (size)
		*size = mww_model_data_hey_jarvis_size;
	return mww_model_data_hey_jarvis;
#elif CONFIG_COMP_MWW_MODEL_STRAWBERRY
	(void)slot_id;
	if (size)
		*size = mww_model_data_strawberry_size;
	return mww_model_data_strawberry;
#elif CONFIG_COMP_MWW_MODEL_ORANGE
	(void)slot_id;
	if (size)
		*size = mww_model_data_orange_size;
	return mww_model_data_orange;
#elif CONFIG_COMP_MWW_MODEL_BANANA
	(void)slot_id;
	if (size)
		*size = mww_model_data_banana_size;
	return mww_model_data_banana;
#else
	switch (slot_id) {
	case 0:
		if (size)
			*size = mww_model_data_strawberry_size;
		return mww_model_data_strawberry;
	case 1:
		if (size)
			*size = mww_model_data_hi_intel_size;
		return mww_model_data_hi_intel;
	case 2:
	default:
		if (size)
			*size = mww_model_data_orange_size;
		return mww_model_data_orange;
	}
#endif
}

/** \brief A built-in model and its keyword name for MWW_GetBuiltinModel() */
struct mww_builtin_model {
	const char *name;		/**< Keyword name, as in the model header */
	const unsigned char *data;	/**< Model blob with struct sof_mww_model_hdr */
	size_t size;			/**< Model blob size in bytes */
};

/** \brief The models built into the firmware, as selected with COMP_MWW_MODEL */
static const struct mww_builtin_model mww_builtin_models[] = {
#if CONFIG_COMP_MWW_MODEL_HI_INTEL
	{ "hi_intel", mww_model_data_hi_intel, sizeof(mww_model_data_hi_intel) },
#elif CONFIG_COMP_MWW_MODEL_HEY_JARVIS
	{ "hey_jarvis", mww_model_data_hey_jarvis, sizeof(mww_model_data_hey_jarvis) },
#elif CONFIG_COMP_MWW_MODEL_STRAWBERRY
	{ "strawberry", mww_model_data_strawberry, sizeof(mww_model_data_strawberry) },
#elif CONFIG_COMP_MWW_MODEL_ORANGE
	{ "orange", mww_model_data_orange, sizeof(mww_model_data_orange) },
#elif CONFIG_COMP_MWW_MODEL_BANANA
	{ "banana", mww_model_data_banana, sizeof(mww_model_data_banana) },
#else
	{ "strawberry", mww_model_data_strawberry, sizeof(mww_model_data_strawberry) },
	{ "hi_intel", mww_model_data_hi_intel, sizeof(mww_model_data_hi_intel) },
	{ "orange", mww_model_data_orange, sizeof(mww_model_data_orange) },
#endif
};

const unsigned char *MWW_GetBuiltinModel(const char *name, size_t *size)
{
	for (const struct mww_builtin_model &m : mww_builtin_models) {
		if (!strncmp(name, m.name, MWW_MODEL_NAME_LEN)) {
			if (size)
				*size = m.size;
			return m.data;
		}
	}

	return nullptr;
}

int MWW_SetModel(struct mww_classify *mwc, const unsigned char *model_tflite, size_t model_size)
{
	if (!mwc)
		return -EINVAL;

	uint8_t slot = mwc->slot_id;
	if (slot >= kMaxSlots)
		slot = 0;

	struct mww_instance *inst = &g_instances[slot];
	inst->slot_id = slot;
	mwc->instance = inst;

	if (!model_tflite || model_size == 0) {
		mwc->error = "no model provided";
		return -EINVAL;
	}

	inst->model = tflite::GetModel(model_tflite);
	if (inst->model->version() != TFLITE_SCHEMA_VERSION) {
		mwc->error = "failed to load model (schema mismatch)";
		return -EINVAL;
	}

	return 0;
}

int MWW_InitOps(struct mww_classify *mwc)
{
	if (!mwc || !mwc->instance)
		return -EINVAL;

	struct mww_instance *inst = static_cast<struct mww_instance *>(mwc->instance);
	uint8_t slot = inst->slot_id;

	if (inst->interpreter) {
		inst->interpreter->~MicroInterpreter();
		inst->interpreter = nullptr;
	}
	if (inst->op_resolver) {
		inst->op_resolver->~MwwOpResolver();
		inst->op_resolver = nullptr;
	}

	inst->op_resolver = new (&g_op_resolver_storage[slot]) MwwOpResolver();

	if (RegisterOps(inst->op_resolver) != 0) {
		mwc->error = "register ops failed";
		inst->op_resolver->~MwwOpResolver();
		inst->op_resolver = nullptr;
		return -EINVAL;
	}

	inst->arena = g_arenas[slot];
	inst->arena_size = kArenaSize;

	inst->allocator = tflite::MicroAllocator::Create(inst->arena, inst->arena_size);
	if (!inst->allocator) {
		mwc->error = "allocator alloc failed (OOM)";
		inst->op_resolver->~MwwOpResolver();
		inst->op_resolver = nullptr;
		return -ENOMEM;
	}

	inst->resource_variables = tflite::MicroResourceVariables::Create(inst->allocator, kNumResourceVariables);
	if (!inst->resource_variables) {
		mwc->error = "resource_variables alloc failed (OOM)";
		inst->op_resolver->~MwwOpResolver();
		inst->op_resolver = nullptr;
		return -ENOMEM;
	}

#ifdef MWW_PROFILE
	if (!g_profilers[slot])
		g_profilers[slot] = new (&g_profiler_storage[slot]) MwwProfiler();
	g_profilers[slot]->Reset();
	inst->interpreter = new (&g_interpreter_storage[slot])
		tflite::MicroInterpreter(inst->model, *inst->op_resolver,
					 inst->allocator, inst->resource_variables,
					 g_profilers[slot]);
#else
	inst->interpreter = new (&g_interpreter_storage[slot])
		tflite::MicroInterpreter(inst->model, *inst->op_resolver,
					 inst->allocator, inst->resource_variables);
#endif

	if (inst->interpreter->AllocateTensors() != kTfLiteOk) {
		mwc->error = "interpreter tensor allocate failed";
		inst->interpreter->~MicroInterpreter();
		inst->op_resolver->~MwwOpResolver();
		inst->interpreter = nullptr;
		inst->op_resolver = nullptr;
		return -EINVAL;
	}

	inst->input = inst->interpreter->input(0);
	if (!inst->input) {
		mwc->error = "input interpreter NULL";
		return -EINVAL;
	}

	int in_elems = 1;
	for (int i = 0; i < inst->input->dims->size; i++)
		in_elems *= inst->input->dims->data[i];
	if (kFeatureElementCount != in_elems) {
		mwc->error = "input interpreter shape incompatible";
		return -EINVAL;
	}

	inst->output = inst->interpreter->output(0);
	if (!inst->output) {
		mwc->error = "output interpreter NULL";
		return -EINVAL;
	}

	if (inst->output->type != kTfLiteInt8 && inst->output->type != kTfLiteUInt8) {
		mwc->error = "output tensor type != int8/uint8";
		return -EINVAL;
	}

	/* LOGISTIC output scale is fixed to 1/256, so raw - zero_point is Q0.8 */
	if (inst->output->params.zero_point != (inst->output->type == kTfLiteInt8 ? -128 : 0)) {
		mwc->error = "output tensor is not a logistic probability";
		return -EINVAL;
	}

	return 0;
}

int MWW_ProcessClassify(struct mww_classify *mwc)
{
	if (!mwc || !mwc->instance)
		return -EINVAL;

	struct mww_instance *inst = static_cast<struct mww_instance *>(mwc->instance);

	std::copy_n(mwc->audio_features, kFeatureElementCount,
		    tflite::GetTensorData<int8_t>(inst->input));

	if (inst->interpreter->Invoke() != kTfLiteOk) {
		mwc->error = "invoke failed";
		return -EINVAL;
	}
#ifdef MWW_PROFILE
	g_profilers[inst->slot_id]->InvokeDone();
#endif

	if (inst->output->type == kTfLiteInt8)
		mwc->raw_output = tflite::GetTensorData<int8_t>(inst->output)[0];
	else
		mwc->raw_output = tflite::GetTensorData<uint8_t>(inst->output)[0];

	mwc->prob_q8 = mwc->raw_output - inst->output->params.zero_point;

	return 0;
}

int MWW_Reset(struct mww_classify *mwc)
{
	if (!mwc || !mwc->instance)
		return 0;

	struct mww_instance *inst = static_cast<struct mww_instance *>(mwc->instance);
	if (inst->resource_variables)
		inst->resource_variables->ResetAll();
#ifdef MWW_PROFILE
	if (g_profilers[inst->slot_id])
		g_profilers[inst->slot_id]->Reset();
#endif
	return 0;
}

uint32_t MWW_ProfileGet(struct mww_classify *mwc, int idx, const char **tag,
			uint32_t *avg_cycles)
{
#ifdef MWW_PROFILE
	if (!mwc || !mwc->instance || !tag || !avg_cycles)
		return 0;

	struct mww_instance *inst = static_cast<struct mww_instance *>(mwc->instance);

	if (!g_profilers[inst->slot_id])
		return 0;
	return g_profilers[inst->slot_id]->Get(idx, tag, avg_cycles);
#else
	(void)mwc;
	(void)idx;
	(void)tag;
	(void)avg_cycles;
	return 0;
#endif
}

void MWW_Free(struct mww_classify *mwc)
{
	if (!mwc || !mwc->instance)
		return;

	struct mww_instance *inst = static_cast<struct mww_instance *>(mwc->instance);
	if (inst->interpreter) {
		inst->interpreter->~MicroInterpreter();
		inst->interpreter = nullptr;
	}
	if (inst->op_resolver) {
		inst->op_resolver->~MwwOpResolver();
		inst->op_resolver = nullptr;
	}
	inst->allocator = nullptr;
	inst->resource_variables = nullptr;
	inst->model = nullptr;
	inst->input = nullptr;
	inst->output = nullptr;
	mwc->instance = nullptr;
}

size_t MWW_ArenaUsedBytes(struct mww_classify *mwc)
{
	if (!mwc || !mwc->instance)
		return 0;
	struct mww_instance *inst = static_cast<struct mww_instance *>(mwc->instance);
	return inst->interpreter ? inst->interpreter->arena_used_bytes() : 0;
}

size_t MWW_ArenaCapacity(struct mww_classify *mwc)
{
	(void)mwc;
	return kArenaSize;
}
