#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
#
# Copyright(c) 2026 Intel Corporation.
#
# Generate or decode SOF IPC4 Topology2 bytes-control configuration blobs
# (struct sof_abi_hdr + struct sof_ultrasound_tx_config / rx_config) for
# per-board ultrasonic gesture & presence sensing tuning.

import argparse
import math
import re
import struct
import sys

SOF_IPC4_ABI_MAGIC = 0x34464F53  # 'S', 'O', 'F', '4'
SOF_ABI_VER_3_27_0 = (3 << 24) | (27 << 12) | 0
SOF_ULTRASOUND_ABI_VERSION = 1

SOF_US_TX_PARAM_CONFIG = 1
SOF_US_RX_PARAM_CONFIG = 1

SOF_US_RX_FLAG_SWAP_LR = 1 << 0

# struct sof_abi_hdr: magic, type, size, abi, reserved[4] (32 bytes)
ABI_HDR_FMT = "<IIII4I"
ABI_HDR_SIZE = struct.calcsize(ABI_HDR_FMT)

# struct sof_ultrasound_tx_config: version, mode, carrier_hz[2], amplitude_q31,
#   ramp_ms, duty_period_ms, duty_on_ms, auto_boost_on_presence (36 bytes? Check!)
# Wait: version(4) + mode(4) + carrier_hz[2](8) + amplitude_q31(4) +
#       ramp_ms(4) + duty_period_ms(4) + duty_on_ms(4) + auto_boost_on_presence(4) = 36 bytes!
TX_CFG_FMT = "<IIIIiIIII"
TX_CFG_SIZE = struct.calcsize(TX_CFG_FMT)

# struct sof_ultrasound_rx_config: version, enable, carrier_hz[2], snr_threshold_q8,
#   min_peak_level, cooldown_ms, tap_window_ms, swipe_min_lag_ms, swipe_max_lag_ms,
#   presence_timeout_ms, input_gain_shift, flags (52 bytes)
RX_CFG_FMT = "<13I"
RX_CFG_SIZE = struct.calcsize(RX_CFG_FMT)


def dbfs_to_q31(dbfs: float) -> int:
    if dbfs <= -120.0:
        return 0
    scale = min(1.0, max(0.0, 10.0 ** (dbfs / 20.0)))
    return int(round(scale * 0x7FFFFFFF))


def q31_to_dbfs(val: int) -> float:
    if val <= 0:
        return -120.0
    return 20.0 * math.log10(val / float(0x7FFFFFFF))


def format_tplg2_bytes(obj_name: str, blob: bytes, comment_lines: list[str]) -> str:
    lines = [f"# {c}" for c in comment_lines]
    lines.append(f'Object.Base.data."{obj_name}" {{')
    lines.append('\tbytes "')
    for i in range(0, len(blob), 8):
        chunk = blob[i:i + 8]
        hex_str = ",".join(f"0x{b:02x}" for b in chunk)
        suffix = "," if (i + 8) < len(blob) else '"'
        lines.append(f"\t\t{hex_str}{suffix}")
    lines.append("}")
    return "\n".join(lines) + "\n"


def pack_blob(param_id: int, payload: bytes) -> bytes:
    hdr = struct.pack(
        ABI_HDR_FMT,
        SOF_IPC4_ABI_MAGIC,
        param_id,
        len(payload),
        SOF_ABI_VER_3_27_0,
        0, 0, 0, 0,
    )
    return hdr + payload


