#!/usr/bin/env python3
"""
inject.py — transmit spoofed frames onto the main J1939 bus to map how the
cluster renders fault codes. THIS WRITES TO A LIVE VEHICLE BUS.

The cluster shows the most recent value it saw, so the spoof wins by
transmitting several times faster than the real ECU broadcasts.

Payload modes (pick one)
------------------------
--bytes HEX       explicit 8-byte payload ("04 FF 2F 00 1F 01 FF FF", ":" or
                  "," separators and a bare 16-digit string also work)
--set BYTE=VALUE  sniff the ECU's current frame, change one byte, replay it
--bit BYTE,BIT    exactly one bit set, rest zero
--sweep           walk every bit of --sweep-bytes, holding each for --hold-s
                  and (unless --no-prompt) recording the code the cluster shows

Examples
--------
    # MC error code (FF21CA from SA 0xCA, ~80 Hz): probe byte 7 = 0x2F
    # (47, HPD/Sequencing per the operator manual).
    inject.py --id 0x0CFF21CA --rate 250 --set 7=0x2F --log mc-byte7-2F.asc

    # Sniff the MC baseline only; transmit nothing.
    inject.py --id 0x0CFF21CA --set 7=0x2F --dry-run

    # BMS fault bitmap (F108 from SA 0xF3, ~10 Hz; bit map in
    # solecan_proto.py). All-zero is the sanity check: if a code the cluster
    # is currently showing disappears, the spoof is winning. If not, raise
    # --rate.
    inject.py --id 0x18F108F3 --bytes 00:00:00:00:00:00:00:00

    # Walk F108 bytes 0..6 bit by bit, 8 s each, log what the cluster shows.
    inject.py --id 0x18F108F3 --sweep --out f108-mapping.csv

SAFETY
------
Park brake on, neutral, wheels chocked, no one near the machine. For MC
frames, best with E-stop pressed (contactor open) so the MC can't act on
contradictory frames it reads back from its own PGN. Each payload is held
for a bounded --hold-s by default; `--hold-s inf` runs until Ctrl-C.
"""

import argparse
import csv
import sys
import time

import can

SNIFF_TIMEOUT_S = 3.0


def parse_payload(s: str) -> bytes:
    parts = s.replace("0x", "").replace(",", " ").replace(":", " ").split()
    if len(parts) == 1:
        parts = [parts[0][i:i + 2] for i in range(0, len(parts[0]), 2)]
    try:
        data = bytes(int(p, 16) for p in parts)
    except ValueError as e:
        raise argparse.ArgumentTypeError(f"bad hex payload: {e}")
    if len(data) != 8:
        raise argparse.ArgumentTypeError(f"need 8 hex bytes, got {len(data)}")
    return data


def parse_pair(sep: str, hi: int):
    """argparse type for 'BYTE<sep>N': byte index 0..7, N in 0..hi."""
    def parse(s: str):
        try:
            a, b = s.split(sep)
            byte_idx, n = int(a), int(b, 0)
        except ValueError:
            raise argparse.ArgumentTypeError(f"expected BYTE{sep}N, got {s!r}")
        if not (0 <= byte_idx <= 7 and 0 <= n <= hi):
            raise argparse.ArgumentTypeError(
                f"{s!r}: byte must be 0..7 and value 0..{hi}")
        return byte_idx, n
    return parse


def parse_byte_list(s: str) -> list:
    out = [int(p) for p in s.split(",") if p.strip()]
    if not out or not all(0 <= v <= 7 for v in out):
        raise argparse.ArgumentTypeError("need byte indices 0..7, e.g. 0,1,2")
    return out


def one_bit(byte_idx: int, bit_idx: int) -> bytes:
    p = bytearray(8)
    p[byte_idx] = 1 << bit_idx
    return bytes(p)


def sniff_baseline(bus, arb_id: int):
    """Current 8-byte payload of `arb_id`, or None plus what was seen instead."""
    seen = set()
    deadline = time.monotonic() + SNIFF_TIMEOUT_S
    while time.monotonic() < deadline:
        msg = bus.recv(timeout=0.1)
        if msg is None:
            continue
        seen.add(msg.arbitration_id)
        if msg.arbitration_id == arb_id and msg.is_extended_id and msg.dlc >= 8:
            return bytes(msg.data), seen
    return None, seen


def transmit_for(bus, arb_id: int, payload: bytes,
                 duration_s: float, rate_hz: float) -> int:
    """Send `payload` at `rate_hz` for `duration_s` (inf = until Ctrl-C)."""
    msg = can.Message(arbitration_id=arb_id, data=payload, is_extended_id=True)
    period = 1.0 / rate_hz
    next_send = time.monotonic()
    deadline = next_send + duration_s
    n = 0
    while time.monotonic() < deadline:
        bus.send(msg)
        n += 1
        next_send += period
        slack = next_send - time.monotonic()
        if slack > 0:
            time.sleep(slack)
        else:
            next_send = time.monotonic()
    return n


