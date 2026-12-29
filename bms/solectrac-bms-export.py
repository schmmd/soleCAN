#!/usr/bin/env python3
"""
Export the UDAN BMS history log to an XLSX workbook, like the iBMS PC
utility's History -> Export.

The BMS logs a record stream to its SPI NAND (2048-byte pages + 64-byte
spare, 64 pages per block). The iBMS tool reads it back over the UDS
diagnostic port (0x740 / 0x748) with RequestUpload (0x35) / TransferData
(0x36); this script replays that sequence and decodes the records into the
same ten sheets. Protocol and record layouts are documented in
bms/README.md ("History export"); everything here was derived from one
capture of the iBMS tool plus its XLSX, so enum values that capture never
showed are written as raw numbers rather than guessed names.

    # last 24 h over a python-can interface
    python3 bms/solectrac-bms-export.py --interface slcan \
        --channel /dev/cu.usbmodemXXXX --days 1 -o export.xlsx

    # decode the pages contained in a capture of an export (no bus needed)
    python3 bms/solectrac-bms-export.py --replay ibms-history.asc -o export.xlsx

NOTE: a live export WRITES to the bus and RESETS the BMS twice, exactly as
the iBMS tool does: ECUReset 0x61 before reading (the tool's history-read
entry; the BMS keeps answering DIDs afterwards) and ECUReset 0x01 when done.
Don't run it while driving or charging.
"""

import argparse
import datetime
import importlib.util
import os
import pathlib
import sys
import time
import zipfile
from xml.sax.saxutils import escape

import can

# Reuse the diagnostics tool's ISO-TP transport (hyphenated filename, so no
# plain import).
_spec = importlib.util.spec_from_file_location(
    "bms_diag", pathlib.Path(__file__).with_name("solectrac-bms-diagnostics.py"))
diag = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(diag)

NAND_BASE = 0x08000000      # UDS address of NAND page 0
PAGE_STRIDE = 2112          # 2048 data + 64 spare
PAGE_DATA = 2048
PAGES_PER_BLOCK = 64
NUM_BLOCKS = 1024           # W25N01G: 1 Gbit
EPOCH = datetime.datetime(2000, 1, 1)   # record timestamps: s since, BMS local time


def page_addr(page):
    return NAND_BASE + page * PAGE_STRIDE


# ---------------------------------------------------------------------------
# SecurityAccess L1 seed -> key (reversed from iBMSUpper.exe, see README).
# ---------------------------------------------------------------------------

def _crc16(data, crc):
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021 if crc & 0x8000 else crc << 1) & 0xFFFF
    return crc


def calc_key(seed):
    s0, s1, s2, s3 = seed
    a = _crc16(bytes([(s0 & 0x0F) | (s3 & 0xF0), (s1 & 0x0F) | (s2 & 0xF0),
                      (s1 & 0xF0) | (s2 & 0x0F), (s0 & 0xF0) | (s3 & 0x0F)]), 0x13F8)
    b = _crc16(bytes([(s0 & 0x3C) | (s3 & 0xC3), (s1 & 0x3C) | (s2 & 0xC3),
                      (s2 & 0x3C) | (s1 & 0xC3), (s3 & 0x3C) | (s0 & 0xC3)]), 0x76ED)
    return bytes([a & 0xFF, b & 0xFF, a >> 8, b >> 8])


# ---------------------------------------------------------------------------
# UDS
# ---------------------------------------------------------------------------

class Nrc(Exception):
    def __init__(self, req, code):
        super().__init__(f"NRC 0x{code:02X} to {req.hex(' ')}")
        self.code = code


def uds(tp, req):
    tp.send(req)
    while True:
        r = tp.recv()
        if r[:1] == b"\x7f":
            if r[2] == 0x78:        # response pending
                continue
            raise Nrc(req, r[2])
        if r[0] != req[0] | 0x40:
            raise diag.IsoTpError(f"unexpected reply {r[:8].hex(' ')} to {req.hex(' ')}")
        return r