def decode_file(path: str) -> None:
    raw = open(path, "rb").read()
    try:
        txt = raw.decode("utf-8")
        hex_bytes = re.findall(r"0x([0-9a-fA-F]{2})", txt)
        if hex_bytes:
            raw = bytes(int(h, 16) for h in hex_bytes)
    except UnicodeDecodeError:
        pass

    if len(raw) < ABI_HDR_SIZE:
        raise SystemExit(f"Blob too short ({len(raw)} bytes)")

    magic, param_id, size, abi, *_ = struct.unpack(ABI_HDR_FMT, raw[:ABI_HDR_SIZE])
    payload = raw[ABI_HDR_SIZE:ABI_HDR_SIZE + size]
    print(f"ABI header: magic=0x{magic:08x} param_id={param_id} size={size} abi=0x{abi:08x}")
    if len(payload) == TX_CFG_SIZE:
        ver, mode, f0, f1, amp, ramp, dp, don, boost = struct.unpack(TX_CFG_FMT, payload)
        print(
            f"TX config : version={ver} mode={mode} carrier=[{f0}, {f1}] Hz "
            f"amp_q31={amp} ({q31_to_dbfs(amp):.1f} dBFS) ramp={ramp} ms "
            f"duty={don}/{dp} ms auto_boost={boost}"
        )
    elif len(payload) == RX_CFG_SIZE:
        (ver, en, f0, f1, snr_q8, min_pk, cd_ms, tap_ms, sw_min, sw_max,
         pres_ms, shift, flags) = struct.unpack(RX_CFG_FMT, payload)
        print(
            f"RX config : version={ver} enable={en} carrier=[{f0}, {f1}] Hz "
            f"snr={snr_q8 / 256.0:.2f} dB (q8={snr_q8}) min_peak={min_pk} "
            f"cooldown={cd_ms} ms tap={tap_ms} ms swipe=[{sw_min}, {sw_max}] ms "
            f"presence_to={pres_ms} ms gain_shift={shift} flags=0x{flags:x}"
        )
    else:
        print(f"Unknown payload size: {len(payload)} bytes")


