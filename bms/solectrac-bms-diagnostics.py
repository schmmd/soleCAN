#!/usr/bin/env python3
"""Web dashboard for the Solectrac UDAN BMS diagnostic CAN port.

A background thread polls the UDS DIDs documented in bms/README.md over
0x740 (request) / 0x748 (response). The HTTP server on localhost serves a
single-page dashboard that re-renders the snapshot at ~1 Hz, organised into
sections that roughly follow the iBMS UI tabs:

  Overview    identity + pack state + per-cell voltages + temps + extremes + alarms
  Limits      0x30xx alarm-threshold tables against the live value each guards
  Contactors  0x0900 / 0x0901 / 0x0902 Hlss state, feedback voltage, feedback
              current (HSS1..HSS4 + LSS1)
  BMU         0x1600 BMU rails, 0x1620 on-board temps, 0x0E00 HV detection,
              0x0E40 shunt state, 0x0E70 / 0x0E71 Hall state
  ChargePort  0x0EA0/0x0EA1 charge-port temps / volts, 0x0ED0-0x0ED2 CC / CC2 /
              CP, 0x2803 / 0x2804 charge capacity blocks
  Identity    0xA50x identity strings + 0x0100 Batt config

The default UDS session is read-only — no SecAccess unlock is required for
any of the DIDs this tool reads.

Usage:
    ./solectrac-bms-diagnostics.py                          # socketcand → tractor.local
    ./solectrac-bms-diagnostics.py --interface socketcand \\
        --host tractor.local --socketcand-port 28600 --channel can0
    ./solectrac-bms-diagnostics.py --interface canalystii --channel 0
    ./solectrac-bms-diagnostics.py --interface slcan \\
        --channel /dev/tty.usbmodem1101
    ./solectrac-bms-diagnostics.py --replay data/bms/bms-screenshots.asc
    ./solectrac-bms-diagnostics.py --replay data/bms/bms-screenshots.asc \\
        --replay-speed 5 --loop
    ./solectrac-bms-diagnostics.py --output session.asc          # record bus
    ./solectrac-bms-diagnostics.py --jsonl snapshots.jsonl        # + JSONL log

Then open http://127.0.0.1:8000/ (or pass --open to launch the browser).
"""

import argparse
import json
import os
import sys
import threading
import time
import webbrowser
from collections import deque
from dataclasses import dataclass, field
from datetime import datetime, timedelta
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Optional

import can

BITRATE = 250_000
REQ_ID = 0x740
RESP_ID = 0x748

# Per-frame and end-to-end timeouts (seconds).
FRAME_TIMEOUT = 0.5
RESPONSE_TIMEOUT = 1.5


# ---------------------------------------------------------------------------
# ISO-TP transport (just enough to drive UDS ReadDataByIdentifier).
# ---------------------------------------------------------------------------


class IsoTpError(Exception):
    pass


class IsoTpTimeout(IsoTpError):
    pass


class IsoTp:
    """Single-target ISO-TP 15765-2 over classic CAN, 11-bit IDs, 8-byte frames."""

    def __init__(
        self,
        bus: can.BusABC,
        req_id: int,
        resp_id: int,
        pad: int = 0x00,
        reader: Optional["can.BufferedReader"] = None,
        writer: Optional["can.Listener"] = None,
    ):
        self.bus = bus
        self.req_id = req_id
        self.resp_id = resp_id
        self.pad = pad
        # When ``reader`` is set, a Notifier owns ``bus.recv()`` so we must
        # consume from the BufferedReader instead — otherwise the Notifier
        # thread and our recv() race for incoming frames.
        self.reader = reader
        # When ``writer`` is set, also log our outgoing requests; most CAN
        # backends don't echo TX frames back through ``bus.recv()``.
        self.writer = writer

    def _pad(self, data: bytes) -> bytes:
        if len(data) >= 8:
            return data[:8]
        return data + bytes([self.pad]) * (8 - len(data))

    def _send_frame(self, data: bytes):
        msg = can.Message(
            arbitration_id=self.req_id,
            data=self._pad(data),
            is_extended_id=False,
            is_rx=False,
            timestamp=time.time(),
        )
        self.bus.send(msg)
        if self.writer is not None:
            self.writer.on_message_received(msg)

    def _recv_frame(self, deadline: float) -> can.Message:
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise IsoTpTimeout("no response frame")
            timeout = min(remaining, FRAME_TIMEOUT)
            if self.reader is not None:
                msg = self.reader.get_message(timeout=timeout)
            else:
                msg = self.bus.recv(timeout=timeout)
            if msg is None:
                continue
            if msg.is_extended_id or msg.arbitration_id != self.resp_id:
                continue
            return msg

    def send(self, payload: bytes):
        if len(payload) <= 7:
            self._send_frame(bytes([len(payload)]) + payload)
        else:
            # First frame + flow-control wait + consecutive frames.
            first = bytes([0x10 | ((len(payload) >> 8) & 0x0F), len(payload) & 0xFF]) + payload[:6]
            self._send_frame(first)
            # Wait for flow control from the BMS.
            deadline = time.monotonic() + RESPONSE_TIMEOUT
            fc = self._recv_frame(deadline)
            if (fc.data[0] >> 4) != 0x3 or (fc.data[0] & 0x0F) != 0:
                raise IsoTpError(f"unexpected FC frame: {fc.data.hex()}")
            seq = 1
            offset = 6
            while offset < len(payload):
                chunk = payload[offset : offset + 7]
                self._send_frame(bytes([0x20 | (seq & 0x0F)]) + chunk)
                seq += 1
                offset += 7

    def recv(self) -> bytes:
        deadline = time.monotonic() + RESPONSE_TIMEOUT
        msg = self._recv_frame(deadline)
        pci = msg.data[0]
        pt = pci >> 4
        if pt == 0:
            n = pci & 0x0F
            return bytes(msg.data[1 : 1 + n])
        if pt == 1:
            total = ((pci & 0x0F) << 8) | msg.data[1]
            buf = bytearray(msg.data[2:8])
            # Send flow control: CTS, BS=0 (no limit), STmin=0 (as fast as possible).
            self._send_frame(bytes([0x30, 0x00, 0x00]))
            seq = 1
            while len(buf) < total:
                cf = self._recv_frame(deadline)
                if (cf.data[0] >> 4) != 0x2:
                    raise IsoTpError(f"expected CF, got {cf.data.hex()}")
                if (cf.data[0] & 0x0F) != (seq & 0x0F):
                    raise IsoTpError(
                        f"CF sequence mismatch: want {seq & 0x0F}, got {cf.data[0] & 0x0F}"
                    )
                buf.extend(cf.data[1:8])
                seq += 1
            return bytes(buf[:total])
        raise IsoTpError(f"unexpected PCI type {pt:#x}")


_device_clock_offset: Optional[float] = None


def host_stamp(msg: can.Message) -> None:
    """Notifier listener: put device-clock RX timestamps on the host clock.

    Some drivers (canalystii) stamp received frames with the adapter's own
    counter, seconds since it powered up, while IsoTp stamps the requests it
    logs with time.time(). Shift the device clock by a fixed offset, taken at
    the first frame, so one capture has one timebase and the adapter's
    inter-frame timing is kept. Host-stamped frames pass through unchanged.
    List it ahead of the listeners that log.
    """
    global _device_clock_offset
    if msg.timestamp < 1e9:             # not an epoch time
        if _device_clock_offset is None:
            _device_clock_offset = time.time() - msg.timestamp
        msg.timestamp += _device_clock_offset


# ---------------------------------------------------------------------------
# ISO-TP reassembly for captures (same algorithm as util/uds_extract.py).
# ---------------------------------------------------------------------------


def iso_tp_assemble(frames):
    """frames: iterable of (ts, data_bytes). Yields (ts, full_payload_bytes)."""
    pending = None
    for ts, data in frames:
        if not data:
            continue
        pt = data[0] >> 4
        pl = data[0] & 0x0F
        if pt == 0:
            n = pl
            yield ts, bytes(data[1 : 1 + n])
            pending = None
        elif pt == 1:
            n = (pl << 8) | data[1]
            pending = {"ts": ts, "len": n, "buf": bytearray(data[2:8]), "seq": 1}
        elif pt == 2:
            if pending is None:
                continue
            if pl != (pending["seq"] & 0x0F):
                pending = None
                continue
            pending["buf"].extend(data[1:8])
            pending["seq"] += 1
            if len(pending["buf"]) >= pending["len"]:
                yield pending["ts"], bytes(pending["buf"][: pending["len"]])
                pending = None
        # Flow-control frames (pt=3) are ignored.


# ---------------------------------------------------------------------------
# UDS ReadDataByIdentifier helper.
# ---------------------------------------------------------------------------


class UdsError(Exception):
    pass


class UdsNrc(UdsError):
    """The BMS answered with a negative response: asking again won't help."""


NRC_NAMES = {
    0x10: "GeneralReject",
    0x11: "ServiceNotSupported",
    0x12: "SubFunctionNotSupported",
    0x13: "IncorrectMessageLengthOrInvalidFormat",
    0x22: "ConditionsNotCorrect",
    0x31: "RequestOutOfRange",
    0x33: "SecurityAccessDenied",
    0x35: "InvalidKey",
    0x36: "ExceededNumberOfAttempts",
    0x7E: "SubFunctionNotSupportedInActiveSession",
    0x7F: "ServiceNotSupportedInActiveSession",
}


def read_did(tp: IsoTp, did: int) -> bytes:
    req = bytes([0x22, (did >> 8) & 0xFF, did & 0xFF])
    tp.send(req)
    deadline = time.monotonic() + RESPONSE_TIMEOUT
    while True:
        payload = tp.recv()
        if len(payload) >= 3 and payload[0] == 0x7F and payload[1] == 0x22:
            nrc = payload[2]
            raise UdsNrc(f"NRC 0x{nrc:02X} {NRC_NAMES.get(nrc, '?')} on DID 0x{did:04X}")
        if payload[:1] == b"\x62" and payload[1:3] == req[1:3]:
            return payload[3:]
        # A positive reply to some other DID is the late answer to a request
        # that already timed out: skip it and keep waiting for ours, or every
        # later read would be off by one.
        if payload[:1] != b"\x62" or len(payload) < 3 or time.monotonic() >= deadline:
            raise UdsError(f"malformed response for DID 0x{did:04X}: {payload.hex()}")


# ---------------------------------------------------------------------------
# Transport: uniform read_did() / describe() interface for live and replay.
# ---------------------------------------------------------------------------


class LiveTransport:
    def __init__(
        self,
        bus: can.BusABC,
        desc: str,
        req_id: int = REQ_ID,
        resp_id: int = RESP_ID,
        reader: Optional["can.BufferedReader"] = None,
        writer: Optional["can.Listener"] = None,
        notifier: Optional["can.Notifier"] = None,
    ):
        self.bus = bus
        self._desc = desc
        self._reader = reader
        self._writer = writer
        self._notifier = notifier
        self.tp = IsoTp(bus, req_id, resp_id, reader=reader, writer=writer)

    def drain(self):
        if self._reader is not None:
            while self._reader.get_message(timeout=0.05) is not None:
                pass
        else:
            while self.bus.recv(timeout=0.05) is not None:
                pass

    def read_did(self, did: int) -> bytes:
        try:
            return read_did(self.tp, did)
        except (can.CanError, OSError) as e:
            # Adapter / socket trouble is a failed read, not a reason to stop
            # polling: a full TX buffer or a brief network drop passes.
            raise IsoTpError(f"bus error: {e}") from e
        except IsoTpError:
            self.drain()    # drop the tail of a late or broken reply
            raise

    def describe(self) -> str:
        return self._desc

    def close(self):
        # Order matters: stop the Notifier first so no further frames are
        # dispatched to the writer, then flush the writer, then close the bus.
        if self._notifier is not None:
            self._notifier.stop()
        if self._writer is not None:
            self._writer.stop()
        self.bus.shutdown()


