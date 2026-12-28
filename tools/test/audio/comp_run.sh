#!/bin/bash
# SPDX-License-Identifier: BSD-3-Clause
# Copyright(c) 2018-2020 Intel Corporation. All rights reserved.

# stop on most errors
set -e

usage ()
{
    cat <<EOFHELP
Usage:     $0 <options> <comp direction bits_in bits_out fs_in fs_out input output>
Example 1: $0 volume playback 16 16 48000 48000 input.raw output.raw
Example 2: $0 -e volume_trace.txt -t volume_config.sh

Where volume_config.sh could be e.g. next. Minimal configuration need is only
the COMP line.

# Volume component configuration
COMP=gain
DIRECTION=playback
BITS_IN=16
BITS_OUT=16
CHANNELS_IN=2
CHANNELS_OUT=2
FS_IN=48000
FS_OUT=48000
FN_IN=input.raw
FN_OUT=output.raw
FN_TRACE:=trace.txt # This is default value if FN_TRACE is not set via -e option
VALGRIND=true
XTRUN=
TESTBENCH=sof-testbench4
EOFHELP
}

parse_args ()
{
    # Defaults
    DIRECTION=playback
    BITS_IN=16
    BITS_OUT=
    CHANNELS_IN=2
    CHANNELS_OUT=
    FS_IN=48000
    FS_OUT=
    VALGRIND=true
    DEBUG=
    SOURCED_CONFIG=false
    FN_TRACE=
    EXTRA_OPTS=
    XTRUN=
    TESTBENCH=sof-testbench4

    while getopts ":he:t:" opt; do
        case "${opt}" in
            e)
                FN_TRACE="${OPTARG}"
                ;;
            h)
                usage
                exit
                ;;
            t)
                # shellcheck disable=SC1090
                source "${OPTARG}"
                SOURCED_CONFIG=true
                ;;
            *)
                usage
                exit 1
                ;;
        esac
    done

    shift $((OPTIND -1))

    if ! "$SOURCED_CONFIG"; then
        [ $# -eq 8 ] || {
            usage "$0"
            exit 1
        }

        COMP="$1"
        DIRECTION="$2"
        BITS_IN="$3"
        BITS_OUT="$4"
        FS_IN="$5"
        FS_OUT="$6"
        FN_IN="$7"
        FN_OUT="$8"
    fi

    if [[ -z $BITS_OUT ]]; then
        BITS_OUT=$BITS_IN
    fi

    if [[ -z $FS_OUT ]]; then
        FS_OUT=$FS_IN
    fi

    if [[ -z $CHANNELS_OUT ]]; then
        CHANNELS_OUT=$CHANNELS_IN
    fi
}

delete_file_check ()
{
    if [ -f "$1" ]; then
        rm -f "$1"
    fi
}

run_testbench ()
{
    delete_file_check "$FN_OUT"
    delete_file_check "$FN_TRACE"
    if [ -z "$FN_TRACE" ]; then
        # shellcheck disable=SC2086
        $VALGRIND_CMD $CMD
    else
        $VALGRIND_CMD $CMD 2> "$FN_TRACE" || {
            local ret=$?
            echo ----------------------------------------------------------
            cat "$FN_TRACE"
            echo ----------------------------------------------------------
            return $ret # "exit" would be for something unexpected and catastrophic,
                        # not for a "regular" test failure
        }
    fi
}

parse_args "$@"

# Path to topologies (sof-topologies sibling checkout by default)
SOF_TOPOLOGIES_DIR=${SOF_TOPOLOGIES_DIR:-../../../../sof-topologies}
TPLG_DIR="${SOF_TOPOLOGIES_DIR}/build/test/topology"

# Testbench path and executable: the sof-utils testbench next to sof, as in
# the west workspace, or TESTBENCH_DIR. TESTBENCH_BIN overrides the host build.
TESTBENCH_DIR=${TESTBENCH_DIR:-../../../../sof-utils/sof-testbench}
if [[ -z $XTRUN ]]; then
    PATH_TESTBENCH=${TESTBENCH_BIN:-$TESTBENCH_DIR/build_testbench/install/bin/$TESTBENCH}
else
    BUILD_DIR=$TESTBENCH_DIR/build_xt_testbench
    PATH_TESTBENCH="$BUILD_DIR"/$TESTBENCH
    source "$BUILD_DIR"/xtrun_env.sh
    XTRUN_CMD=$XTENSA_PATH/$XTRUN
    if $VALGRIND; then
        >&2 printf "WARNING: Ignoring VALGRIND with xt-run\n"
        VALGRIND=false
    fi
fi

if $VALGRIND; then
    VALGRIND_CMD="valgrind --leak-check=yes --error-exitcode=1"
else
    VALGRIND_CMD=
fi

HOST_EXE="$XTRUN_CMD $PATH_TESTBENCH"

# Use topology from component test topologies
INFMT=s${BITS_IN}le
OUTFMT=s${BITS_OUT}le
TPLGFN=test-${DIRECTION}-ssp5-mclk-0-I2S-${COMP}-${INFMT}-${OUTFMT}-48k-24576k-codec.tplg
TPLG_BUILD_TIP="Please build test topologies in sof-topologies (./scripts/build-topology.sh -t)"
PIPELINES=

[[ $TESTBENCH == "sof-testbench4" ]] && {
    # With comp benchmark topologies for playback use pipelines 1-2, for capture 3-4
    [[ $DIRECTION == "playback" ]] && PIPELINES="-p 1,2"
    [[ $DIRECTION == "capture" ]] && PIPELINES="-p 3,4"
    TPLGFN=sof-hda-benchmark-${COMP}${BITS_IN}.tplg
    if [[ -n "${SOF_TPLG_DIR:-}" ]]; then
        TPLG_DIR="${SOF_TPLG_DIR}/development"
    else
        TPLG_DIR="${SOF_TOPOLOGIES_DIR}/build/topology2/development"
    fi
    TPLG_BUILD_TIP="Please build topology2 in sof-topologies (./scripts/build-topology.sh -2)"
}

TPLG=${TPLG_DIR}/${TPLGFN}
[ -f "$TPLG" ] || {
    echo
    echo "Error: topology $TPLG does not exist."
    echo "$TPLG_BUILD_TIP"
    exit 1
}

# If binary test vectors
if [ "${FN_IN: -4}" == ".raw" ]; then
    BINFMT="-b S${BITS_IN}_LE"
else
    BINFMT=""
fi

# Run command
OPTS="$DEBUG -r $FS_IN -R $FS_OUT -c $CHANNELS_IN -n $CHANNELS_OUT $BINFMT $PIPELINES -t $TPLG"
DATA="-i $FN_IN -o $FN_OUT"
ARG="$OPTS $EXTRA_OPTS $DATA"
CMD="$HOST_EXE $ARG"

# Run test bench
echo "Command:         $HOST_EXE"
echo "Argument:        $ARG"

run_testbench
