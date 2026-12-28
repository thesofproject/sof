// SPDX-License-Identifier: BSD-3-Clause
/*
 * Copyright(c) 2026 Intel Corporation.
 */

/*
 * Tests for the LL user heap, whose allocator runs in user mode: LL user
 * threads allocate from it without system calls, kernel code refuses to
 * use it, and a user thread that corrupts its metadata can only fault
 * itself. Also checks that the LL and IPC user threads only use the
 * resources of registered LL modules.
 *
 * Tests for the fast_get area of the LL memory region: LL user threads
 * get shared read-only copies with fast_get_ll(), freed copies are reused
 * without stale data, only the LL and IPC user threads may make the calls,
 * and kernel code does not release LL copies with fast_put(). LL modules
 * fall back to a private copy when the area is full.
 *
 * Tests for the user-mode interim heap of the pipeline regions: the IPC
 * user thread allocates from it without system calls, kernel code refuses
 * to use the interim range, only the LL and IPC user threads get the range,
 * and a user thread that corrupts the heap metadata can only fault itself.
 *
 * Tests for the owner of a region, the DP thread of a module: it may use the
 * lifetime allocator of its own region through the system calls, never the
 * kernel interim heap, and other DP threads may not use the region at all.
 * With an owner heap, the owner runs the interim heap of its region in user
 * mode, the kernel refuses to, and an owner that corrupts the heap metadata
 * can only fault itself.
 */

#include <sof/boot_test.h>
#include <sof/audio/component.h>
#include <sof/audio/module_adapter/module/generic.h>
#include <sof/debug/telemetry/telemetry.h>
#include <sof/lib/fast-get.h>
#include <sof/schedule/ll_schedule_domain.h>
#include <sof/userspace/syscall_caller.h>
#include <sof/lib/alloc.h>

#include <zephyr/cache.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/logging/log.h>
#include <zephyr/app_memory/app_memdomain.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/sys/kobject.h>
#include <zephyr/sys/mutex.h>
#include <zephyr/sys/sys_heap.h>

LOG_MODULE_DECLARE(sof_boot_test, LOG_LEVEL_DBG);

#define USER_STACKSIZE	2048
/* words of the heap header that the corruption case overwrites */
#define HDR_WORDS	32

static struct k_thread user_thread;
static K_THREAD_STACK_DEFINE(user_stack, USER_STACKSIZE);

K_APPMEM_PARTITION_DEFINE(ll_user_heap_test_part);

/* test objects that user threads write, so in a user partition */
K_APP_BMEM(ll_user_heap_test_part) static struct processing_module fake_mod;
K_APP_BMEM(ll_user_heap_test_part) static struct processing_module other_mod;
K_APP_BMEM(ll_user_heap_test_part) static struct comp_dev fake_dev;
K_APP_BMEM(ll_user_heap_test_part) static struct mod_alloc_ctx fake_alloc;
K_APP_BMEM(ll_user_heap_test_part) static void *user_ptr;
K_APP_BMEM(ll_user_heap_test_part) static uint32_t *user_hdr;
K_APP_BMEM(ll_user_heap_test_part) static uint32_t user_hdr_value;
/* the user thread runs as the IPC user thread, read by the user thread */
K_APP_BMEM(ll_user_heap_test_part) static bool user_infra;

/* kernel-only: a forged heap or vregion handle points here */
static uint32_t kernel_only_words[16];

static uint32_t saved_hdr[HDR_WORDS];

enum user_heap_test_case {
	/* allocate, check and free memory */
	UHEAP_ALLOC_FREE,
	/* allocate and keep the memory in user_ptr */
	UHEAP_ALLOC_KEEP,
	/* free user_ptr */
	UHEAP_FREE_KEPT,
	/* overwrite the heap header with user_hdr_value */
	UHEAP_CORRUPT,
	/* allocate from the corrupted heap */
	UHEAP_ALLOC_CORRUPTED,
	/* allocate from a heap that is not the LL user heap */
	UHEAP_ALLOC_OTHER_HEAP,
	/* call the module allocator in user mode with fake_mod */
	UHEAP_MOD_USER_ALLOC,
	/* register fake_mod as an LL module for the user-mode resource path */
	UHEAP_MOD_REGISTER,
	/* call the module allocator in user mode with other_mod */
	UHEAP_MOD_OTHER_ALLOC,
};

static void check_alloc(uint32_t flags, size_t bytes, size_t align)
{
	struct zephyr_ll_user_heap_stats before, after;
	struct k_heap *heap = zephyr_ll_user_heap();
	uint8_t *ptr;

	zephyr_ll_user_heap_stats_get(&before);

	ptr = sof_heap_alloc(heap, flags, bytes, align);
	zassert_not_null(ptr);
	zassert_equal((uintptr_t)ptr % MAX(align, PLATFORM_DCACHE_ALIGN), 0, "%p misaligned",
		      ptr);
	/* only mirrored cached and uncached aliases can be told apart */
	if (IS_ENABLED(CONFIG_CACHE_MANAGEMENT) &&
	    IS_ENABLED(CONFIG_CACHE_HAS_MIRRORED_MEMORY_REGIONS))
		zassert_equal(sys_cache_is_ptr_cached(ptr), !(flags & SOF_MEM_FLAG_COHERENT));
	memset(ptr, 0x5a, bytes);

	zephyr_ll_user_heap_stats_get(&after);
	zassert_true(after.allocated_bytes >= before.allocated_bytes + bytes);

	sof_heap_free(heap, ptr);

	zephyr_ll_user_heap_stats_get(&after);
	zassert_equal(after.allocated_bytes, before.allocated_bytes);
}