class ReplayTransport:
    """Replays UDS responses streamed from a previously captured log.

    A background thread walks the capture file in order, pacing each frame to
    its capture timestamp (scaled by ``speed``), reassembles ISO-TP responses
    on the fly, and keeps the latest payload per DID. ``read_did`` returns
    whatever has been delivered so far — DIDs that haven't streamed in yet
    raise ``UdsError`` (handled per-DID by the poller, same as a live bus
    that hasn't answered yet). The transport never touches a CAN bus.
    """

    def __init__(
        self,
        path: str,
        req_id: int = REQ_ID,
        resp_id: int = RESP_ID,
        speed: float = 1.0,
        loop: bool = True,
    ):
        self.path = path
        self.req_id = req_id
        self.resp_id = resp_id
        self.speed = speed
        self.loop = loop
        self._latest: dict[int, bytes] = {}
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._first_ts: Optional[float] = None
        self._last_ts: Optional[float] = None
        self._eof = False
        self._thread = threading.Thread(
            target=self._run, name="bms-replay", daemon=True
        )
        self._thread.start()

    def _run(self):
        while not self._stop.is_set():
            try:
                reader = can.LogReader(self.path)
            except Exception as e:
                print(f"replay: failed to open {self.path!r}: {e}", file=sys.stderr)
                return
            wall_start = time.monotonic()
            cap_start: Optional[float] = None

            def frames():
                nonlocal cap_start
                for msg in reader:
                    if self._stop.is_set():
                        return
                    if msg.is_extended_id or msg.arbitration_id != self.resp_id:
                        continue
                    ts = msg.timestamp
                    if cap_start is None:
                        cap_start = ts
                        with self._lock:
                            if self._first_ts is None:
                                self._first_ts = ts
                    target = wall_start + (ts - cap_start) / self.speed
                    now = time.monotonic()
                    if target > now and self._stop.wait(target - now):
                        return
                    with self._lock:
                        self._last_ts = ts
                    yield ts, bytes(msg.data)

            for _ts, payload in iso_tp_assemble(frames()):
                if len(payload) < 3 or payload[0] != 0x62:
                    continue
                did = (payload[1] << 8) | payload[2]
                with self._lock:
                    self._latest[did] = payload[3:]

            if not self.loop:
                self._eof = True
                return

    def drain(self):
        pass

    def read_did(self, did: int) -> bytes:
        with self._lock:
            data = self._latest.get(did)
        if data is None:
            raise UdsError(f"no captured response yet for DID 0x{did:04X}")
        return data

    def describe(self) -> str:
        with self._lock:
            first = self._first_ts
            last = self._last_ts
            n = len(self._latest)
        speed = "" if self.speed == 1.0 else f" ×{self.speed:g}"
        flag = " loop" if self.loop else ""
        if self._eof:
            flag += " eof"
        if first is None:
            return f"replay {os.path.basename(self.path)} starting…{speed}{flag}"
        elapsed = (last if last is not None else first) - first
        return (
            f"replay {os.path.basename(self.path)} "
            f"t={elapsed:5.1f}s{speed}{flag} "
            f"({n} DIDs)"
        )

    def close(self):
        self._stop.set()


# ---------------------------------------------------------------------------
# Decoders for the DIDs we care about (see bms/README.md).
# ---------------------------------------------------------------------------


@dataclass
class BmsState:
    # Identity (one-shot)
    fw_version: Optional[str] = None
    hw_string: Optional[str] = None
    discovery: Optional[int] = None
    # Alarm-threshold tables, raw by DID (one-shot) — see LIMITS
    limit_raw: dict = field(default_factory=dict)
    # --probe raw hex by DID (one-shot)
    probe: dict = field(default_factory=dict)
    # Pack topology, static (one-shot)
    cell_index_map: list = field(default_factory=list)   # 0x0202 — 20 phys cell idx
    probe_channel_map: list = field(default_factory=list)  # 0x0205 — 7 channel idx

    # Pack state (DID 0x2800)
    soc_pct: Optional[float] = None
    soh_pct: Optional[float] = None
    pack_v: Optional[float] = None
    pack_a: Optional[float] = None
    cell_spread_mv: Optional[int] = None    # 0x2800 byte 9 — mirrored by 0x2810 byte 8
    state_extra: tuple = ()                 # 0x2800 bytes 8, 10 (byte 8 padding)
    state_code: Optional[int] = None        # 0x2800 byte 10 raw — meaning UNKNOWN (50–54)
    flow: Optional[str] = None              # charging / discharging / idle, from pack_a sign

    # Counters
    rtc_s: Optional[int] = None             # 0x2801 bytes 0..3 — BMS RTC, s since 2000-01-01
    rtc_offset_s: Optional[int] = None      # BMS RTC − host local clock (live only)
    replay: bool = False                    # set at startup; a replayed RTC has no offset to "now"
    session_uptime_s: Optional[int] = None
    charge_time_s: Optional[int] = None
    discharge_time_s: Optional[int] = None
    heartbeat: Optional[int] = None

    # Energy (DID 0x2810)
    cell_count: Optional[int] = None
    ntc_count: Optional[int] = None         # 0x2810 bytes 2..3 BE (= 7) — TENTATIVE
    cycle_count: Optional[int] = None       # 0x2810 bytes 10..11 BE — iBMS "Cycle Count"
    avg_cell_mv: Optional[int] = None       # 0x2810 bytes 4..5 BE
    avg_cell_temp_c: Optional[int] = None   # 0x2810 byte 6, °C = raw − 50
    charge_ah: Optional[float] = None       # lifetime accumulator, ×1 Ah/LSB
    discharge_ah: Optional[float] = None    # lifetime accumulator, ×1 Ah/LSB

    # Session baselines: first value of each lifetime counter seen this
    # connection, so the UI can show a per-session delta, not just the total.
    charge_ah_base: Optional[float] = None
    discharge_ah_base: Optional[float] = None
    charge_time_s_base: Optional[int] = None
    discharge_time_s_base: Optional[int] = None

    # Cells (DID 0x0101) and temps (DID 0x0102)
    cell_mv: list = field(default_factory=list)
    temp_c: list = field(default_factory=list)

    # Peak data (DID cluster 0x2820/2828/2830/2838)
    # Each entry: (value, subsys_0based, idx_0based) — wire convention is
    # 0-based throughout (matches the 0x0202 logical-to-physical map). The
    # iBMS UI and XLSX exports render these 1-based: e.g. `Cell ID of max
    # volt. = 16` in `Peak data 0x06` corresponds to wire `idx_0based=15`.
    # peakRow() in the dashboard adds 1 when displaying.
    max_cells: list = field(default_factory=list)
    min_cells: list = field(default_factory=list)
    max_temps: list = field(default_factory=list)
    min_temps: list = field(default_factory=list)

    # Active-session status (DID 0x4000), layout in bms/README.md: bytes
    # 0..4 charge status flags (byte 0 is NOT an alarm count), bytes 5..8
    # mirror FF50E5 data[0..3] (charger output V / A, BE u16 × 0.1), bytes
    # 9..12 charging elapsed / remaining seconds. The 0x4000 DID does NOT
    # carry a per-alarm-category bitmap — that lives in F108F3 on the
    # broadcast bus.
    alarms_raw: bytes = b""

    # Hlss (high/low-side switch = contactor) cluster, BMS tab. Seven slots
    # each; the iBMS UI shows HSS1..HSS4 + LSS1.
    hlss_state: bytes = b""        # 0x0900 — 7 × u8, 1 = Close, 0 = Open
    hlss_feedback: bytes = b""     # 0x0901 — 7 × BE u16 feedback mV (FFFF = absent)
    hlss_current: bytes = b""      # 0x0902 — 7 × BE u16 feedback current
    # Open/close transitions seen since startup, newest last
    hlss_events: deque = field(default_factory=lambda: deque(maxlen=50))

    # BMU on-board rails (BMS tab)
    bmu_power: bytes = b""         # 0x1600 — BMU power-supply rail (~12.75 V)
    bmu_rail_v: Optional[float] = None   # decoded bytes 0..1 BE × 0.001 V/bit
    bmu_temps: bytes = b""         # 0x1620 — on-board temps (RTC / HV ADC / shunt ADC)
    bmu_temps_c: list = field(default_factory=list)  # [{name, c}]; c None = not fitted
    hv_detect: bytes = b""         # 0x0E00 — B+, HV1..HV5 × 10
    hv_v: list = field(default_factory=list)   # [B+, HV1..HV5] V; None = Invalid
    shunt_state: bytes = b""       # 0x0E40 — shunt current + zero calibration
    shunt_current_a: Optional[float] = None    # bytes 0..1 BE i16 ÷ 10 (before zero calib)
    shunt_zero_calib_a: Optional[float] = None  # bytes 3..4 BE i16 ÷ 10
    shunt_zero_range_a: Optional[float] = None  # bytes 5..6 BE u16 ÷ 10
    hall: dict = field(default_factory=dict)   # 0x0E70 / 0x0E71 → Hall1 / Hall2

    # Wake-source (0x0F50 byte 0) — 5-bit bitmask. Anchored against the
    # iBMS XLSX `System state 0x93` → `Wake-up signal` column which renders
    # the active bits as a space-separated list: KL15 alone (4435×),
    # OBC alone (10518×), `KL15 OBC` (26× transitions), and
    # `KL15 OBC RTC CP CAN` (1× full-wake transient = 0x1F).
    # The raw bytes observed (0x01 / 0x02 / 0x03 / 0x1F) match the bit
    # assignments exactly:
    #   bit 0 (0x01) = KL15
    #   bit 1 (0x02) = OBC
    #   bit 2 (0x04) = RTC
    #   bit 3 (0x08) = CP
    #   bit 4 (0x10) = CAN
    wake_source: Optional[int] = None         # 0x0F50 byte 0 — raw u8 mask
    wake_source_labels: list = field(default_factory=list)  # decoded names
    wake_block_f60: bytes = b""         # 0x0F60 — 3 bytes (07 00 80 observed)
    wake_block_f10: bytes = b""         # 0x0F10 — 3 bytes (00 01 00 observed)
    wake_block_f30: bytes = b""         # 0x0F30 — 4 bytes (toggles 00 0B 00 00 ↔ 00 00 00 00)

    # Charge port (Charge info tab)
    port_temps: bytes = b""        # 0x0EA0 — SCH_T1..3, FCH_T1..2 temps (FF = Invalid)
    port_volts: bytes = b""        # 0x0EA1 — the matching 5 × BE u16 volts
    open_wire: dict = field(default_factory=dict)   # 0x0ED0 CC, 0x0ED1 CC2, 0x0ED2 CP, 0x0ED5 unknown
    cell_extremum: bytes = b""     # 0x2803
    cell_index: bytes = b""        # 0x2804

    # Extended identity (Identity tab)
    ident_503: bytes = b""         # 0xA503 — "U6/iU6", meaning UNKNOWN
    ident: dict = field(default_factory=dict)   # name → string, see IDENT_DIDS
    batt_config: bytes = b""       # 0x0100 — Batt config thresholds

    # Comms stats
    polls_ok: int = 0
    polls_err: int = 0
    last_error: str = ""
    last_update_s: float = 0.0
    poll_period_s: float = 1.0     # set at startup; the dashboard's staleness yardstick
    poll_durations_ms: deque = field(default_factory=lambda: deque(maxlen=10))

    # Transport label, set once at startup (used by the /state endpoint).
    transport_desc: str = ""

    def to_dict(self) -> dict:
        """JSON-safe snapshot — bytes → hex strings, deques → lists."""
        avg_ms = (sum(self.poll_durations_ms) / len(self.poll_durations_ms)) if self.poll_durations_ms else 0
        age_s = (time.time() - self.last_update_s) if self.last_update_s else None
        return {
            "identity": {
                "fw_version": self.fw_version,
                "hw_string": self.hw_string,
                "discovery": self.discovery,
                "cell_index_map": list(self.cell_index_map),
                "probe_channel_map": list(self.probe_channel_map),
                "ident_503": self.ident_503.hex(),
                **self.ident,
                "batt_config": self.batt_config.hex(),
            },
            "pack": {
                "soc_pct": self.soc_pct,
                "soh_pct": self.soh_pct,
                "pack_v": self.pack_v,
                "pack_a": self.pack_a,
                "cell_spread_mv": self.cell_spread_mv,
                "avg_cell_mv": self.avg_cell_mv,
                "avg_cell_temp_c": self.avg_cell_temp_c,
                "state_extra": list(self.state_extra),
                "state_code": self.state_code,
                "flow": self.flow,
                "cell_count": self.cell_count,
                "ntc_count": self.ntc_count,
                "cycle_count": self.cycle_count,
                "charge_ah": self.charge_ah,
                "discharge_ah": self.discharge_ah,
                "charge_ah_session": _delta(self.charge_ah, self.charge_ah_base, 1),
                "discharge_ah_session": _delta(self.discharge_ah, self.discharge_ah_base, 1),
                "remaining_ah": remaining_ah(self),
                "rtc_s": self.rtc_s,
                "rtc": rtc_iso(self.rtc_s),
                "rtc_offset_s": self.rtc_offset_s,
                "session_uptime_s": self.session_uptime_s,
                "charge_time_s": self.charge_time_s,
                "discharge_time_s": self.discharge_time_s,
                "charge_time_s_session": _delta(self.charge_time_s, self.charge_time_s_base, None),
                "discharge_time_s_session": _delta(self.discharge_time_s, self.discharge_time_s_base, None),
                "heartbeat": self.heartbeat,
            },
            "cells": {
                "cell_mv": list(self.cell_mv),
                "temp_c": list(self.temp_c),
                "max_cells": [list(t) for t in self.max_cells],
                "min_cells": [list(t) for t in self.min_cells],
                "max_temps": [list(t) for t in self.max_temps],
                "min_temps": [list(t) for t in self.min_temps],
            },
            "alarms_raw": self.alarms_raw.hex(),
            "hlss": hlss_rows(self.hlss_state, self.hlss_feedback, self.hlss_current),
            "hlss_events": list(self.hlss_events),
            "bmu": {
                "power": self.bmu_power.hex(),
                "rail_v": self.bmu_rail_v,
                "temps": self.bmu_temps.hex(),
                "temps_c": list(self.bmu_temps_c),
                "hv_detect": self.hv_detect.hex(),
                "hv_v": list(self.hv_v),
                "shunt_state": self.shunt_state.hex(),
                "shunt_current_a": self.shunt_current_a,
                "shunt_zero_calib_a": self.shunt_zero_calib_a,
                "shunt_zero_range_a": self.shunt_zero_range_a,
                "hall": dict(self.hall),
                "wake_source": self.wake_source,
                "wake_source_labels": list(self.wake_source_labels),
                "wake_block_f60": self.wake_block_f60.hex(),
                "wake_block_f10": self.wake_block_f10.hex(),
                "wake_block_f30": self.wake_block_f30.hex(),
            },
            "charge_port": {
                "port_temps": self.port_temps.hex(),
                "port_volts": self.port_volts.hex(),
                "open_wire": {f"0x{did:04X}": data.hex() for did, data in self.open_wire.items()},
                "cell_extremum": self.cell_extremum.hex(),
                "cell_index": self.cell_index.hex(),
            },
            "limits": limit_rows(self),
            "probe": dict(self.probe),
            "comms": {
                "transport": self.transport_desc,
                "polls_ok": self.polls_ok,
                "polls_err": self.polls_err,
                "last_error": self.last_error,
                "avg_poll_ms": avg_ms,
                "age_s": age_s,
                "period_s": self.poll_period_s,
            },
        }


