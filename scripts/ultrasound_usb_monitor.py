#!/usr/bin/env python3
"""
Host-side USB monitor for SOF ESP32-S3 Waveshare standalone ultrasonic gesture
and presence sensing.

Reads binary 32-byte USB HID input reports directly from Linux /dev/hidrawX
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

REPORT_FMT = "<4sBBHIiiIII"
REPORT_SIZE = struct.calcsize(REPORT_FMT)  # 32 bytes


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
    if len(data) < REPORT_SIZE:
        return None
    # Some HID stacks prepend report ID 0x00 if numbered; ours is unnumbered 32B
    if data[:4] != b"SOFU" and len(data) >= REPORT_SIZE + 1 and data[1:5] == b"SOFU":
        data = data[1:1 + REPORT_SIZE]
    magic, ver, etype, conf, seq, doppler_mhz, vel_mm_s, snr_q8, carrier_hz, ts_ms = (
        struct.unpack(REPORT_FMT, data[:REPORT_SIZE])
    )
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
    }


def find_waveshare_cdc():
    """Find /dev/serial/by-id/* belonging to SOF ESP32S3 Waveshare CAM."""
    matches = sorted(glob.glob("/dev/serial/by-id/*Waveshare_CAM*"))
    return matches[0] if matches else None


def monitor_cdc(dev_path, duration, max_events, show_logs=False):
    import serial

    print(f"[USB CDC-ACM] Listening on {dev_path} for US_EVENT lines...", flush=True)
    pat = re.compile(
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
                m = pat.search(line)
                if m:
                    count += 1
                    seq = int(m.group(1))
                    name = m.group(2)
                    doppler_hz = int(m.group(4)) / 1000.0
                    vel = int(m.group(5))
                    snr = float(m.group(6))
                    conf = int(m.group(7))
                    carrier = int(m.group(8))
                    ts_ms = int(m.group(9))
                    print(
                        f"[CDC #{seq:3d}] {name:18s} | "
                        f"doppler={doppler_hz:+7.2f} Hz  vel={vel:+5d} mm/s  "
                        f"snr={snr:5.2f} dB  conf={conf/10.0:5.1f}%  "
                        f"f0={carrier} Hz  ts={ts_ms} ms",
                        flush=True,
                    )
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

    print(f"[USB HID] Listening on {dev_path} (32-byte SOFU reports)...", flush=True)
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
            print(
                f"[HID #{ev['seq']:3d}] {ev['name']:18s} | "
                f"doppler={ev['doppler_hz']:+7.2f} Hz  vel={ev['velocity_mm_s']:+5d} mm/s  "
                f"snr={ev['snr_db']:5.2f} dB  conf={ev['confidence']/10.0:5.1f}%  "
                f"f0={ev['carrier_hz']} Hz  ts={ev['timestamp_ms']} ms",
                flush=True,
            )
            if args.max_events > 0 and count >= args.max_events:
                break
    except KeyboardInterrupt:
        pass
    finally:
        os.close(fd)
    print(f"[USB HID] Done ({count} events received).", flush=True)


if __name__ == "__main__":
    main()
