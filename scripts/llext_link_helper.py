#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause

# We need to calculate ELF section addresses of an LLEXT module and use them to
# run the linker. We could just use Python to calculate addresses and pass them
# back to cmake to have it call the linker. However, there doesn't seem to be a
# portable way to do that. Therefore we pass the linker path and all the command
# line parameters to this script and call the linker directly.

import os
import sys
import argparse
import struct
import subprocess
from elftools.elf.elffile import ELFFile
from elftools.elf.constants import SH_FLAGS
import re
import pathlib

args = None
def parse_args():
	global args

	parser = argparse.ArgumentParser(description='Helper utility to run a linker command '
                                         'with calculated ELF section addresses')

	parser.add_argument('command', type=str, help='Linker command to execute')
	parser.add_argument('params', nargs='+', help='Additional linker parameters')
	parser.add_argument("-f", "--file", required=True, type=str,
						help='Object file name')
	parser.add_argument("-c", "--copy", required=True, type=str,
						help='Objcopy command')
	parser.add_argument("-o", "--output", required=True, type=str,
						help='Output file name')
	parser.add_argument("-t", "--text-addr", required=True, type=str,
						help='.text section address')
	parser.add_argument("-s", "--size-file", required=True, type=str,
						help='File with stored accumulated size')

	args = parser.parse_args()

def align_up(addr, align):
	upper = addr + align - 1
	return upper - (upper % align)

def max_alignment(addr, align1, align2):
	if align2 > align1:
		align1 = align2

	upper = addr + align1 - 1
	return upper - (upper % align1)

# The Zephyr LLEXT loader merges the sections of an extension into regions by
# type: code, read-only data and writable data, and pads the start of each
# region down to the largest alignment of its sections. For relocatable
# objects it only moves the file offset of the region that way, not its
# address, so if the first section of a region isn't at a file offset with
# that alignment, addresses within that region are translated to wrong file
# offsets. Among other things the names of symbols, exported by the module,
# can't be found then. Return the sections, which have to be aligned in the
# file to avoid that, and their required alignment.
def region_alignment_fixes(path, detached):
	regions = {}

	with open(path, 'rb') as f:
		elf = ELFFile(f)

		for section in elf.iter_sections():
			s_flags = section.header['sh_flags']

			if (not s_flags & SH_FLAGS.SHF_ALLOC or s_flags & SH_FLAGS.SHF_TLS or
			    not section.header['sh_size'] or section.name in detached):
				continue

			if section.name == '.exported_sym':
				region = 'export'
			elif section.header['sh_type'] != 'SHT_PROGBITS':
				continue
			elif s_flags & SH_FLAGS.SHF_EXECINSTR:
				region = 'text'
			elif s_flags & SH_FLAGS.SHF_WRITE:
				region = 'data'
			else:
				region = 'rodata'

			regions.setdefault(region, []).append((section.header['sh_offset'],
							       section.name,
							       section.header['sh_addralign'],
							       section.header['sh_addr']))

	fixes = []

	for sections in regions.values():
		offset, name, align, addr = min(sections)
		region_align = max(s[2] for s in sections)

		if offset % region_align == 0:
			continue

		if addr % region_align:
			print(f'llext_link_helper.py: WARNING: cannot align {name} to {region_align}',
			      file=sys.stderr)
			continue

		fixes.append((name, region_align))

	return fixes