def _be_u16(data: bytes, off: int) -> int:
    return int.from_bytes(data[off:off + 2], "big")


def _be_i16(data: bytes, off: int) -> int:
    return int.from_bytes(data[off:off + 2], "big", signed=True)


def _be_u32(data: bytes, off: int) -> int:
    return int.from_bytes(data[off:off + 4], "big")


def _u16_valid(data: bytes, off: int):
    """BE u16, or None for the 0xFFFF sentinel the iBMS UI renders as "Invalid"."""
    v = _be_u16(data, off)
    return None if v == 0xFFFF else v


RTC_EPOCH = datetime(2000, 1, 1)


def rtc_iso(rtc_s):
    """0x2801 bytes 0..3: BMS RTC as seconds since 2000-01-01, in whatever
    local time the last iBMS session wrote (it sets the clock from the PC on
    connect with `2E 28 01 <u32>`)."""
    return None if rtc_s is None else (RTC_EPOCH + timedelta(seconds=rtc_s)).isoformat(sep=" ")


# 0x0900 / 0x0901 / 0x0902 slot order. Slots 0..3 match the iBMS BMS-tab
# "Hlss state" rows HSS1..HSS4 exactly (state + feedback voltage); slot 4 as
# LSS1 follows the UI row order (TENTATIVE — it has only been seen Open / 0 V).
# Slots 5..6 report feedback 0xFFFF (not fitted) and the UI has no row for them.
HLSS_NAMES = ("HSS1 (Main+)", "HSS2", "HSS3", "HSS4", "LSS1", "slot 5", "slot 6")


def hlss_rows(state: bytes, feedback: bytes, current: bytes) -> list:
    """One row per fitted Hlss slot: closed flag, feedback V, feedback current
    raw (the UI shows it as x.xxx A; only 0 has been observed, so the mA scale
    is TENTATIVE and the raw u16 is passed through)."""
    rows = []
    for i, name in enumerate(HLSS_NAMES):
        mv = _u16_valid(feedback, i * 2) if len(feedback) >= i * 2 + 2 else None
        if i >= len(state) or (mv is None and len(feedback) >= i * 2 + 2):
            continue
        rows.append({
            "name": name,
            "closed": bool(state[i]),
            "feedback_v": None if mv is None else mv / 1000.0,
            "feedback_raw": _be_u16(current, i * 2) if len(current) >= i * 2 + 2 else None,
        })
    return rows


# --- Protection limits (alarm-threshold tables, bms/README.md) --------------
#
# Each 32-byte table is four alarm levels × four BE u16: threshold, recovery
# threshold, delay × 0.01 s, recovery delay × 0.01 s. Only the even DID of
# each Sys. para / Cal. para pair is read; the two are identical on the one
# pack examined.

# kind → (unit, decimals, raw → value, extra "unset" raw besides 0xFFFF)
LIMIT_KINDS = {
    "pack_v": ("V", 1, lambda r: r / 10.0, None),
    "amp":    ("A", 1, lambda r: r / 10.0, 0x8000),
    "cell_v": ("V", 3, lambda r: r / 1000.0, None),
    "temp":   ("°C", 0, lambda r: r - 50, 0x00FF),
    "soc":    ("%", 1, lambda r: r / 10.0, None),
}


def _cells_v(st, fn):
    mv = [v for v in st.cell_mv if v is not None]
    return fn(mv) / 1000.0 if mv else None


def _temps(st, fn):
    t = [v for v in st.temp_c if v is not None]
    return fn(t) if t else None


def _amps(st, sign):
    return None if st.pack_a is None else max(sign * st.pack_a, 0.0)


# (fault name, kind, trips when live is over the threshold?, live getter,
#  [(DID, variant label)], variant order known?). Variants whose tables are
#  identical are shown as one row; where they differ and the order is not
#  known the label gets a "?" (see the README's "pair order TENT" rows).
LIMITS = [
    ("PackOV", "pack_v", True, lambda st: st.pack_v, [(0x3030, "Chg"), (0x3032, "Dchg")], False),
    ("PackUV", "pack_v", False, lambda st: st.pack_v, [(0x3040, "Chg"), (0x3042, "Dchg")], False),
    ("charge OC", "amp", True, lambda st: _amps(st, +1),
     [(0x3050, "AcChg"), (0x3052, "DcChg"), (0x3054, "Feedback")], False),
    ("DchgContOC", "amp", True, lambda st: _amps(st, -1), [(0x3056, "")], True),
    ("cell OV", "cell_v", True, lambda st: _cells_v(st, max), [(0x3080, "Chg"), (0x3082, "Dchg")], False),
    ("cell UV", "cell_v", False, lambda st: _cells_v(st, min), [(0x3090, "Chg"), (0x3092, "Dchg")], False),
    ("cell Vdiff", "cell_v", True, lambda st: _cells_v(st, lambda c: max(c) - min(c)),
     [(0x30A0, "Chg"), (0x30A2, "Dchg")], False),
    ("OT", "temp", True, lambda st: _temps(st, max), [(0x30B0, "Chg"), (0x30B2, "Dchg")], True),
    ("UT", "temp", False, lambda st: _temps(st, min), [(0x30C0, "Chg"), (0x30C2, "Dchg")], True),
    ("Tdiff", "temp", True, lambda st: _temps(st, lambda t: max(t) - min(t)),
     [(0x30D0, "Chg"), (0x30D2, "Dchg")], False),
    ("HighSoc", "soc", True, lambda st: st.soc_pct, [(0x30E3, "")], True),
    ("LowSoc", "soc", False, lambda st: st.soc_pct, [(0x30E5, "")], True),
]
LIMIT_DIDS = [did for *_, dids, _known in LIMITS for did, _ in dids]


def decode_limit_table(data: bytes, kind: str) -> list:
    """Four levels → [{thr, rec, delay_s, rec_delay_s} or None if unset]."""
    _unit, _dec, conv, unset = LIMIT_KINDS[kind]
    levels = []
    for off in range(0, 32, 8):
        thr = _be_u16(data, off)
        if len(data) < off + 8 or thr in (0xFFFF, unset):
            levels.append(None)
            continue
        # Tdiff tables carry the −50 offset too (raw 59 = 9 °C on screen).
        levels.append({"thr": conv(thr), "rec": conv(_be_u16(data, off + 2)),
                       "delay_s": _be_u16(data, off + 4) / 100.0,
                       "rec_delay_s": _be_u16(data, off + 6) / 100.0})
    return levels


def limit_rows(st) -> list:
    """One row per distinct threshold table, with the live value it guards,
    the margin to LVL 1 (positive = inside the limit) and the highest level
    currently crossed (0 = none)."""
    rows = []
    for name, kind, over, live_fn, dids, order_known in LIMITS:
        unit, decimals, _conv, _unset = LIMIT_KINDS[kind]
        groups = []     # [(levels, [labels])], identical tables merged
        for did, label in dids:
            raw = st.limit_raw.get(did)
            if raw is None:
                continue
            levels = decode_limit_table(raw, kind)
            for g_levels, labels in groups:
                if g_levels == levels:
                    labels.append(label)
                    break
            else:
                groups.append((levels, [label]))
        live = live_fn(st)
        for levels, labels in groups:
            if not any(levels):
                continue
            prefix = "/".join(l for l in labels if l)
            if len(groups) > 1 and not order_known:
                prefix += "?"
            hit, margin = 0, None
            if live is not None:
                for n, lv in enumerate(levels, 1):
                    if lv and (live >= lv["thr"] if over else live <= lv["thr"]):
                        hit = n
                first = next(lv for lv in levels if lv)
                margin = round((first["thr"] - live) if over else (live - first["thr"]), 3)
            rows.append({"name": f"{prefix} {name}".strip(), "unit": unit, "decimals": decimals,
                         "over": over, "live": live, "levels": levels,
                         "margin": margin, "hit": hit})
    return rows


def remaining_ah(st):
    """Rated capacity (0x0100 bytes 1..2, × 0.1 Ah) × SOC — derived, not read."""
    if st.soc_pct is None or len(st.batt_config) < 3:
        return None
    return round(_be_u16(st.batt_config, 1) / 10.0 * st.soc_pct / 100.0, 1)


def _delta(current, base, ndigits):
    """current - base, or None if either is missing. Rounds to ``ndigits``
    (pass None to keep an integer)."""
    if current is None or base is None:
        return None
    d = current - base
    return d if ndigits is None else round(d, ndigits)


