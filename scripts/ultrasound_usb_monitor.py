#!/usr/bin/env python3
"""
Host-side USB monitor for SOF ESP32-S3 Waveshare standalone ultrasonic gesture
and presence sensing.

Reads binary 32/48-byte USB HID input reports directly from Linux /dev/hidrawX
(matching VID 0x303a / PID 0x4003 / "SOF ESP32S3 Waveshare CAM") and/or
structured US_EVENT lines from the USB CDC-ACM serial port.
"""

import argparse
import glob
import os
import re
import select
import struct
import sys
import time

EVT_NAMES = {
    0: "NONE",
    1: "PUSH",
    2: "PULL",
    3: "TAP",
    4: "SWIPE_LEFT",
    5: "SWIPE_RIGHT",
    6: "PRESENCE_DETECTED",
    7: "PRESENCE_LOST",
}

REPORT_V1_FMT = "<4sBBHIiiIII"
REPORT_V1_SIZE = struct.calcsize(REPORT_V1_FMT)  # 32 bytes
REPORT_V2_FMT = "<4sBBHIiiIIIIihhHH"
REPORT_V2_SIZE = struct.calcsize(REPORT_V2_FMT)  # 48 bytes


def fmt_zone(pos_x):
    if pos_x <= -150:
        return f"L({pos_x:+4d})"
    if pos_x >= 150:
        return f"R({pos_x:+4d})"
    return f"C({pos_x:+4d})"


def fmt_prox(prox):
    if prox >= 700:
        return f"NEAR({prox:4d})"
    if prox >= 350:
        return f"MID ({prox:4d})"
    if prox > 0:
        return f"FAR ({prox:4d})"
    return "  - (   0)"


def format_event_line(tag, ev):
    base = (
        f"[{tag} #{ev['seq']:3d}] {ev['name']:18s} | "
        f"dur={ev['duration_ms']:4d}ms  disp={ev['displacement_mm']:+4d}mm  "
        f"pos={fmt_zone(ev['pos_x'])}  prox={fmt_prox(ev['proximity'])}"
    )
    if ev["zc_lag_ms"] != 0.0:
        base += f"  lag={ev['zc_lag_ms']:+6.2f}ms"
    base += (
        f" | vel={ev['velocity_mm_s']:+5d}mm/s  "
        f"snr={ev['snr_db']:5.2f}dB  conf={ev['confidence']/10.0:5.1f}%"
    )
    return base


def find_waveshare_hidraw():
    """Find /dev/hidraw* belonging to SOF ESP32S3 Waveshare CAM (303a:4003)."""
    for uevent_path in sorted(glob.glob("/sys/class/hidraw/hidraw*/device/uevent")):
        try:
            txt = open(uevent_path).read()
        except OSError:
            continue
        if "0000303A:00004003" in txt.upper() and "Waveshare" in txt:
            name = uevent_path.split("/")[4]
            return f"/dev/{name}"
    # Fallback: match VID/PID 303A:4003 with SOF Ultrasound HID
    for uevent_path in sorted(glob.glob("/sys/class/hidraw/hidraw*/device/uevent")):
        try:
            txt = open(uevent_path).read()
        except OSError:
            continue
        if "0000303A:00004003" in txt.upper():
            name = uevent_path.split("/")[4]
            return f"/dev/{name}"
    return None