# A partial (-r) link keeps every per-function section and every C++ COMDAT
# group as a separate section. Below, all executable sections except .text
# are linked to run from DRAM, and sections only pulled in from libraries
# wouldn't be seen in the input object at all and would stay at address 0.
# So for relocatable modules first partially link all objects and libraries
# into a single object, dissolving section groups and merging sections of
# the same type, and then calculate addresses for that object.
# Returns the merged object and the linker parameters to use with it, or
# None if the linker doesn't support this.
def prelink_relocatable():
	merged = f'{args.file}.merged'
	script = pathlib.Path(__file__).parent / 'llext_merge_sections.ld'

	command = [args.command] + args.params + ['-Wl,--force-group-allocation',
						  f'-Wl,-T,{script}', '-o', merged]
	if subprocess.run(command).returncode != 0:
		print('llext_link_helper.py: WARNING: pre-linking failed, '
		      'linking without merging sections', file=sys.stderr)
		return None

	# All objects and libraries are in the merged object now, keep options
	options = [p for p in args.params if p.startswith('-') and
		   not p.startswith(('-l', '-L'))]

	return merged, options + [merged]

R_XTENSA_NONE = 0
R_XTENSA_ASM_EXPAND = 11
R_XTENSA_SLOT0_OP = 20

# Check if the Zephyr LLEXT loader would leave this instruction unchanged,
# see r_xtensa_slot0_op_relocate(): it only patches L32R and CALLn
# instructions with an all-zero operand field
def xtensa_slot0_resolved(insn):
	b0, b1, b2 = insn
	if b1 or b2:
		return True
	if (b0 & 0xf) == 1:
		return False
	return not ((b0 & 0xf) == 5 and not (b0 & 0xc0))

# Most relocations in a partially linked Xtensa object need no action at
# run time: R_XTENSA_NONE and R_XTENSA_ASM_EXPAND ones, and R_XTENSA_SLOT0_OP
# ones for PC-relative references within a section, which the linker has
# already resolved. Still the loader has to read each of them, together with
# its symbol and the instruction in the module image, which is in slow DRAM.
# Remove them from the relocation sections.
def prune_xtensa_relocs(path):
	RELA_SIZE = 12

	with open(path, 'rb') as f:
		elf = ELFFile(f)
		if elf['e_machine'] != 'EM_XTENSA' or elf['e_type'] != 'ET_REL':
			return

		shoff = elf['e_shoff']
		shentsize = elf['e_shentsize']
		updates = []
		dropped = 0
		total = 0

		for idx, section in enumerate(elf.iter_sections()):
			if section['sh_type'] != 'SHT_RELA' or section['sh_entsize'] != RELA_SIZE:
				continue

			target = elf.get_section(section['sh_info'])
			data = target.data() if target['sh_type'] != 'SHT_NOBITS' else b''
			raw = section.data()
			kept = bytearray()

			for i in range(0, len(raw), RELA_SIZE):
				r_offset, r_info = struct.unpack_from('<II', raw, i)
				r_type = r_info & 0xff
				total += 1

				if r_type in (R_XTENSA_NONE, R_XTENSA_ASM_EXPAND) or \
				   (r_type == R_XTENSA_SLOT0_OP and r_offset + 3 <= len(data) and
				    xtensa_slot0_resolved(data[r_offset:r_offset + 3])):
					dropped += 1
					continue

				kept += raw[i:i + RELA_SIZE]

			if len(kept) != len(raw):
				updates.append((idx, section['sh_offset'], len(raw), bytes(kept)))

	with open(path, 'r+b') as f:
		for idx, offset, size, kept in updates:
			f.seek(offset)
			f.write(kept + bytes(size - len(kept)))
			# sh_size of an Elf32_Shdr is at offset 20
			f.seek(shoff + idx * shentsize + 20)
			f.write(struct.pack('<I', len(kept)))

	print(f'llext_link_helper.py: dropped {dropped} of {total} relocations not needing '
	      'run-time processing')

