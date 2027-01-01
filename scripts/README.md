# SOF Helper Scripts

This folder contains a lot of useful scripts that can speed up development for routine tasks or simplify execution of complex tasks.

## Build Scripts

SOF has several build targets depending on whether you are building firmware, tooling, documentation or topologies. This directory has a helper for each.

### Firmware Build (`xtensa-build-zephyr.py`)

Firmware can either be built using west commands directly or by the `xtensa-build-zephyr.py` script. This script wraps up the west commands and can build using either the Zephyr SDK compiler or the Cadence xtensa compiler for xtensa targets.

Please run the script with `--help` to see all options.

E.g to build SOF for Intel Pantherlake:

1) Enable the python virtual environment for west. This should be in your SOF workspace installation directory. Default is `~/work/sof` (only needs run once).

```bash
source ~/work/sof/.venv/bin/activate
```

2) Now run the build script. *Note: most build errors are a result of ingredients being out of sync with the west manifest. Please run `west update` and rebuild before fixing/reporting build errors.*

```bash
./scripts/xtensa-build-zephyr.py -p ptl
```

## Tools and Topologies

Tooling and topology can be built together using one script. To build all topologies please run:

```bash
./scripts/build-tools.sh
```

**Options for `build-tools.sh`:**

* `-c` : Rebuild `ctl/` tool
* `-l` : Rebuild `logger/` tool
* `-p` : Rebuild `probes/` tool
* `-T` : Rebuild ALL `topology/` targets
* `-X` : Rebuild topology1 only
* `-Y` : Rebuild topology2 only
* `-s` : Force sequential (one at a time) topology builds, for debugging. Topologies build in parallel by default.
* `-t` : Rebuild test topologies
* `-A` : Clone and rebuild the local ALSA git version for `alsa-lib` and `alsa-utils` with latest non-distro features.
* `-C` : No build, only CMake re-configuration. Shows CMake targets.

*Warning: building tools is incremental by default. To build from scratch delete the `tools/build_tools` directory or use `-C`.*

### ALSA Specific Build (`build-alsa-tools.sh`)

If you want to pull down and explicitly recompile only the associated ALSA libraries from their public `alsa-lib` GitHub upstream independently of SOF topologies:

```bash
./scripts/build-alsa-tools.sh
```

## Testbench and Emulation

Testbench is a host application that is used to run SOF processing modules on developers PC. This allows for module development using regular host based tooling.

The testbench is in [sof-utils](https://github.com/thesofproject/sof-utils), in
`sof-testbench/`, with its build (`scripts/rebuild-testbench.sh`, also for `xt-run`),
helper and profiling scripts. It builds the modules of this SOF tree; see its README.

### Running the Testbench (`host-testbench.sh`)

Starts the testing sequences. This invokes specific components to ensure basic inputs process without segfaults.
It runs the sof-utils testbench next to `sof` in the west workspace, or the binary in `TESTBENCH_BIN`.

```bash
../sof-utils/sof-testbench/scripts/rebuild-testbench.sh
./scripts/host-testbench.sh
```

## Docker

`scripts/docker_build/zephyr_lite/Dockerfile` defines the `thesofproject/zephyr-lite`
container image used by GitHub Actions firmware build workflows.