static void user_function(void *p1, void *p2, void *p3)
{
	enum user_heap_test_case test_case = (enum user_heap_test_case)(uintptr_t)p1;
	struct k_heap *heap = zephyr_ll_user_heap();
	int i;

	zassert_true(k_is_user_context(), "isn't user");

	switch (test_case) {
	case UHEAP_ALLOC_FREE:
		check_alloc(SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT, 100, 0);
		check_alloc(SOF_MEM_FLAG_USER, 100, 256);
		check_alloc(SOF_MEM_FLAG_USER, 3000, 4096);
		return;
	case UHEAP_ALLOC_KEEP:
		user_ptr = sof_heap_alloc(heap, SOF_MEM_FLAG_USER, 64, 0);
		zassert_not_null(user_ptr);
		return;
	case UHEAP_FREE_KEPT:
		sof_heap_free(heap, user_ptr);
		user_ptr = NULL;
		return;
	case UHEAP_CORRUPT:
		/* the heap metadata is user-writable by design */
		for (i = 0; i < HDR_WORDS; i++)
			user_hdr[i] = user_hdr_value;
		return;
	case UHEAP_ALLOC_CORRUPTED:
		/* may fault, and may also return garbage */
		(void)sof_heap_alloc(heap, SOF_MEM_FLAG_USER, 64, 0);
		return;
	case UHEAP_ALLOC_OTHER_HEAP:
		(void)sof_heap_alloc((struct k_heap *)kernel_only_words, SOF_MEM_FLAG_USER, 64, 0);
		break;
	case UHEAP_MOD_USER_ALLOC:
		(void)mod_alloc_ext(&fake_mod, SOF_MEM_FLAG_USER, 64, 0);
		break;
	case UHEAP_MOD_REGISTER:
		zassert_ok(mod_res_user_add(&fake_mod));
		return;
	case UHEAP_MOD_OTHER_ALLOC:
		zassert_is_null(mod_alloc_ext(&other_mod, SOF_MEM_FLAG_USER, 64, 0));
		return;
	default:
		zassert_unreachable("unknown test case");
	}

	zassert_unreachable("user thread did not fault");
}

/*
 * The user thread is the LL or IPC user thread for sof_user_thread_is_infra()
 * when it runs in that role.
 */
bool sof_boot_test_infra_stack_contains(uintptr_t addr)
{
	return user_infra && addr - (uintptr_t)user_stack < sizeof(user_stack);
}

/* @infra: run as the IPC user thread, otherwise as another LL domain thread */
static void run_user(k_thread_entry_t entry, int test_case, bool infra, bool fault_allowed)
{
	int ret;

	user_infra = infra;

	k_thread_create(&user_thread, user_stack, USER_STACKSIZE,
			entry, (void *)(uintptr_t)test_case, NULL, NULL,
			-1, K_USER, K_FOREVER);
	k_mem_domain_add_thread(zephyr_ll_mem_domain(), &user_thread);
	if (infra)
		sof_sysuser_thread_set(SOF_SYSUSER_IPC, PLATFORM_PRIMARY_CORE_ID, &user_thread);

	if (fault_allowed)
		sof_boot_test_set_fault_valid(&user_thread);

	k_thread_start(&user_thread);
	ret = k_thread_join(&user_thread, K_FOREVER);

	sof_boot_test_set_fault_valid(NULL);
	if (infra)
		sof_sysuser_thread_set(SOF_SYSUSER_IPC, PLATFORM_PRIMARY_CORE_ID, NULL);

	zassert_equal(ret, 0, "user thread join failed: %d", ret);
}

static void run_case(enum user_heap_test_case test_case, bool fault_allowed)
{
	run_user(user_function, test_case, false, fault_allowed);
}

/*
 * Register fake_mod as an LL module once, as LL modules are when they are
 * created. It stays registered: a case may leave the resource lock with a
 * faulted thread.
 */
static void fake_mod_register(void)
{
	static bool registered;

	if (!registered)
		run_user(user_function, UHEAP_MOD_REGISTER, true, false);
	registered = true;
}

static void *ll_user_heap_setup(void)
{
	k_mem_domain_add_partition(zephyr_ll_mem_domain(), &ll_user_heap_test_part);

	return NULL;
}

static void ll_user_heap_teardown(void *fixture)
{
	k_mem_domain_remove_partition(zephyr_ll_mem_domain(), &ll_user_heap_test_part);
}

ZTEST(userspace_ll_user_heap, user_alloc_free)
{
	run_case(UHEAP_ALLOC_FREE, false);
}

ZTEST(userspace_ll_user_heap, kernel_use_refused)
{
	struct zephyr_ll_user_heap_stats before, after;
	struct k_heap *heap = zephyr_ll_user_heap();

	run_case(UHEAP_ALLOC_KEEP, false);
	zephyr_ll_user_heap_stats_get(&before);

	/* kernel code does not run the allocator: nothing is allocated or freed */
	zassert_is_null(sof_heap_alloc(heap, SOF_MEM_FLAG_USER, 64, 0));
	zassert_is_null(sof_heap_alloc(heap, SOF_MEM_FLAG_USER | SOF_MEM_FLAG_COHERENT, 64, 0));
	sof_heap_free(heap, user_ptr);

	zephyr_ll_user_heap_stats_get(&after);
	zassert_equal(after.allocated_bytes, before.allocated_bytes);

	run_case(UHEAP_FREE_KEPT, false);
}

ZTEST(userspace_ll_user_heap, user_rejects_other_heaps)
{
	run_case(UHEAP_ALLOC_OTHER_HEAP, true);
}