# 0x2800 byte 10 is a raw "state code" whose meaning is UNKNOWN. Across the
# dual captures it takes 50–54 and does NOT map to charge/discharge direction:
# code 52 appears in both ~19 A charging (L1 10→100 %) and ~19 A discharging
# (mowing); 53/54 appear only under L2 (240 V) charging; 50 only under heavier
# discharge; 51 near idle. The pattern tracks current magnitude / charge stage,
# not direction. An earlier {50: discharging, 51: idle, 52: charging} mapping
# fit the two short early captures but is contradicted by the longer/L2 ones.
# Charge/discharge/idle is therefore derived from the signed pack current
# (0x2800 bytes 6..7 = pack_a) instead — see current_flow().

# Below this magnitude (A) the pack is treated as idle rather than actively
# charging or discharging.
FLOW_IDLE_THRESHOLD_A = 2.0


def current_flow(pack_a):
    """Charge / discharge / idle from the signed pack current (positive =
    into pack = charging). Reliable, unlike the byte-10 state code."""
    if pack_a is None:
        return None
    if pack_a > FLOW_IDLE_THRESHOLD_A:
        return "charging"
    if pack_a < -FLOW_IDLE_THRESHOLD_A:
        return "discharging"
    return "idle"


def decode_pack_state(data: bytes, st: BmsState):
    # 0x2800 — 12 data bytes:
    #   0..1  BE u16  Real SOC × 10 (%)
    #   2..3  BE u16  SOH × 10 (%)
    #   4..5  BE u16  HV1 pack voltage × 10 (V)
    #   6..7  BE i16  signed pack current × 10 (A) — positive = charging,
    #                 negative = discharging (opposite of F100F3 J1939)
    #   8..9  BE u16  cell-mV spread (max − min) — iBMS "Cell volt. delta";
    #                 only the low byte has ever been non-zero
    #   10    u8      Raw state code, meaning UNKNOWN (50–54 observed; does not
    #                 map to charge/discharge — see current_flow() note above).
    #                 Mirrored 99.9 % by 0x2810 byte 9.
    #   11    u8      0x06 constant — UNKNOWN
    if len(data) < 12:
        return
    st.soc_pct = _be_u16(data, 0) / 10.0
    st.soh_pct = _be_u16(data, 2) / 10.0
    st.pack_v = _be_u16(data, 4) / 10.0
    st.pack_a = _be_i16(data, 6) / 10.0
    st.cell_spread_mv = data[9]
    st.state_extra = (data[8], data[10])
    st.state_code = data[10]
    st.flow = current_flow(st.pack_a)


def decode_times(data: bytes, st: BmsState):
    if len(data) < 16:
        return
    st.rtc_s = _be_u32(data, 0)
    if not st.replay:
        # Both sides are naive local time: iBMS writes the PC's local clock.
        st.rtc_offset_s = st.rtc_s - round((datetime.now() - RTC_EPOCH).total_seconds())
    st.session_uptime_s = _be_u32(data, 4)
    st.charge_time_s = _be_u32(data, 8)
    st.discharge_time_s = _be_u32(data, 12)
    st.heartbeat = data[3]
    if st.charge_time_s_base is None:
        st.charge_time_s_base = st.charge_time_s
    if st.discharge_time_s_base is None:
        st.discharge_time_s_base = st.discharge_time_s


def decode_energy(data: bytes, st: BmsState):
    # 0x2810 — 20 data bytes:
    #   0..1   BE u16  cell count (= 20)
    #   2..3   BE u16  NTC count (= 7) — TENTATIVE; sits next to the cell
    #                   count and equals 0x0203 / 0x0100 bytes 15..16
    #   4..5   BE u16  average cell voltage (mV)  — r ≈ 1.0 vs mean(0x0101)
    #   6      u8      average cell temperature (°C = raw − 50)
    #   7      u8      0x00 padding
    #   8      u8      cell-mV spread (mirrors 0x2800 byte 9)
    #   9      u8      pack-current state code (mirrors 0x2800 byte 10)
    #   10..11 BE u16  cycle count — matches the iBMS System overview
    #                   "Cycle Count" (34 = 0x0022; read 0x1E = 30 in mid-2026)
    #   12..15 BE u32  accumulated charge Ah (lifetime; 1 LSB ≈ 1 Ah)
    #   16..19 BE u32  accumulated discharge Ah (same scale convention)
    if len(data) < 20:
        return
    st.cell_count = _be_u16(data, 0)
    st.ntc_count = _be_u16(data, 2)
    st.cycle_count = _be_u16(data, 10)
    st.avg_cell_mv = _be_u16(data, 4)
    st.avg_cell_temp_c = data[6] - 50
    if st.cell_spread_mv is None:
        st.cell_spread_mv = data[8]
    st.charge_ah = float(_be_u32(data, 12))
    st.discharge_ah = float(_be_u32(data, 16))
    if st.charge_ah_base is None:
        st.charge_ah_base = st.charge_ah
    if st.discharge_ah_base is None:
        st.discharge_ah_base = st.discharge_ah


def decode_cells(data: bytes, st: BmsState):
    # 0xFFFF / 0xFF are taken as "no reading" (None), the sentinel the other
    # DIDs and the history export use; neither is a possible cell or NTC value.
    n = len(data) // 2
    st.cell_mv = [_u16_valid(data, i * 2) for i in range(n)]


def decode_temps(data: bytes, st: BmsState):
    # UDS DIDs use a +50 offset (UDAN-internal), not the SAE J1939 +40.
    # Confirmed by disassembling main.U600TemperatureType.MarshalJSON in
    # the iBMS PC Utility: `add eax, 0xffffffce` (= −50).
    st.temp_c = [None if b == 0xFF else b - 50 for b in data]


def decode_hlss_state(data: bytes, st: BmsState):
    # 0x0900. Log every slot that changed since the previous poll (the first
    # poll only sets the baseline). `ts` is host wall-clock time.
    old = st.hlss_state
    st.hlss_state = data
    if not old:
        return
    for i, (was, now) in enumerate(zip(old, data)):
        if bool(was) != bool(now):
            st.hlss_events.append({
                "ts": time.strftime("%Y-%m-%d %H:%M:%S"),
                "name": HLSS_NAMES[i] if i < len(HLSS_NAMES) else f"slot {i}",
                "closed": bool(now),
                "pack_a": st.pack_a,
            })


def decode_hv_detect(data: bytes, st: BmsState):
    # 0x0E00 — 12 bytes = 6 × BE u16 × 0.1 V: B+, HV1 (Main+), HV2, HV3, HV4,
    # HV5. 0xFFFF = "Invalid" (HV4 / HV5 on this pack). Matches the iBMS
    # BMS-tab "HV detection" row value-for-value.
    st.hv_detect = data
    st.hv_v = [None if (v := _u16_valid(data, i)) is None else v / 10.0
               for i in range(0, len(data) - 1, 2)]


def decode_bmu_power(data: bytes, st: BmsState):
    # 0x1600 — 22 bytes. Bytes 0..1 BE = BMU power-supply rail × 1000.
    # The other 10 u16 slots (MCU / peripheral / insulation 5 V / Hall 5 V /
    # HV ADC2 / PSU 5 V in the iBMS "On-board volt." table) read 0 on this pack.
    st.bmu_power = data
    if len(data) >= 2:
        st.bmu_rail_v = _be_u16(data, 0) / 1000.0


# 0x1620 byte → iBMS "On-board temp." column. Bytes 4 and 6 have no column.
BMU_TEMP_NAMES = {0: "Board NTC", 1: "RTC", 2: "HV ADC1", 3: "HV ADC2", 5: "Shunt ADC"}


def decode_bmu_temps(data: bytes, st: BmsState):
    # 0x1620 — 7 bytes, °C = raw − 50. Raw 0 is what the UI shows as −50 °C
    # for the sensors this pack doesn't have (Board NTC, HV ADC2), so it is
    # reported as None. These are chip-internal temps and run a few °C above
    # the pack NTCs.
    st.bmu_temps = data
    st.bmu_temps_c = [{"name": name, "c": (data[i] - 50) if data[i] else None}
                      for i, name in BMU_TEMP_NAMES.items() if i < len(data)]


WAKE_SOURCE_BITS = ("KL15", "OBC", "RTC", "CP", "CAN")


def decode_wake_source(data: bytes, st: BmsState):
    # 0x0F50 — 1 byte. 5-bit mask anchored against iBMS XLSX
    # `Wake-up signal` column: KL15=bit 0, OBC=bit 1, RTC=bit 2,
    # CP=bit 3, CAN=bit 4. Observed raw values: 0x01, 0x02, 0x03, 0x1F.
    if data:
        b = data[0]
        st.wake_source = b
        st.wake_source_labels = [name for i, name in enumerate(WAKE_SOURCE_BITS) if b & (1 << i)]


def decode_shunt_state(data: bytes, st: BmsState):
    # 0x0E40 — 7 bytes, the iBMS BMS-tab "Shunt state" row:
    #   0..1  BE i16 ÷ 10  shunt current (A), before zero calibration
    #   2     u8           UNKNOWN (0xFD constant)
    #   3..4  BE i16 ÷ 10  zero-current calib (A)   (−1.2 A on this pack)
    #   5..6  BE u16 ÷ 10  zeroing range (A)        (0.2 A)
    # Same sign convention as 0x2800 pack_a (positive = charging). 0x2800 is
    # this reading plus the zero calib, which is the constant ~1.2–1.4 A gap
    # between the two. Use 0x2800 as the authoritative pack current.
    st.shunt_state = data
    if len(data) >= 7:
        st.shunt_current_a = _be_i16(data, 0) / 10.0
        st.shunt_zero_calib_a = _be_i16(data, 3) / 10.0
        st.shunt_zero_range_a = _be_u16(data, 5) / 10.0


def _decode_hall(name: str):
    # 0x0E70 (Hall1) / 0x0E71 (Hall2) — 8 bytes, the iBMS "Hall state" rows.
    # Only bytes 4..5 (zeroing range ÷ 10 A, = 1.0 A) have been seen non-zero;
    # the positions of the other three columns are TENTATIVE.
    def _set(data: bytes, st: BmsState):
        if len(data) >= 8:
            st.hall[name] = {
                "current_a": _be_i16(data, 0) / 10.0,
                "monitor_v": _be_u16(data, 2) / 1000.0,
                "zero_range_a": _be_u16(data, 4) / 10.0,
                "zero_calib_a": _be_i16(data, 6) / 10.0,
            }
    return _set


def decode_peak_v(data: bytes) -> list:
    # 4 × (u16 BE mV, u8 subsys, u8 cell_idx)
    out = []
    for i in range(0, len(data), 4):
        if i + 4 > len(data):
            break
        out.append((_be_u16(data, i), data[i + 2], data[i + 3]))
    return out


def decode_peak_t(data: bytes) -> list:
    # 4 × (u8 raw, u8 subsys, u8 probe_idx)
    out = []
    for i in range(0, len(data), 3):
        if i + 3 > len(data):
            break
        out.append((data[i] - 50, data[i + 1], data[i + 2]))
    return out


# --- Raw-store decoders (panels parse the bytes at render time) ------------


def _store(attr):
    def _set(data: bytes, st: BmsState):
        setattr(st, attr, data)
    return _set


def _store_ident(name: str, as_hex: bool = False):
    def _set(data: bytes, st: BmsState):
        st.ident[name] = (data.hex().upper() if as_hex
                          else data.decode("ascii", errors="replace").rstrip("\x00"))
    return _set


def _store_open_wire(did: int):
    def _set(data: bytes, st: BmsState):
        st.open_wire[did] = data
    return _set



# ---------------------------------------------------------------------------
# Polling loop.
# ---------------------------------------------------------------------------


def _store_peak(attr, decoder):
    def _set(data: bytes, st: BmsState):
        setattr(st, attr, decoder(data))
    return _set