def upload(tp, addr, n):
    """RequestUpload + TransferData: read n bytes at addr."""
    uds(tp, b"\x35\x00\x24" + addr.to_bytes(4, "big") + n.to_bytes(2, "big"))
    data, seq = b"", 1
    while len(data) < n:
        r = uds(tp, bytes([0x36, seq]))
        if r[1] != seq or len(r) <= 2:
            raise diag.IsoTpError(f"bad TransferData block {seq}")
        data += r[2:]
        seq = (seq + 1) & 0xFF
    return data[:n]


def upload_retry(tp, addr, n, tries=4):
    """upload() with retries: the BMS abandons a reply if our flow-control
    frame is late, so an occasional timeout is normal on a busy host."""
    for attempt in range(tries):
        try:
            return upload(tp, addr, n)
        except diag.IsoTpError as e:
            err = e
            while tp.bus.recv(timeout=0.1) is not None:     # drain stragglers
                pass
    print(f"  giving up on 0x{addr:08X}: {err}", file=sys.stderr)
    return None


def unlock(tp):
    uds(tp, b"\x10\x03")
    for _ in range(20):
        try:
            seed = uds(tp, b"\x27\x01")[2:6]
            break
        except Nrc as e:
            if e.code != 0x37:      # requiredTimeDelayNotExpired after a reset
                raise
            time.sleep(1)
    else:
        raise SystemExit("SecurityAccess: seed still refused after 20 s")
    if any(seed):                   # all-zero seed = already unlocked
        uds(tp, b"\x27\x02" + calc_key(seed))


def ring_order(heads):
    """heads: {block: header timestamp}. Returns [(ts, block)] oldest first.

    The log is a ring written in physical block order, so the oldest block
    is the one just after the biggest backwards step in time. Sorting by
    timestamp instead would misplace blocks whenever the BMS clock was set
    back. Headers dated in the future are not history blocks (block 0 reads
    as year 2135) and are dropped.
    """
    limit = (datetime.datetime.now() + datetime.timedelta(days=2) - EPOCH).total_seconds()
    ring = [(ts, b) for b, ts in sorted(heads.items()) if ts < limit]
    if not ring:
        return []
    start = max(range(len(ring)), key=lambda i: ring[i - 1][0] - ring[i][0])
    return ring[start:] + ring[:start]


def reset_to_normal(tp):
    print("resetting BMS back to normal (11 01)", file=sys.stderr)
    try:
        uds(tp, b"\x11\x01")
    except Exception as e:
        print(f"  reset failed: {e} -- power-cycle the BMS", file=sys.stderr)


def read_live(args, since, until):
    """Returns {page: 2048 bytes} for the blocks overlapping [since, until]."""
    bus = can.Bus(interface=args.interface, channel=args.channel, bitrate=diag.BITRATE)
    tp = diag.IsoTp(bus, diag.REQ_ID, diag.RESP_ID)
    pages = {}
    try:
        print("resetting BMS into history-read mode (11 61)", file=sys.stderr)
        try:
            uds(tp, b"\x11\x61")
        except Nrc:
            raise           # refused: the BMS never left normal mode
        except Exception:
            # No usable reply, but the BMS may have acted on the request
            # all the same, so put it back before giving up.
            reset_to_normal(tp)
            raise
        try:
            time.sleep(3)
            unlock(tp)
            # Every block starts with a 4-byte timestamp; index them all.
            heads = {}
            for b in range(NUM_BLOCKS):
                try:
                    h = upload_retry(tp, page_addr(b * PAGES_PER_BLOCK), 4)
                except Nrc:
                    continue        # outside the history region
                if h and h != b"\xff" * 4:
                    heads[b] = int.from_bytes(h, "big")
            heads = ring_order(heads)
            if not heads:
                raise SystemExit("no history blocks found")
            print(f"{len(heads)} blocks hold data, "
                  f"{ts_dt(heads[0][0])} .. {ts_dt(heads[-1][0])}", file=sys.stderr)
            # A block holds records from its header time up to the next block's.
            want = [b for i, (ts, b) in enumerate(heads)
                    if ts_dt(ts) <= until
                    and (i + 1 == len(heads) or ts_dt(heads[i + 1][0]) >= since)]
            # The BMS has been reset by now, so whatever stops the read
            # early, keep the pages already in hand and export those.
            try:
                for n, b in enumerate(want):
                    for p in range(b * PAGES_PER_BLOCK, (b + 1) * PAGES_PER_BLOCK):
                        try:
                            d = upload_retry(tp, page_addr(p), PAGE_DATA)
                        except Nrc as e:
                            print(f"\n  skipping page {p}: {e}", file=sys.stderr)
                            continue
                        if d:
                            pages[p] = d
                        print(f"\rblock {n + 1}/{len(want)} page {p}", end="", file=sys.stderr)
            except (KeyboardInterrupt, can.CanError, OSError) as e:
                print(f"\nstopped early ({e!r}); exporting the {len(pages)} pages read so far",
                      file=sys.stderr)
            print(file=sys.stderr)
            order = [b for _, b in heads]
            return pages, order
        finally:
            reset_to_normal(tp)
    finally:
        bus.shutdown()