ZTEST(userspace_ll_user_heap, corrupted_metadata_faults_user_only)
{
	struct zephyr_ll_user_heap_stats stats;
	struct k_heap *heap = zephyr_ll_user_heap();
	struct sys_mutex *lock;
	struct sys_heap *sh;
#ifdef CONFIG_SYS_MUTEX_IMPL_K_MUTEX
	struct k_object *ko;
#endif

	zephyr_ll_user_heap_test_get(&sh, &lock);
	user_hdr = (uint32_t *)sh->heap;
	memcpy(saved_hdr, user_hdr, sizeof(saved_hdr));

	/*
	 * Make every chunk index in the header point at address 0x100, so
	 * that following one faults instead of writing to LL memory.
	 */
	user_hdr_value = (uint32_t)((0x100 - (uintptr_t)user_hdr) / 8);

	run_case(UHEAP_CORRUPT, false);
	run_case(UHEAP_ALLOC_CORRUPTED, true);

	/* the paths that used to run the allocator in the kernel */
	zassert_is_null(sof_heap_alloc(heap, SOF_MEM_FLAG_USER, 64, 0));
	sof_heap_free(heap, (uint8_t *)user_hdr + 4096);
	zephyr_ll_user_heap_stats_get(&stats);

	/* the faulting thread may have died holding the heap lock */
#ifdef CONFIG_SYS_MUTEX_IMPL_K_MUTEX
	ko = k_object_find(lock);
	zassert_not_null(ko);
	k_mutex_init(ko->data.mutex);
#else
	sys_mutex_init(lock);
#endif

	memcpy(user_hdr, saved_hdr, sizeof(saved_hdr));

	run_case(UHEAP_ALLOC_FREE, false);
}

ZTEST(userspace_ll_user_heap, mod_user_rejects_forged_heap)
{
	memset(&fake_mod, 0, sizeof(fake_mod));
	memset(&fake_dev, 0, sizeof(fake_dev));
	fake_mod.dev = &fake_dev;
	fake_dev.mod = &fake_mod;
	fake_mod.priv.resources.alloc = &fake_alloc;
	fake_dev.ipc_config.proc_domain = COMP_PROCESSING_DOMAIN_LL;
	fake_alloc.heap = (struct k_heap *)kernel_only_words;
	fake_alloc.vreg = NULL;
	mod_resource_init(&fake_mod);
	fake_mod_register();

	/* the allocator runs in user mode and refuses the heap */
	run_user(user_function, UHEAP_MOD_USER_ALLOC, true, true);
}

ZTEST(userspace_ll_user_heap, mod_user_needs_registration)
{
	/*
	 * A module that claims to be an LL module, as a DP thread could make
	 * its own module look, but was not registered when it was created.
	 */
	memset(&other_mod, 0, sizeof(other_mod));
	memset(&fake_dev, 0, sizeof(fake_dev));
	other_mod.dev = &fake_dev;
	fake_dev.mod = &other_mod;
	other_mod.priv.resources.alloc = &fake_alloc;
	fake_dev.ipc_config.proc_domain = COMP_PROCESSING_DOMAIN_LL;
	fake_alloc.heap = zephyr_ll_user_heap();
	fake_alloc.vreg = NULL;
	mod_resource_init(&other_mod);

	/* the IPC user thread gets nothing */
	run_user(user_function, UHEAP_MOD_OTHER_ALLOC, true, false);
}

ZTEST_SUITE(userspace_ll_user_heap, sof_boot_test_standalone_predicate, ll_user_heap_setup,
	    NULL, NULL, ll_user_heap_teardown);

/* without DRAM execution fast_get_ll() is a passthrough and there are no copies */
#define HAVE_LL_FAST_GET_COPIES (CONFIG_FAST_GET && CONFIG_COLD_STORE_EXECUTE_DRAM)

#if HAVE_LL_FAST_GET_COPIES
#define DATA_SIZE	1000
/* more than the fast_get area can hold */
#define FG_MAX_BLOCKS	(CONFIG_SOF_ZEPHYR_LL_FG_AREA_SIZE / 256 + 1)

/* source data and results, the user threads read and write them */
K_APP_BMEM(ll_user_heap_test_part) static uint8_t data_a[DATA_SIZE];
K_APP_BMEM(ll_user_heap_test_part) static uint8_t data_b[DATA_SIZE];
K_APP_BMEM(ll_user_heap_test_part) static const void *fg_ptr[2];

/* kernel-only, a user thread must not get a copy of it */
static uint8_t kernel_only_data[DATA_SIZE];

static void *fg_blocks[FG_MAX_BLOCKS];

enum fast_get_test_case {
	/* get data_a twice, check the copies, keep them in fg_ptr */
	FG_GET_SHARED,
	/* put the copies in fg_ptr */
	FG_PUT_KEPT,
	/* get data_a, check it and put it, then the same for data_b */
	FG_GET_PUT_A_THEN_B,
	/* write to a copy */
	FG_WRITE_COPY,
	/* get a copy of kernel memory */
	FG_GET_KERNEL_DATA,
	/* get data_a with the module interface, keep it in fg_ptr[0] */
	FG_MOD_GET,
	/* put fg_ptr[0] with the module interface */
	FG_MOD_PUT,
	/* free the module resources */
	FG_MOD_FREE_ALL,
};

static void check_copy(const void *copy, const uint8_t *data)
{
	zassert_not_null(copy);
	zassert_not_equal(copy, data);
	zassert_true(sys_cache_is_ptr_cached((void *)copy));
	zassert_mem_equal(copy, data, DATA_SIZE);
}