# (DID, decoder_callable(data, st)). One unified list — the background poller
# walks the whole list every cycle. Ordered roughly by importance so a slow
# bus still gets the headline values first.
ALL_POLLS = [
    # Pack state + counters
    (0x2800, decode_pack_state),
    (0x2801, decode_times),
    (0x2810, decode_energy),
    # Per-cell + temps
    (0x0101, decode_cells),
    (0x0102, decode_temps),
    # Peaks
    (0x2820, _store_peak("max_cells", decode_peak_v)),
    (0x2828, _store_peak("min_cells", decode_peak_v)),
    (0x2830, _store_peak("max_temps", decode_peak_t)),
    (0x2838, _store_peak("min_temps", decode_peak_t)),
    # Alarms
    (0x4000, _store("alarms_raw")),
    # Hlss (contactor) cluster
    (0x0900, decode_hlss_state),
    (0x0901, _store("hlss_feedback")),
    (0x0902, _store("hlss_current")),
    # BMU on-board rails
    (0x1600, decode_bmu_power),
    (0x1620, decode_bmu_temps),
    (0x0E00, decode_hv_detect),
    (0x0E40, decode_shunt_state),
    (0x0E70, _decode_hall("Hall1")),
    (0x0E71, _decode_hall("Hall2")),
    # Wake-source candidates ("On-board volt" sub-tab) — TENTATIVE
    (0x0F50, decode_wake_source),
    (0x0F60, _store("wake_block_f60")),
    (0x0F10, _store("wake_block_f10")),
    (0x0F30, _store("wake_block_f30")),
    # Charge port (Charge info tab)
    (0x0EA0, _store("port_temps")),
    (0x0EA1, _store("port_volts")),
    (0x2803, _store("cell_extremum")),
    (0x2804, _store("cell_index")),
    # 0x0ED0 = CC resistance + CC voltage, 0x0ED1 = the same for CC2,
    # 0x0ED2 = CP freq + duty; 0x0ED5 answers but is UNKNOWN. The rest of
    # 0x0ED0..0x0ED7 are rejected (NRC 0x31) on this pack, so they are skipped.
    *[(did, _store_open_wire(did)) for did in (0x0ED0, 0x0ED1, 0x0ED2, 0x0ED5)],
]


def _store_limit(did: int):
    def _set(data: bytes, st: BmsState):
        st.limit_raw[did] = data
    return _set


def _store_str(attr):
    def _set(data: bytes, st: BmsState):
        setattr(st, attr, data.decode("ascii", errors="replace").rstrip("\x00"))
    return _set


# (DID, decoder) for blocks that never change while connected: identity
# strings, pack topology, battery config, alarm-threshold tables. Read once at startup instead of on
# every cycle.
STATIC_POLLS = [
    (0xF195, _store_str("fw_version")),
    (0xA50F, _store_str("hw_string")),
    (0xA500, lambda d, st: setattr(st, "discovery", d[0] if d else None)),
    (0x0202, lambda d, st: setattr(st, "cell_index_map", list(d))),
    (0x0205, lambda d, st: setattr(st, "probe_channel_map", list(d))),
    (0x0100, _store("batt_config")),
    (0xA503, _store("ident_503")),
    (0xA505, _store_ident("fwid")),
    (0xA50D, _store_ident("hwid", as_hex=True)),
    (0xA501, _store_ident("vendor")),
    (0xA502, _store_ident("product")),
    (0xA506, _store_ident("burn_id")),
    (0xA507, _store_ident("scid")),
    *[(did, _store_limit(did)) for did in LIMIT_DIDS],
]


# Documented in bms/README.md but not in ALL_POLLS: mostly static blocks
# (calibration / alarm-threshold tables, unmapped ranges). --probe reads each
# once at startup and stores the raw hex so two packs can be diffed without
# a decode. Silent DIDs cost RESPONSE_TIMEOUT each, so this can take a
# couple of minutes on a live bus.
PROBE_DIDS = sorted({
    *range(0x0103, 0x0106), *(d for d in range(0x0200, 0x020C) if d not in (0x0202, 0x0205)),
    0x0620, 0x0621, *range(0x0641, 0x0649), 0x064E, 0x0670, 0x0671,
    0x0905, 0x0960, 0x0961, 0x0962,
    0x0E11, 0x0E21, 0x0E61, 0x0E72, 0x0EF0,
    0x2832, 0x283A, 0x2850,
    0x3010, *range(0x3030, 0x3094), *range(0x30A0, 0x30E7), *range(0x3140, 0x3154),
    0x4011, 0x4012, 0x4019, 0x401A,
    0x30E0, 0xA50E,
})


def probe_once(transport, st: BmsState, lock: threading.Lock):
    """Read every PROBE_DID once; store hex (or the error text) in st.probe."""
    for did in PROBE_DIDS:
        try:
            val = transport.read_did(did).hex()
        except (IsoTpError, UdsError) as e:
            val = f"ERR {e}"
        with lock:
            st.probe[f"0x{did:04X}"] = val


STATIC_TIMEOUT_TRIES = 5


def read_static(transport, st: BmsState, lock: threading.Lock, pending: list) -> list:
    """Try each pending (did, decoder, tries) once; return the ones still owed.

    Called every cycle until the list is empty, so a block that isn't
    available yet still lands — under --replay nothing has streamed in when
    the poller starts. A DID the BMS rejects (NRC) is dropped at once; one
    that times out is dropped after STATIC_TIMEOUT_TRIES, and a timeout ends
    the pass so a silent DID costs at most one timeout per cycle.
    """
    still = []
    for i, (did, decoder, tries) in enumerate(pending):
        try:
            data = transport.read_did(did)
        except UdsNrc as e:
            with lock:
                st.last_error = f"0x{did:04X}: {e}"
            continue
        except UdsError:          # replay: not streamed in yet
            still.append((did, decoder, tries))
            continue
        except IsoTpError as e:
            with lock:
                st.last_error = f"0x{did:04X}: {e}"
            if tries + 1 < STATIC_TIMEOUT_TRIES:
                still.append((did, decoder, tries + 1))
            return still + pending[i + 1:]
        with lock:
            decoder(data, st)
    return still


# ponytail: a DID that never answers costs RESPONSE_TIMEOUT every cycle; add
# a per-DID back-off if a pack turns up that ignores one.
POLL_ABORT_AFTER = 3


def poll_once(transport, st: BmsState, lock: threading.Lock, jsonl=None):
    """Poll every DID in ALL_POLLS, updating ``st`` under ``lock``.

    If ``jsonl`` is an open file, append one ``to_dict()`` snapshot (plus a
    wall-clock ``ts``) per successful cycle.

    Per-DID UdsError is non-fatal — leaves that field stale and continues.
    So does a lone IsoTpError (timeout, bus error): one DID the BMS ignores
    must not starve the ones after it. POLL_ABORT_AFTER of them in a row
    mean the bus itself is down and abort the cycle, so a dead bus costs a
    few timeouts per cycle rather than one per DID.
    """
    start = time.monotonic()
    any_ok = False
    failed = 0

    for did, decoder in ALL_POLLS:
        try:
            data = transport.read_did(did)
        except UdsError as e:
            failed = 0      # the BMS answered, just not with data
            with lock:
                st.last_error = f"0x{did:04X}: {e}"
            continue
        except IsoTpError as e:
            failed += 1
            with lock:
                st.last_error = f"0x{did:04X}: {e}"
                if failed >= POLL_ABORT_AFTER:
                    st.polls_err += 1
                    return
            continue
        failed = 0
        with lock:
            decoder(data, st)
            any_ok = True

    with lock:
        if any_ok:
            st.polls_ok += 1
            st.last_update_s = time.time()
            st.poll_durations_ms.append((time.monotonic() - start) * 1000)
            if jsonl is not None:
                snap = {"ts": time.strftime("%Y-%m-%dT%H:%M:%S%z"), **st.to_dict()}
                jsonl.write(json.dumps(snap) + "\n")
                jsonl.flush()
        else:
            st.polls_err += 1


def poller_thread(transport, st: BmsState, lock: threading.Lock,
                  period: float, stop_event: threading.Event, jsonl=None,
                  probe: bool = False):
    """Background polling loop. Exits when ``stop_event`` is set."""
    try:
        transport.drain()
        with lock:
            pass  # let any startup race settle
        pending = [(did, dec, 0) for did, dec in STATIC_POLLS]
        if probe:
            probe_once(transport, st, lock)
        next_t = time.monotonic()
        while not stop_event.is_set():
            if pending:
                pending = read_static(transport, st, lock, pending)
            poll_once(transport, st, lock, jsonl)
            next_t += period
            slack = next_t - time.monotonic()
            if slack > 0:
                stop_event.wait(slack)
            else:
                next_t = time.monotonic()
    except Exception as e:
        with lock:
            st.last_error = f"poller crashed: {e!r}"


# ---------------------------------------------------------------------------
# CLI / main.
# ---------------------------------------------------------------------------


def open_transport(args):
    if args.replay:
        if args.output:
            raise SystemExit("--output cannot be combined with --replay")
        return ReplayTransport(
            args.replay, speed=args.replay_speed, loop=args.loop
        )
    kwargs = dict(interface=args.interface, channel=args.channel, bitrate=BITRATE)
    if args.host:
        kwargs["host"] = args.host
    if args.socketcand_port:
        kwargs["port"] = args.socketcand_port
    bus = can.Bus(**kwargs)
    desc = f"{args.interface} {args.channel} @ {BITRATE // 1000} kbit/s"

    reader = None
    writer = None
    notifier = None
    if args.output:
        writer = can.ASCWriter(args.output)
        reader = can.BufferedReader()
        notifier = can.Notifier(bus, [host_stamp, writer, reader])
        desc += f"  → {args.output}"

    return LiveTransport(bus, desc, reader=reader, writer=writer, notifier=notifier)


# ---------------------------------------------------------------------------
# HTTP server.
# ---------------------------------------------------------------------------


