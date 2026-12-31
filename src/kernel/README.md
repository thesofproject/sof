# Kernel-only code (`src/kernel`)

> **Runs in:** Kernel — this is kernel code, which runs in supervisor context and which user
> code reaches through system calls. The exception is a few helpers that user threads also call
> directly and run in user mode, see
> [Helpers that user threads call directly](#helpers-that-user-threads-call-directly). See also
> [User/kernel split](../include/sof/userspace/README.md).

This directory collects the SOF code that belongs to the kernel: OS, hardware and
memory-domain facing code such as boot and initialization, inter-core communication and
module loading. Kernel-only code elsewhere in `src/` moves here one subsystem at a time as part
of the kernel / user-space partition.

## Layout

Each subdirectory keeps the path the code had under `src/`, so `src/<path>` moves to
`src/kernel/<path>`. For example `src/audio/base_fw.c` becomes `src/kernel/audio/base_fw.c`.
When only some files of a directory are kernel-only, only those files move, and the rest of
the directory stays where it is.

## Build

Zephyr builds everything below this directory into the `sof_kernel` library instead of
`modules_sof`. [`CMakeLists.txt`](CMakeLists.txt) makes `sof_kernel` the current Zephyr
library for this directory tree, so the CMake files of moved directories do not change. Their
Kconfig files are sourced from [`Kconfig`](Kconfig).

## Headers

Kernel-only headers are in [`include/sof/kernel`](include/sof/kernel) and are included as
`<sof/kernel/...>`, keeping the path they had below `sof/`: `sof/platform.h` is
`<sof/kernel/platform.h>`. The directory is on the include path of the firmware and of the
unit tests, but not of LLEXT modules. Kernel-only headers that the host builds
replace with their own versions, such as the `rtos/` headers, have not moved yet.
User-space code must not include anything from here: the `codestyle` CI workflow runs
`scripts/check_kernel_includes.py --sources --strict`, which fails when a user-space source or
header includes `<sof/kernel/...>`.

Code here may use kernel-only headers. User-space code must not call into it directly, apart
from the [helpers that user threads call directly](#helpers-that-user-threads-call-directly).
The checker in `scripts/check_kernel_includes.py` reports kernel-only includes from user-space
sources, and CI fails when one is added. The user-space sources that still include
kernel-only headers are listed in the `[leak-baseline]` section of
`scripts/kernel_user_partition.txt`; that list must only shrink.

The other direction is checked too: code here must not call user-space code or use its
data, because user-space code may be untrusted and its data is writable by user threads.
`scripts/check_kernel_calls.py` lists the user-space symbols that kernel objects reference,
from the objects of a build, and CI fails when a new reference is added. The references that
still have to be removed are listed in the `[kernel-user-baseline]` section of
`scripts/kernel_user_partition.txt`; that list must only shrink. `[kernel-user-refs]` lists the
references that are allowed, such as the entry functions of user threads.

## Helpers that user threads call directly

Kernel code must not call user-space code, so a helper that kernel code and user-space code both
use is kernel code too, and lives here. User threads call such a helper directly, without a
system call, and it runs in user mode with the access rights of the calling thread. Examples are
task initialisation (`schedule_task_init()` in `schedule/schedule-kernel.c`) and allocation from
the LL user heap (`schedule/zephyr_ll_user_heap.c`).

Code that can run in user mode must use only memory that the caller can access: no kernel-only
data, no privileged operations and no locks that a user thread can not take. It is not a way
into the kernel: it gives the caller no rights that the caller does not already have. All other
functions here are only for kernel code, and user code reaches them through system calls.