static void fast_get_user_function(void *p1, void *p2, void *p3)
{
	enum fast_get_test_case test_case = (enum fast_get_test_case)(uintptr_t)p1;
	const void *ptr;

	zassert_true(k_is_user_context(), "isn't user");

	switch (test_case) {
	case FG_GET_SHARED:
		fg_ptr[0] = fast_get_ll(data_a, DATA_SIZE);
		check_copy(fg_ptr[0], data_a);
		fg_ptr[1] = fast_get_ll(data_a, DATA_SIZE);
		zassert_equal(fg_ptr[1], fg_ptr[0], "copy not shared");
		/* a size that does not match the shared copy */
		zassert_is_null(fast_get_ll(data_a, DATA_SIZE / 2));
		return;
	case FG_PUT_KEPT:
		fast_put_ll(fg_ptr[0]);
		fast_put_ll(fg_ptr[1]);
		return;
	case FG_GET_PUT_A_THEN_B:
		/* reads data_a into the cache, a later copy may reuse the lines */
		fg_ptr[0] = fast_get_ll(data_a, DATA_SIZE);
		check_copy(fg_ptr[0], data_a);
		fast_put_ll(fg_ptr[0]);
		fg_ptr[1] = fast_get_ll(data_b, DATA_SIZE);
		check_copy(fg_ptr[1], data_b);
		fast_put_ll(fg_ptr[1]);
		return;
	case FG_WRITE_COPY:
		ptr = fast_get_ll(data_a, DATA_SIZE);
		zassert_not_null(ptr);
		fg_ptr[0] = ptr;
		*(volatile uint8_t *)ptr = 0;
		break;
	case FG_GET_KERNEL_DATA:
		(void)fast_get_ll(kernel_only_data, DATA_SIZE);
		break;
	case FG_MOD_GET:
		fg_ptr[0] = mod_fast_get(&fake_mod, data_a, DATA_SIZE);
		check_copy(fg_ptr[0], data_a);
		return;
	case FG_MOD_PUT:
		mod_fast_put(&fake_mod, fg_ptr[0]);
		return;
	case FG_MOD_FREE_ALL:
		mod_free_all(&fake_mod);
		return;
	default:
		zassert_unreachable("unknown test case");
	}

	zassert_unreachable("user thread did not fault");
}

static void run_fg_case(enum fast_get_test_case test_case, bool infra, bool fault_allowed)
{
	run_user(fast_get_user_function, test_case, infra, fault_allowed);
}

static void *ll_fast_get_setup(void)
{
	int i;

	for (i = 0; i < DATA_SIZE; i++) {
		data_a[i] = i;
		data_b[i] = ~i;
	}

	return ll_user_heap_setup();
}

ZTEST(userspace_ll_fast_get, shared_copy)
{
	size_t used = zephyr_ll_fg_used();

	run_fg_case(FG_GET_SHARED, true, false);
	zassert_true(zephyr_ll_fg_contains(fg_ptr[0], DATA_SIZE));
	zassert_equal(zephyr_ll_fg_used(), used + ROUND_UP(DATA_SIZE, 256));

	/* kernel code does not release LL copies with fast_put() */
	fast_put(NULL, NULL, fg_ptr[0]);
	zassert_equal(zephyr_ll_fg_used(), used + ROUND_UP(DATA_SIZE, 256));

	/* the copy is freed with its last user */
	run_fg_case(FG_PUT_KEPT, true, false);
	zassert_equal(zephyr_ll_fg_used(), used);
}

ZTEST(userspace_ll_fast_get, reuse_without_stale_data)
{
	size_t used = zephyr_ll_fg_used();

	run_fg_case(FG_GET_PUT_A_THEN_B, true, false);
	zassert_equal(fg_ptr[1], fg_ptr[0], "freed copy not reused");
	zassert_equal(zephyr_ll_fg_used(), used);
}

ZTEST(userspace_ll_fast_get, copy_read_only)
{
	size_t used = zephyr_ll_fg_used();

	run_fg_case(FG_WRITE_COPY, true, true);
	zassert_mem_equal(fg_ptr[0], data_a, DATA_SIZE);

	/* the faulting thread kept its reference */
	fast_put_ll(fg_ptr[0]);
	zassert_equal(zephyr_ll_fg_used(), used);
}

ZTEST(userspace_ll_fast_get, caller_checks)
{
	size_t used = zephyr_ll_fg_used();

	/* an LL domain thread that is not the LL or IPC user thread */
	if (IS_ENABLED(CONFIG_SOF_USERSPACE_SYSCALL_CALLER_CHECK))
		run_fg_case(FG_GET_SHARED, false, true);
	/* memory that the caller cannot read */
	run_fg_case(FG_GET_KERNEL_DATA, true, true);

	zassert_equal(zephyr_ll_fg_used(), used);
}

ZTEST(userspace_ll_fast_get, mod_fast_get_falls_back)
{
	size_t used = zephyr_ll_fg_used();
	int n;

	memset(&fake_mod, 0, sizeof(fake_mod));
	memset(&fake_dev, 0, sizeof(fake_dev));
	fake_mod.dev = &fake_dev;
	fake_dev.mod = &fake_mod;
	fake_mod.priv.resources.alloc = &fake_alloc;
	fake_dev.ipc_config.proc_domain = COMP_PROCESSING_DOMAIN_LL;
	fake_alloc.heap = zephyr_ll_user_heap();
	fake_alloc.vreg = NULL;
	mod_resource_init(&fake_mod);
	fake_mod_register();

	run_fg_case(FG_MOD_GET, true, false);
	zassert_true(zephyr_ll_fg_contains(fg_ptr[0], DATA_SIZE));
	run_fg_case(FG_MOD_PUT, true, false);
	zassert_equal(zephyr_ll_fg_used(), used);

	/* fill the area */
	for (n = 0; n < FG_MAX_BLOCKS; n++) {
		fg_blocks[n] = zephyr_ll_fg_alloc(256);
		if (!fg_blocks[n])
			break;
	}
	zassert_true(n < FG_MAX_BLOCKS, "fast_get area not full");

	run_fg_case(FG_MOD_GET, true, false);
	zassert_false(zephyr_ll_fg_contains(fg_ptr[0], 1), "copy in the full area");
	run_fg_case(FG_MOD_PUT, true, false);

	while (n--)
		zephyr_ll_fg_free(fg_blocks[n], 256);
	zassert_equal(zephyr_ll_fg_used(), used);

	run_fg_case(FG_MOD_FREE_ALL, true, false);
}

static bool ll_fast_get_predicate(const void *state)
{
	return CONFIG_SOF_ZEPHYR_LL_FG_AREA_SIZE && sof_boot_test_standalone_predicate(state);
}

ZTEST_SUITE(userspace_ll_fast_get, ll_fast_get_predicate, ll_fast_get_setup,
	    NULL, NULL, ll_user_heap_teardown);

#endif /* HAVE_LL_FAST_GET_COPIES */