def decode_report(data):
    if len(data) < REPORT_V1_SIZE:
        return None
    # Some HID stacks prepend report ID 0x00 if numbered; ours is unnumbered
    if data[:4] != b"SOFU" and len(data) >= REPORT_V1_SIZE + 1 and data[1:5] == b"SOFU":
        data = data[1:]
    if len(data) >= REPORT_V2_SIZE:
        (
            magic, ver, etype, conf, seq, doppler_mhz, vel_mm_s, snr_q8,
            carrier_hz, ts_ms, dur_ms, disp_mm, pos_x, zc_lag_q2, prox, _rsv
        ) = struct.unpack(REPORT_V2_FMT, data[:REPORT_V2_SIZE])
    else:
        magic, ver, etype, conf, seq, doppler_mhz, vel_mm_s, snr_q8, carrier_hz, ts_ms = (
            struct.unpack(REPORT_V1_FMT, data[:REPORT_V1_SIZE])
        )
        dur_ms, disp_mm, pos_x, zc_lag_q2, prox = 0, 0, 0, 0, 0
    if magic != b"SOFU":
        return None
    return {
        "version": ver,
        "event_type": etype,
        "name": EVT_NAMES.get(etype, f"UNKNOWN({etype})"),
        "confidence": conf,
        "seq": seq,
        "doppler_hz": doppler_mhz / 1000.0,
        "velocity_mm_s": vel_mm_s,
        "snr_db": snr_q8 / 256.0,
        "carrier_hz": carrier_hz,
        "timestamp_ms": ts_ms,
        "duration_ms": dur_ms,
        "displacement_mm": disp_mm,
        "pos_x": pos_x,
        "zc_lag_ms": zc_lag_q2 / 4.0,
        "proximity": prox,
    }


def find_waveshare_cdc():
    """Find /dev/serial/by-id/* belonging to SOF ESP32S3 Waveshare CAM."""
    matches = sorted(glob.glob("/dev/serial/by-id/*Waveshare_CAM*"))
    return matches[0] if matches else None


def monitor_cdc(dev_path, duration, max_events, show_logs=False):
    import serial

    print(f"[USB CDC-ACM] Listening on {dev_path} for US_EVENT lines...", flush=True)
    pat_v2 = re.compile(
        r"US_EVENT\s+seq=(\d+)\s+type=(\S+)\s+id=(\d+)\s+"
        r"doppler=([+-]?\d+)\s+mHz\s+vel=([+-]?\d+)\s+mm/s\s+"
        r"snr=([0-9.]+)\s+dB\s+conf=(\d+)\s+"
        r"dur=(\d+)\s+ms\s+disp=([+-]?\d+)\s+mm\s+pos_x=([+-]?\d+)\s+"
        r"zc_lag=([+-]?[0-9.]+)\s+ms\s+prox=(\d+)\s+"
        r"carrier=(\d+)\s+Hz\s+ts=(\d+)\s+ms"
    )
    pat_v1 = re.compile(
        r"US_EVENT\s+seq=(\d+)\s+type=(\S+)\s+id=(\d+)\s+"
        r"doppler=([+-]?\d+)\s+mHz\s+vel=([+-]?\d+)\s+mm/s\s+"
        r"snr=([0-9.]+)\s+dB\s+conf=(\d+)\s+carrier=(\d+)\s+Hz\s+ts=(\d+)\s+ms"
    )
    start = time.monotonic()
    count = 0
    with serial.Serial(dev_path, 115200, timeout=0.2) as ser:
        ser.dtr = True
        try:
            while True:
                if duration > 0 and (time.monotonic() - start) >= duration:
                    break
                line = ser.readline().decode("utf-8", errors="replace").strip()
                if not line:
                    continue
                m = pat_v2.search(line)
                if m:
                    count += 1
                    ev = {
                        "seq": int(m.group(1)),
                        "name": m.group(2),
                        "doppler_hz": int(m.group(4)) / 1000.0,
                        "velocity_mm_s": int(m.group(5)),
                        "snr_db": float(m.group(6)),
                        "confidence": int(m.group(7)),
                        "duration_ms": int(m.group(8)),
                        "displacement_mm": int(m.group(9)),
                        "pos_x": int(m.group(10)),
                        "zc_lag_ms": float(m.group(11)),
                        "proximity": int(m.group(12)),
                        "carrier_hz": int(m.group(13)),
                        "timestamp_ms": int(m.group(14)),
                    }
                    print(format_event_line("CDC", ev), flush=True)
                    if max_events > 0 and count >= max_events:
                        break
                    continue
                m = pat_v1.search(line)
                if m:
                    count += 1
                    ev = {
                        "seq": int(m.group(1)),
                        "name": m.group(2),
                        "doppler_hz": int(m.group(4)) / 1000.0,
                        "velocity_mm_s": int(m.group(5)),
                        "snr_db": float(m.group(6)),
                        "confidence": int(m.group(7)),
                        "duration_ms": 0,
                        "displacement_mm": 0,
                        "pos_x": 0,
                        "zc_lag_ms": 0.0,
                        "proximity": 0,
                        "carrier_hz": int(m.group(8)),
                        "timestamp_ms": int(m.group(9)),
                    }
                    print(format_event_line("CDC", ev), flush=True)
                    if max_events > 0 and count >= max_events:
                        break
                elif show_logs:
                    print(f"[LOG] {line}", flush=True)
        except KeyboardInterrupt:
            pass
    print(f"[USB CDC-ACM] Done ({count} events received).", flush=True)