def read_replay(path):
    """Pull the uploaded pages out of a capture of an export session."""
    frames = {diag.REQ_ID: [], diag.RESP_ID: []}
    for m in can.LogReader(path):
        if not m.is_extended_id and m.arbitration_id in frames:
            frames[m.arbitration_id].append((m.timestamp, bytes(m.data)))
    msgs = sorted([(t, 0, p) for t, p in diag.iso_tp_assemble(frames[diag.REQ_ID])] +
                  [(t, 1, p) for t, p in diag.iso_tp_assemble(frames[diag.RESP_ID])])
    pages, cur, heads = {}, None, {}
    for _, is_resp, p in msgs:
        if not is_resp:
            if p[:1] == b"\x35" and len(p) == 9:
                cur = [int.from_bytes(p[3:7], "big"), int.from_bytes(p[7:9], "big"), b""]
        elif cur and p[:1] == b"\x76":
            cur[2] += p[2:]
            off, n = cur[0] - NAND_BASE, cur[1]
            if len(cur[2]) >= n and off % PAGE_STRIDE == 0:
                page = off // PAGE_STRIDE
                if n == PAGE_DATA:
                    pages[page] = cur[2][:n]
                elif n == 4 and page % PAGES_PER_BLOCK == 0 and cur[2][:4] != b"\xff" * 4:
                    heads[page // PAGES_PER_BLOCK] = int.from_bytes(cur[2][:4], "big")
    return pages, [b for _, b in ring_order(heads)]


# ---------------------------------------------------------------------------
# Record stream
# ---------------------------------------------------------------------------

def ts_dt(ts):
    return EPOCH + datetime.timedelta(seconds=ts)


def records(pages, block_order):
    """Yield (datetime, type, payload) from the page image.

    Stream framing: FE FE, u16 length, u32 timestamp, u16 type, payload.
    Two things are spliced into it on flash: the last byte of every 512 is
    an 0xFF filler, and each block starts with a 4-byte timestamp header.
    """
    blocks = [b for b in block_order if any(p // PAGES_PER_BLOCK == b for p in pages)]
    blocks += sorted({p // PAGES_PER_BLOCK for p in pages} - set(blocks))
    d = bytearray()
    for b in blocks:
        for p in range(b * PAGES_PER_BLOCK, (b + 1) * PAGES_PER_BLOCK):
            if p not in pages:
                d += b"\xff" * 16       # break the stream so the scanner resyncs
                continue
            raw = b"".join(pages[p][o:o + 511] for o in range(0, PAGE_DATA, 512))
            d += raw[4:] if p % PAGES_PER_BLOCK == 0 else raw
    i = 0
    while i < len(d) - 10:
        if d[i] == 0xFE and d[i + 1] == 0xFE:
            n = int.from_bytes(d[i + 2:i + 4], "big")
            ty = int.from_bytes(d[i + 8:i + 10], "big")
            end = i + 10 + n
            # Accept only if a known type and the next thing is another
            # record, erased flash, or the end of what we read.
            if ty in SHEETS and end <= len(d) and (
                    d[end:end + 2] == b"\xfe\xfe" or d[end:end + 1] in (b"\xff", b"")):
                yield ts_dt(int.from_bytes(d[i + 4:i + 8], "big")), ty, bytes(d[i + 10:end])
                i = end
                continue
        i += 1


# ---------------------------------------------------------------------------
# Record decoders -> row values (without the Time column).
# Name tables hold only values seen in the reference export; anything else is
# emitted as the raw number.
# ---------------------------------------------------------------------------

def u16(p, o):
    return int.from_bytes(p[o:o + 2], "big")


def u32(p, o):
    return int.from_bytes(p[o:o + 4], "big")


def tenth(raw):
    return round(raw / 10, 1)


def hv(raw):
    return "Invalid" if raw == 0xFFFF else tenth(raw)


def temp(raw):
    return "Invalid" if raw == 0xFF else raw - 40


def text(b):
    return b.split(b"\0")[0].decode("ascii", "replace")


def dec_voltages(p):
    n = min(p[10], (len(p) - 11) // 2)      # a corrupt record can claim more cells than it holds
    return ([p[0], p[1], tenth(u16(p, 2)), tenth(int.from_bytes(p[4:6], "big", signed=True)),
             u16(p, 6), u16(p, 8) - 1, p[10]]
            + [v if v != 0xFFFF else "Invalid" for v in (u16(p, 11 + 2 * i) for i in range(n))])


def dec_temps(p):
    return [p[0], p[1], u16(p, 2)] + [temp(b) for b in p[4:4 + u16(p, 2)]]


def dec_peak(p):
    return [p[0], p[1], u16(p, 2), p[4], p[5], u16(p, 6),
            p[8], p[9], temp(p[10]), p[11], p[12], temp(p[13])]


def dec_alarms(p):
    n = u16(p, 0)
    row = [n] + [""] * len(ALARMS)
    for i in range(n):              # (alarm id, level) pairs
        name = ALARM_IDS.get(p[2 + 2 * i])
        if name:                    # an unknown id still shows in the count
            row[1 + ALARMS.index(name)] = f"Lvl {p[3 + 2 * i]} Alarm"
    return row


ENERGY_TYPE = {1: "AH"}


def dec_energy(p):
    row = []
    for o in (0, 11):               # charge, then discharge
        unit = u16(p, o + 1) / 100
        row += [ENERGY_TYPE.get(p[o], p[o]), int(unit) if unit == int(unit) else unit,
                u32(p, o + 3), u32(p, o + 7)]
    return row


def dec_times(p):
    return [u32(p, 2), u32(p, 6)]


RESET_SOURCE = {1: "Powered On"}
SYSTEM_STATE = {2: "Discharging", 3: "Charging"}
WAKE_BITS = ["KL15", "OBC", "RTC", "CP", "CAN"]
RELAY = {0: "Open", 1: "Close"}
CALIBRATION = {0: "Not Triggered"}


def dec_system(p):
    def fault(b, i):                # alarm id; iBMS leaves the two "Other" columns numeric
        if b == 0xFF:
            return "No Fault" if i in (4, 8) else "NoFault"
        return b if i in (4, 8) else ALARM_IDS.get(b, b)
    return ([p[2], u16(p, 3), RESET_SOURCE.get(p[5], p[5]),
             tenth(u16(p, 6)), tenth(u16(p, 8)), u16(p, 10), u16(p, 12) // 10,
             u16(p, 14), u16(p, 16), u16(p, 18),
             SYSTEM_STATE.get(p[20], p[20]),
             " ".join(n for i, n in enumerate(WAKE_BITS) if p[21] >> i & 1),
             tenth(u16(p, 22)), tenth(u16(p, 24))] +
            [hv(u16(p, o)) for o in (26, 28, 30, 32, 34)] +
            list(p[36:40]) +
            [fault(b, i) for i, b in enumerate(p[40:49])] +
            [CALIBRATION.get(p[49], p[49]), CALIBRATION.get(p[50], p[50])] +
            ["", 0, 0, 0, 0, 0, 0] +       # not in the record; iBMS writes these constants
            [p[51], RELAY.get(p[52], p[52]), RELAY.get(p[53], p[53])] + [""] * 6)


CHARGER_CONN = {2: "AC Chg"}
S2_STATE = {0: "Open"}
LOCK_STATE = {0: "Unlocked"}
# Seen when AC was removed mid-charge. Bit 2 is "input voltage abnormal" in
# the charger's own J1939 status byte too, so this is probably that bitmask
# (TENTATIVE); only the one value is confirmed.
CHARGER_FAULT = {0: "", 4: "Abnormal Input Volt."}


def dec_charging(p):
    # Bytes 13..15 and 22..26 were all-zero in every reference row, so the
    # field boundaries inside them are TENTATIVE.
    fault = u32(p, 13)
    return [CHARGER_CONN.get(p[2], p[2]), u16(p, 3), tenth(u16(p, 5)), tenth(u16(p, 7)),
            tenth(u16(p, 9)), tenth(u16(p, 11)), CHARGER_FAULT.get(fault, fault),
            S2_STATE.get(p[17], p[17]),
            u16(p, 18), u16(p, 20), u16(p, 22), u16(p, 24), LOCK_STATE.get(p[26], p[26]),
            temp(p[27]), temp(p[28]), temp(p[29])]


MODE = {6: "Calibrating"}


def dec_devinfo(p):
    # "Up time" is a u32 that reads 10010 where iBMS shows 10: ms, TENTATIVE.
    return [text(p[2:32]), text(p[32:72]), u16(p, 72), p[74], u32(p, 75) // 1000,
            MODE.get(p[79], p[79]), u16(p, 80), text(p[82:98]), text(p[98:114]), ""]


def dec_devlist(p):
    def hwid(b):
        return b.hex().upper() if any(b) else 0
    return [text(p[0:16]), u16(p, 16), hwid(p[18:34]), text(p[34:44]),
            hwid(p[44:60]), text(p[60:70])]


ALARMS = """ChgOV DchgOV ChgUV DchgUV ChgPackOV DchgPackOV ChgPackUV DchgPackUV
ChgPackVdiff DchgPackVdiff ChgVdiff DchgVdiff ChgOT DchgOT ChgUT DchgUT ChgTdiff
DchgTdiff DcChgOC AcChgOC FeedbackOC DchgContOC DchgTransOC HighSoc LowSoc
Insulation ChgHeatOT DchgHeatOT ChgHeatTdiff DchgHeatTdiff ChgHeatTimeout
DchgHeatTimeout ChgHeatOC DchgHeatOC SocUnstable LowSupplyPwr ChgLugOT DchgLugOT
ChgLugTdiff DchgLugTdiff ChgCurAbnormal HighSupplyPwr ChgMosOT DcgMosOT
VoltOpenWire TempOpenWire InterComm DcChgSktOT DcChgNegSktOT AcChgALSktOT
AcChgBNSktOT AcChgCSktOT ChargerComm VcuComm FullCharge ChgSktAbnormal
PrechargeFail CurAbnormal BmsSysFault HvilFault RlyFault HeatFault Cc2ConnFault
CcConnFault CpConnFault HeatSenAbnormal PoleSenAbnormal EleLockFault MultiChgConn
BattCountMismatch TeNumMismatch SupVoltAbnormal CrashFault""".split() + [
    "Thermal failure", "Hood Sensor", "ShortCur failure"]

# Alarm id -> name. Ids 0, 1, 4, 5, 8 and 35 are confirmed to equal the sheet
# column index and 0x88 is confirmed as ChargerComm (column 52), so the id is
# not simply the column index; the rest of 0..43 is assumed by position
# (TENTATIVE). iBMS showed no name for ids 44, 58, 149 and 223.
ALARM_IDS = {i: ALARMS[i] for i in range(44)} | {0x88: "ChargerComm"}

# type -> (sheet name, column headers after Time, decoder); iBMS sheet order.
SHEETS = {
    0x08: ("Voltages 0x08",
           ["Rechargable subsys. count", "Subsys. ID", "Pack volt.(V)", "Current(A)",
            "Cell count", "This frame's starting cell index N", "Cell count in this frame"]
           + [f"Cell volt.N+{i}(mV)" for i in range(20)], dec_voltages),
    0x09: ("Temperatures 0x09",
           ["Rechargable subsys. count", "Subsys. ID", "Temp. probe count"]
           + [f"CellTemp{i}(℃)" for i in range(1, 8)], dec_temps),
    0x06: ("Peak data 0x06",
           ["Subsys ID of max volt.", "Cell ID of max volt.", "Max cell(mv)",
            "Subsys ID of min volt.", "Cell ID of min. volt.", "Min cell(mv)",
            "Subsys ID of max temp.", "Max temp. ID", "Max temp.(℃)",
            "Subsys ID of min temp.", "Min temp. ID", "Min temp.(℃)"], dec_peak),
    0x87: ("Alarm state 0x87", ["Alarm number"] + ALARMS, dec_alarms),
    0x89: ("(Dis)charged energy 0x89",
           ["Type for charging energy/capacity", "Unit for charging energy/capacity",
            "This time charged energy/capacity", "Acc. charged energy/capacity",
            "Type for discharged energy/capacity", "Unit for discharged energy/capacity",
            "This time discharged energy/capacity", "Acc. discharged energy/capacity"],
           dec_energy),
    0x95: ("(Dis)charged time 0x95",
           ["ACC. charge time(s)", "ACC. discharge time(s)"], dec_times),
    0x93: ("System state 0x93",
           ["Heartbeat", "Power volt", "Reset source", "Shown SOC（%）", "Real SOC（%）",
            "Integral ratio", "SOH（%）", "Sys. insul. resistance(KΩ)", "Pos. insulation(KΩ)",
            "Neg. insulation(KΩ)", "System state", "Wake-up signal", "Acc. voltage(V)",
            "HVBPOS(V)", "HV1(V)", "HV2(V)", "HV3(V)", "HV4(V)", "HV5(V)",
            "DI1", "DI2", "SW1", "SW2", "Chg Self-Diag Fault", "Dchg Diag. Fault Flag",
            "Dchg Diag. Fault Action", "Chg GB Comm. Fault", "Other Chg Fault",
            "Dchg Self-Diag Fault", "Dchg Diag. Fault Flag", "Dchg Diag. Fault Action",
            "Other Dchg Fault", "Empty calibration", "Full calibration",
            "Slave communication interruption status", "HALL Power Supply Voltage（mV）",
            "HALL Channel 1 Calibration Current（A）", "HALL Channel 2 Calibration Current（A）",
            "SOC cloud setting count / local setting count",
            "SOC parameter error count / upper computer setting count", "SOC OCV set count",
            "Relay count", "Relay 0", "Relay 1", "P- VOL", "CC RES", "CC2 RES", "FaultFlag",
            "Dcharging High Voltage Process Node", "Charging High Voltage Process Node"],
           dec_system),
    0x94: ("Charging 0x94",
           ["Charger conn.", "Charging elapsed time", "Charge Req. Volt.(V)",
            "Charge Req. Curr.(A)", "Charger Output Volt.(V)", "Charger Output Curr.(A)",
            "Charger fault stat.", "S2 state", "CC Resistance", "CC2 Resistance", "CP freq.",
            "CP duty", "Elec. lock state", "Charger port temp.01", "Charger port temp.02",
            "Charger port temp.03"], dec_charging),
    0x92: ("Device info. 0x92",
           ["releaseName", "SCID", "Custom info. ver.", "FW zone", "Up time", "Current mode",
            "Charging cycles", "FWID", "BurnID", "PackSN"], dec_devinfo),
    0x82: ("Device list 0x82",
           ["VIN", "Hardware Device count", "Hardware Device 1 HWID",
            "Hardware Device 1 FWVerion", "Hardware Device 2 HWID",
            "Hardware Device 2 FWVerion"], dec_devlist),
}


# ---------------------------------------------------------------------------
# XLSX output (stdlib only: an .xlsx is a zip of small XML files).
# ---------------------------------------------------------------------------

def write_xlsx(path, sheets):
    """sheets: list of (name, rows); cells are str or numbers."""
    def cell(v):
        if isinstance(v, str):
            return f'<c t="inlineStr"><is><t>{escape(v)}</t></is></c>' if v else "<c/>"
        return f"<c><v>{v:g}</v></c>" if isinstance(v, float) else f"<c><v>{v}</v></c>"

    ns = "http://schemas.openxmlformats.org/spreadsheetml/2006/main"
    rel = "http://schemas.openxmlformats.org/officeDocument/2006/relationships"
    pkg = "http://schemas.openxmlformats.org/package/2006"
    ct = "application/vnd.openxmlformats-officedocument.spreadsheetml"
    ids = range(1, len(sheets) + 1)
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr("[Content_Types].xml",
                   f'<Types xmlns="{pkg}/content-types">'
                   '<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>'
                   '<Default Extension="xml" ContentType="application/xml"/>'
                   f'<Override PartName="/xl/workbook.xml" ContentType="{ct}.sheet.main+xml"/>'
                   + "".join(f'<Override PartName="/xl/worksheets/sheet{i}.xml" ContentType="{ct}.worksheet+xml"/>' for i in ids)
                   + "</Types>")
        z.writestr("_rels/.rels",
                   f'<Relationships xmlns="{pkg}/relationships"><Relationship Id="rId1" '
                   f'Type="{rel}/officeDocument" Target="xl/workbook.xml"/></Relationships>')
        z.writestr("xl/workbook.xml",
                   f'<workbook xmlns="{ns}" xmlns:r="{rel}"><sheets>'
                   + "".join(f'<sheet name="{escape(n)}" sheetId="{i}" r:id="rId{i}"/>'
                             for i, (n, _) in zip(ids, sheets))
                   + "</sheets></workbook>")
        z.writestr("xl/_rels/workbook.xml.rels",
                   f'<Relationships xmlns="{pkg}/relationships">'
                   + "".join(f'<Relationship Id="rId{i}" Type="{rel}/worksheet" Target="worksheets/sheet{i}.xml"/>' for i in ids)
                   + "</Relationships>")
        for i, (_, rows) in zip(ids, sheets):
            z.writestr(f"xl/worksheets/sheet{i}.xml",
                       f'<worksheet xmlns="{ns}"><sheetData>'
                       + "".join("<row>" + "".join(map(cell, r)) + "</row>" for r in rows)
                       + "</sheetData></worksheet>")


# ---------------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--interface", default="slcan", help="python-can interface (default slcan)")
    ap.add_argument("--channel", help="python-can channel, e.g. /dev/cu.usbmodemXXXX or can0")
    ap.add_argument("--replay", metavar="FILE",
                    help="decode the pages in a capture of an export instead of reading the BMS")
    ap.add_argument("--days", type=float, default=7,
                    help="export the last N days by the host clock (default 7)")
    ap.add_argument("--since", type=datetime.datetime.fromisoformat,
                    help="start time on the BMS clock, ISO format (overrides --days)")
    ap.add_argument("--until", type=datetime.datetime.fromisoformat,
                    help="end time on the BMS clock, ISO format (default: no limit)")
    ap.add_argument("-o", "--output", default="bms-export.xlsx")
    args = ap.parse_args()

    assert calc_key(bytes.fromhex("0000c916")) == bytes.fromhex("863f2da0")  # captured pair

    until = args.until or datetime.datetime.max
    if args.replay:
        since = args.since or datetime.datetime.min
        pages, order = read_replay(args.replay)
    else:
        if not args.channel:
            ap.error("--channel is required (or use --replay)")
        # Fail on an unwritable output before resetting the BMS, not after.
        if not os.access(pathlib.Path(args.output).resolve().parent, os.W_OK):
            ap.error(f"cannot write {args.output}")
        since = args.since or datetime.datetime.now() - datetime.timedelta(days=args.days)
        pages, order = read_live(args, since, until)

    rows = {ty: [["Time"] + cols] for ty, (_, cols, _) in SHEETS.items()}
    bad = 0
    for when, ty, payload in records(pages, order):
        if not since <= when <= until:
            continue
        try:
            rows[ty].append([when.strftime("%Y/%m/%d %H:%M:%S")] + SHEETS[ty][2](payload))
        except IndexError:          # short/corrupt payload
            bad += 1
    write_xlsx(args.output, [(SHEETS[ty][0], rows[ty]) for ty in SHEETS])
    print(f"{len(pages)} pages -> {args.output}: "
          + ", ".join(f"{SHEETS[ty][0].rsplit(' ', 1)[0]} {len(r) - 1}" for ty, r in rows.items())
          + (f"  ({bad} undecodable records skipped)" if bad else ""), file=sys.stderr)


if __name__ == "__main__":
    main()
