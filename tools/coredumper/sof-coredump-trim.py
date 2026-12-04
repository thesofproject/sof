#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Intel Corporation. All rights reserved.

"""Cut an Intel ADSP core dump capture down to the Zephyr core dump it holds.

On Intel ADSP the Zephyr core dump goes to the telemetry slot of the debug
memory window, and /sys/kernel/debug/sof/exception returns the whole slot. The
dump does not record its length, so the capture ends with the rest of the slot,
which the Zephyr core dump parser rejects. This tool parses the capture with the
Zephyr parser, stops at the first byte that does not start a known section and
writes the dump up to that point, ready for coredump_gdbserver.py.

Zephyr writes the sections of a dump in a fixed order, so a section out of that
order also ends the dump. Data after the dump that happens to form a valid
memory region is still kept, as gdb would show it as dumped memory.
"""

import argparse
import io
import logging
import os
import sys


def zephyr_base(arg):
    """Find the Zephyr tree: the argument, $ZEPHYR_BASE or the west workspace."""
    candidates = [arg, os.environ.get("ZEPHYR_BASE"),
                  os.path.join(os.path.dirname(os.path.abspath(__file__)),
                               "..", "..", "..", "zephyr")]
    for path in candidates:
        if path and os.path.isfile(os.path.join(path, "scripts", "coredump",
                                                "coredump_parser", "log_parser.py")):
            return path
    sys.exit("Zephyr tree not found: use --zephyr-base or set ZEPHYR_BASE")


class SectionTracker(io.BytesIO):
    """Remember where the parser read the last section ID.

    The parser reads each section ID as a single byte before the section
    itself, so a one-byte read marks the start of a section.
    """

    section_start = 0

    def read(self, size=-1):
        if size == 1:
            self.section_start = self.tell()
        return super().read(size)


def dump_parser(log_parser):
    """The Zephyr parser, stopping at a section that is out of order.

    Zephyr writes the sections of a dump in a fixed order: the architecture
    block, the threads metadata, the CPU snapshots, then the memory regions,
    with one architecture block and at most one threads metadata block. A
    section out of that order is data after the dump that happens to look like
    a section. The Zephyr parser would accept it, and a second architecture
    block would replace the registers of the dump.
    """

    class InOrder(log_parser.CoredumpLogFile):
        def __init__(self):
            super().__init__(None)
            self.last = None

        def in_order(self, rank, repeats, parse):
            if self.last is not None and (rank < self.last or
                                          (rank == self.last and not repeats)):
                return False
            self.last = rank
            return parse()

        def parse_arch_section(self):
            return self.in_order(0, False, super().parse_arch_section)

        def parse_threads_metadata_section(self):
            return self.in_order(1, False, super().parse_threads_metadata_section)

        def parse_cpu_snapshot_section(self):
            return self.in_order(2, True, super().parse_cpu_snapshot_section)

        def parse_memory_section(self):
            return self.in_order(3, True, super().parse_memory_section)

    return InOrder()


def dump_length(log_parser, data):
    """Length of the core dump at the start of data, or 0 if there is none."""
    logf = dump_parser(log_parser)
    logf.fd = SectionTracker(data)
    if logf.parse():
        end = len(data)
    else:
        # the dump ends where the section that failed to parse starts
        end = logf.fd.section_start
    if not logf.get_arch_data():
        return 0
    return end


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("capture", help="file read from /sys/kernel/debug/sof/exception")
    parser.add_argument("dump", help="output core dump for coredump_gdbserver.py")
    parser.add_argument("--zephyr-base", help="Zephyr tree (default: $ZEPHYR_BASE)")
    args = parser.parse_args()

    sys.path.insert(0, os.path.join(zephyr_base(args.zephyr_base), "scripts", "coredump"))
    from coredump_parser import log_parser  # pylint: disable=import-outside-toplevel

    with open(args.capture, "rb") as f:
        data = f.read()

    # the parser logs the section it cannot handle as an error, which is
    # expected here: that is where the dump ends
    logging.disable(logging.CRITICAL)
    length = dump_length(log_parser, data)
    if length:
        # check that the cut dump parses on its own
        logf = dump_parser(log_parser)
        logf.fd = io.BytesIO(data[:length])
        if not logf.parse():
            length = 0
    logging.disable(logging.NOTSET)

    if not length:
        sys.exit(f"{args.capture}: no Zephyr core dump found")

    with open(args.dump, "wb") as f:
        f.write(data[:length])
    print(f"{args.dump}: {length} of {len(data)} bytes")


if __name__ == "__main__":
    main()