HTML_PAGE = r"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>BMS Diagnostics for Solectrac Tractor</title>
<style>
  :root {
    --bg: #0f1115;
    --panel: #161a21;
    --panel2: #1d222b;
    --border: #2a313d;
    --fg: #e6e9ef;
    --dim: #8a93a3;
    --accent: #7dd3fc;
    --ok: #4ade80;
    --warn: #facc15;
    --err: #f87171;
    --max: #f87171;
    --min: #60a5fa;
  }
  * { box-sizing: border-box; }
  html { scroll-behavior: smooth; }
  body {
    margin: 0; padding: 0;
    background: var(--bg); color: var(--fg);
    font: 13px/1.45 ui-monospace, "SF Mono", Menlo, Consolas, monospace;
  }
  nav.topbar {
    position: sticky; top: 0; z-index: 10;
    background: #11141a; border-bottom: 1px solid var(--border);
    padding: 10px 20px; display: flex; align-items: center; gap: 24px; flex-wrap: wrap;
  }
  nav.topbar .title { font-weight: 700; color: var(--accent); }
  nav.topbar a {
    color: var(--fg); text-decoration: none; padding: 4px 10px;
    border-radius: 4px; border: 1px solid transparent;
  }
  nav.topbar a:hover { background: var(--panel2); border-color: var(--border); }
  nav.topbar .conn { margin-left: auto; font-size: 12px; color: var(--dim); }
  nav.topbar .conn.ok { color: var(--ok); }
  nav.topbar .conn.err { color: var(--err); }
  main { padding: 20px; max-width: 1400px; margin: 0 auto; }
  /* Offset anchor jumps so the section heading isn't hidden under the sticky topbar. */
  section { margin-bottom: 28px; scroll-margin-top: 60px; }
  section h2 {
    margin: 0 0 12px; padding-bottom: 6px; font-size: 14px; letter-spacing: 1px;
    text-transform: uppercase; color: var(--accent);
    border-bottom: 1px solid var(--border);
  }
  .grid { display: grid; gap: 12px; }
  .cols-3 { grid-template-columns: repeat(3, 1fr); }
  .cols-4 { grid-template-columns: repeat(4, 1fr); }
  .cols-2 { grid-template-columns: 1fr 1fr; }
  .panel {
    background: var(--panel); border: 1px solid var(--border);
    border-radius: 6px; padding: 14px;
  }
  .panel h3 {
    margin: 0 0 10px; font-size: 12px; color: var(--dim);
    letter-spacing: 0.5px; text-transform: uppercase; font-weight: 600;
  }
  .bignum { font-size: 32px; line-height: 1; font-weight: 600; }
  .bignum .unit { font-size: 14px; color: var(--dim); margin-left: 4px; font-weight: 400; }
  .sub { color: var(--dim); font-size: 11px; margin-top: 4px; }
  table { width: 100%; border-collapse: collapse; }
  th, td { text-align: left; padding: 4px 8px; }
  th { color: var(--dim); font-weight: 500; font-size: 11px; text-transform: uppercase; }
  tr + tr td { border-top: 1px solid var(--border); }
  td.num { text-align: right; font-variant-numeric: tabular-nums; }
  .tag { color: var(--dim); font-size: 11px; }
  .tent { color: var(--warn); font-size: 10px; margin-left: 6px; letter-spacing: 0.5px; }
  .hex { font-family: inherit; color: var(--dim); word-break: break-all; font-size: 12px; }
  .cells {
    display: grid; gap: 6px;
    grid-template-columns: repeat(5, 1fr);
  }
  .cell {
    background: var(--panel2); border: 1px solid var(--border);
    border-radius: 4px; padding: 6px 8px;
    display: grid; grid-template-columns: 28px 1fr; gap: 6px; align-items: center;
  }
  .cell.max { border-color: var(--max); }
  .cell.min { border-color: var(--min); }
  .cell .n { color: var(--dim); font-size: 11px; }
  .cell .mv { font-variant-numeric: tabular-nums; }
  .cell .bar {
    grid-column: 1 / -1; height: 4px; background: #222b38;
    border-radius: 2px; overflow: hidden;
  }
  .cell .bar > div {
    height: 100%; background: var(--accent);
  }
  .cell.max .bar > div { background: var(--max); }
  .cell.min .bar > div { background: var(--min); }
  .temps { display: grid; grid-template-columns: repeat(7, 1fr); gap: 6px; }
  .temps .t {
    background: var(--panel2); border: 1px solid var(--border);
    border-radius: 4px; padding: 8px; text-align: center;
  }
  .temps .t .n { color: var(--dim); font-size: 11px; }
  .temps .t .v { font-size: 18px; font-variant-numeric: tabular-nums; }
  .alarm-ok { color: var(--ok); font-weight: 600; }
  .alarm-bad { color: var(--err); font-weight: 600; }
  .alarm-list { display: grid; gap: 4px; margin-top: 8px; }
  .alarm-byte {
    padding: 4px 8px; background: rgba(248, 113, 113, 0.1);
    border-left: 3px solid var(--err); border-radius: 3px;
  }
  .badge {
    display: inline-block; padding: 2px 8px; border-radius: 10px;
    font-size: 11px; background: var(--panel2); border: 1px solid var(--border);
  }
  .badge.ok { color: var(--ok); border-color: rgba(74, 222, 128, 0.3); }
  .badge.warn { color: var(--warn); border-color: rgba(250, 204, 21, 0.3); }
  .badge.err { color: var(--err); border-color: rgba(248, 113, 113, 0.3); }
  details { margin-top: 8px; }
  summary { color: var(--dim); cursor: pointer; font-size: 11px; }
  summary:hover { color: var(--fg); }
</style>
</head>
<body>
<nav class="topbar">
  <span class="title">BMS Diagnostics for Solectrac Tractor</span>
  <a href="#overview">Overview</a>
  <a href="#limits">Limits</a>
  <a href="#hlss">Contactors</a>
  <a href="#bmu">BMU</a>
  <a href="#chargeport">Charge port</a>
  <a href="#identity">Identity</a>
  <span class="conn" id="conn">connecting…</span>
</nav>
<main>
  <section id="overview">
    <h2>Overview</h2>
    <div class="grid cols-4" id="ov-bignums"></div>
    <div class="grid cols-2" style="margin-top:12px;">
      <div class="panel">
        <h3>Counters</h3>
        <table id="ov-counters"></table>
      </div>
      <div class="panel">
        <h3>Charge session status (0x4000)</h3>
        <div id="ov-alarms"></div>
      </div>
    </div>
    <div class="panel" style="margin-top:12px;">
      <h3>Cells (mV)</h3>
      <div class="cells" id="ov-cells"></div>
      <div class="sub" id="ov-cells-summary"></div>
    </div>
    <div class="panel" style="margin-top:12px;">
      <h3>NTC temperatures (°C, raw − 50)</h3>
      <div class="temps" id="ov-temps"></div>
    </div>
    <div class="grid cols-2" style="margin-top:12px;">
      <div class="panel">
        <h3>Top-4 cells (0x2820 max / 0x2828 min)</h3>
        <table id="ov-peak-v"></table>
      </div>
      <div class="panel">
        <h3>Top-4 NTCs (0x2830 max / 0x2838 min)</h3>
        <table id="ov-peak-t"></table>
      </div>
    </div>
  </section>

  <section id="limits">
    <h2>Protection limits</h2>
    <div class="panel">
      <h3>Alarm thresholds (0x30xx) vs live values</h3>
      <table id="limits-table"></table>
      <div class="sub" style="margin-top:8px;">Margin is the distance from the live value to LVL 1; a badge marks the highest level currently crossed. Thresholds are read once at startup.</div>
    </div>
  </section>

  <section id="hlss">
    <h2>Contactors (Hlss state)</h2>
    <div class="panel">
      <h3>0x0900 state / 0x0901 feedback voltage / 0x0902 feedback current</h3>
      <table id="hlss-table"></table>
    </div>
    <div class="panel" style="margin-top:12px;">
      <h3>Open / close events since startup</h3>
      <table id="hlss-events"></table>
    </div>
  </section>

  <section id="bmu">
    <h2>BMU on-board rails</h2>
    <div class="grid cols-4">
      <div class="panel">
        <h3>BMU power (0x1600)</h3>
        <div id="bmu-power"></div>
      </div>
      <div class="panel">
        <h3>HV detection (0x0E00)</h3>
        <div id="bmu-hv"></div>
      </div>
      <div class="panel">
        <h3>Shunt (0x0E40) / Hall (0x0E70, 0x0E71)</h3>
        <div id="bmu-shunt"></div>
      </div>
      <div class="panel">
        <h3>On-board temps (0x1620)</h3>
        <div id="bmu-temps"></div>
      </div>
    </div>
  </section>

  <section id="chargeport">
    <h2>Charge port</h2>
    <div class="grid cols-2">
      <div class="panel">
        <h3>Port temps / volts (0x0EA0 / 0x0EA1)</h3>
        <div id="cp-port"></div>
      </div>
      <div class="panel">
        <h3>CC / CC2 / CP (0x0ED0–0x0ED2)</h3>
        <table id="cp-cc"></table>
      </div>
    </div>
    <div class="panel" style="margin-top:12px;">
      <h3>Charge capacity blocks (0x2803 / 0x2804) <span class="tent">TENTATIVE</span></h3>
      <table id="cp-cap"></table>
    </div>
  </section>

  <section id="identity">
    <h2>Identity &amp; Batt config</h2>
    <div class="grid cols-2">
      <div class="panel">
        <h3>Identity</h3>
        <table id="id-basic"></table>
      </div>
      <div class="panel">
        <h3>Batt config (0x0100)</h3>
        <table id="id-battconfig"></table>
      </div>
    </div>
    <div class="panel" style="margin-top:12px;">
      <h3>Unidentified identity block</h3>
      <table id="id-extra"></table>
    </div>
    <div class="panel" style="margin-top:12px;">
      <h3>Comms</h3>
      <table id="id-comms"></table>
    </div>
  </section>
</main>

<script>
"use strict";

const $ = (id) => document.getElementById(id);
const dash = '—';