def promote_defined_weak_syms(path):
	# Zephyr llext_load/llext_link only index and relocate STB_GLOBAL and
	# STB_LOCAL symbols, leaving STB_WEAK relocations (e.g. C++ templates
	# and vtables) unpatched at 0. Promote defined STB_WEAK FUNC/OBJECT
	# symbols to STB_GLOBAL so LLEXT resolves them against ext->sym_tab.
	SYM_SIZE = 16
	STB_GLOBAL = 1
	STB_WEAK = 2
	STT_OBJECT = 1
	STT_FUNC = 2
	SHN_UNDEF = 0
	SHN_LORESERVE = 0xff00

	with open(path, 'rb') as f:
		elf = ELFFile(f)
		if elf['e_type'] != 'ET_REL':
			return
		symtab = None
		for section in elf.iter_sections():
			if section['sh_type'] == 'SHT_SYMTAB' and section['sh_entsize'] == SYM_SIZE:
				symtab = section
				break
		if symtab is None:
			return
		sh_offset = symtab['sh_offset']
		raw = bytearray(symtab.data())

	promoted = 0
	for off in range(0, len(raw), SYM_SIZE):
		st_info = raw[off + 12]
		st_shndx, = struct.unpack_from('<H', raw, off + 14)
		bind = st_info >> 4
		stype = st_info & 0xf
		if (bind == STB_WEAK and stype in (STT_OBJECT, STT_FUNC) and
		    SHN_UNDEF < st_shndx < SHN_LORESERVE):
			raw[off + 12] = (STB_GLOBAL << 4) | stype
			promoted += 1

	if promoted:
		with open(path, 'r+b') as f:
			f.seek(sh_offset)
			f.write(raw)
		print(f'llext_link_helper.py: promoted {promoted} defined STB_WEAK symbols to STB_GLOBAL')