#if CONFIG_SOF_VREGION_USER_HEAP
#define VREG_PAGES	3
/* lifetime allocation made before the switch to interim allocations */
#define VREG_LIFETIME	100

K_APP_BMEM(ll_user_heap_test_part) static struct vregion *test_vreg;
/* region base, for the kernel side of the tests */
static uintptr_t test_vreg_base;
K_APP_BMEM(ll_user_heap_test_part) static int vheap_ret;
K_APP_BMEM(ll_user_heap_test_part) static struct vregion_user_heap_stats vheap_stats;
#if CONFIG_SOF_VREGION_OWNER_HEAP
/* the allocation context of the test DP module, in its memory */
K_APP_BMEM(ll_user_heap_test_part) static struct mod_alloc_ctx owner_ctx;
#endif

enum vregion_heap_test_case {
	/* set up the user-mode heap, result in vheap_ret */
	VHEAP_ADD,
	/* remove the user-mode heap */
	VHEAP_REMOVE,
	/* allocate, check and free memory */
	VHEAP_ALLOC_FREE,
	/* allocate and keep the memory in user_ptr */
	VHEAP_ALLOC_KEEP,
	/* free user_ptr */
	VHEAP_FREE_KEPT,
	/* get the usage counters into vheap_stats */
	VHEAP_STATS,
	/* overwrite the heap header with user_hdr_value */
	VHEAP_CORRUPT,
	/* allocate from the corrupted heap */
	VHEAP_ALLOC_CORRUPTED,
	/* get the interim range */
	VHEAP_INTERIM_GET,
	/* copy the counters for telemetry */
	VHEAP_TEL_SYNC,
	/* allocate and free with the system calls */
	VHEAP_SYSCALL_ALLOC_FREE,
	/* allocate with the system calls, expect a refusal */
	VHEAP_SYSCALL_ALLOC_REFUSED,
	/* allocate with the system call */
	VHEAP_SYSCALL_ALLOC,
	/* as the owner, allocate from owner_ctx and keep it in user_ptr */
	VHEAP_OWNER_ALLOC_KEEP,
	/* as the owner, allocate and free from the interim heap of owner_ctx */
	VHEAP_OWNER_ALLOC_FREE,
	/* as the owner, free user_ptr to owner_ctx */
	VHEAP_OWNER_FREE_KEPT,
	/* as the owner, allocate from the corrupted heap of owner_ctx */
	VHEAP_OWNER_ALLOC_CORRUPTED,
	/* create and free a region with a user-run heap */
	VHEAP_CREATE,
	/* create a region with a kernel-run heap, vheap_ret = 1 if not killed */
	VHEAP_CREATE_KERNEL_HEAP,
};

static void check_vheap_alloc(bool coherent, size_t bytes, size_t align)
{
	struct vregion_user_heap_stats before, after;
	uintptr_t start, addr;
	uint8_t *ptr;
	size_t size;

	zassert_ok(vregion_interim_get(test_vreg, &start, &size));
	zassert_ok(vregion_user_heap_stats_get(test_vreg, &before));

	if (coherent)
		ptr = vregion_user_alloc_coherent_align(test_vreg, bytes, align);
	else
		ptr = vregion_user_alloc_align(test_vreg, bytes, align);
	zassert_not_null(ptr);
	zassert_equal((uintptr_t)ptr % MAX(align, PLATFORM_DCACHE_ALIGN), 0, "%p misaligned",
		      ptr);
	zassert_equal(sys_cache_is_ptr_cached(ptr), !coherent);

	/* in the interim range */
	addr = (uintptr_t)ptr;
	if (coherent)
		addr = (uintptr_t)sys_cache_cached_ptr_get(ptr);
	zassert_true(addr >= start && addr + bytes <= start + size, "%p not in interim", ptr);
	memset(ptr, 0x5a, bytes);

	zassert_ok(vregion_user_heap_stats_get(test_vreg, &after));
	zassert_true(after.allocated_bytes >= before.allocated_bytes + bytes);

	vregion_user_free(test_vreg, ptr);

	zassert_ok(vregion_user_heap_stats_get(test_vreg, &after));
	zassert_equal(after.allocated_bytes, before.allocated_bytes);
}