function fmtNum(v, decimals = 1, unit = '') {
  if (v == null || isNaN(v)) return dash;
  const s = Number(v).toFixed(decimals);
  return unit ? `${s} ${unit}` : s;
}
function fmtInt(v) { return v == null ? dash : v.toString(); }
function fmtDur(s) {
  if (s == null) return dash;
  s = Math.floor(s);
  const d = Math.floor(s / 86400); s -= d * 86400;
  const h = Math.floor(s / 3600); s -= h * 3600;
  const m = Math.floor(s / 60); s -= m * 60;
  const pad = (n) => n.toString().padStart(2, '0');
  return d > 0 ? `${d}d ${pad(h)}:${pad(m)}:${pad(s)}` : `${pad(h)}:${pad(m)}:${pad(s)}`;
}
function hexSpaced(hex, max = 32) {
  if (!hex) return dash;
  const trimmed = hex.length > max * 2 ? hex.slice(0, max * 2) + '...' : hex;
  return trimmed.match(/.{1,2}/g).join(' ');
}
function parseHexBytes(hex) {
  const bytes = [];
  if (!hex) return bytes;
  for (let i = 0; i + 1 < hex.length; i += 2) {
    bytes.push(parseInt(hex.slice(i, i + 2), 16));
  }
  return bytes;
}
function byteHex(b) {
  return b == null ? dash : '0x' + b.toString(16).padStart(2, '0').toUpperCase();
}
function beU16(hex, off) {
  if (!hex || hex.length < (off + 2) * 2) return null;
  return parseInt(hex.slice(off * 2, off * 2 + 4), 16);
}
function bigNum(label, value, unit, sub) {
  return `<div class="panel">
    <h3>${label}</h3>
    <div class="bignum">${value}<span class="unit">${unit || ''}</span></div>
    ${sub ? `<div class="sub">${sub}</div>` : ''}
  </div>`;
}
// For strings that come off the wire, a capture or the command line.
function esc(v) {
  return String(v).replace(/[&<>]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;' }[c]));
}
function row(label, value) {
  return `<tr><td class="tag">${label}</td><td class="num">${value}</td></tr>`;
}

// ---- Render functions ---------------------------------------------------

function renderOverview(s) {
  const p = s.pack;
  // Sign convention: 0x2800 reports positive = charging into pack.
  // Power: pack_v × pack_a, signed (positive while charging).
  const powerW = (p.pack_v != null && p.pack_a != null)
    ? p.pack_v * p.pack_a : null;
  const stateLabel = p.flow
    ? `<span class="badge ${p.flow === 'charging' ? 'ok'
          : p.flow === 'discharging' ? 'warn' : ''}">${p.flow}</span>`
    : dash;
  $('ov-bignums').innerHTML = [
    bigNum('SOC', fmtNum(p.soc_pct, 1), '%', stateLabel),
    bigNum('SOH', fmtNum(p.soh_pct, 1), '%'),
    bigNum('Pack voltage', fmtNum(p.pack_v, 1), 'V'),
    bigNum('Pack current', fmtNum(p.pack_a, 1), 'A',
           powerW != null ? `${(powerW >= 0 ? '+' : '')}${powerW.toFixed(0)} W` : ''),
  ].join('');

  $('ov-counters').innerHTML = [
    row('Cells', fmtInt(p.cell_count)),
    row('State code', p.state_code == null ? dash : `${p.state_code} (raw, meaning unknown)`),
    row('Remaining (rated capacity × SOC)', fmtNum(p.remaining_ah, 1, 'Ah')),
    row('Charged (session)', fmtNum(p.charge_ah_session, 1, 'Ah')),
    row('Discharged (session)', fmtNum(p.discharge_ah_session, 1, 'Ah')),
    row('Charged (lifetime)', fmtNum(p.charge_ah, 0, 'Ah')),
    row('Discharged (lifetime)', fmtNum(p.discharge_ah, 0, 'Ah')),
    row('Session uptime', fmtDur(p.session_uptime_s)),
    row('Charge time (session)', fmtDur(p.charge_time_s_session)),
    row('Discharge time (session)', fmtDur(p.discharge_time_s_session)),
    row('Charge time (Σ)', fmtDur(p.charge_time_s)),
    row('Discharge time (Σ)', fmtDur(p.discharge_time_s)),
    row('Cycle count', fmtInt(p.cycle_count)),
    row('BMS clock', p.rtc || dash),
    row('BMS clock − host clock', p.rtc_offset_s == null ? dash
        : (p.rtc_offset_s < 0 ? '−' : '+') + fmtDur(Math.abs(p.rtc_offset_s))),
    row('Heartbeat', p.heartbeat == null ? dash : '0x' + p.heartbeat.toString(16).padStart(2, '0').toUpperCase()),
  ].join('');

  renderCells(s.cells.cell_mv);
  renderTemps(s.cells.temp_c);
  renderPeakV(s.cells);
  renderPeakT(s.cells);
  renderAlarms(s.alarms_raw);
}

function renderCells(cells) {
  if (!cells || !cells.length) {
    $('ov-cells').innerHTML = `<div class="sub">${dash}</div>`;
    $('ov-cells-summary').textContent = '';
    return;
  }
  // null = no reading (0xFFFF on the wire); kept out of min / max / avg.
  const valid = cells.filter(mv => mv != null);
  const vmin = Math.min(...valid);
  const vmax = Math.max(...valid);
  const span = Math.max(1, vmax - vmin);
  const html = cells.map((mv, i) => {
    const cls = mv == null ? '' : mv === vmax && vmax !== vmin ? 'max'
              : mv === vmin && vmax !== vmin ? 'min' : '';
    const pct = mv == null ? 0 : ((mv - vmin) / span) * 100;
    return `<div class="cell ${cls}">
      <span class="n">#${(i + 1).toString().padStart(2, '0')}</span>
      <span class="mv">${mv == null ? 'Invalid' : mv + ' mV'}</span>
      <div class="bar"><div style="width:${pct.toFixed(1)}%"></div></div>
    </div>`;
  }).join('');
  $('ov-cells').innerHTML = html;
  if (!valid.length) { $('ov-cells-summary').textContent = ''; return; }
  const avg = (valid.reduce((a, b) => a + b, 0) / valid.length).toFixed(1);
  $('ov-cells-summary').textContent =
    `min ${vmin}  max ${vmax}  Δ ${vmax - vmin} mV  avg ${avg} mV` +
    (valid.length < cells.length ? `  (${cells.length - valid.length} invalid)` : '');
}

function renderTemps(temps) {
  if (!temps || !temps.length) {
    $('ov-temps').innerHTML = `<div class="sub">${dash}</div>`;
    return;
  }
  $('ov-temps').innerHTML = temps.map((t, i) =>
    `<div class="t"><div class="n">NTC ${i + 1}</div><div class="v">${t == null ? 'Invalid' : t + '°'}</div></div>`
  ).join('');
}

function peakRow(label, entries, unit) {
  if (!entries || !entries.length) {
    return `<tr><td class="tag">${label}</td><td colspan="4">${dash}</td></tr>`;
  }
  const cells = entries.slice(0, 4).map(([v, sub, idx]) =>
    `<td class="num">${v}${unit} <span class="tag">s${sub + 1}/#${idx + 1}</span></td>`
  );
  while (cells.length < 4) cells.push('<td class="num">—</td>');
  return `<tr><td class="tag">${label}</td>${cells.join('')}</tr>`;
}

function renderPeakV(c) {
  const head = `<thead><tr><th></th><th>#1</th><th>#2</th><th>#3</th><th>#4</th></tr></thead>`;
  $('ov-peak-v').innerHTML = head + '<tbody>' +
    peakRow('max V', c.max_cells, 'mV') +
    peakRow('min V', c.min_cells, 'mV') + '</tbody>';
}
function renderPeakT(c) {
  const head = `<thead><tr><th></th><th>#1</th><th>#2</th><th>#3</th><th>#4</th></tr></thead>`;
  $('ov-peak-t').innerHTML = head + '<tbody>' +
    peakRow('max T', c.max_temps, '°') +
    peakRow('min T', c.min_temps, '°') + '</tbody>';
}

function renderAlarms(hex) {
  const root = $('ov-alarms');
  if (!hex) { root.innerHTML = `<div class="sub">${dash}</div>`; return; }
  const bytes = parseHexBytes(hex);
  if (!bytes.length) { root.innerHTML = `<div class="sub">${dash}</div>`; return; }

  // Layout per bms/README.md "0x4000": bytes 5..8 mirror FF50E5 data[0..3].
  const vRaw = beU16(hex, 5);
  const iRaw = beU16(hex, 7);
  const elapsed = beU16(hex, 9);
  const remaining = beU16(hex, 11);
  const statusBlock = bytes.slice(0, 5).map(byteHex).join(' ');
  const tailSentinel = bytes.length >= 31 && bytes.slice(26, 31).every(b => b === 0xFF);

  root.innerHTML = `<table>
    ${row('Bytes 0..4 status', `<span class="hex">${statusBlock || dash}</span>`)}
    ${row('Charger output voltage (bytes 5..6)', vRaw == null ? dash : fmtNum(vRaw / 10, 1, 'V'))}
    ${row('Charger output current (bytes 7..8)', iRaw == null ? dash : fmtNum(iRaw / 10, 1, 'A'))}
    ${row('Charging elapsed (bytes 9..10)', fmtDur(elapsed))}
    ${row('Remaining (bytes 11..12)', remaining === 0xFFFF ? dash : fmtDur(remaining))}
    ${row('Tail 26..30', tailSentinel ? '<span class="badge ok">0xFF sentinels</span>' : '<span class="badge warn">not all 0xFF</span>')}
  </table>
  <div class="sub" style="margin-top:8px;">0x4000 is charge-session status: bytes 0..4 are status flags (byte 0 = 02 whenever a charger is present; it is not an alarm count), bytes 5..8 mirror FF50E5 data[0..3] (charger output V/A, BE u16 × 0.1), bytes 9..12 are charging elapsed / remaining seconds. F108F3 (broadcast bus) carries the per-fault bitmap, not 0x4000.</div>
  <div class="hex" style="margin-top:8px;">${hexSpaced(hex)}</div>`;
}

function renderLimits(rows) {
  if (!rows || !rows.length) {
    $('limits-table').innerHTML = `<tbody><tr><td class="sub">${dash}</td></tr></tbody>`;
    return;
  }
  const body = rows.map(r => {
    const f = v => v == null ? dash : `${Number(v).toFixed(r.decimals)} ${r.unit}`;
    const lv = r.levels.slice(0, 3).map(l => `<td class="num">${l ? (r.over ? '≥ ' : '≤ ') + f(l.thr) : dash}</td>`).join('');
    const badge = r.hit ? ` <span class="badge err">LVL ${r.hit}</span>` : '';
    return `<tr><td class="tag">${r.name}</td><td class="num">${f(r.live)}</td>${lv}
      <td class="num">${f(r.margin)}${badge}</td></tr>`;
  }).join('');
  $('limits-table').innerHTML = `<thead><tr><th>Fault</th><th>Live</th><th>LVL 1</th><th>LVL 2</th><th>LVL 3</th><th>Margin</th></tr></thead><tbody>${body}</tbody>`;
}

function renderHlssEvents(events) {
  if (!events || !events.length) {
    $('hlss-events').innerHTML = `<tbody><tr><td class="sub">none yet</td></tr></tbody>`;
    return;
  }
  const body = events.slice().reverse().map(e => `<tr><td class="tag">${e.ts}</td><td>${e.name}</td>
    <td>${e.closed ? '<span class="badge ok">Close</span>' : '<span class="badge warn">Open</span>'}</td>
    <td class="num">${e.pack_a == null ? dash : e.pack_a.toFixed(1) + ' A'}</td></tr>`).join('');
  $('hlss-events').innerHTML = `<thead><tr><th>Host time</th><th>Switch</th><th>Went</th><th>Pack current</th></tr></thead><tbody>${body}</tbody>`;
}

function renderHlss(rows) {
  // 0x0900 / 0x0901 / 0x0902 decoded server-side into one row per fitted slot.
  if (!rows || !rows.length) {
    $('hlss-table').innerHTML = `<tbody><tr><td class="sub">${dash}</td></tr></tbody>`;
    return;
  }
  const body = rows.map(r => `<tr><td class="tag">${r.name}</td>
    <td>${r.closed ? '<span class="badge ok">Close</span>' : '<span class="badge">Open</span>'}</td>
    <td class="num">${r.feedback_v == null ? dash : r.feedback_v.toFixed(3) + ' V'}</td>
    <td class="num">${r.feedback_raw == null ? dash : r.feedback_raw}</td></tr>`).join('');
  $('hlss-table').innerHTML = `<thead><tr><th>Switch</th><th>State</th><th>Feedback voltage</th><th>Feedback current (raw)</th></tr></thead><tbody>${body}</tbody>`;
}

function renderBmu(b) {
  // 0x1600 BMU rail
  if (b.rail_v != null) {
    $('bmu-power').innerHTML = `<div class="bignum">${b.rail_v.toFixed(3)}<span class="unit">V</span></div>
      <div class="sub">raw u16 [0:2] ÷ 1000 — expected ~12.75 V per BMS.md</div>
      <div class="hex" style="margin-top:8px;">${hexSpaced(b.power)}</div>`;
  } else {
    $('bmu-power').innerHTML = `<div class="sub">${dash}</div>`;
  }
  // 0x0E00 HV detection: B+, HV1..HV5 (null = Invalid)
  const hv = b.hv_v || [];
  if (hv.length) {
    const names = ['B+', 'HV1 (Main+)', 'HV2', 'HV3', 'HV4', 'HV5'];
    $('bmu-hv').innerHTML = `<table>${hv.map((v, i) => row(names[i] || `#${i}`, v == null ? 'Invalid' : v.toFixed(1) + ' V')).join('')}</table>
      <div class="hex" style="margin-top:8px;">${hexSpaced(b.hv_detect)}</div>`;
  } else {
    $('bmu-hv').innerHTML = `<div class="sub">${dash}</div>`;
  }
  // 0x0E40 shunt state + 0x0E70 / 0x0E71 Hall state
  if (b.shunt_current_a != null) {
    const amps = v => (v >= 0 ? '+' : '') + v.toFixed(1) + ' A';
    const hallRows = Object.keys(b.hall || {}).sort().map(k => {
      const h = b.hall[k];
      return row(k, `${amps(h.current_a)}, zeroing ${h.zero_range_a.toFixed(1)} A`);
    }).join('');
    $('bmu-shunt').innerHTML = `<table>
        ${row('Shunt current', amps(b.shunt_current_a))}
        ${row('Zero-current calib', amps(b.shunt_zero_calib_a))}
        ${row('Zeroing range', b.shunt_zero_range_a.toFixed(1) + ' A')}
        ${hallRows}
      </table>
      <div class="sub">0x2800 pack current = shunt current + zero calib.</div>
      <div class="hex" style="margin-top:8px;">${hexSpaced(b.shunt_state)}</div>`;
  } else {
    $('bmu-shunt').innerHTML = `<div class="sub">${dash}</div>`;
  }
  // 0x1620 on-board temps, decoded server-side (c null = sensor not fitted)
  const temps = b.temps_c || [];
  if (temps.length) {
    $('bmu-temps').innerHTML = `<table>${temps.map(t => row(t.name, t.c == null ? 'not fitted' : `${t.c}°C`)).join('')}</table>
      <div class="hex" style="margin-top:8px;">${hexSpaced(b.temps)}</div>`;
  } else {
    $('bmu-temps').innerHTML = `<div class="sub">${dash}</div>`;
  }
}

function renderChargePort(c) {
  // 0x0EA0: 5 port temps (raw − 50, FF = Invalid); 0x0EA1: 5 × BE u16 volts
  // (FFFF = Invalid, scale unknown — never seen valid on this pack).
  const names = ['SCH_T1', 'SCH_T2', 'SCH_T3', 'FCH_T1', 'FCH_T2'];
  const t = parseHexBytes(c.port_temps), v = c.port_volts || '';
  if (!t.length) {
    $('cp-port').innerHTML = `<div class="sub">${dash}</div>`;
  } else {
    $('cp-port').innerHTML = `<table>${names.map((n, i) => {
      const temp = t[i] == null || t[i] === 0xFF ? 'Invalid' : `${t[i] - 50}°C`;
      const raw = v.length >= i * 4 + 4 ? beU16(v, i * 2) : null;
      const volt = raw == null || raw === 0xFFFF ? 'Invalid' : `raw ${raw}`;
      return row(n, `${temp} / ${volt}`);
    }).join('')}</table>`;
  }

  // 0x0ED0 / 0x0ED1: BE u16 resistance (FFFF = Invalid) + BE u16 voltage mV.
  // 0x0ED2: CP frequency + duty (both 0 on this pack; scales unverified).
  const ow = c.open_wire || {};
  const cc = (did, label) => {
    const raw = ow[did];
    if (!raw || raw.length < 8) return row(label, dash);
    const r = beU16(raw, 0);
    return row(label, `${r === 0xFFFF ? 'Invalid' : r} Ω / ${(beU16(raw, 2) / 1000).toFixed(3)} V`);
  };
  const cp = ow['0x0ED2'];
  $('cp-cc').innerHTML = `<tbody>
    ${cc('0x0ED0', 'CC resistance / voltage')}
    ${cc('0x0ED1', 'CC2 resistance / voltage')}
    ${row('CP PWM freq / duty (raw)', cp && cp.length >= 8 ? `${beU16(cp, 0)} / ${beU16(cp, 2)}` : dash)}
    ${row('0x0ED5 (unknown)', `<span class="hex">${hexSpaced(ow['0x0ED5'] || '')}</span>`)}
  </tbody>`;

  // 0x2803 / 0x2804 feed the Charge info tab's "Real cap remain" / "Chg cap"
  // / "Time to charge" cells; all 0xFF (Invalid) when not charging.
  $('cp-cap').innerHTML = `<tbody>
    ${row('0x2803', `<span class="hex">${hexSpaced(c.cell_extremum)}</span>`)}
    ${row('0x2804', `<span class="hex">${hexSpaced(c.cell_index)}</span>`)}
  </tbody>`;
}

function renderIdentity(id) {
  const cellMap = id.cell_index_map || [];
  const probeMap = id.probe_channel_map || [];
  $('id-basic').innerHTML = `<tbody>
    ${row('Firmware (0xF195)', esc(id.fw_version || dash))}
    ${row('Hardware (0xA50F)', esc(id.hw_string || dash))}
    ${row('Vendor / product (0xA501 / 0xA502)', esc(`${id.vendor || dash} / ${id.product || dash}`))}
    ${row('FWID (0xA505)', esc(id.fwid || dash))}
    ${row('BurnId (0xA506)', esc(id.burn_id || dash))}
    ${row('HWID (0xA50D)', esc(id.hwid || dash))}
    ${row('SCID (0xA507)', esc(id.scid || dash))}
    ${row('Discovery (0xA500)', id.discovery == null ? dash : '0x' + id.discovery.toString(16).padStart(2, '0').toUpperCase())}
    ${row('Cell map (0x0202)', cellMap.length ? cellMap.join(' ') : dash)}
    ${row('Probe map (0x0205)', probeMap.length ? probeMap.join(' ') : dash)}
  </tbody>`;

  // Batt config decoded
  const bc = id.batt_config;
  if (!bc || bc.length < 42) {
    $('id-battconfig').innerHTML = `<tbody><tr><td class="sub">${dash}</td></tr></tbody>`;
  } else {
    const chemRaw = parseInt(bc.slice(0, 2), 16);
    const chem = chemRaw === 6 ? 'NiCoMn (0x06)' : '0x' + bc.slice(0, 2).toUpperCase();
    const cap = (beU16(bc, 1) / 10).toFixed(1) + ' Ah';
    const curr = (beU16(bc, 3) / 10).toFixed(1) + ' A';
    const volt = (beU16(bc, 5) / 10).toFixed(1) + ' V';
    const f7 = (beU16(bc, 7) / 10).toFixed(1) + ' A';
    const f9 = (beU16(bc, 9) / 10).toFixed(1) + ' A';
    const series = beU16(bc, 11);
    const par = beU16(bc, 13);
    const ntc = beU16(bc, 15);
    const isoc = (beU16(bc, 17) / 10).toFixed(1) + ' %';
    const f19 = (beU16(bc, 19) / 10).toFixed(1);
    $('id-battconfig').innerHTML = `<tbody>
      ${row('Batt. type', chem)}
      ${row('Rated capacity', cap)}
      ${row('Rated current', curr)}
      ${row('Rated voltage', volt)}
      ${row('Rated DC current', f7)}
      ${row('Rated AC current', f9)}
      ${row('Series count', series)}
      ${row('"parallel" (iBMS label; pack is 20S1P)', par)}
      ${row('NTC count', ntc)}
      ${row('Initial SOC', isoc)}
      ${row('Field@19 <span class="tent">UNKNOWN</span>', f19)}
    </tbody>`;
  }

  // Extra identity raw blocks
  $('id-extra').innerHTML = `<thead><tr><th>DID</th><th>Length</th><th>Raw</th></tr></thead>
    <tbody>
      <tr><td class="tag">0xA503</td><td class="num">${(id.ident_503 || '').length / 2} B</td><td class="hex">${hexSpaced(id.ident_503 || '')}</td></tr>
    </tbody>`;
}

function renderComms(c) {
  $('id-comms').innerHTML = `<tbody>
    ${row('Transport', esc(c.transport || dash))}
    ${row('Polls OK', c.polls_ok)}
    ${row('Polls error', c.polls_err)}
    ${row('Avg poll time', fmtNum(c.avg_poll_ms, 0, 'ms'))}
    ${row('Data age', c.age_s == null ? dash : fmtNum(c.age_s, 1, 's'))}
    ${row('Last error', c.last_error ? esc(c.last_error) : '<span class="badge ok">none</span>')}
  </tbody>`;
}

// ---- Polling ------------------------------------------------------------

async function refresh() {
  try {
    const r = await fetch('/state', { cache: 'no-store' });
    if (!r.ok) throw new Error(`HTTP ${r.status}`);
    const s = await r.json();
    renderOverview(s);
    renderLimits(s.limits);
    renderHlss(s.hlss);
    renderHlssEvents(s.hlss_events);
    renderBmu(s.bmu);
    renderChargePort(s.charge_port);
    renderIdentity(s.identity);
    renderComms(s.comms);
    // A good fetch only proves this script is up. The BMS is live only if
    // a poll cycle finished recently.
    const c = s.comms;
    const stale = c.age_s == null || c.age_s > Math.max(5, 3 * c.period_s);
    $('conn').textContent = !stale ? `connected · ${c.transport}`
      : (c.age_s == null ? 'no BMS data yet' : `no BMS data for ${fmtDur(c.age_s)}`)
        + (c.last_error ? ` · ${c.last_error}` : '');
    $('conn').className = stale ? 'conn err' : 'conn ok';
  } catch (e) {
    $('conn').textContent = `error: ${e.message}`;
    $('conn').className = 'conn err';
  }
}

setInterval(refresh, 1000);
refresh();
</script>
</body>
</html>
"""


class StateServer(ThreadingHTTPServer):
    """ThreadingHTTPServer with shared BmsState + lock attached."""

    def __init__(self, addr, handler, state: BmsState, lock: threading.Lock):
        super().__init__(addr, handler)
        self.state = state
        self.lock = lock


class StateHandler(BaseHTTPRequestHandler):
    server: StateServer  # type hint for IDEs

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        if path in ("/", "/index.html"):
            self._serve_bytes(HTML_PAGE.encode("utf-8"), "text/html; charset=utf-8")
        elif path == "/state":
            with self.server.lock:
                body = json.dumps(self.server.state.to_dict()).encode("utf-8")
            self._serve_bytes(body, "application/json", no_cache=True)
        else:
            self.send_error(404, f"not found: {path}")

    def _serve_bytes(self, body: bytes, content_type: str, no_cache: bool = False):
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        if no_cache:
            self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def log_message(self, format, *args):
        # Suppress the default per-request access log — too noisy for a 1 Hz poller.
        pass


def main():
    p = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    # CAN backend
    p.add_argument("--interface", default="socketcand",
                   help="python-can interface (e.g. socketcand, canalystii, "
                        "slcan; default: socketcand)")
    p.add_argument("--channel", default="can0",
                   help="bus channel: socketcand channel name, canalystii "
                        "channel index, or slcan serial device (default: can0)")
    p.add_argument("--host", default="tractor.local",
                   help="remote host for network interfaces, e.g. socketcand "
                        "(default: tractor.local)")
    p.add_argument("--socketcand-port", type=int, default=28600,
                   help="socketcand port (default: 28600); HTTP server port "
                        "is --port")
    p.add_argument("--rate", type=float, default=1.0,
                   help="polling rate in Hz (default: 1.0)")
    # Output recording
    p.add_argument("--output", metavar="FILE",
                   help="record all CAN frames (live bus traffic + our UDS "
                        "requests) to an ASC file while running. Live "
                        "transports only — incompatible with --replay.")
    p.add_argument("--jsonl", metavar="FILE",
                   help="append one JSON snapshot (same shape as /state, plus "
                        "a wall-clock 'ts') per poll cycle to FILE. Works "
                        "with live buses and --replay. Diff two tractors "
                        "with: diff <(jq -S . a.jsonl) <(jq -S . b.jsonl)")
    p.add_argument("--probe", action="store_true",
                   help="also read every documented-but-unpolled DID once at "
                        "startup (calibration tables, unmapped ranges) "
                        "and expose the raw hex under 'probe' in /state and "
                        "--jsonl. Takes up to a few minutes on a live bus.")
    # Replay
    p.add_argument("--replay", metavar="FILE",
                   help="replay UDS responses from a captured CAN log "
                        "(.asc, .blf, .log, .trc, ...) instead of opening a bus")
    p.add_argument("--replay-speed", type=float, default=1.0,
                   help="replay time scale (default: 1.0 = real time)")
    p.add_argument("--loop", action="store_true",
                   help="restart replay from the beginning at EOF "
                        "(default: stop at end of capture)")
    # HTTP server
    p.add_argument("--bind", default="127.0.0.1",
                   help="HTTP bind address (default: 127.0.0.1)")
    p.add_argument("--port", type=int, default=8000,
                   help="HTTP port (default: 8000)")
    p.add_argument("--open", action="store_true",
                   help="open the dashboard URL in your browser after startup")
    args = p.parse_args()

    transport = open_transport(args)
    state = BmsState()
    state.transport_desc = transport.describe()
    state.replay = bool(args.replay)
    lock = threading.Lock()
    stop_event = threading.Event()

    period = state.poll_period_s = 1.0 / args.rate
    jsonl = open(args.jsonl, "a") if args.jsonl else None
    poller = threading.Thread(
        target=poller_thread,
        args=(transport, state, lock, period, stop_event, jsonl, args.probe),
        name="bms-poller",
        daemon=True,
    )
    poller.start()

    server = StateServer((args.bind, args.port), StateHandler, state, lock)
    url = f"http://{args.bind}:{args.port}/"
    print(f"Serving BMS dashboard at {url}", file=sys.stderr)
    print(f"Transport: {state.transport_desc}", file=sys.stderr)
    print("Ctrl-C to stop.", file=sys.stderr)
    if args.open:
        try:
            webbrowser.open(url)
        except Exception:
            pass

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down...", file=sys.stderr)
    finally:
        stop_event.set()
        server.server_close()
        poller.join(timeout=2.0)
        transport.close()
        if jsonl:
            jsonl.close()


if __name__ == "__main__":
    main()