def main() -> None:
    ap = argparse.ArgumentParser(
        description="Generate/decode SOF Topology2 bytes blobs for ultrasound_tx / ultrasound_rx"
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    tx = sub.add_parser("tx", help="Generate ultrasound_tx configuration blob")
    tx.add_argument("--mode", type=int, default=1, help="0=bypass, 1=additive, 2=replace")
    tx.add_argument("--carrier-hz", type=int, nargs="+", default=[20000, 20000],
                    help="1 or 2 carrier frequencies in Hz")
    tx.add_argument("--amplitude-dbfs", type=float, default=-18.0,
                    help="Carrier amplitude in dBFS (overridden by --amplitude-q31)")
    tx.add_argument("--amplitude-q31", type=int, default=None, help="Exact Q1.31 amplitude")
    tx.add_argument("--ramp-ms", type=int, default=20, help="Fade-in/out ramp in ms")
    tx.add_argument("--duty-period-ms", type=int, default=0, help="0=continuous, >0=pulsed period ms")
    tx.add_argument("--duty-on-ms", type=int, default=96, help="Active burst duration in ms")
    tx.add_argument("--auto-boost", type=int, default=1, help="1=force continuous on presence")
    tx.add_argument("--name", default="ultrasound_tx_config", help="Object.Base.data name")
    tx.add_argument("--out", "-o", default=None, help="Output file path (stdout if omitted)")
    tx.add_argument("--bin", action="store_true", help="Write raw binary blob instead of Topology2 .conf")

    rx = sub.add_parser("rx", help="Generate ultrasound_rx configuration blob")
    rx.add_argument("--enable", type=int, default=1, help="1=active, 0=bypass")
    rx.add_argument("--carrier-hz", type=int, nargs="+", default=[20000, 20000],
                    help="1 or 2 carrier frequencies in Hz")
    rx.add_argument("--snr-db", type=float, default=13.5, help="SNR threshold in dB")
    rx.add_argument("--min-peak", type=int, default=600, help="Minimum FFT bin magnitude floor")
    rx.add_argument("--cooldown-ms", type=int, default=400, help="Post-gesture debounce in ms")
    rx.add_argument("--tap-window-ms", type=int, default=350, help="PUSH->PULL tap window in ms")
    rx.add_argument("--swipe-min-lag-ms", type=int, default=40, help="Min stereo swipe lag in ms")
    rx.add_argument("--swipe-max-lag-ms", type=int, default=350, help="Max stereo swipe lag in ms")
    rx.add_argument("--presence-timeout-ms", type=int, default=3000, help="Presence timeout in ms")
    rx.add_argument("--gain-shift", type=int, default=2, help="Post-CIC shift bits (0..4)")
    rx.add_argument("--swap-lr", action="store_true", help="Swap ch0/ch1 for L/R swipe polarity")
    rx.add_argument("--name", default="ultrasound_rx_config", help="Object.Base.data name")
    rx.add_argument("--out", "-o", default=None, help="Output file path (stdout if omitted)")
    rx.add_argument("--bin", action="store_true", help="Write raw binary blob instead of Topology2 .conf")

    dec = sub.add_parser("decode", help="Decode an existing .conf or .bin ultrasound blob")
    dec.add_argument("path", help="Path to .conf or .bin blob file")

    args = ap.parse_args()

    if args.cmd == "decode":
        decode_file(args.path)
        return

    if args.cmd == "tx":
        f0 = args.carrier_hz[0]
        f1 = args.carrier_hz[1] if len(args.carrier_hz) > 1 else f0
        amp = args.amplitude_q31 if args.amplitude_q31 is not None else dbfs_to_q31(args.amplitude_dbfs)
        payload = struct.pack(
            TX_CFG_FMT,
            SOF_ULTRASOUND_ABI_VERSION,
            args.mode,
            f0,
            f1,
            amp,
            args.ramp_ms,
            args.duty_period_ms,
            args.duty_on_ms,
            args.auto_boost,
        )
        blob = pack_blob(SOF_US_TX_PARAM_CONFIG, payload)
        comments = [
            "Generated by tools/tune/ultrasound/ultrasound_tplg_blob.py",
            f"ultrasound_tx: mode={args.mode} carrier=[{f0}, {f1}] Hz "
            f"amp_q31={amp} ({q31_to_dbfs(amp):.1f} dBFS) ramp={args.ramp_ms} ms "
            f"duty={args.duty_on_ms}/{args.duty_period_ms} ms auto_boost={args.auto_boost}",
        ]
    else:
        f0 = args.carrier_hz[0]
        f1 = args.carrier_hz[1] if len(args.carrier_hz) > 1 else f0
        snr_q8 = int(round(args.snr_db * 256.0))
        flags = SOF_US_RX_FLAG_SWAP_LR if args.swap_lr else 0
        payload = struct.pack(
            RX_CFG_FMT,
            SOF_ULTRASOUND_ABI_VERSION,
            args.enable,
            f0,
            f1,
            snr_q8,
            args.min_peak,
            args.cooldown_ms,
            args.tap_window_ms,
            args.swipe_min_lag_ms,
            args.swipe_max_lag_ms,
            args.presence_timeout_ms,
            args.gain_shift,
            flags,
        )
        blob = pack_blob(SOF_US_RX_PARAM_CONFIG, payload)
        comments = [
            "Generated by tools/tune/ultrasound/ultrasound_tplg_blob.py",
            f"ultrasound_rx: enable={args.enable} carrier=[{f0}, {f1}] Hz "
            f"snr={args.snr_db:.2f} dB (q8={snr_q8}) min_peak={args.min_peak} "
            f"swipe=[{args.swipe_min_lag_ms}, {args.swipe_max_lag_ms}] ms "
            f"gain_shift={args.gain_shift} flags=0x{flags:x}",
        ]

    if args.bin:
        if args.out:
            open(args.out, "wb").write(blob)
        else:
            sys.stdout.buffer.write(blob)
    else:
        txt = format_tplg2_bytes(args.name, blob, comments)
        if args.out:
            open(args.out, "w", encoding="utf-8").write(txt)
        else:
            sys.stdout.write(txt)


if __name__ == "__main__":
    main()