static void vheap_user_function(void *p1, void *p2, void *p3)
{
	enum vregion_heap_test_case test_case = (enum vregion_heap_test_case)(uintptr_t)p1;
	struct vregion *vr;
	uintptr_t start;
	size_t size;
	int i;

	zassert_true(k_is_user_context(), "isn't user");

	switch (test_case) {
	case VHEAP_ADD:
		vheap_ret = vregion_user_heap_add(test_vreg);
		return;
	case VHEAP_REMOVE:
		vregion_user_heap_remove(test_vreg);
		return;
	case VHEAP_ALLOC_FREE:
		check_vheap_alloc(true, 100, 0);
		check_vheap_alloc(false, 100, 256);
		check_vheap_alloc(false, 3000, 4096);
		return;
	case VHEAP_ALLOC_KEEP:
		user_ptr = vregion_user_alloc_align(test_vreg, 64, 0);
		zassert_not_null(user_ptr);
		return;
	case VHEAP_FREE_KEPT:
		vregion_user_free(test_vreg, user_ptr);
		user_ptr = NULL;
		return;
	case VHEAP_STATS:
		vheap_ret = vregion_user_heap_stats_get(test_vreg, &vheap_stats);
		return;
	case VHEAP_CORRUPT:
		/* the heap metadata is user-writable by design */
		for (i = 0; i < HDR_WORDS; i++)
			user_hdr[i] = user_hdr_value;
		return;
	case VHEAP_ALLOC_CORRUPTED:
		/* may fault, and may also return garbage */
		(void)vregion_user_alloc_align(test_vreg, 64, 0);
		return;
	case VHEAP_INTERIM_GET:
		(void)vregion_interim_get(test_vreg, &start, &size);
		break;
	case VHEAP_TEL_SYNC:
		telemetry_sync_user();
		return;
	case VHEAP_SYSCALL_ALLOC_FREE:
		user_ptr = vregion_alloc(test_vreg, 64);
		zassert_not_null(user_ptr);
		vregion_free(test_vreg, user_ptr);
		user_ptr = vregion_alloc_coherent(test_vreg, 64);
		zassert_not_null(user_ptr);
		zassert_false(sys_cache_is_ptr_cached(user_ptr));
		vregion_free(test_vreg, user_ptr);
		return;
	case VHEAP_SYSCALL_ALLOC_REFUSED:
		zassert_is_null(vregion_alloc(test_vreg, 64));
		zassert_is_null(vregion_alloc_coherent(test_vreg, 64));
		return;
	case VHEAP_SYSCALL_ALLOC:
		(void)vregion_alloc(test_vreg, 64);
		break;
	case VHEAP_CREATE:
		size = CONFIG_MM_DRV_PAGE_SIZE;
		vr = vregion_create_map(&start, &size, VREGION_FLAG_USER_HEAP);
		zassert_not_null(vr);
		zassert_is_null(vregion_put(vr));
		return;
	case VHEAP_CREATE_KERNEL_HEAP:
		size = CONFIG_MM_DRV_PAGE_SIZE;
		vr = vregion_create_map(&start, &size, 0);
		/* a failed zassert faults too, so tell the test thread */
		vheap_ret = 1;
		if (vr)
			(void)vregion_put(vr);
		return;
#if CONFIG_SOF_VREGION_OWNER_HEAP
	case VHEAP_OWNER_ALLOC_KEEP:
		user_ptr = sof_ctx_alloc(&owner_ctx, SOF_MEM_FLAG_USER, 64, 0);
		zassert_not_null(user_ptr);
		return;
	case VHEAP_OWNER_ALLOC_FREE:
		zassert_ok(vregion_interim_get(test_vreg, &start, &size));
		for (i = 0; i < 2; i++) {
			uint32_t flags = i ? SOF_MEM_FLAG_COHERENT : SOF_MEM_FLAG_USER;
			uint8_t *ptr = sof_ctx_alloc(&owner_ctx, flags, 1000, 128);
			uintptr_t addr = (uintptr_t)ptr;

			zassert_not_null(ptr);
			zassert_equal(addr % 128, 0);
			zassert_equal(sys_cache_is_ptr_cached(ptr), !i);
			if (i)
				addr = (uintptr_t)sys_cache_cached_ptr_get(ptr);
			zassert_true(addr >= start && addr + 1000 <= start + size,
				     "%p not in interim", ptr);
			memset(ptr, 0x5a, 1000);
			sof_ctx_free(&owner_ctx, ptr);
		}
		zassert_not_null(owner_ctx.uheap);
		return;
	case VHEAP_OWNER_FREE_KEPT:
		sof_ctx_free(&owner_ctx, user_ptr);
		user_ptr = NULL;
		return;
	case VHEAP_OWNER_ALLOC_CORRUPTED:
		/* may fault, and may also return garbage */
		(void)sof_ctx_alloc(&owner_ctx, SOF_MEM_FLAG_USER, 64, 0);
		return;
#endif
	default:
		zassert_unreachable("unknown test case");
	}

	zassert_unreachable("user thread did not fault");
}

static void run_vheap_case(enum vregion_heap_test_case test_case, bool infra,
			   bool fault_allowed)
{
	run_user(vheap_user_function, test_case, infra, fault_allowed);
}

/* a pipeline region with a lifetime allocation, mapped into the LL domain */
static struct vregion *vheap_vreg_create(uint32_t flags, bool interim)
{
	size_t size = VREG_PAGES * CONFIG_MM_DRV_PAGE_SIZE;
	struct vregion *vr;
	uintptr_t start;

	vr = z_impl_vregion_create_map(&start, &size, flags);
	zassert_not_null(vr);
	test_vreg_base = start;
	zassert_not_null(vregion_alloc(vr, VREG_LIFETIME));

	if (interim)
		vregion_set_interim(vr);

	return vr;
}

static void vheap_vreg_destroy(struct vregion *vr)
{
	zassert_is_null(vregion_put(vr));
}

ZTEST(userspace_vregion_user_heap, user_alloc_free)
{
	test_vreg = vheap_vreg_create(VREGION_FLAG_USER_HEAP, true);

	run_vheap_case(VHEAP_ADD, true, false);
	zassert_ok(vheap_ret);
	run_vheap_case(VHEAP_ALLOC_FREE, true, false);

	/* the heap is gone with the region */
	run_vheap_case(VHEAP_REMOVE, true, false);
	run_vheap_case(VHEAP_STATS, true, false);
	zassert_equal(vheap_ret, -ENOENT);

	vheap_vreg_destroy(test_vreg);
}

ZTEST(userspace_vregion_user_heap, lifetime_before_interim)
{
	uintptr_t start;
	size_t size;

	test_vreg = vheap_vreg_create(VREGION_FLAG_USER_HEAP, false);

	/* lifetime allocations still go to the kernel */
	zassert_equal(z_impl_vregion_interim_get(test_vreg, &start, &size), -EAGAIN);
	run_vheap_case(VHEAP_ADD, true, false);
	zassert_equal(vheap_ret, -EAGAIN);
	run_vheap_case(VHEAP_ALLOC_KEEP, true, false);
	run_vheap_case(VHEAP_FREE_KEPT, true, false);

	vheap_vreg_destroy(test_vreg);

	/* the kernel runs the interim heap of the other regions */
	test_vreg = vheap_vreg_create(0, true);
	zassert_equal(z_impl_vregion_interim_get(test_vreg, &start, &size), -EPERM);
	run_vheap_case(VHEAP_ADD, true, false);
	zassert_equal(vheap_ret, -EPERM);
	run_vheap_case(VHEAP_ALLOC_KEEP, true, false);
	run_vheap_case(VHEAP_FREE_KEPT, true, false);

	vheap_vreg_destroy(test_vreg);
}

