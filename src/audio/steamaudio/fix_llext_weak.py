#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Rewrite R_XTENSA_32 relocations targeting defined STB_WEAK symbols in an ELF32
LLEXT to target the defining section's STT_SECTION symbol (folding st_value into
the relocated 32-bit word).

Why: Zephyr's llext_link.c switches only on STB_GLOBAL and STB_LOCAL (skipping
STB_WEAK), and Xtensa's arch_elf_relocate_local() only uses the defining section's
sh_addr for STT_SECTION symbols. Folding st_value into the target word and
pointing the relocation at the section symbol makes C++ vtables (_ZTV*) and
weak inline/template symbols relocate with 100% accuracy on Xtensa LLEXT.
"""
import struct
import sys

SHT_SYMTAB = 2
SHT_RELA = 4
STB_LOCAL = 0
STB_WEAK = 2
STT_SECTION = 3
R_XTENSA_32 = 1


def rewrite_weak_relocs(elf_path: str) -> int:
    data = bytearray(open(elf_path, "rb").read())
    e_shoff, = struct.unpack_from("<I", data, 32)
    e_shentsize, e_shnum = struct.unpack_from("<HH", data, 46)

    sections = []
    symtab_idx = None
    for i in range(e_shnum):
        sh_off = e_shoff + i * e_shentsize
        sh = struct.unpack_from("<IIIIIIIIII", data, sh_off)
        # (name, type, flags, addr, offset, size, link, info, addralign, entsize)
        sections.append(sh)
        if sh[1] == SHT_SYMTAB:
            symtab_idx = i

    if symtab_idx is None:
        return 0

    sym_sh = sections[symtab_idx]
    sym_off, sym_size, sym_entsize = sym_sh[4], sym_sh[5], sym_sh[9]
    num_syms = sym_size // sym_entsize

    # Map section index -> STT_SECTION symbol index
    sect_sym_map = {}
    syms = []
    for j in range(num_syms):
        off = sym_off + j * sym_entsize
        st_name, st_value, st_size, st_info, st_other, st_shndx = struct.unpack_from("<IIIBBH", data, off)
        syms.append((st_name, st_value, st_size, st_info, st_other, st_shndx))
        bind = st_info >> 4
        stype = st_info & 0xF
        if bind == STB_LOCAL and stype == STT_SECTION:
            sect_sym_map[st_shndx] = j

    rewritten = 0
    for i, sh in enumerate(sections):
        if sh[1] != SHT_RELA:
            continue
        rela_off, rela_size, target_shndx, rela_entsize = sh[4], sh[5], sh[7], sh[9]
        target_sh = sections[target_shndx]
        target_file_off = target_sh[4]
        num_relas = rela_size // rela_entsize

        for k in range(num_relas):
            roff = rela_off + k * rela_entsize
            r_offset, r_info, r_addend = struct.unpack_from("<IIi", data, roff)
            r_sym = r_info >> 8
            r_type = r_info & 0xFF
            if r_type != R_XTENSA_32 or r_sym >= num_syms:
                continue

            _, st_value, _, st_info, _, st_shndx = syms[r_sym]
            bind = st_info >> 4
            if bind == STB_WEAK and st_shndx != 0 and st_shndx in sect_sym_map:
                sect_sym = sect_sym_map[st_shndx]
                # Fold st_value + r_addend into target 32-bit word
                word_off = target_file_off + r_offset
                cur_word, = struct.unpack_from("<I", data, word_off)
                new_word = (cur_word + st_value + r_addend) & 0xFFFFFFFF
                struct.pack_into("<I", data, word_off, new_word)
                # Point relocation at STT_SECTION symbol with addend 0
                new_info = (sect_sym << 8) | R_XTENSA_32
                struct.pack_into("<IIi", data, roff, r_offset, new_info, 0)
                rewritten += 1

    with open(elf_path, "wb") as f:
        f.write(data)
    return rewritten


if __name__ == "__main__":
    n = rewrite_weak_relocs(sys.argv[1])
    print(f"Rewrote {n} STB_WEAK R_XTENSA_32 relocations -> STT_SECTION in {sys.argv[1]}")