def main():
    ap = argparse.ArgumentParser(description="Monitor SOF ESP32-S3 ultrasound USB HID / CDC-ACM events")
    ap.add_argument("--mode", choices=["auto", "hid", "cdc"], default="auto",
                    help="Transport: hid (/dev/hidrawX), cdc (USB CDC-ACM), or auto (try hid then cdc)")
    ap.add_argument("--hidraw", default=None, help="Path to /dev/hidrawX (auto-detected if omitted)")
    ap.add_argument("--cdc", default=None, help="Path to CDC-ACM serial device (auto-detected if omitted)")
    ap.add_argument("--show-logs", action="store_true", help="In CDC mode, also print non-event log lines")
    ap.add_argument("--duration", type=float, default=0.0, help="Stop after N seconds (0 = forever)")
    ap.add_argument("--max-events", type=int, default=0, help="Stop after N events (0 = forever)")
    args = ap.parse_args()

    if args.mode == "cdc":
        cdc_path = args.cdc or find_waveshare_cdc()
        if not cdc_path:
            print("ERROR: Waveshare CDC-ACM serial device not found", file=sys.stderr)
            sys.exit(1)
        monitor_cdc(cdc_path, args.duration, args.max_events, args.show_logs)
        return

    dev_path = args.hidraw or find_waveshare_hidraw()
    if not dev_path:
        if args.mode == "auto":
            cdc_path = args.cdc or find_waveshare_cdc()
            if cdc_path:
                monitor_cdc(cdc_path, args.duration, args.max_events, args.show_logs)
                return
        print("ERROR: Waveshare SOF Ultrasound HID device not found in /sys/class/hidraw/", file=sys.stderr)
        sys.exit(1)

    try:
        fd = os.open(dev_path, os.O_RDONLY | os.O_NONBLOCK)
    except PermissionError:
        if args.mode == "auto":
            cdc_path = args.cdc or find_waveshare_cdc()
            if cdc_path:
                print(
                    f"[INFO] {dev_path} requires root/udev permissions; falling back to CDC-ACM ({cdc_path}).",
                    file=sys.stderr,
                    flush=True,
                )
                monitor_cdc(cdc_path, args.duration, args.max_events, args.show_logs)
                return
        print(
            f"ERROR: Permission denied opening {dev_path}. Run with sudo, add a udev rule for 303a:4003, or use --mode cdc.",
            file=sys.stderr,
        )
        sys.exit(1)

    print(f"[USB HID] Listening on {dev_path} (SOFU v1/v2 reports)...", flush=True)
    start = time.monotonic()
    count = 0
    try:
        while True:
            if args.duration > 0 and (time.monotonic() - start) >= args.duration:
                break
            timeout = 0.2
            if args.duration > 0:
                rem = args.duration - (time.monotonic() - start)
                if rem <= 0:
                    break
                timeout = min(timeout, rem)
            r, _, _ = select.select([fd], [], [], timeout)
            if not r:
                continue
            raw = os.read(fd, 64)
            ev = decode_report(raw)
            if not ev:
                print(f"[RAW {len(raw)}B] {raw.hex()}", flush=True)
                continue
            count += 1
            print(format_event_line("HID", ev), flush=True)
            if args.max_events > 0 and count >= args.max_events:
                break
    except KeyboardInterrupt:
        pass
    finally:
        os.close(fd)
    print(f"[USB HID] Done ({count} events received).", flush=True)


if __name__ == "__main__":
    main()