def main() -> int:
    p = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--interface", default="slcan",
                   help="python-can interface (default slcan)")
    p.add_argument("--channel", default="/dev/tty.usbmodem101",
                   help="bus channel (default /dev/tty.usbmodem101)")
    p.add_argument("--bitrate", type=int, default=250_000,
                   help="bus bitrate (default 250000)")
    p.add_argument("--id", dest="arb_id", type=lambda x: int(x, 0), required=True,
                   help="29-bit arbitration ID to transmit, e.g. 0x0CFF21CA "
                        "(MC error code) or 0x18F108F3 (BMS fault bitmap)")
    p.add_argument("--rate", type=float, default=50.0,
                   help="transmit rate in Hz (default 50)")
    p.add_argument("--hold-s", type=float, default=None,
                   help="seconds per payload (default 8 with --sweep, else 5; "
                        "'inf' = until Ctrl-C)")

    mode = p.add_mutually_exclusive_group(required=True)
    mode.add_argument("--bytes", dest="payload", type=parse_payload,
                      help="explicit 8-byte hex payload")
    mode.add_argument("--set", dest="set_byte", type=parse_pair("=", 0xFF),
                      metavar="BYTE=VALUE",
                      help="sniff the live frame and replay it with one byte "
                           "changed, e.g. 7=0x2F")
    mode.add_argument("--bit", type=parse_pair(",", 7), metavar="BYTE,BIT",
                      help="set one bit (e.g. 0,3); rest zero")
    mode.add_argument("--sweep", action="store_true",
                      help="walk each bit in --sweep-bytes one at a time")

    p.add_argument("--sweep-bytes", type=parse_byte_list,
                   default=[0, 1, 2, 3, 4, 5, 6],
                   help="byte indices to sweep (default 0,1,2,3,4,5,6)")
    p.add_argument("--out", help="CSV path for sweep results "
                                 "(step, payload, observed_code)")
    p.add_argument("--no-prompt", action="store_true",
                   help="don't prompt for the observed code between steps")
    p.add_argument("--log", help="record the bus to this ASC file while injecting")
    p.add_argument("--dry-run", action="store_true",
                   help="print the plan and transmit nothing (--set still "
                        "opens the bus to sniff the baseline)")
    args = p.parse_args()

    if args.hold_s is None:
        args.hold_s = 8.0 if args.sweep else 5.0
    forever = args.hold_s == float("inf")
    hold_str = "until Ctrl-C" if forever else f"{args.hold_s:.1f} s"

    if args.payload is not None:
        steps = [("explicit", args.payload)]
    elif args.bit is not None:
        steps = [("byte{}.bit{}".format(*args.bit), one_bit(*args.bit))]
    elif args.sweep:
        steps = [(f"byte{b}.bit{n}", one_bit(b, n))
                 for b in args.sweep_bytes for n in range(8)]
    else:
        steps = []  # --set: filled in from the sniffed baseline below

    bus = notifier = None
    results = []
    interrupted = False
    try:
        if args.set_byte is not None or not args.dry_run:
            bus = can.Bus(interface=args.interface, channel=args.channel,
                          bitrate=args.bitrate)
        if args.set_byte is not None:
            baseline, seen = sniff_baseline(bus, args.arb_id)
            if baseline is None:
                ids = " ".join(f"{i:08X}" for i in sorted(seen))
                print(f"no {args.arb_id:08X} in {SNIFF_TIMEOUT_S}s; "
                      + (f"saw {ids}. Use --bytes to inject anyway." if seen else
                         "bus silent (adapter, port, bitrate, or another "
                         "process holds the device)."), file=sys.stderr)
                return 1
            idx, value = args.set_byte
            data = bytearray(baseline)
            data[idx] = value
            print(f"baseline   : {baseline.hex(' ').upper()}")
            steps = [(f"byte{idx}=0x{value:02X}", bytes(data))]

        print(f"target ID  : 0x{args.arb_id:08X}")
        print(f"rate       : {args.rate:.1f} Hz")
        print(f"steps      : {len(steps)} x {hold_str}")
        if args.dry_run:
            for label, payload in steps:
                print(f"  {label}: {payload.hex(' ').upper()}")
            return 0

        if args.log:
            notifier = can.Notifier(bus, [can.ASCWriter(args.log)])
        for i, (label, payload) in enumerate(steps, 1):
            hexp = payload.hex(" ").upper()
            print(f"[{i}/{len(steps)}] {label} -> {hexp}  ({hold_str})", flush=True)
            sent = transmit_for(bus, args.arb_id, payload, args.hold_s, args.rate)
            print(f"          sent {sent} frames", flush=True)
            if not args.sweep or args.no_prompt or forever:
                continue
            try:
                obs = input("          observed code (blank = none, q = quit): ").strip()
            except EOFError:
                obs = ""
            if obs.lower() == "q":
                break
            results.append((label, hexp, obs))
    except KeyboardInterrupt:
        interrupted = True
        print("\ninterrupted; stopping injection.", file=sys.stderr)
    finally:
        if notifier is not None:
            notifier.stop()   # also closes the ASC log
        if bus is not None:
            bus.shutdown()

    if args.out and results:
        with open(args.out, "w", newline="") as f:
            w = csv.writer(f)
            w.writerow(["step", "payload", "observed_code"])
            w.writerows(results)
        print(f"wrote {len(results)} rows to {args.out}")
    return 130 if interrupted else 0


if __name__ == "__main__":
    sys.exit(main())