def main():
	global args

	parse_args()

	# Get the size of the previous module, if this isn't the first one.
	# It is used to automatically calculate starting address of the current
	# module.
	try:
		with open(args.size_file, 'r') as f_size:
			size = int(f_size.read().strip(), base = 0)
	except OSError:
		size = 0

	text_addr = int(args.text_addr, 0) + size
	text_size = 0

	# File names differ when building shared or relocatable objects
	if args.file[:-3] == '.so':
		p = re.compile(r'(^lib|\.so$)')
		fname = args.file
	else:
		fpath = pathlib.Path(args.file)
		fname = fpath.name
		p = re.compile(r'(^lib|_llext_lib\.obj$)')
	module = p.sub('', fname)

	command = [args.command]

	executable = []
	writable = []
	readonly = []
	readonly_dram = []

	text_found = False

	params = args.params
	elf_file = args.file

	if '-r' in params:
		merged = prelink_relocatable()
		if merged:
			params = merged[1]
			elf_file = merged[0]

	elf = ELFFile(open(elf_file, 'rb'))

	# Create an object file with sections grouped by their properties,
	# similar to how program segments are created: all executable sections,
	# then all read-only data sections, and eventually all writable data
	# sections like .data and .bss. Each group is aligned on a page boundary
	# (0x1000) to make dynamic memory mapping possible. The resulting object
	# file will either be a shared library or a relocatable (partially
	# linked) object, depending on the build configuration.
	for section in elf.iter_sections():
		s_flags = section.header['sh_flags']
		s_type = section.header['sh_type']
		s_name = section.name
		s_size = section.header['sh_size']
		s_alignment = section.header['sh_addralign']

		if not s_flags & SH_FLAGS.SHF_ALLOC:
			continue

		if (s_flags & (SH_FLAGS.SHF_ALLOC | SH_FLAGS.SHF_EXECINSTR) ==
                    SH_FLAGS.SHF_ALLOC | SH_FLAGS.SHF_EXECINSTR and
		    s_type == 'SHT_PROGBITS'):
			# An executable section.
			if s_name == '.text':
				text_found = True
				text_addr = max_alignment(text_addr, 0x1000, s_alignment)
				text_size = s_size
				command.append(f'-Wl,-Ttext=0x{text_addr:x}')
			else:
				executable.append(section)

			continue

		if (s_flags & (SH_FLAGS.SHF_WRITE | SH_FLAGS.SHF_ALLOC) ==
                    SH_FLAGS.SHF_WRITE | SH_FLAGS.SHF_ALLOC):
			# .data, .bss or other writable sections
			writable.append(section)
			continue

		if s_type == 'SHT_PROGBITS' and s_flags & SH_FLAGS.SHF_ALLOC:
			# .rodata or other read-only sections
			if s_name == '.coldrodata':
				readonly_dram.append(section)
			else:
				readonly.append(section)

	if not text_found:
		raise RuntimeError('No .text section found in the object file')

	# The original LLEXT support in SOF linked all LLEXT modules with pre-
	# calculated addresses. Such modules can only be used at those exact
	# addresses, so we map memory buffers for such modules to those
	# addresses and copy them there.
	# Now we also need to be able to re-link parts of modules at run-time to
	# run at arbitrary memory locations. One of the use-cases is running
	# parts of the module directly in DRAM - sacrificing performance but
	# saving scarce SRAM. We achieve this by placing non-performance
	# critical functions in a .cold ELF section, read-only data in a
	# .coldrodata ELF section, etc. When compiling and linking such
	# functions, an additional .cold.literal section is automatically
	# created.
	# This script links those sections at address 0. We could hard-code
	# section names, but so far we choose to only link .text the "original"
	# way and all other executable sections we link at 0. For data sections
	# we accept only the .coldrodata name for now.

	dram_addr = 0
	first_dram_text = None
	first_dram_rodata = None

	for section in executable:
		s_alignment = section.header['sh_addralign']
		s_name = section.name

		if not first_dram_text:
			first_dram_text = s_name

		dram_addr = align_up(dram_addr, s_alignment)

		command.append(f'-Wl,--section-start={s_name}=0x{dram_addr:x}')

		dram_addr += section.header['sh_size']

	dram_addr = align_up(dram_addr, 0x1000)

	for section in readonly_dram:
		s_alignment = section.header['sh_addralign']
		s_name = section.name

		if not first_dram_rodata:
			first_dram_rodata = s_name

		dram_addr = align_up(dram_addr, s_alignment)

		command.append(f'-Wl,--section-start={s_name}=0x{dram_addr:x}')

		dram_addr += section.header['sh_size']

	start_addr = align_up(text_addr + text_size, 0x1000)

	for section in readonly:
		s_alignment = section.header['sh_addralign']
		s_name = section.name

		start_addr = align_up(start_addr, s_alignment)

		command.append(f'-Wl,--section-start={s_name}=0x{start_addr:x}')

		start_addr += section.header['sh_size']

	start_addr = align_up(start_addr, 0x1000)

	for section in writable:
		s_alignment = section.header['sh_addralign']
		s_name = section.name

		start_addr = align_up(start_addr, s_alignment)

		if s_name == '.data':
			command.append(f'-Wl,-Tdata=0x{start_addr:x}')
		else:
			command.append(f'-Wl,--section-start={s_name}=0x{start_addr:x}')

		start_addr += section.header['sh_size']

	command.extend(['-o', f'{args.file}.tmp'])
	command.extend(params)

	subprocess.run(command)

	if '-r' in params:
		prune_xtensa_relocs(f'{args.file}.tmp')
		promote_defined_weak_syms(f'{args.file}.tmp')

	copy_command = [args.copy]

	if first_dram_text:
		copy_command.extend(['--set-section-alignment', f'{first_dram_text}=4096'])
	if first_dram_rodata:
		copy_command.extend(['--set-section-alignment', f'{first_dram_rodata}=4096'])

	if '-r' in args.params:
		detached = [section.name for section in executable + readonly_dram]

		for s_name, s_align in region_alignment_fixes(f'{args.file}.tmp', detached):
			copy_command.extend(['--set-section-alignment', f'{s_name}={s_align}'])

	copy_command.extend([f'{args.file}.tmp', f'{args.output}'])
	subprocess.run(copy_command)

if __name__ == "__main__":
	main()