#if CONFIG_SOF_TELEMETRY_VREGION
static struct sof_tel_vregion_section tel_vsec;

/* the interim usage that telemetry reports for the test region */
static uint32_t tel_interim_alloc_bytes(void)
{
	int i;

	/* the IPC user thread copies the counters, the kernel does not read them */
	run_vheap_case(VHEAP_TEL_SYNC, true, false);
	telemetry_collect_vregion_stats(&tel_vsec);
	for (i = 0; i < SOF_TEL_MAX_VREGIONS; i++)
		if (tel_vsec.vregions[i].base_va == test_vreg_base)
			return tel_vsec.vregions[i].interim_alloc_bytes;

	zassert_unreachable("region %p not in telemetry", (void *)test_vreg_base);
	return 0;
}
#endif

ZTEST(userspace_vregion_user_heap, kernel_use_refused)
{
	const struct vregion_user_heap_stats *stats;
	size_t allocated;
	uintptr_t start;
	size_t size;

	test_vreg = vheap_vreg_create(VREGION_FLAG_USER_HEAP, true);
	run_vheap_case(VHEAP_ADD, true, false);
	zassert_ok(vheap_ret);

	zassert_ok(z_impl_vregion_interim_get(test_vreg, &start, &size));
	stats = sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)
					   UINT_TO_POINTER(start));

	run_vheap_case(VHEAP_ALLOC_KEEP, true, false);
	allocated = stats->allocated_bytes;
	zassert_true(allocated >= 64);
#if CONFIG_SOF_TELEMETRY_VREGION
	/* the allocation made no system call, the user threads copy the counters */
	zassert_equal(tel_interim_alloc_bytes(), allocated);
#endif

	/* kernel code does not run the allocator, and frees nothing */
	zassert_is_null(vregion_alloc(test_vreg, 64));
	zassert_is_null(vregion_alloc_coherent(test_vreg, 64));
	vregion_free(test_vreg, user_ptr);
	zassert_is_null(vregion_user_alloc_align(test_vreg, 64, 0));
	vregion_user_free(test_vreg, user_ptr);
	zassert_equal(stats->allocated_bytes, allocated);

	run_vheap_case(VHEAP_FREE_KEPT, true, false);
	zassert_equal(stats->allocated_bytes, 0);
#if CONFIG_SOF_TELEMETRY_VREGION
	zassert_equal(tel_interim_alloc_bytes(), 0);
#endif

	run_vheap_case(VHEAP_REMOVE, true, false);
	vheap_vreg_destroy(test_vreg);
}

ZTEST(userspace_vregion_user_heap, interim_get_caller_check)
{
	test_vreg = vheap_vreg_create(VREGION_FLAG_USER_HEAP, true);

	/* an LL domain thread that is not the LL or IPC user thread */
	run_vheap_case(VHEAP_INTERIM_GET, false, true);

	vheap_vreg_destroy(test_vreg);
}

ZTEST(userspace_vregion_user_heap, corrupted_metadata_faults_user_only)
{
	struct sys_mutex *lock;
	struct sys_heap *sh;
#ifdef CONFIG_SYS_MUTEX_IMPL_K_MUTEX
	struct k_object *ko;
#endif

	test_vreg = vheap_vreg_create(VREGION_FLAG_USER_HEAP, true);
	run_vheap_case(VHEAP_ADD, true, false);
	zassert_ok(vheap_ret);
	run_vheap_case(VHEAP_ALLOC_KEEP, true, false);

	vregion_user_heap_test_get(test_vreg, &sh, &lock);
	zassert_not_null(sh);
	user_hdr = (uint32_t *)sh->heap;

	/*
	 * Make every chunk index in the header point at address 0x100, so
	 * that following one faults instead of writing to LL memory.
	 */
	user_hdr_value = (uint32_t)((0x100 - (uintptr_t)user_hdr) / 8);

	run_vheap_case(VHEAP_CORRUPT, true, false);
	run_vheap_case(VHEAP_ALLOC_CORRUPTED, true, true);

	/* the paths that used to run the allocator in the kernel */
	zassert_is_null(vregion_alloc(test_vreg, 64));
	vregion_free(test_vreg, user_ptr);

	/* the faulting thread may have died holding the heap lock */
#ifdef CONFIG_SYS_MUTEX_IMPL_K_MUTEX
	ko = k_object_find(lock);
	zassert_not_null(ko);
	k_mutex_init(ko->data.mutex);
#else
	sys_mutex_init(lock);
#endif

	/* the kernel frees the region with the corrupted heap */
	run_vheap_case(VHEAP_REMOVE, true, false);
	vheap_vreg_destroy(test_vreg);
	user_ptr = NULL;
}

ZTEST(userspace_vregion_user_heap, owner_lifetime_only)
{
	/* a DP module region, the kernel runs its interim heap */
	test_vreg = vheap_vreg_create(0, false);

	/* the DP thread of the module, not an LL or IPC user thread */
	vregion_owner_set(test_vreg, &user_thread);

	run_vheap_case(VHEAP_SYSCALL_ALLOC_FREE, false, false);

	/* never the kernel interim heap */
	vregion_set_interim(test_vreg);
	run_vheap_case(VHEAP_SYSCALL_ALLOC_REFUSED, false, false);

	/*
	 * nor any other thread while a DP thread owns the region: here the
	 * IPC user thread, while the owner is another thread, as the user
	 * thread of the test is the same thread object in both roles
	 */
	vregion_owner_set(test_vreg, (struct k_thread *)kernel_only_words);
	run_vheap_case(VHEAP_SYSCALL_ALLOC_REFUSED, true, false);

	/* the IPC user thread may once there is no owner */
	vregion_owner_set(test_vreg, NULL);
	run_vheap_case(VHEAP_SYSCALL_ALLOC_FREE, true, false);

	vheap_vreg_destroy(test_vreg);
}

