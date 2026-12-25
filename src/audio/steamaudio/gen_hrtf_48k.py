#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Extract a compact 48 kHz DSP-sized Valve .hrtf binary table from Valve's
unmodified cipic_124.inl so steamaudio.llext fits comfortably in DSP SRAM
(<250 KB) with zero modifications to Valve's hrtf_map.cpp / hrtf_database.cpp.
"""
import math
import re
import struct
import sys


def parse_cipic_inl(inl_path: str) -> bytes:
    with open(inl_path, "r", encoding="utf-8") as f:
        text = f.read()
    # Extract array initializer inside { ... }
    m = re.search(r"\{([^}]+)\}", text, re.S)
    if not m:
        raise RuntimeError(f"Could not find byte array in {inl_path}")
    hex_bytes = re.findall(r"0x[0-9a-fA-F]+|\d+", m.group(1))
    return bytes(int(x, 0) for x in hex_bytes)


def compact_hrtf_48k(raw: bytes, az_stride: int = 2, el_stride: int = 4, target_samples: int = 128) -> bytes:
    off = 0
    fourcc, version = struct.unpack_from("<ii", raw, off)
    off += 8

    num_hrirs = struct.unpack_from("<i", raw, off)[0]
    off += 4

    # Directions: float pairs (elevation, azimuth) in canonical coords
    dirs = []
    for _ in range(num_hrirs):
        el, az = struct.unpack_from("<ff", raw, off)
        dirs.append((el, az))
        off += 8

    # CIPIC is 25 azimuths x 50 elevations = 1250, or similar row-major grid.
    # Determine grid dimensions via unique interaural azimuth count (first ring).
    # In CIPIC canonical coords, Valve sorts by interaural azimuth; row-major
    # blocks have constant azimuth ring length. Compute exact num_az / num_el.
    # Valve's CIPIC 124 has 25 azimuths x 50 elevations = 1250 (or 828 = 36x23).
    # Detect run length of azimuths in interaural coordinates just like hrtf_map.cpp:
    def to_interaural_az_deg(el_deg: float, az_deg: float) -> int:
        el_rad = math.radians(el_deg)
        az_rad = math.radians(az_deg)
        x = math.cos(el_rad) * math.sin(az_rad)
        x = max(-1.0, min(1.0, x))
        return int(round(math.degrees(math.asin(x))))

    ia_az = [to_interaural_az_deg(el, az) for (el, az) in dirs]
    num_az = len(set(ia_az))
    num_el = num_hrirs // num_az
    assert num_az * num_el == num_hrirs, f"Non-rectangular HRTF grid: {num_hrirs} != {num_az}*{num_el}"

    num_rates = struct.unpack_from("<i", raw, off)[0]
    off += 4
    rates = []
    for _ in range(num_rates):
        sr, ns = struct.unpack_from("<ii", raw, off)
        rates.append((sr, ns))
        off += 8

    hrir_48k = None
    orig_ns_48k = 0
    for sr, ns in rates:
        block_bytes = 2 * num_hrirs * ns * 4
        if sr == 48000:
            hrir_48k = raw[off : off + block_bytes]
            orig_ns_48k = ns
        off += block_bytes

    if hrir_48k is None:
        raise RuntimeError("48000 Hz table not found in cipic_124.inl")

    # Parse Ambisonics SH HRIRs if version >= 2
    sh_48k_order = None
    sh_48k_data = None
    if version >= 2 and off < len(raw):
        while off + 12 <= len(raw):
            order, sr, ns = struct.unpack_from("<iii", raw, off)
            off += 12
            num_coeffs = (order + 1) * (order + 1)
            sh_bytes = 2 * num_coeffs * ns * 4
            if sr == 48000:
                sh_48k_order = order
                sh_48k_data = (num_coeffs, ns, raw[off : off + sh_bytes])
            off += sh_bytes

    # Subsample grid evenly while keeping endpoints
    sel_az = list(range(0, num_az, az_stride))
    if (num_az - 1) not in sel_az:
        sel_az.append(num_az - 1)
    sel_el = list(range(0, num_el, el_stride))
    if (num_el - 1) not in sel_el:
        sel_el.append(num_el - 1)

    sel_indices = [a * num_el + e for a in sel_az for e in sel_el]
    new_num_hrirs = len(sel_indices)
    out_ns = min(target_samples, orig_ns_48k)

    def truncate_hrir(floats_in):
        out = list(floats_in[:out_ns])
        # Apply gentle 8-sample raised-cosine fade-out at tail end
        fade = min(8, out_ns // 4)
        for k in range(fade):
            w = 0.5 * (1.0 + math.cos(math.pi * (k + 1) / (fade + 1)))
            out[out_ns - fade + k] *= w
        return out

    out = bytearray()
    out += struct.pack("<ii", fourcc, version)
    out += struct.pack("<i", new_num_hrirs)
    for idx in sel_indices:
        out += struct.pack("<ff", dirs[idx][0], dirs[idx][1])

    # Single sample rate: 48000 Hz
    out += struct.pack("<i", 1)
    out += struct.pack("<ii", 48000, out_ns)

    # Ear 0 (left), then Ear 1 (right), each new_num_hrirs x out_ns floats
    ear_stride = num_hrirs * orig_ns_48k * 4
    for ear in range(2):
        for idx in sel_indices:
            base = ear * ear_stride + idx * orig_ns_48k * 4
            samples = struct.unpack_from(f"<{orig_ns_48k}f", hrir_48k, base)
            trunc = truncate_hrir(samples)
            out += struct.pack(f"<{out_ns}f", *trunc)

    # Ambisonics SH HRIRs for 48000 Hz
    if sh_48k_order is not None and sh_48k_data is not None:
        num_coeffs, sh_ns, sh_raw = sh_48k_data
        out += struct.pack("<iii", sh_48k_order, 48000, out_ns)
        sh_ear_stride = num_coeffs * sh_ns * 4
        for ear in range(2):
            for c in range(num_coeffs):
                base = ear * sh_ear_stride + c * sh_ns * 4
                samples = struct.unpack_from(f"<{sh_ns}f", sh_raw, base)
                trunc = truncate_hrir(samples)
                out += struct.pack(f"<{out_ns}f", *trunc)

    return bytes(out)


def main():
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <cipic_124.inl> <out_hrtf_48k.cpp>", file=sys.stderr)
        sys.exit(1)

    raw = parse_cipic_inl(sys.argv[1])
    compact = compact_hrtf_48k(raw, az_stride=4, el_stride=8, target_samples=96)

    with open(sys.argv[2], "w", encoding="utf-8") as f:
        f.write("/* Auto-generated compact 48 kHz CIPIC HRTF table from Valve cipic_124.inl */\n")
        f.write("#include <types.h>\n")
        f.write(f"/* Compact 48 kHz HRTF size: {len(compact)} bytes */\n")
        f.write("ipl::byte_t gDefaultHrtfData[] = {\n")
        for i in range(0, len(compact), 16):
            chunk = compact[i : i + 16]
            f.write("  " + ", ".join(f"0x{b:02x}" for b in chunk) + ",\n")
        f.write("};\n")

    print(f"Generated compact 48 kHz HRTF table: {len(raw)} B -> {len(compact)} B")


if __name__ == "__main__":
    main()