ZTEST(userspace_vregion_user_heap, other_dp_thread_killed)
{
	struct vregion *own_vreg = vheap_vreg_create(0, false);

	/* the region of another module, also mapped for the caller */
	test_vreg = vheap_vreg_create(0, false);
	vregion_owner_set(own_vreg, &user_thread);

	run_vheap_case(VHEAP_SYSCALL_ALLOC, false, true);

	/* no owner at all */
	vregion_owner_set(own_vreg, NULL);
	run_vheap_case(VHEAP_SYSCALL_ALLOC, false, true);

	/* the pins of the killed calls are released */
	vheap_vreg_destroy(test_vreg);
	vheap_vreg_destroy(own_vreg);
}

#if CONFIG_SOF_VREGION_OWNER_HEAP
/* a DP module region with an owner heap, owned by the test thread */
static void owner_vreg_create(bool interim)
{
	test_vreg = vheap_vreg_create(VREGION_FLAG_OWNER_HEAP, interim);
	vregion_owner_set(test_vreg, &user_thread);

	memset(&owner_ctx, 0, sizeof(owner_ctx));
	owner_ctx.vreg = test_vreg;
}

/* the header of the owner heap, the counters at the start of the interim range */
static const struct vregion_user_heap_stats *owner_heap_stats(void)
{
	uintptr_t start;
	size_t size;

	zassert_ok(z_impl_vregion_interim_get(test_vreg, &start, &size));

	return sys_cache_uncached_ptr_get((__sparse_force void __sparse_cache *)
					  UINT_TO_POINTER(start));
}

ZTEST(userspace_vregion_user_heap, owner_heap_alloc_free)
{
	const struct vregion_user_heap_stats *stats;

	owner_vreg_create(false);

	/* the lifetime allocator, with the system calls */
	run_vheap_case(VHEAP_OWNER_ALLOC_KEEP, false, false);
	zassert_is_null(owner_ctx.uheap);
	run_vheap_case(VHEAP_OWNER_FREE_KEPT, false, false);

	/* then the interim heap, in user mode */
	vregion_set_interim(test_vreg);
	run_vheap_case(VHEAP_OWNER_ALLOC_FREE, false, false);
	stats = owner_heap_stats();
	zassert_equal(stats->allocated_bytes, 0);
	zassert_true(stats->max_allocated_bytes >= 1000);

	/* kernel code does not run the heap */
	run_vheap_case(VHEAP_OWNER_ALLOC_KEEP, false, false);
	zassert_is_null(vregion_alloc(test_vreg, 64));
	vregion_free(test_vreg, user_ptr);
	zassert_true(stats->allocated_bytes >= 64);
	run_vheap_case(VHEAP_OWNER_FREE_KEPT, false, false);
	zassert_equal(stats->allocated_bytes, 0);

	/* the IPC user thread does not get the range */
	run_vheap_case(VHEAP_ADD, true, false);
	zassert_equal(vheap_ret, -EPERM);

	vregion_owner_set(test_vreg, NULL);
	vheap_vreg_destroy(test_vreg);
}

ZTEST(userspace_vregion_user_heap, owner_heap_corrupted_faults_owner_only)
{
	struct sys_heap *sh;

	owner_vreg_create(true);
	run_vheap_case(VHEAP_OWNER_ALLOC_KEEP, false, false);

	sh = vregion_owner_heap_test_get(&owner_ctx);
	zassert_not_null(sh);
	user_hdr = (uint32_t *)sh->heap;

	/* as in corrupted_metadata_faults_user_only */
	user_hdr_value = (uint32_t)((0x100 - (uintptr_t)user_hdr) / 8);

	run_vheap_case(VHEAP_CORRUPT, false, false);
	run_vheap_case(VHEAP_OWNER_ALLOC_CORRUPTED, false, true);

	/* the kernel still refuses the heap, and frees the region */
	zassert_is_null(vregion_alloc(test_vreg, 64));
	vregion_free(test_vreg, user_ptr);
	user_ptr = NULL;

	vregion_owner_set(test_vreg, NULL);
	vheap_vreg_destroy(test_vreg);
}

ZTEST(userspace_vregion_user_heap, owner_interim_get_caller_check)
{
	owner_vreg_create(true);

	/* a thread that is neither the owner nor the LL or IPC user thread */
	vregion_owner_set(test_vreg, (struct k_thread *)kernel_only_words);
	run_vheap_case(VHEAP_INTERIM_GET, false, true);

	vregion_owner_set(test_vreg, NULL);
	vheap_vreg_destroy(test_vreg);
}
#endif

ZTEST(userspace_vregion_user_heap, kernel_heap_refused_to_user)
{
	/* the user threads only get regions whose interim heap they run */
	run_vheap_case(VHEAP_CREATE, true, false);
	vheap_ret = 0;
	run_vheap_case(VHEAP_CREATE_KERNEL_HEAP, true, true);
	zassert_equal(vheap_ret, 0, "kernel-run heap given to a user thread");
}

ZTEST_SUITE(userspace_vregion_user_heap, sof_boot_test_standalone_predicate, ll_user_heap_setup,
	    NULL, NULL, ll_user_heap_teardown);

#endif /* CONFIG_SOF_VREGION_USER_HEAP */

/**
 * SOF main has booted up and IPC handling is stopped.
 * Run test suites with ztest_run_all.
 */
static int run_tests(void)
{
	ztest_run_test_suite(userspace_ll_user_heap, false, 1, 1, NULL);
#if HAVE_LL_FAST_GET_COPIES && CONFIG_SOF_ZEPHYR_LL_FG_AREA_SIZE
	ztest_run_test_suite(userspace_ll_fast_get, false, 1, 1, NULL);
#endif
#if CONFIG_SOF_VREGION_USER_HEAP
	ztest_run_test_suite(userspace_vregion_user_heap, false, 1, 1, NULL);
#endif
	return 0;
}

SYS_INIT(run_tests, APPLICATION, 99);
