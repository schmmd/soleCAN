# Solectrac BMS Diagnostic Port

Reference for the diagnostic CAN port on the UDAN BMS shipped in the
Solectrac e25G tractor (India 72V 300Ah variant). Covers wire protocol,
session lifecycle, and the Data Identifier (DID) map. Provenance of each
decode and unresolved investigations are in the Appendix.

Confidence markers used throughout: **CONFIRMED**, **TENTATIVE**, **UNKNOWN**.

---

## Pack identity

| Field                              | Value                                 |
|------------------------------------|---------------------------------------|
| Variant                            | India 72V 300Ah, original (`印度系列72V300Ah原版`) |
| UI / firmware project              | `C121.082.001.01`                     |
| Hardware build string (DID 0xA50F) | `A650_C121.074.001.01_T1.0.2`         |
| Firmware version (DID 0xF195)      | `3.0.4.4`                             |
| BMS family                         | UDS-capable (P700 / U600 / X700 class) |
| MCU (per UDAN symbol table)        | NXP S32K142 / S32K314 (ARM Cortex-M)  |
| Flash                              | GD25Q64 (SPI NOR, 64 Mbit) + W25N01G (NAND, 1 Gbit) |

## Pack structure (CONFIRMED)

- Chemistry: NCM
- Configuration: 20S × 1 subsystem
- Rated capacity: 300 Ah; rated current: 500 A
- Nominal pack voltage: 72 V (≈ 78.5 V at high SOC)
- Temperature probes: 7 per subsystem
- HV rails: B+, HV1 (Main+), HV2, HV3 active; HV4 / HV5 not used
- Contactors: HSS1 (Main+), HSS2–HSS4, LSS1 — live state in DID `0x0900`
  (HSS1 + HSS3 closed with the key on, not charging)
- "Calibrating" Running mode — CONFIRMED as this BMS's normal idle state,
  not a special diagnostic mode. Anchored against the iBMS XLSX
  `Device info. 0x92` → `Current mode` column: every populated row across
  two 7-day exports reads `Calibrating` (44/44 and 45/45 rows).

---

## Wire protocol

### CAN parameters

| Direction               | 11-bit ID | Notes                                |
|-------------------------|-----------|--------------------------------------|
| Tester → BMS (UDS req)  | `0x740`   | Only request ID this BMS responds to |
| BMS → Tester (UDS resp) | `0x748`   |                                      |

ISO-TP (ISO 15765-2) over CAN, 11-bit standard IDs. Bitrate: not measured
directly, but the bus is shared with the OBD-II side at 250 kbit/s
(see `DOCUMENTATION.md`).

### UDS services in use

| SID    | Service                 | Observed use                                  |
|--------|-------------------------|-----------------------------------------------|
| `0x10` | DiagnosticSessionControl | Enter extended session (`10 03`) before unlock |
| `0x11` | ECUReset                | `11 61` before a history read, `11 01` after — see "History export" |
| `0x22` | ReadDataByIdentifier    | All live-data and identity reads              |
| `0x27` | SecurityAccess          | Level 1 unlock (`27 01` seed, `27 02` key)    |
| `0x2E` | WriteDataByIdentifier   | `2E 28 01 <u32>` — iBMS sets the BMS RTC on connect |
| `0x31` | RoutineControl          | Six `0xF009`–`0xF011` routines, polled by the iBMS force-control page |
| `0x35` / `0x36` | RequestUpload / TransferData | History log read from NAND — see "History export" |
| `0x34` / `0x36` / `0x37` | RequestDownload / TransferData / TransferExit | Bootstrap 1528 B write to `0x00003A00`, purpose UNKNOWN |

DID notation: `0xXXXX` everywhere. Wire format is the standard UDS form:

```
Request:  03 22 02 09          PCI=3, SID=22, DID=0x0209
Response: 05 62 02 09 00 00    PCI=5, SID|0x40=62, DID echoed, data
```

Responses longer than 7 bytes use ISO-TP first/consecutive framing.

### Session lifecycle

Default session is read-only for live data. Extended session + SecAccess L1
are required before any write or routine call is honored.

```
1.  02 10 03                                 → 06 50 03 00 32 00 C8 00    DSC: enter extended session (P2 = 50 ms, P2* = 200 ms)
2.  02 27 01                                 → 06 67 01 <4-byte seed>     SecAccess L1: request seed
3.  06 27 02 <4-byte key>                    → 02 67 02                   SecAccess L1: send key
```

### Connection bootstrap

The iBMS PC tool performs a fixed 11-step sequence on every connection
(elapsed ~0.5 s, before any UI polling starts):

| Step | Request                              | Purpose                                       |
|------|--------------------------------------|-----------------------------------------------|
| 1    | `22 A5 00`                           | Discovery probe (1-byte response, `01`)       |
| 2    | `22 01 06`                           | UNKNOWN (2-byte response)                     |
| 3    | `22 F1 95`                           | Firmware version (one-shot only)              |
| 4    | `22 A5 0F`                           | Hardware/build string                         |
| 5    | `22 28 00`                           | System state snapshot                         |
| 6    | `10 03`                              | Enter extended session                        |
| 7    | `27 01` / `27 02`                    | SecAccess L1 unlock                           |
| 8    | `34 00 24 00 00 3A 00 05 F8`         | RequestDownload: 1528 B to `0x00003A00`       |
| 9    | `36 01` / `36 02` / `36 03`          | TransferData (3 × ~516 B)                     |
| 10   | `37`                                 | TransferExit                                  |
| 11   | `22 A5 03`, `22 A5 05`, `22 A5 0D`   | Additional identity reads (FWID, HWID)        |
| 12   | `2E 28 01 <BE u32>`                  | Set BMS RTC to PC time (seen ~1.7 s in, iBMS v3.1.8) |

Steps 8–10 are the open mystery — see "Bootstrap RequestDownload" in the investigation notes appendix.

---

## Data Identifiers

Organized by data category. UDAN message IDs (`0xNN`) refer to the
iBMS-internal symbol table that names CSV exports; see "Message-ID symbol
table" in the iBMS-software-notes appendix.

### Identity (one-shot, or polled in baseline)

| DID    | Type             | Sample value                              | Confidence |
|--------|------------------|-------------------------------------------|------------|
| `0xF195` | ASCII string   | `"3.0.4.4"` (FW version)                  | CONFIRMED  |
| `0xA50F` | ASCII string   | `"A650_C121.074.001.01_T1.0.2"`           | CONFIRMED  |
| `0xA500` | 1-byte flag    | `0x01` (discovery / liveness)             | TENTATIVE  |
| `0xA505` | ASCII string   | `"F9BVL020901"` — iBMS flash page **FWID**   | CONFIRMED  |
| `0xA506` | ASCII string   | `"BB8TA421601"` — **BurnId**                 | CONFIRMED  |
| `0xA507` | ASCII string   | 40 hex chars — **SCID** (`e66e357d…7b3975`)  | CONFIRMED  |
| `0xA50D` | 16 raw bytes   | **HWID**, shown as 32 hex digits (`2290432064100800D090A000A0000022`) | CONFIRMED |
| `0xA501`, `0xA502` | ASCII string | `"UDAN"`, `"BMS"` (vendor / product)   | TENTATIVE  |
| `0xA503` | 7 bytes        | `"U6/iU6"` + NUL                             | UNKNOWN    |
| `0xA50E` | ASCII string   | `"7"`                                        | UNKNOWN    |

The FWID / BurnId / SCID / HWID rows match the iBMS flash ("Burn Device")
page character-for-character. The same page's `Device type A650` and
`SW Ver. T1.0.2` are the two ends of the `0xA50F` string; its
`HWVersion V1.0.7` has no identified source DID.

### Per-cell live data

| DID    | UDAN tag           | Format                                       | Confidence |
|--------|--------------------|----------------------------------------------|------------|
| `0x0101` | `0x08` Voltages  | 20 × BE u16, mV                              | CONFIRMED  |
| `0x0102` | `0x09` Temperatures | 7 × u8, `°C = raw − 50` | CONFIRMED  |

Sample `0x0101` payload (76.8 % SOC, idle):
`3925 3925 3926 3926 3925 3924 3928 3927 3925 3925 3925 3923 3928 3926 3929 3929 3925 3927 3930 3929` mV.

Sample `0x0102` payload: `41 41 41 41 40 41 41` → 14–15 °C across 7 probes
(matches the ~15 °C ambient in that capture). The UDS DIDs use a +50
offset (UDAN-internal), **not** the SAE J1939 +40 used by the broadcast
module-temperature PGNs — confirmed by disassembling
`main.U600TemperatureType.MarshalJSON` in the iBMS PC Utility
(`add eax, 0xffffffce` = −50). The two buses carry different raw values
for the same physical probe.

### Pack-level state — DID `0x2800` (UDAN `0x93`)

12 data bytes.

| Offset | Type    | Field                                | Sample          |
|--------|---------|--------------------------------------|-----------------|
| 0..1   | BE u16  | Real SOC × 10 (%)                    | `0x0312` = 78.6 % |
| 2..3   | BE u16  | SOH × 10 (%)                         | `0x03E8` = 100.0 % |
| 4..5   | BE u16  | HV1 / Pack voltage × 10 (V)          | `0x0311` = 78.5 V |
| 6..7   | BE i16  | Signed pack current × 10 (A). **Positive = charging into pack, negative = discharging** — opposite sign convention from J1939 `F100F3` data[2..3] | `0xFFED` = −1.9 A (idle standby draw); +194 (`0x00C2`) during 120 V charging |
| 8..9   | BE u16  | Cell-mV spread (max − min) — iBMS "Cell volt. delta" (`0x0005` = 0.005 V on screen); high byte never seen non-zero | 4–15 mV; r ≈ 0.83 vs `0x2820`/`0x2828`; exact match ≈ 76 % of the time (small skew from staggered polls) |
| 10     | u8      | Raw state code — meaning **UNKNOWN**. Values 50–54 seen across the dual captures; it does **not** map cleanly to charge/discharge direction or to current magnitude. Examples: 52 appears in both ~19 A charging (L1 10→100 %) and ~19 A discharging (mowing); 50 only under heavier discharge; 53 under both 38 A L2 charging **and** idle (0 A) at high SOC/voltage (97.5 %, 82.7 V); 54 near-idle on L2. Derive charge/discharge from the signed current (bytes 6..7) instead. An earlier CONFIRMED {50 = discharge, 51 = idle, 52 = charge} reading fit the two short early captures but is contradicted by the longer L1/L2/idle ones. Across a full 13.75 h L2 charge + idle capture it dithered 51–53 the whole time (348 one-count flips), at 38 A and at 0 A alike, with no correlation to voltage, current, temperature or supply rail — it behaves like a noisy analog reading, not a state. Mirrored 99.9 % by `0x2810` byte 9. | 50–54; not a clean direction/level indicator |
| 11     | u8      | `0x06` constant — UNKNOWN            | constant        |

### Peak data — DID cluster `0x2820`/`0x2828`/`0x2830`/`0x2838` (UDAN `0x06`)

Each DID carries the top-4 extremes for one quantity. The iBMS UI and CSV
export only the #1 entry per column; the BMS internally tracks four.

| DID      | Tuple format                                                       | Sorted | Quantity                |
|----------|--------------------------------------------------------------------|--------|-------------------------|
| `0x2820` | 4 × (u16 BE voltage_mV, u8 subsys_0based, u8 cell_idx_0based)      | DESC   | Top-4 **max** cell V    |
| `0x2828` | same                                                               | ASC    | Top-4 **min** cell V    |
| `0x2830` | 4 × (u8 temp_raw, u8 subsys_0based, u8 probe_idx_0based)           | DESC   | Top-4 **max** probe T   |
| `0x2838` | same                                                               | ASC    | Top-4 **min** probe T   |

Cross-checks against `0x0101`: top-1 entries match the cell-array max
(3930 mV at cell 18) and min (3923 mV at cell 11) exactly. Subsys byte is
0-based internally (CSV reports 1-based).

### Counters

#### DID `0x2801` — (Dis)charged time (UDAN `0x95`)

16 data bytes = 4 × BE uint32, all in seconds:

| Offset | Sample      | Field                                                      |
|--------|-------------|------------------------------------------------------------|
| 0      | 832,857,443 | **BMS RTC, seconds since 2000-01-01 00:00:00** in the local time of the PC that last set it — CONFIRMED. iBMS writes this field on connect (`2E 28 01 32 C5 4F 21` = 2026-12-28 16:47:29, the PC's clock at that moment) and the readback then tracks the PC clock to the second. |
| 4      | 1,329       | Session uptime; zero at boot, ticks 1/s                    |
| 8      | 3,873,795   | Accumulated charge time (1076 h) — **× 1 s/LSB CONFIRMED** via iBMS XLSX `(Dis)charged time 0x95` → `ACC. charge time(s)`: column advances 3,874,090 → 3,925,043 (+50,953 s = ~14.2 h) over a 7-day export, matching wire poll rate. |
| 12     | 576,772     | Accumulated discharge / usage time (160 h) — **× 1 s/LSB CONFIRMED** same way (`ACC. discharge time(s)` 589,909 → 604,320 = +14,411 s ~ 4 h). |

**Heartbeat byte:** byte 3 of the payload (low byte of the RTC u32)
increments by 1 every ~1 s — this is the byte exported as the `Heartbeat`
column in the iBMS System-state CSV.

#### DID `0x2810` — (Dis)charged energy (UDAN `0x89`)

20 data bytes:

| Offset | Type    | Field                                                 |
|--------|---------|-------------------------------------------------------|
| 0..1   | BE u16  | Cell count (= 20)                                     |
| 2..3   | BE u16  | NTC count (= 7) — TENTATIVE: sits beside the cell count and equals `0x0203` / `0x0100` bytes 15..16. Not a cycle counter (see bytes 10..11). |
| 4..5   | BE u16  | Average cell voltage (mV) — r ≈ 1.000 vs mean(`0x0101`); mean error 0.3 mV |
| 6      | u8      | Average cell temperature (°C = raw − 50) — matches round(mean(`0x0102`)) ≥99 % |
| 7      | u8      | `0x00` padding                                        |
| 8      | u8      | Cell-mV spread (mirrors `0x2800` byte 9)              |
| 9      | u8      | Pack-current state code (mirrors `0x2800` byte 10; 99.9 % match) — meaning **UNKNOWN**; see the `0x2800` byte 10 note above and derive charge/discharge from the signed current instead |
| 10..11 | BE u16  | **Cycle count** — CONFIRMED against the iBMS System overview `Cycle Count` (34 = `0x0022`). The `0x1E` once read here as a "struct version tag" was the count at the time (30). The XLSX `Charging cycles` column that reads 0 is a different field. |
| 12..15 | BE u32  | Accumulated charge capacity, **raw u32 = lifetime Ah** (one LSB per Ah delivered) — CONFIRMED. Cross-checked across a 13.9 h L1 charge (10 → 99 % SOC): integrating signed pack current from `0x2800` yields 269 Ah delivered; counter advanced raw 7763 → 8032 (+269). Match at × 1 Ah scale is <1 %; the documented × 0.01 Ah scale would have moved ~26,900 LSBs. The wire format may nominally be × 0.01 Ah resolution but the firmware quantizes to whole-Ah steps. **Independent second-source confirmation:** the iBMS XLSX `(Dis)charged energy 0x89` export's `Acc. charged energy/capacity` column advances 7763 → 8037 (+274 over 7 days) with explicit unit `AH` and scale `1` — same × 1 Ah/LSB. |
| 16..19 | BE u32  | Accumulated discharge capacity, same scale convention as bytes 12..15 — **CONFIRMED** by the same XLSX export (`Acc. discharged energy/capacity` 8004 → 8154 = +150 Ah over 7 days, unit `AH` scale `1`). **In-capture cross-check:** a 15.5 min mow (97.5 → 92.4 % SOC, mean −59.5 A, peak −110 A) advanced the counter raw 8164 → 8179 (+15) while integrating signed pack current from `0x2800` yielded 14.2 Ah drawn — × 1 Ah/LSB matches within ~5 % (shunt vs whole-LSB quantization on a 15-LSB delta). The × 0.01 Ah scale would have moved ~1,420 LSBs. |

### `0x4000` — active-session status (UDAN `0x87` mapping QUESTIONED)

31 data bytes. The original interpretation (31 severity-level enums, one
per fault category) **does not fit the wire data**: active-charge dual
captures show several bytes carrying numeric measurements and counters, not
severity enums. This was first visible in a short ~215 s L1/120 V charge
capture (~19 A), then repeated across 30,235 diagnostic polls in the full
L1 10→100 % charge capture (9.6% to 99.2% SOC).

Observed structure (144 polls in the short dual capture, no broadcast fault
on F108F3, charger delivering ~19 A throughout; same byte roles in the long
dual capture):

| Byte    | Idle (charger off) | Active (charging) | Interpretation                          |
|---------|--------------------|-------------------|-----------------------------------------|
| 0       | `00`               | `02`              | Status — `02` whenever a charger is present. **Not** an active-alarm count (see the full L2 charge note below) |
| 1       | `00`               | `03`              | Status bit — set when charging engages   |
| 2       | `00`               | `01`              | Static `01` once charger present         |
| 3       | `00`               | `01`              | **Charge being delivered** — sets ~1 s after bytes 1 / 4, drops to `00` at charge termination while the charger stays plugged in (TENTATIVE: one full L2 charge) |
| 4       | `00`               | `01`              | Status bit — set when charging engages, stays set after completion while plugged in |
| 5–6     | `00 00`            | `02 EE..02 F1`    | **Charger output voltage, BE u16 × 0.1 V** — mirrors FF50 `data[0..1]` (75.0–75.3 V here). Tracks pack V while delivering. |
| 7–8     | `00 00`            | `00 C7`           | **Charger output current, BE u16 × 0.1 A** — mirrors FF50 `data[2..3]` (19.9 A at `00 C7`). |
| 9–10    | `00 00`            | counts up 1/s     | **Charging elapsed, BE u16 seconds** — CONFIRMED against the iBMS "Time charged" / "Charging elapsed" fields during a live 240 V charge (`01 A7` = 423 s ↔ `7m3s`) |
| 11–12   | `FF FF`            | `53xx..56xx`      | **Remaining time, BE u16 seconds** — CONFIRMED against iBMS "Time to charge" / "Remaining" (`4E EF` = 20207 s ↔ `5h36m47s`); `FFFF` renders as `-` |
| 13–20   | `00`               | `00`              | Reserved / zero                          |
| 21      | `FF`               | `00`              | Status — `FF` when no charger, `00` during charge |
| 22–23   | `00`               | `00`              | Reserved                                 |
| 24      | `FF`               | `00`              | Status — same flip as byte 21; goes `40` once the charger stops delivering (FF50 flags `08`). TENTATIVE: bytes 21–24 are the 4-byte charger fault status of the history `0x94` record |
| 25      | `FF`               | `FC`              | Status — `FF` no charger, `FC` charging  |
| 26–30   | `FF`               | `FF`              | True sentinels (constant)                |

**Bytes 5–8 mirror FF50 `data[0..3]`** — CONFIRMED by simultaneous
diagnostic-port (0x4000) and broadcast (FF50E5) frame capture: the
Elcon status frame's BE-16 output voltage (bytes 5–6) and BE-16 output
current (bytes 7–8). The FF50 fault-flag byte (`data[4]`) is **not**
mirrored there; byte 24 appears to carry it in a different encoding (see
the full L2 charge note below). DOCUMENTATION.md §FF50E5 has the full
frame layout.

**`0x4000` feeds the System overview "Charge info" panel** (TENTATIVE). The
iBMS polls it only on the System overview, Cell info and Charge info tabs,
and that panel has exactly the fields this block carries: Charge conn,
Charge state, Charger output (V), Charger output (A), Charging elapsed,
Remaining. The elapsed / remaining assignment was first read off that field
list and the idle `Not Connected / 0.0V / 0.0A / 0s / -` screenshot (all
zero, bytes 11–12 `FF FF`), then checked against a live charge on
2026-12-28: four screenshots of the System overview and Charge info pages,
matched to a listen-only capture by save time, agree with bytes 9–10 and
11–12 to within the 1–4 s between a poll and a screenshot (e.g. `4m39s` /
`5h39m12s` on screen ↔ 277 s / 20353 s on the wire). In the same capture
bytes 0–4 (`02 03 01 01 01` while charging) all dropped to `00` in the first
poll after the charger was unplugged, as Connection / ON-OFF / State /
CC-CV went to `Not Connected` / `Not Started` / `Not Charging` / `None`;
which of the five bytes drives which field is still open. With the key off
the BMS stopped answering about 1.5 s after the unplug (wake mask `0x0F50`
went `02` → `00`).

**Full L2 charge with live fault transitions** (dual capture, 2026-12-28:
28.8 → 100 % SOC in 5 h 57 m, then 7.8 h plugged in idle, 49,492 polls):

- **Byte 0 stayed `02` throughout** while broadcast `F108F3` went from no
  fault to code 109 + 140, back to none, to 109 + 140 again, then added 102,
  then 142–145 at termination. Byte 0 is therefore not a count of active
  alarms.
- Engage sequence at plug-in: bytes 0 / 2 first (`02 00 01 00 00`), bytes
  1 / 4 0.5 s later (`02 03 01 00 01`), byte 3 one second after that
  (`02 03 01 01 01`). At termination only byte 3 dropped; the rest held
  for the whole plugged-in idle period.
- Byte 24 went `00` → `40` 2 s after the BMS commanded stop, within one
  poll of FF50 `data[4]` going `00` → `08`. The other candidate bytes
  (21–23) stayed `00`. The AC unplug at the end (FF50 `0C`) fell just after
  the last poll, so the `04` = `Abnormal Input Volt.` value known from the
  history record was not seen here.
- **Elapsed (bytes 9–10) keeps counting after the charge completes**, as
  long as the charger is plugged in (21443 s at termination, 49488 s at the
  last poll). Remaining (bytes 11–12) goes to `00 00` at termination, and
  is recomputed from the present current: it jumped 1630 → 3186 s when the
  current stepped 39 → 20 A and 1401 → 2828 s at 20 → 10 A. The initial
  estimate was 20085 s against 21443 s actual.

**Implication for the UDAN `0x87 = DID 0x4000` mapping.** Byte 0 was
thought to mirror the CSV "Alarm number" column (count of active alarms), and the
historical on-pack alarm CSV showing `ChgOV` + `ChgPackOV` as persistent
Lvl 1 alarms was consistent with byte 0 = `0x02` in our capture (= 2
alarms still active). But the rest of the 31-byte block is dominated by
charging telemetry, not severity codes. Two possibilities remain open:

  - **Mixed-purpose DID.** `0x4000` carries both an alarm header (byte 0
    = active-alarm count, maybe a few flag bytes) *and* a charging-status
    block — and the UDAN `0x87` "Alarm state" CSV is sourced from byte 0
    alone (or from a different DID merged with it).
  - **Mis-attributed DID.** UDAN `0x87` actually maps to a DID we haven't
    polled, and `0x4000` is the (mis-labeled in our notes) "ChgState"
    block that UDAN tag `0x99` ("Charging state / ChgState — UNKNOWN")
    refers to.

The 2026-12-28 full L2 charge was the capture with *new* faults firing
live, and byte 0 did not move (see above), so the "byte 0 = alarm count"
half of the mixed-purpose reading is refuted and the mis-attributed-DID
reading is the one left standing (TENTATIVE). The 76-category Alarm CSV's
per-byte-to-column mapping remains unresolved. The newer XLSX
export *does* contain rich alarm-history data — 2,942 rows with
`Alarm number > 0` spanning **8 distinct categories** (LowSoc Lvl 3,
ChgOV, ChgPackOV, DchgTdiff, DchgOV, DchgPackOV, ChargerComm,
ChgTdiff) — but those rows predate any known RTC offset (the clock
is only set when iBMS connects, see `0x2801`), so their timestamps cannot
be aligned to a wire-trace clock. Resolving
the byte-to-column order still requires a *time-aligned* dual capture
where a fault transitions live on both the diagnostic-port frame and
either the broadcast `F108F3` or the iBMS UI.

### Hlss (contactor) state — DIDs `0x0900` + `0x0901` + `0x0902` (CONFIRMED)

Polled on the BMS tab ("Hlss state" table) and on the force-control page.
Seven slots per DID; the UI shows five rows.

| DID      | Data (B) | Format                                   | Sample (key on, idle)                         |
|----------|----------|------------------------------------------|-----------------------------------------------|
| `0x0900` | 7        | 7 × u8 state, `01` = Close, `00` = Open  | `01 00 01 00 00 00 00`                        |
| `0x0901` | 14       | 7 × BE u16 feedback voltage, mV; `FFFF` = slot not fitted | `32 CA 00 00 32 E0 00 00 00 00 FF FF FF FF` |
| `0x0902` | 14       | 7 × BE u16 feedback current (scale TENTATIVE: UI shows `0.000A`, only 0 observed) | all zero |

| Slot | UI row        | Sample state | Sample feedback |
|------|---------------|--------------|-----------------|
| 0    | HSS1 (Main+)  | Close        | 13.002 V        |
| 1    | HSS2          | Open         | 0.000 V         |
| 2    | HSS3          | Close        | 13.024 V        |
| 3    | HSS4          | Open         | 0.000 V         |
| 4    | LSS1          | Open         | 0.000 V         |
| 5–6  | (no row)      | `00`         | `FFFF`          |

Slots 0–3 are anchored by a time-aligned screenshot: the two closed switches
and their 13.002 V / 13.024 V feedback voltages match `0x0901` exactly.
Slot 4 = LSS1 follows the UI row order (TENTATIVE — never seen closed).

This cluster was previously read as the `Charging 0x94` record. The
observations made under that reading still hold, re-labelled:

- `0x0900` byte 0 going `01` → `00` at end of charge / unplug is **HSS1
  (Main+) opening**, not a "Charger conn." enum. The post-CV L2 pattern
  `00 00 01 …` is HSS1 open with HSS3 still closed.
- The "opaque" paired u16s in `0x0901` (13100..13290 across the L1 and L2
  charges, quantized to 11-LSB steps) are the HSS1 / HSS3 feedback voltage:
  the 12 V rail at 13.1–13.3 V while charging. That is why they were
  mains-invariant and absent from every export sheet.
- `0x0901` bytes 10..13 `FF FF FF FF` are the two unfitted slots, not the
  CC / CC2 resistance sentinels (those are in `0x0ED0` / `0x0ED1`).
- `0x0901` bytes 3 and 7 cycling `{00, 0B, 16}` are the low bytes of the
  HSS2 / HSS4 feedback (0, 11, 22 mV of noise on an open switch).

`0x0905` (7 zero bytes) and `0x0962` (1 byte) are read only on the
force-control page next to these — TENTATIVE: the per-slot Hlss and
elec-lock force-control state.

### Charge info tab — `0x0EA0`/`0x0EA1`, `0x0ED0`–`0x0ED2`, `0x2803`/`0x2804`, `0x0960`/`0x0961`

Polled only while the Charge info tab is open (previously attributed to
the Cell info tab as balancing / open-wire data).

| DID      | Data (B) | Idle sample      | Charge info field(s)                                            | Confidence |
|----------|----------|------------------|-----------------------------------------------------------------|------------|
| `0x0ED0` | 4        | `FF FF 13 81`    | BE u16 **CC Resistance** (`FFFF` = Invalid) + BE u16 **CC voltage, mV** (4.993 V on screen) | CONFIRMED |
| `0x0ED1` | 4        | `FF FF 13 81`    | Same for **CC2**                                                | CONFIRMED  |
| `0x0ED2` | 4        | `00 00 00 00`    | CP PWM freq. (0 Hz) + CP PWM duty (0.0 %); scales unverified    | TENTATIVE  |
| `0x0EA0` | 5        | `FF FF FF FF FF` | SCH_T1..T3 + FCH_T1..T2 charge-port temps, all Invalid          | TENTATIVE  |
| `0x0EA1` | 10       | 10 × `FF`        | The matching five port voltages (BE u16), all Invalid           | TENTATIVE  |
| `0x2803` | 4        | `FF FF FF FF`    | Two of Real cap remain / Chg cap / Time to charge               | TENTATIVE  |
| `0x2804` | 5        | 5 × `FF`         | Remainder of the same group. Latched `FF 8A 8A FF FF` at the instant an L2 charge completed and held it while plugged in — meaning of 138 (or `0x8A8A`) UNKNOWN; `0x2803` stayed all `FF` | TENTATIVE  |
| `0x0960`, `0x0961` | 1 each | `00`     | Elec. lock driving / actual state (`00` = Unlocked)             | TENTATIVE  |
| `0x0ED6`, `0x0ED7` | —    | NRC `0x31`       | Requested by the tab, rejected by this pack                     | —          |

The CC / CC2 voltage is the oscillating 4982–4998 value earlier logged as
an "ADC self-check"; it is the ~5 V pull-up on an unconnected CC line. The
TENTATIVE rows match the tab by field count and Invalid state only.

For reference, the History → XLSX export's `Charging 0x94` sheet has
exactly **17 columns** (vendor-anchored, from a 10,536-row × 7-day export).
Its source DIDs are a mix of the rows above and `0x4000`:

| Col | Name (vendor)                | Sample (active charge) | Dynamic? |
|-----|------------------------------|------------------------|----------|
| 0   | Time                         | timestamp              | —        |
| 1   | Charger conn.                | `AC Chg`               | enum     |
| 2   | Charging elapsed time        | 0..50292 s             | counter  |
| 3   | Charge Req. Volt.(V)         | 0 or 84.6              | binary   |
| 4   | Charge Req. Curr.(A)         | 8 distinct, 0..39      | dynamic  |
| 5   | Charger Output Volt.(V)      | 151 distinct, 0..83.1  | dynamic  |
| 6   | Charger Output Curr.(A)      | 42 distinct, 0..39     | dynamic  |
| 7   | Charger fault stat.          | blank                  | —        |
| 8   | S2 state                     | `Open`                 | constant |
| 9   | CC Resistance                | `65535` (Invalid)      | sentinel |
| 10  | CC2 Resistance               | `65535` (Invalid)      | sentinel |
| 11  | CP freq.                     | 0                      | constant |
| 12  | CP duty                      | 0                      | constant |
| 13  | Elec. lock state             | `Unlocked`             | constant |
| 14–16 | Charger port temp. 01/02/03 | `Invalid`             | sentinel |

### X700 IoT / DTU subsystem

The BMS contains a built-in cellular telemetry subsystem ("X700"), visible
in the iBMS UI but unprovisioned on the shipped Solectrac unit. Config
schema exposed by the UI (all fields empty in the observed unit):

```
HWID, FWVersion, HWVersion, DeviceName, Host, Port,
APN UserName, APN Password, MQTT UserName, MQTT Password
```

The DIDs once listed here (`0xA501`, `0xA502`, `0xA506`, `0xA507`,
`0xA50E`) are BMS identity strings — see "Identity" above.

**`0x0620` — DTU status** (TENTATIVE). 18 bytes, polled only on the System
overview tab, whose DTU panel is the only thing on that tab not covered by
baseline DIDs. Idle sample `00 00 00 00 00 FF FF FF FF 00 00 …`: bytes
5..6 `FFFF` and bytes 7..10 `FFFF0000` are the panel's `LAC 65535` and
`CI 4294901760`; the leading zeros cover Running state (`Unknown`), voltage
(`0.000V`) and signal (`0`). `0x0621` is requested alongside and rejected
(NRC `0x31`). UDAN message IDs `0x98` / `0x9D` likely cover this data.

### Calibration / alarm-threshold tables — `0x30xx` / `0x40xx` (~80 DIDs)

Triggered by the "Read" button on the iBMS edit page (tabs SOC / Total
volt. / Current / Cell volt. / Temp.): a one-shot dump of ~80 DIDs.

**Alarm-threshold block layout (CONFIRMED).** Each 32-byte block is four
alarm levels (LVL 1..4) × four BE u16:

```
[threshold] [recovery threshold] [delay × 0.01 s] [recovery delay × 0.01 s]
```

Threshold scale follows the quantity (pack V × 0.1, current × 0.1 A, cell
V × 0.001, SOC × 0.1 %, temperature raw − 50 °C). An unused level is
`FFFF` (shown as 65535), `8000` for currents (shown as −32768) or `00FF`
for temperatures (shown as 255). Example, `0x3030`:
`831 830 200 200 | 836 835 200 200 | 847 0 200 500 | FFFF×4` = LVL 1
83.1 V / 83.0 V / 2 s / 2 s, LVL 2 83.6 / 83.5 / 2 / 2, LVL 3 84.7 / 0 / 2 / 5.

Every block exists twice, at an even DID and the next odd one (`0x3030` /
`0x3031`): the UI's **Sys. para** and **Cal. para** rows. The two are
identical on this pack, so which is which is UNKNOWN (even = Sys. para is
the guess, from read order).

| DID (even)        | Fault                         | LVL 1 / 2 / 3 threshold              | Confidence |
|-------------------|-------------------------------|--------------------------------------|------------|
| `0x3030`, `0x3032` | ChgPackOV, DchgPackOV        | 83.1 / 83.6 / 84.7 V                 | CONFIRMED (pair order TENT) |
| `0x3034`, `0x3036` | ChgPackVdiff, DchgPackVdiff  | unset (all `FFFF`)                   | TENTATIVE  |
| `0x3040`, `0x3042` | ChgPackUV, DchgPackUV        | 63.9 / 61.9 / 59.9 V                 | CONFIRMED (pair order TENT) |
| `0x3050`, `0x3052`, `0x3054` | AcChgOC, DcChgOC, FeedbackOC | 125.1 / 130.1 / 135.1 A     | CONFIRMED as a set; order within it UNKNOWN (identical values) |
| `0x3056`          | DchgContOC                    | 300.1 / 400.1 / 450.1 A              | CONFIRMED  |
| `0x3058`, `0x305A` | DchgTransOC, ChgCurAbnormal  | unset (`8000`)                       | TENTATIVE  |
| `0x305C`, `0x305E` | ChgHeatOC, DchgHeatOC        | NRC `0x31` — UI shows `NA`           | TENTATIVE  |
| `0x3070`          | not on a captured screenshot  | 49.9 / 49.9 / 9.9 (raw 499, 499, 99) | UNKNOWN    |
| `0x3080`, `0x3082` | ChgOV, DchgOV (cell)         | 4.151 / 4.181 / 4.231 V              | LVL 1 value CONFIRMED live (below); labels TENTATIVE (tab rows not screenshotted) |
| `0x3090`, `0x3092` | ChgUV, DchgUV (cell)         | 3.199 / 3.099 / 2.999 V              | CONFIRMED (pair order TENT) |
| `0x30A0`, `0x30A2` | ChgVdiff, DchgVdiff (cell)   | 0.301 / 0.401 / 0.701 V              | CONFIRMED (pair order TENT) |
| `0x30B0`          | ChgOT                         | 51 / 54 / 56 °C                      | CONFIRMED  |
| `0x30B2`          | DchgOT                        | 51 / 56 / 61 °C                      | CONFIRMED  |
| `0x30C0`          | ChgUT                         | −1 / −3 / −6 °C                      | CONFIRMED  |
| `0x30C2`          | DchgUT                        | −1 / −11 / −21 °C                    | CONFIRMED  |
| `0x30D0`, `0x30D2` | ChgTdiff, DchgTdiff          | 9 / 11 / 21 °C                       | CONFIRMED (pair order TENT) |
| `0x30D4`, `0x30D6`, `0x3060` | —                  | NRC `0x31`                           | —          |
| `0x30E3`          | HighSoc                       | 100.1 / 100.1 / 101.1 %              | CONFIRMED  |
| `0x30E5`          | LowSoc                        | 14.9 / 14.9 / 14.9 %                 | CONFIRMED  |

**Two LVL 1 thresholds seen tripping live** (full L2 charge dual capture,
2026-12-28), each against the broadcast `F108F3` bitmap:

- **Cell ChgOV 4.151 V** — `F108F3` byte 2 = `04` (code 109 "Battery over
  voltage") plus byte 7 bit 0 (140) asserted within 1 s of the top cell
  (`0x2820`) first reading 4151 mV, cleared 3.4 s later once the current
  step-down had pulled that cell to 4148 mV, and re-asserted for good when
  it reached 4151 mV again 9 min later.
- **ChgPackOV 83.1 V** — byte 0 = `10` (code 102 "Total voltage is too
  high") asserted 2–3 s after `0x2800` pack voltage first read 83.1 V,
  consistent with the 2 s delay in `0x3030`. The top cell was at 4157 mV,
  short of any cell threshold.

Both 2-bit pairs read `01`, which fits the pair carrying the alarm level
(TENTATIVE — LVL 2 / 3 never reached; the charge terminated at a top cell
of 4180 mV, 1 mV under ChgOV LVL 2).

Where a Chg / Dchg pair has different values (`0x30B0`/`B2`, `0x30C0`/`C2`)
the lower DID is the charge variant; the "pair order TENT" rows assume the
same.

The dashboard's "Limits" section reads the even DID of each table above
once at startup and shows it against the live value it guards (pack V, pack
current, max / min cell, max / min NTC, SOC).

Other blocks in the dump:

| DID      | Data                                         | Meaning                                                  | Confidence |
|----------|----------------------------------------------|----------------------------------------------------------|------------|
| `0x0E11` | 6 × BE u16: `1000 1003 1001 1001 1000 1000`  | B+, HV1..HV5 **gain error** × 0.1 % (100 / 100.3 / 100.1 / 100.1 / 100 / 100) | CONFIRMED |
| `0x0E61` | BE u16 `990`                                 | **Shunt gain error** × 0.1 % (99)                        | CONFIRMED  |
| `0x3010` | `01 01`, `1000`, `1000`                      | 2 flag bytes, then Pack chg / dchg efficiency factor × 0.1 % (100 / 100) | TENTATIVE |
| `0x30E0` | `3000`, `753`                                | Capacity × 0.1 Ah (300.0) and remaining capacity × 0.1 Ah (75.3 = 300 Ah × the 25.1 % shown SOC) | TENTATIVE |
| `0x30E1` / `0x30E2` | 15 × BE u16, starting `3900 3300 100 6000` | SOC calib. config: avg cell V to trigger full calib (3.9 V), to trigger MT calib (3.3 V), SOC THR for MT calib (10 %), empty calib delay (60 s). The rest (`846 300 100 830 846 1500 100 830 50 60 1000`) looks like AC / DC charge request V and A (84.6 V, 30.0 A, 150.0 A) | first four CONFIRMED, rest TENTATIVE |
| `0x4011`/`12`, `0x4019`/`1A` | 8 × BE u16                 | Repeat slices of the `0x30E1` tail                       | UNKNOWN    |
| `0x3140`–`0x3143`, `0x3150`–`0x3153` | 8 × BE u16 (`50 60 1000 1000 55 55 1000 1000`; `90 60 …  85 55 …`) | Not on a captured screenshot | UNKNOWN |

### `0x28xx` address-space map

The `0x28xx` range is segmented by purpose, not a single state block:

| DID                | Content                                          |
|--------------------|--------------------------------------------------|
| `0x2800`           | System state                                     |
| `0x2801`           | (Dis)charged time                                |
| `0x2810`           | (Dis)charged energy                              |
| `0x2820` / `0x2828`| Peak data — max-V / min-V                        |
| `0x2830` / `0x2838`| Peak data — max-T / min-T                        |
| `0x2832` / `0x283A`| Rejected (NRC `0x31`) on every baseline poll — TENTATIVE: subsystem-2 slots |
| `0x2850`           | UNKNOWN 2-byte block                             |
| `0x2803`, `0x2804` | Charge info tab capacity / time fields (TENTATIVE; all `FF` when idle) |

### Pack topology — DIDs `0x0202` and `0x0205` (CONFIRMED static)

Two one-shot lookup tables that describe the BMS-internal channel layout
for this pack. Both have been static across every capture, so they are
read once at connection and stored in `BmsState.cell_index_map` and
`BmsState.probe_channel_map`.

| DID    | Bytes | Sample value                                              | Meaning                                  |
|--------|-------|-----------------------------------------------------------|------------------------------------------|
| `0x0202` | 20  | `00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F 14 15 16 17` | Logical → physical cell index map        |
| `0x0205` | 7   | `00 01 02 04 05 06 07`                                    | Logical → physical NTC channel map       |

Two findings:

- `0x0202` shows the BMS uses a **24-channel cell-monitoring chip** on a
  20-series pack: physical slots 0..15 are used contiguously, then 20..23;
  physical slots 16..19 are skipped.
- `0x0205` shows the **NTC probe map skips channel 3** — probes wired to
  physical channels 0, 1, 2, 4, 5, 6, 7 only. Aligned with the 7-populated
  layout in `0x1620` and J1939 `F155F3..F15EF3`.

### BMU on-board telemetry — BMS tab DIDs

All anchored against a time-aligned screenshot of the iBMS BMS tab.

#### `0x0E00` — HV detection (12 data bytes, CONFIRMED)

Six BE u16 × 0.1 V; `FFFF` = Invalid.

| Offset | Field        | Sample (`02 CC 02 CD 00 01 00 01 FF FF FF FF`) |
|--------|--------------|------------------------------------------------|
| 0..1   | B+           | 71.6 V                                         |
| 2..3   | HV1 (Main+)  | 71.7 V — matches F100F3 within 0.1 V           |
| 4..5   | HV2          | 0.1 V                                          |
| 6..7   | HV3          | 0.1 V                                          |
| 8..9   | HV4          | Invalid                                        |
| 10..11 | HV5          | Invalid                                        |

(Bytes 0..3 were earlier read as "HV1 twice" and 4..7 as state flags.)

#### `0x0E40` — Shunt state (7 data bytes, CONFIRMED)

| Offset | Type   | Field                         | Sample (`FF FB FD FF F4 00 02`) |
|--------|--------|-------------------------------|---------------------------------|
| 0..1   | i16 BE | Shunt current × 10 (A), before zero calibration | −0.5 A      |
| 2      | u8     | UNKNOWN                       | `FD` constant                   |
| 3..4   | i16 BE | Zero-current calib × 10 (A)   | −1.2 A                          |
| 5..6   | u16 BE | Zeroing range × 10 (A)        | 0.2 A                           |

Same sign convention as `0x2800` (positive = charging). `0x2800` pack
current equals this reading plus the zero calib (−0.5 + −1.2 = −1.7 A on
the screenshot), which is the constant offset seen across the 14-hour
charge capture (r = 0.9991, ~+1.4 A). This DID was previously labelled
"Hall current"; the Hall sensors are `0x0E70` / `0x0E71`. Use `0x2800` as
the authoritative pack current.

#### `0x0E70`, `0x0E71` — Hall1 / Hall2 state (8 data bytes each)

Sample `00 00 00 00 00 0A 00 00` for both. UI columns: Current, Monitor
point voltage, Zeroing range, Zero-current calib.

| Offset | Type   | Field                       | Confidence |
|--------|--------|-----------------------------|------------|
| 4..5   | u16 BE | Zeroing range × 10 (A) = 1.0 A | CONFIRMED |
| 0..1, 2..3, 6..7 | 16-bit | Current, monitor voltage, zero calib — all zero, so order TENTATIVE | TENTATIVE |

`0x0E72` (Hall3) is rejected with NRC `0x31`.

#### `0x1600` — BMU on-board voltages (22 data bytes)

| Offset | Type   | Field                                | Notes |
|--------|--------|--------------------------------------|-------|
| 0..1   | u16 BE | `BCU_POWER_SUPPLY_VOLTAGE` × 1000 (V) — CONFIRMED | 12.741 V on screen; 12.66 – 12.79 V across captures |
| 2..21  | 10 × u16 | All `0x0000` on this pack          | The UI's other columns (MCU, Peripheral, Insulation 5V, Hall 5V, HV ADC2, PSU_5V) all read 0.000 V |

#### `0x1620` — BMU on-board temps (7 data bytes, CONFIRMED)

One temp per byte, °C = raw − 50. Sample `00 44 44 00 00 41 00`:

| Offset | UI column                          | Sample                        |
|--------|------------------------------------|-------------------------------|
| 0      | Board NTC temp.                    | −50 °C (raw 0 = not fitted)   |
| 1      | Temp. in RTC                       | 18 °C                         |
| 2      | Temp. within ADC1 for HV detection | 18 °C                         |
| 3      | Temp. within ADC2 for HV detection | −50 °C (raw 0 = not fitted)   |
| 5      | ADC temp. of shunt                 | 15 °C                         |
| 4, 6   | no column                          | `00`                          |

Byte 0 is **not** a `BoardTempNum` count, and bytes 1..6 are not stub
values: the `47 47 00 00 45 00` seen in earlier captures is RTC 21 °C,
ADC1 21 °C, shunt 19 °C. These are chip-internal temperatures, so reading
a few °C above the pack NTCs is expected.

### Battery config — DID `0x0100` (CONFIRMED)

35-byte static payload, read once per session. Defines the pack's nameplate
ratings and topology. Sample from the full L1 10→100 % charge capture:

```
06 0B B8 13 88 02 D0 05 DC 01 2C 00 14 00 14 00 07
01 F4 03 E8 00 00 00 00 10 CC 0A 8C 00 71 00 00 13 88
```

Field names are the iBMS System overview "System config" labels, matched
value-for-value against a screenshot:

| Offset | Type    | Value (this pack) | Field (iBMS label)                           | Status |
|--------|---------|-------------------|----------------------------------------------|--------|
| 0      | u8      | `0x06`            | Batt. type — `NiCoMn`                         | CONFIRMED |
| 1..2   | BE u16  | 3000 → 300.0 Ah   | Rated capacity (× 0.1 Ah)                     | CONFIRMED |
| 3..4   | BE u16  | 5000 → 500.0 A    | Rated current (× 0.1 A)                       | CONFIRMED |
| 5..6   | BE u16  | 720 → 72.0 V      | Rated voltage (× 0.1 V)                       | CONFIRMED |
| 7..8   | BE u16  | 1500 → 150.0 A    | Rated DC current (× 0.1 A)                    | CONFIRMED |
| 9..10  | BE u16  | 300 → 30.0 A      | Rated AC current (× 0.1 A)                    | CONFIRMED |
| 11..12 | BE u16  | 20                | series                                        | CONFIRMED |
| 13..14 | BE u16  | 20                | `parallel` — the UI's label, though the pack is physically 20S1P (see below) | CONFIRMED (label) |
| 15..16 | BE u16  | 7                 | NTC count                                     | CONFIRMED |
| 17..18 | BE u16  | 500 → 50.0 %      | Initial SOC (× 0.1 %)                         | CONFIRMED |
| 19..20 | BE u16  | 1000              | Not shown in the UI                           | UNKNOWN |
| 21..34 | 14 B    | (see hex above)   | Unmapped tail; ignored by dashboard           | UNKNOWN |

An earlier revision of this table showed bytes 9..10 as `01 A0` (41.6);
every capture on disk has `01 2C`.

Capacity cross-check: a 13.9 h L1 charge delivered 269 Ah for a 10.2 → 99.0 %
SOC sweep (88.8 %), implying pack capacity ≈ 303 Ah. That matches 300 Ah rated
× 1 parallel within 1 %, so the pack is **20S1P** with ~300 Ah cells.
Consequently the field at bytes 13..14 (reading 20) is not a physical
parallel-string count, whatever the iBMS label says.

### DIDs observed but not yet identified

These are polled by the iBMS but not yet mapped to a known UDAN message:

| Range                                                  | Notes |
|--------------------------------------------------------|-------|
| `0x0103`–`0x0105`                                      | Mostly empty; `0x0100` decoded above |
| `0x0200`, `0x0201`, `0x0203`, `0x0204`, `0x0206`–`0x020B` | `0x0200` = `00 14` (cell count 20) and `0x0203` = `00 07` (NTC count 7), TENTATIVE; rest empty. `0x0202` and `0x0205` decoded above |
| `0x0620`                                               | DTU status — see "X700 IoT / DTU subsystem" |
| `0x0621`, `0x0641`–`0x0648`, `0x064E`, `0x064F`, `0x0670`, `0x0671` | All rejected with NRC `0x31` on this pack. `0x0648` is in the baseline set, so the iBMS eats one NRC per cycle. (Earlier "1-byte values" / "3 B responses" were the 3-byte negative response `7F 22 31`.) |
| `0x0E21`                                               | 6 × `FF`, baseline. TENTATIVE: the System overview's `Insulation+ res.` / `Insulation- res.`, both `Invalid` |
| `0x2850`                                               | `00 00`, baseline. TENTATIVE: alarm count behind the status bar's `Alarm: No Fault` |
| `0x0106`                                               | `A0 00`, bootstrap + baseline — UNKNOWN |
| `0x0F50`                                               | 1-byte response — **`WakeupSignal` 5-bit mask CONFIRMED**. Anchored against the iBMS XLSX `System state 0x93` → `Wake-up signal` column. Bit assignment: bit 0 = KL15, bit 1 = OBC, bit 2 = RTC, bit 3 = CP, bit 4 = CAN. Observed raw values across the 7-day export decode cleanly: `0x01` = `KL15` (4435 rows), `0x02` = `OBC` (10518 rows), `0x03` = `KL15 OBC` (26 rows, transitions), `0x1F` = `KL15 OBC RTC CP CAN` (1 row, full-wake transient). Previous "0x03 transient" interpretation matches: it was always KL15+OBC together, never a third enum value. |
| `0x0F60`                                               | `07 00 80`, baseline — UNKNOWN |
| `0x0F10`, `0x0EF0`, `0x0F30`                           | `00 01 00` / `00 00` / `00 00 00 00` (byte 1 of `0x0F30` has been seen flip to `0x0B`). BMS-tab only; between them they feed the "Signal detection" row (Analog `-`, Digital `Low`, Switch `Open`) — per-DID mapping UNKNOWN |
| `0x0ED5`                                               | Answers all-zero when polled directly; not requested by iBMS v3.1.8 — UNKNOWN |
| `0x0905`, `0x0962`                                     | Force-control page only — see the Hlss section |

---

## Cross-reference: DIDs mirrored on the vehicle J1939 bus

Several pack-state DIDs the BMS publishes over the diagnostic port are
also broadcast on the main vehicle CAN (OBD2 port) as J1939 PGNs from
source-address 0xF3 (the BMS's own SA on the broadcast bus). See
`DOCUMENTATION.md` "BMS (SA 0xF3)" for the full PGN decodes.

Confirmed mirrors (correlation r ≈ 1.0 between the diagnostic-port DID
value and the broadcast-frame byte across a time-synced dual-bus
capture):

| BMS-internal DID (diag port)               | Broadcast PGN (vehicle bus)          | Quantity                                  |
|--------------------------------------------|--------------------------------------|-------------------------------------------|
| `0x2800` bytes 0..1 BE (SOC × 10)          | `F100F3` data[4]                     | SOC                                       |
| `0x2800` bytes 4..5 BE (HV1 / pack V × 10) | `F100F3` data[0..1] BE                     | Pack terminal voltage                     |
| `0x2800` bytes 6..7 BE (pack current)      | `F100F3` data[2..3], `FF2112` data[0]| Signed pack current (motor ctlr mirrors)  |
| `0x0101` (20 × cell mV, BE u16)            | `F113F3`..`F13CF3` (per-cell PGNs)   | Per-cell voltages                         |
| `0x0102` (7 × probe T)                     | `F155F3`..`F15EF3` (per-probe PGNs)  | Module temperatures                       |
| `0x2820` top-1 max-cell tuple              | `F102F3` data[1..2] BE + data[5]     | Max cell mV + 1-based cell number         |
| `0x2828` top-1 min-cell tuple              | `F102F3` data[3..4] BE + data[6]     | Min cell mV + 1-based cell number         |
| `0x2830` top-1 max-temp tuple              | `F104F3` data[0] + data[2]           | Max module °C + 1-based probe number      |
| `0x2838` top-1 min-temp tuple              | `F104F3` data[1] + data[3]           | Min module °C + 1-based probe number      |
| `0x4000` byte 0 (**not** an alarm count) | `F108F3` (active fault bitmap)  | `F108F3` is the authoritative broadcast bitmap; `0x4000` byte 0 did not follow it through live fault transitions — see the `0x4000` section above. |
| `0x4000` bytes 5..8 (charger telemetry block) | `FF50E5` `data[0..3]`         | Charger output V (BE u16 × 0.1 V) + output I (BE u16 × 0.1 A); the FF50 fault-flag byte is not mirrored bit-for-bit (byte 24 = `40` tracks FF50 flags `08`, TENTATIVE); bytes 9..12 are elapsed / remaining seconds, which FF50 does not carry |

The diagnostic-port DIDs expose the **full** BMS internal state (cell
extrema as top-4 sorted tuples, calibration tables, identity blocks,
contactor and charge-port state, etc.), while the J1939 broadcast surface
only re-publishes the summary signals listed above. Anything in the
"DIDs observed but not yet identified" section or the `0x30xx`/`0x40xx`
calibration cluster has **no known broadcast equivalent**.

Methodology: `util/capture_dual_can.py` records both buses to one
ASC with a shared host clock; `util/correlate_did.py` walks every DID
response and ranks per-byte Pearson correlation against every OBD2
broadcast byte. The mirrors above all hit r ≈ 1.0; lower-confidence
correlations are easily contaminated by mostly-static bytes in idle
captures and are not listed.

---

## Comparing two tractors

`solectrac-bms-diagnostics.py --jsonl FILE` appends one JSON snapshot per
poll cycle (the `/state` dict plus a wall-clock `ts`) while the dashboard
keeps serving. It also works with `--replay`, so a capture from another
tractor can be turned into the same format offline.

```bash
python3 bms/solectrac-bms-diagnostics.py --replay other-tractor.asc --jsonl other.jsonl
python3 bms/solectrac-bms-diagnostics.py --interface slcan --channel /dev/tty.usbmodem1101 --jsonl mine.jsonl
diff <(tail -1 mine.jsonl | jq -S 'del(.ts, .comms)') <(tail -1 other.jsonl | jq -S 'del(.ts, .comms)')
```

Identity, alarm state, SOH, cell spread, and cycle counters are the
fields worth diffing; SOC, current, and timings differ on every cycle.

Add `--probe` to also read every DID documented below but not in the
regular poll set (calibration tables `0x30xx`/`0x40xx`,
the unmapped `0x01xx`/`0x02xx`/`0x06xx`/`0x0Exx`/`0x09xx` ranges) once
at startup. The raw hex lands under `probe` keyed by DID, undecoded; most
of these blocks are static, so a byte-level diff between two packs is
still meaningful. Silent DIDs cost a 1.5 s timeout each, so expect a few
minutes on a live bus. Under `--replay` only DIDs present in the capture
before the probe runs will answer.

## History export

`solectrac-bms-export.py` reads the BMS's onboard history log and writes the
same ten-sheet XLSX as the iBMS tool's History → Export.

```bash
# last 24 h, live (writes to the bus and resets the BMS twice — see below)
python3 bms/solectrac-bms-export.py --interface slcan --channel /dev/cu.usbmodemXXXX --days 1 -o export.xlsx
# decode the pages inside a capture of any export session, no bus needed
python3 bms/solectrac-bms-export.py --replay ibms-history.asc -o export.xlsx
```

Everything below was derived from a capture of an iBMS v3.1.8 export plus the
XLSX it produced, then cross-validated (and checked again against an older
month-long export capture from 2026-05 with real charging and alarms): decoding the captured pages
reproduces every row of the iBMS file cell-for-cell (2,170 common
timestamps × 10 sheets, 0 differing), and a live export with the script
matched the same file for the overlapping day.

Differences from the iBMS file: timestamps are zero-padded
(`2026/12/06`, iBMS writes `2026/12/6`); the reference iBMS file lacks the first
record of most types in the range, which the script keeps; and iBMS silently discards
pages whose transfer timed out ("exception data was discarded"), where
the script retries them.

### Wire sequence (CONFIRMED)

```
1.  11 61                          → 51 61        ECUReset, vendor type 0x61; BMS reboots, tool waits 3 s
2.  10 03, 27 01 / 27 02                          unlock as usual; 27 01 answers NRC 0x37 for ~3 s after the reset
3.  35 00 24 <addr u32> <len u16>  → 75 20 02 00  RequestUpload; max block 0x200
4.  36 <seq>                       → 76 <seq> <≤512 B>   repeat seq = 1.. until <len> bytes received
5.  (repeat 3–4 per read; no 0x37 TransferExit)
6.  11 01                          → 51 01        hard reset back to normal operation
```

The BMS keeps answering `0x22` reads and keeps logging while in this
state. Whether `11 61` is *required* for `0x35` to be accepted has not
been tested (UNKNOWN) — the script simply does what iBMS does. Each reset
is a real reboot: it starts a new logging segment and a new `Device info`
row.

The BMS abandons a multi-frame reply if the tester's ISO-TP flow-control
frame arrives more than ~30 ms after its first frame (0 of 7,294 replies
failed under 30 ms; 17 of 24 failed above). On a slow host this shows up
as transfer timeouts — the cause of the iBMS "Timeout … bad blocks"
message, not flash damage.

### Flash layout (CONFIRMED)

The log lives on the W25N01G SPI NAND, addressed as
`0x08000000 + page × 2112` (2048 data bytes + 64 spare per page, 64 pages
per block, 1024 blocks). It is a ring written in physical block order.

- Every block starts with a 4-byte BE timestamp header. iBMS reads all
  1024 headers (4-byte uploads) to index the ring, then reads whole blocks
  of 2048-byte pages for the requested date range. A block that was never
  written reads `FF FF FF FF`; block 0 is not history (its header decodes
  to year 2135).
- The last byte of every 512 (offsets 511, 1023, 1535, 2047 of each page)
  is an `0xFF` filler, not stream data.
- With the block headers and fillers removed, the record stream runs
  continuously across page and block boundaries. Runs of `0xFF` (flash
  left unwritten at power-down) separate logging sessions.

Timestamps are seconds since 2000-01-01 on the BMS's local RTC. The RTC
was ~1 h ahead of wall time on this pack and stepped back 34 min between
two sessions, so order records by position in the ring, not by time.

### Record format (CONFIRMED unless noted)

```
FE FE | len u16 | timestamp u32 | type u16 | payload[len]      (all big-endian)
```

`type` is the UDAN message ID that names the sheet. Telemetry types are
written every 5 s while awake on KL15; a key-off OBC-wake session logged
every 1 s (one observation, TENTATIVE).

| Type   | Len | Payload |
|--------|-----|---------|
| `0x08` | 51  | subsys count u8, subsys id u8, pack V u16 ×0.1, current i16 ×0.1 A (− = discharge), cell count u16, start index u16 (1-based; iBMS shows −1), cells-in-frame u8, cell mV u16 × n |
| `0x09` | 11  | subsys count u8, subsys id u8, probe count u16, temp u8 − 40 °C × n |
| `0x06` | 14  | max-V (subsys u8, cell u8, mV u16), min-V (same), max-T (subsys u8, probe u8, u8 − 40), min-T (same) |
| `0x87` | 2+2n | alarm count u16, then per alarm: id u8, level u8. Ids `0x00` ChgOV, `0x01` DchgOV, `0x04` ChgPackOV, `0x05` DchgPackOV, `0x08` ChgPackVdiff, `0x23` LowSupplyPwr equal the 0-based sheet column index, but `0x88` = ChargerComm (column 52), so the mapping is not the column index throughout; other ids UNKNOWN |
| `0x89` | 22  | twice (charge, discharge): type u8 (`1` = AH), unit u16 ×0.01, this-time u32, accumulated u32 |
| `0x95` | 10  | sub-length u16, accumulated charge s u32, accumulated discharge s u32 |
| `0x93` | 54  | sub-length u16, heartbeat u8, supply mV u16, reset source u8, shown SOC u16 ×0.1, real SOC u16 ×0.1, integral ratio u16, SOH u16 ×0.1, 3× insulation kΩ u16, system state u8, wake-up mask u8 (same bits as DID `0x0F50`), Acc V / HVBPOS / HV1–HV5 u16 ×0.1 (`FFFF` = Invalid), DI1 DI2 SW1 SW2 u8, 9 fault bytes (`FF` = NoFault, otherwise an alarm id as in `0x87`), empty-cal u8, full-cal u8, relay count u8, relay state u8 × 2 |
| `0x94` | 30  | sub-length u16, charger conn u8, elapsed s u16, req V u16 ×0.1, req A u16 ×0.1, out V u16 ×0.1, out A u16 ×0.1, bytes 13–16 charger fault status (byte 16 = `04` → `Abnormal Input Volt.`, seen for ~45 s after AC was unplugged mid-charge — CONFIRMED; bytes 13–15 always zero, so the field width is TENTATIVE), byte 17 S2 state, CC Ω u16, CC2 Ω u16, bytes 22–26 CP freq / CP duty / lock state (TENTATIVE split: u16 + u16 + u8), 3× port temp u8 − 40 (`FF` = Invalid) |
| `0x92` | 114 | sub-length u16, releaseName char[30], SCID char[40], custom-info ver u16, FW zone u8, up time u32 (reads 10010 where iBMS shows 10 — ms, TENTATIVE), mode u8, charging cycles u16, FWID char[16], BurnID char[16] |
| `0x82` | 70  | VIN char[16], device count u16, then twice: HWID byte[16], FW version char[10] |

Enum values seen so far: reset source `1` = Powered On; system state
`2` = Discharging, `3` = Charging; charger conn `2` = AC Chg; S2 `0` =
Open; lock `0` = Unlocked; relay `0` = Open, `1` = Close; calibration `0` = Not
Triggered; mode `6` = Calibrating. Other values are UNKNOWN and the script
writes them as raw numbers. Sheet columns with no backing bytes (`HALL …`,
`SOC … count`, `P- VOL` …) are constants iBMS fills in.

## Polling patterns

| Phase                         | Frequency | DIDs                                                                  |
|-------------------------------|-----------|-----------------------------------------------------------------------|
| Bootstrap (~0.5 s)            | one-shot  | See §"Connection bootstrap" steps 1–11                                |
| Baseline (continuous)         | ~1 Hz     | ~30 DIDs covering identity + per-cell + pack state + peak data + counters + alarms |
| System overview (additive)    | ~1 Hz     | `0x4000`, `0x0620` (+ `0x0621`, NRC)                                  |
| Cell info tab (additive)      | ~1 Hz     | `0x4000` only                                                         |
| Charge info tab (additive)    | ~1 Hz     | `0x4000`, `0x0EA0`/`0x0EA1`, `0x0ED0`–`0x0ED2` (+ `0x0ED6`/`0x0ED7`, NRC), `0x2803`/`0x2804`, `0x0960`/`0x0961` |
| BMS tab (additive)            | ~1 Hz     | `0x0900`–`0x0902`, `0x0E00`/`0x0E40`/`0x0E70`–`0x0E72`/`0x0EF0`/`0x0F10`/`0x0F30`, `0x1600`/`0x1620`, `0xA501`/`0xA502`/`0xA506`/`0xA507`/`0xA50E`, `0x0641`–`0x0647` (NRC) |
| Edit page "Read"              | one-shot  | `0x0E11`, `0x0E61`, ~80 calibration DIDs in `0x30xx` / `0x40xx`       |
| Force-control (wrench) page   | ~1 Hz     | `31 01 F0 09`–`31 01 F0 11`, `0x0900`–`0x0902`, `0x0905`, `0x0960`–`0x0962`, `0x064E`/`0x0670`/`0x0671` (NRC) |
| Flash (chip) page             | ~1 Hz     | `0xA506`, `0xA507` on top of baseline                                 |

The session is kept open by continuous baseline polling; explicit `0x3E`
TesterPresent is referenced in the iBMS binary's symbol table but not
observed on the wire during baseline polling.

---

## Writes

One write has been observed: on connect, iBMS v3.1.8 sets the BMS clock
with WriteDataByIdentifier on the `0x2801` DID, after the SecAccess L1
unlock:

```
2E 28 01 32 C5 4F 21   →   6E 28 01
```

The 4-byte value is the PC's local time as seconds since 2000-01-01
(`0x32C54F21` = 2026-12-28 16:47:29). The BMS read 17:21:34 immediately
before, i.e. it was running ~34 min fast from an earlier sync.

No calibration write has been observed. The iBMS edit page exposes Sync /
Import / Export / Read / Write buttons; **Write** is gated by SecAccess L1
unlock. Specific write services there are TENTATIVE pending an observed
transaction.

The internal protobuf message types in `app/iBMSUpper.exe`
(`MosForceControlMessage`, `WorkModeControlMessage`,
`ChgForceControl`/`Time`, `U600ElecLockForceContrl`, `U600HLSSForceContrl`)
indicate write/control surfaces are available; see "Protobuf message types"
in the iBMS-software-notes appendix.

---

# Appendix

## iBMS software notes

Facts about the UDAN iBMS PC Utility itself: what's in the binary, what
adapters it supports, what its UI looks like, what it does on connect,
and what file formats it produces. Reference material, not active
investigation.

### Working with the binary

Recipe to unpack from the installer (re-runnable; outputs are
`.gitignore`-able):

```sh
mkdir -p extract && innoextract -d extract 'docs/iBMSUpper-setup-x86(v3.1.7).exe'
cp extract/app/iBMSUpper.exe extract/iBMSUpper.unpacked.exe
upx -d extract/iBMSUpper.unpacked.exe         # 29 MB packed → 37 MB unpacked
```

The unpacked binary is a Windows PE32 (x86, 32-bit) Go 1.15.15 build
with cgo. PE-side symbols are stripped, but Go's pclntab is intact at
file offset `0x2014000` (15578 function entries). Recovery tool:

```sh
python3 util/parse_pclntab.py extract/iBMSUpper.unpacked.exe --filter <regex>
```

`r2 -A` is unusable on this binary (silent on stdout for unclear
reasons in r2 6.1.4). The working pattern is:
1. Locate function address via `parse_pclntab.py` (fast, no analysis).
2. Disassemble directly with `r2 -2 -q -c 'e scr.color=0; s <addr>; pd N' file`.

### Architecture: Go + cgo C functions

The seed/key, both CRCs, and at least some I/O helpers are **compiled
C functions called from Go via cgo**. Naming convention: a Go function
named `_Cfunc_Foo` (e.g. `main._Cfunc_CalculateKey`, `main._Cfunc_Crc_CalculateCRC16`)
is a thin marshalling stub; the real implementation is a C function the
stub dispatches to via `runtime.asmcgocall` with a pointer to an
args/return struct on the Go stack. To find the C function: disassemble
the `_Cfunc_*` Go function, look for `mov eax, [<fixed addr>]` followed
by `call <asmcgocall-helper>` — the fixed address holds a pointer to a
C-side trampoline, which in turn calls the real C function. The
trampoline uses the cgo `_cgo_topofstack` pattern: `call topofstack;
mov edi, eax; ... do work ...; call topofstack; sub eax, edi; mov
[args + eax + N], result` (handles Go stack moves during the cgo call).

### Function-address map (for future reversing)

Targets identified but not yet reversed (Go symbols + PE virtual
addresses, recovered from pclntab):

| Function                                  | VA         | What it does                                              |
|-------------------------------------------|------------|-----------------------------------------------------------|
| `main.UDSKeyCalculateForUDAN`             | `0x9b9e80` | Go wrapper: validate seed-len=4, call C, return key       |
| `main._Cfunc_CalculateKey`                | `0x9b61a0` | cgo stub for the C key function                           |
| C function (no Go symbol)                 | `0xa4bca0` | C-side cgo trampoline                                     |
| C function (no Go symbol)                 | `0xa4bb90` | The actual key algorithm — REVERSED, see SecAccess L1      |
| CRC-16-CCITT LUT (256 × u16)              | `0x2731960`| Same poly 0x1021 LUT used by both key CRC steps            |
| `main._Cfunc_Crc_CalculateCRC16`          | `0x9b6210` | cgo stub — Modbus CRC (F700 protocol)                      |
| `main._Cfunc_Crc_CalculateCRC32`          | `0x9b62c0` | cgo stub                                                  |
| `main.(*ConnectionCan).unlock`            | `0x958ec0` | Full SecAccess unlock flow on UDS connection               |
| `main.(*ConnectionCan).tryUnlock`         | `0x958ec0` | (verify VA, near unlock)                                  |
| `main.(*DeviceData).P700UnlockSys`        | `0x8b54a0` | Public unlock entry for P700-family BMS (Solectrac uses this) |
| `main.(*ConnectionCan).uploadData`        | `0x957800` | UDS RequestUpload (0x35) wrapper — generic memory read     |
| `main.(*ConnectionCan).uploadData_UDM`    | `0x955440` | Variant — possibly for UDM/dataflash addressing            |
| `main.(*ConnectionCan).ReadHistoryData`   | `0x88bb40` | Event/log history read from W25N01G NAND                   |
| `main.(*GD25Q64).*` (~10 methods)         | `0x95f9e0+`| SPI NOR address arithmetic (page/sector/block/spare)       |
| `main.(*W25N01G).*` (~12 methods)         | `0x95fc30+`| SPI NAND address arithmetic                                |
| `main.UniversalBurn_P7_boot`              | `0x99a950` | Write firmware *to* bootloader region (P7 family)          |
| `main.UniversalBurn_P7_app2boot`          | `0x99d0e0` | Transition app→boot                                       |
| `main.UniversalBurn_P7_app`               | `0x99f880` | Write firmware *to* app region                            |
| `main.(*ConnectionCan).P700CheckBootMode` | `0x88fb00` | Probe whether BMS is in bootloader mode                    |
| `main.(*ConnectionCan).P700UpdateRun`     | `0x890a00` | Drive a firmware-update session                            |
| `main.(*ConnectionCan).SetUpdatePage`     | `0x88b4c0` | Per-page write during update                              |

A look-once string also notable: `UdsRequestUploadNRC7F3531` — confirms
the tool issues UDS service `0x35` and handles negative-response code
`7F 35 31` (request-out-of-range). So the BMS *does* implement
RequestUpload; the address range that it accepts is the open question
for any "read MCU flash via UDS" attempt.

### UI login (separate from UDS SecAccess)

The iBMS app's username/password screen is NOT gated by the UDS
seed/key algorithm — it's a separate, app-level check. `main.LoginCache`
(`0x882870`) reads a local JSON cache (fields `userName`, `passWord`,
`userType` + timestamp). If empty, `main.LoginLocal` (`0x882b40`) calls
the UDAN cloud at `udandtu-web-admin/client/...` over the configured
host/port from `handlLoginAddress`/`handlLoginPort`. No hardcoded
backdoor in either function. Failure strings:
`"username/password authentication failed"` (remote rejection),
`"invalid username/password version"` (cache schema mismatch).
Local UDS / Modbus operations don't appear to require the UI to be
logged in — the login gates cloud-routed features (uploads, OTA).


### iBMS PC Utility — software provenance

The protocol map above was derived from a Solectrac-specific install of
the iBMS PC Utility (UDAN's vendor tool) plus traces taken while the tool
was running.

#### Installer

- File: `docs/iBMSUpper-setup-x86(v3.1.7).exe`
- Type: Inno Setup installer (PE32, 36 MB), Company: UDAN
- Product: iBMS PC Utility v3.1.6 (build 2020-03-14). The December 2026
  capture / screenshot set was taken with v3.1.8.

#### Application

- Language: Go 1.15.15 → Windows PE32, UPX-compressed
- UI: embedded web app, served on localhost via HTTP
  - JS bundles `static/js/app.e064497ec6be8a62ce23.js`, `vendor.ee7bb8e9289003d7cac7.js` + 9 numbered chunks
- Serialization: Protocol Buffers (protobuf) for internal types
- Connection types (Go iface `Connection`):
  - `ConnectionCan` — UDS/CanTp transport (Solectrac uses this)
  - `ConnectionUart` — Modbus over UART-over-CAN (F700 family — see "Sibling BMS family" below)
  - `ConnectionDemo` — simulation

#### Embedded Go source paths

```
D:/golang/gopath/src/iBMSUpper/uds_read_data.go
D:/golang/gopath/src/iBMSUpper/uds_read_data_A7.go
D:/golang/gopath/src/iBMSUpper/uds_read_data_dataflash_gd25q64.go
D:/golang/gopath/src/iBMSUpper/uds_read_data_dataflash_w25n01g.go
D:/golang/gopath/src/iBMSUpper/uds_save_data_P7.go
D:/golang/gopath/src/iBMSUpper/uds_save_data_U6.go
D:/golang/gopath/src/iBMSUpper/uds_udan_key_calculator_YJC.go
```

#### Supported CAN adapters (kerneldll.ini)

47 ZLG (周立功) adapters across USBCAN / CANDTU / CANWIFI / PCI families,
plus Peak PCAN (separate driver) and CAN232 serial. CANFD support via
`zpcfd_x86.dll` / `usbcanfd.dll`.

#### Message-ID symbol table

The iBMS binary names internal data records by byte ID. These appear in
CSV export filenames (e.g. `Voltages 0x08.csv`); they are *not* CAN
arbitration IDs.

| ID    | Name                            | Mapped to DID(s) |
|-------|---------------------------------|------------------|
| 0x06  | Peak data                       | `0x2820`/`0x2828`/`0x2830`/`0x2838` |
| 0x08  | Voltages                        | `0x0101`         |
| 0x09  | Temperatures                    | `0x0102`         |
| 0x0A  | Heat and Pole Temperatures      | not on this pack |
| 0x0B  | Heat Pole MOS Temperatures      | not on this pack |
| 0x79  | Balancing state                 | UNKNOWN          |
| 0x80  | Device list                     | —                |
| 0x81  | Device info                     | —                |
| 0x82  | Device list                     | composite — XLSX sheet exports VIN + per-device HWID/FW (aggregate, no single DID) |
| 0x83  | System state                    | alt name for `0x93` |
| 0x84  | DTU info                        | —                |
| 0x85  | Charging                        | alt name for `0x94` |
| 0x86  | Balancing state                 | UNKNOWN          |
| 0x87  | Alarm state                     | `0x4000` byte 0 only (TENTATIVE — the rest of `0x4000` is charger telemetry; see above) |
| 0x88  | (Dis)charged energy             | alt name for `0x89` |
| 0x89  | (Dis)charged energy (alt)       | `0x2810`         |
| 0x91  | List of supported commands      | —                |
| 0x92  | Device info                     | composite — XLSX sheet exports releaseName (`0xA50F`), FWID, BurnID, PackSN, Current mode (`Calibrating`), Charging cycles, Up time |
| 0x93  | System state (alt)              | `0x2800`         |
| 0x94  | Charging (alt)                  | TENTATIVE: `0x4000` (conn / output V, A / elapsed) + `0x0ED0`–`0x0ED2` (CC, CC2, CP) + `0x0EA0` (port temps) + `0x0960`/`0x0961` (elec lock). **Not** `0x0900`–`0x0902`, which is Hlss state |
| 0x95  | (Dis)charged time               | `0x2801`         |
| 0x96  | DTU info                        | —                |
| 0x97  | Enable/disable data             | UNKNOWN          |
| 0x98  | WiFi info                       | X700 subsystem (TENTATIVE: `0x0620`) |
| 0x99  | Charging state / ChgState       | UNKNOWN          |
| 0x9A  | Voltages (alt)                  | UNKNOWN          |
| 0x9B  | Peak data (alt)                 | UNKNOWN          |
| 0x9D  | WiFi / DTU                      | X700 subsystem (UNKNOWN DID) |
| 0x9F  | System state                    | —                |
| 0xB6  | System state                    | —                |
| 0xBB  | DTU / "Enter programming session" | —              |
| 0xBE  | Temperature disabled data       | —                |
| 0xC0  | Host diagnostic data            | —                |

#### Protobuf message types

Found in the Go binary:

- `ChargeMessage` — charge request V/A, connect state, fault flags
- `DiagnosisMessage` — alarm count, diagnosis info
- `ExtremumMessage` — max/min cell V/T, SOC parameters
- `TotalPackageMessage` — wraps the above + Remote + CloudConfig
- `MosForceControlMessage` — force MOS index switch state
- `WorkModeControlMessage` — system lock/unlock, reset
- `RemoteControlMessage` — control type + cell-balance state envelope
- `CloudServiceConfigMessage` — cloud config

#### Remote / force-control surfaces

The Go binary exposes:

- `F700WriteForceContrl` (F700 only)
- `P700MOSForceContrl` — force MOS control
- `U600ElecLockForceContrl` — electric-lock control
- `U600HLSSForceContrl` — HLSS contactor control
- `ChgForceControl` / `ChgForceControlTime`

These imply UDS write or routine services exist on the BMS for
force-set, but the wire-level mapping is UNKNOWN until an observed write.

#### Product models listed in the binary

```
F700 / F702 / F715–F723 / F728–F753 / F780–F788
E700 / E720 / E721 / E730 / E750–E753
P700 (parallel BMS), U600, X700
```

### Sibling BMS family — F700 (Modbus over UART-over-CAN)

The iBMS tool also supports an entirely different protocol family used
by F700-class BMSs: **Modbus RTU framed over UART-over-CAN**, not UDS.
The Solectrac BMS is *not* F700 — it ignores the F700 probe — but this
is documented here because the iBMS tool always probes both families on
connect.

- Modbus client lib: `gitlab.udantech.com/wenjun.ye/go-modbus`
- CAN framing: `gitlab.udantech.com/xqp/can.(*RawClient)`, ≤ 8 B Modbus
  payload per CAN frame; transports over TCP to a CANDTU / CANWIFI adapter

#### F700 test mode (`F700TestModeSwitch`)

Writes Modbus holding register `0x0E11` using FC `0x10` (Write Multiple
Registers), slave address `0x01`:

| Direction      | Modbus RTU bytes                                  |
|----------------|---------------------------------------------------|
| Test mode ON   | `01 10 0E 11 00 01 02 00 01 8B 11`                |
| Test mode OFF  | `01 10 0E 11 00 01 02 00 00 4A D1`                |

Field breakdown: `[slave=01] [FC=10] [reg-hi=0E] [reg-lo=11] [qty-hi=00]
[qty-lo=01] [byte-count=02] [data-2-bytes] [CRC-lo] [CRC-hi]`

Split into CAN frames of ≤ 8 B each:

- Frame 1 (both): `01 10 0E 11 00 01 02 00`
- Frame 2 (ON):   `01 8B 11`
- Frame 2 (OFF):  `00 4A D1`

Related registers in the same template (purpose UNKNOWN): `0x0EDC`,
`0x0E13`. Related Go functions: `F700SwitchRunState` (reg `0x0E10`),
`F700SwitchProtocol`. Modbus slave address is configurable via
`ReinitSlaveAddress`. CAN arbitration ID is runtime-configured (not
hardcoded).

### Connection discovery sweep

The iBMS tool does not know in advance which protocol family or which CAN
ID the BMS uses. On connect, it broadcasts probe frames on both families,
sweeping multiple candidate IDs, until something responds. The cycle
repeats every ~2.7 s with no back-off.

#### UDS probe

Sent on each candidate UDS request ID. Observed sweep IDs: `0x740`,
`0x7D0`, `0x36E`.

| Field        | Value                          |
|--------------|--------------------------------|
| Frame bytes  | `03 22 A5 00 00 00 00 00`      |
| UDS request  | `0x22` ReadDID, DID `0xA500`   |

Solectrac BMS responds only on `0x740`/`0x748`.

A separate UDS-shaped frame `01 22 0F 1A 02 08 0F` is also seen on
`0x34E` each cycle. Purpose UNKNOWN.

#### F700 probe

Two CAN frames ~100 ms apart on the configured Modbus-over-CAN ID
(observed: `0x750`):

| # | Bytes                       | Meaning                                                   |
|---|-----------------------------|-----------------------------------------------------------|
| 1 | `AA AA 55 01`               | TENTATIVE: sync/handshake preamble (classic `AA AA 55`)   |
| 2 | `01 03 0B 36 00 0A 27 E7`   | Modbus FC `0x03` Read Holding Registers from `0x0B36`, qty 10, CRC `0x27E7` |

Solectrac BMS does not respond on `0x750`.

The probes contain no target addressing — the tool discriminates by
which ID + framing first gets an answer.

### iBMS UI tab structure

The iBMS PC Utility presents five top-level tabs (with sub-navigation
where present). Pairing tab transitions against trace polling-burst
boundaries was the primary technique for mapping DIDs to data — see
"DID-mapping methodology" in the investigation notes below.

| Top tab          | Right sub-nav                                                                                                                    | Driving DIDs              |
|------------------|----------------------------------------------------------------------------------------------------------------------------------|---------------------------|
| System overview  | —                                                                                                                                | Baseline + `0x4000` + `0x0620` |
| Cell info        | —                                                                                                                                | Baseline + `0x4000`       |
| Charge info      | —                                                                                                                                | Baseline + `0x4000` + `0x0EAx` / `0x0EDx` / `0x2803-4` / `0x096x` |
| BMS              | Hlss state · HV detection · Hall state · Shunt state · Signal detection · On-board volt · On-board temp · BMU info · X700        | Baseline + `0x09xx`/`0x0E*xx`/`0x0F*xx`/`0x16xx`/`0xA50x`/`0x064x` (all polled in parallel) |
| SOC (edit page)  | SOC · Total volt. · Current · Cell volt. · Temp. (more tabs scroll off to the right), each with its own sub-nav                   | Baseline + one-shot `0x30xx` / `0x40xx` dump on "Read" |

System overview itself adds `0x4000` and `0x0620`. Tab ↔ DID assignments
were re-derived from a v3.1.8 capture in which the BMS RTC (`0x2801`)
pins each screenshot to the trace within a second; the Cell info row rests
on the polling window alone (no screenshot of that tab in the set).

The SOC tab also exposes Sync / Import / Export / Read / Write buttons.

### Historical CSV exports

The iBMS tool offers to pull historical state from the BMS's onboard
logger and save it as CSVs. Filename pattern: `<timestamp>_<UDAN-name
0xNN>.csv`. There is also an aggregate Excel file named after the pack
serial: `<pack-serial>_<timestamp>.xlsx`.

The UDAN message ID in the filename is the iBMS-internal record-type
tag (see "Message-ID symbol table" above), *not* a CAN ID. CSV row
timestamps come from the BMS RTC (`0x2801` bytes 0..3), which is only as
good as the last iBMS connection that set it — it was ~34 min fast when
checked. Read `0x2801` in the trace to get the offset before correlating.

CSV file inventory observed:

```
(Dis)charged energy 0x89.csv      — maps to DID 0x2810
(Dis)charged time 0x95.csv        — maps to DID 0x2801
Alarm state 0x87.csv              — maps to DID 0x4000 byte 0 (count); per-column severity bytes still UNMAPPED
Charging 0x94.csv                 — TENTATIVE: DID 0x4000 + 0x0ED0-0x0ED2 + 0x0EA0 + 0x0960/0x0961 (not 0x0900-0x0902)
Peak data 0x06.csv                — maps to DID cluster 0x2820/0x2828/0x2830/0x2838
System state 0x93.csv             — maps to DID 0x2800
Temperatures 0x09.csv             — maps to DID 0x0102
Voltages 0x08.csv                 — maps to DID 0x0101
Device info. 0x92.csv             — Calibrating-mode + firmware/burn IDs + Charging-cycles counter + Up-time
Device list 0x82.csv              — VIN, hardware-device count, per-device HWID + FWVersion
```

The two `Device …` sheets appear in newer XLSX exports
(`<pack-serial>_<timestamp>.xlsx`) and are sampled at much lower
cadence (~45 rows over a 7-day window) than the per-second telemetry
sheets above. The XLSX export carries all 10 sheets in one file — the
loose per-tag `.csv` form is the live "Data Storage" toggle (login-gated,
unlike the History → XLSX export).

---

## Investigation notes

Active investigations: methodology, captured data, unresolved findings,
and open questions. Anything here is subject to change as more captures
arrive.

### DID-mapping methodology

DID-to-data assignments were derived by aligning trace polling-burst
boundaries against screenshots of the iBMS UI taken at known wall-clock
times. Procedure:

1. Note the active iBMS UI tab (and sub-nav) at each screenshot timestamp.
2. Segment the trace into windows where the set of polled DIDs is stable.
3. Intersect each window's DIDs with the "Driving DIDs" expected for the
   active tab (see "iBMS UI tab structure" above).
4. For each candidate DID, compare its response payload to the matching
   CSV's column count + scale and to live-UI values; promote to
   CONFIRMED if both check out.

CSV row timestamps are only usable for correlation once the RTC offset is
known — read `0x2801` bytes 0..3 from the same trace (see "Counters"). CSV
*schema* (column names, widths, units) is the reliable cross-reference.

### Bootstrap RequestDownload (UNKNOWN purpose, CONFIRMED static)

Every iBMS connection includes a 1528-byte write to BMS memory at
`0x00003A00` (3 × ~516 B `TransferData` blocks, then `TransferExit`),
inserted into the bootstrap sequence after the SecAccess unlock and
before any UI polling. The payload is too small to be firmware.

The payload is **static across sessions** (CONFIRMED): the first frames of
each `TransferData` chunk are byte-identical across five separate
connection captures:

```
36 01 → 01 00 3A BC ...
36 02 → 34 37 07 2B ...
36 03 → 0A C6 80 7B ...
```

This rules out a per-session challenge / session ticket and supports a
fixed blob (calibration table or stored auth credential).

TENTATIVE remaining hypotheses:

- A bootstrap / authentication blob the tool installs into RAM
- A calibration lookup table re-uploaded each session

Resolution now requires decompiling the iBMS Go binary to find what
prepares this blob (the per-session-vs-static question is settled).

### Routine burst = force-control page (trigger CONFIRMED)

The parallel burst of RoutineControl calls and extra DID reads at ~1 Hz is
what the iBMS **force-control (wrench) page** polls for as long as it is
open — it starts and stops within a second of that page's screenshots
(Elec. lock / Hlss force control, System config simulation):

| Request                                  | Response                          |
|------------------------------------------|-----------------------------------|
| `31 01 F0 09`                            | `71 01 F0 09` (positive, no data) |
| `31 01 F0 0D`–`31 01 F0 11` (5 RIDs)     | `7F 31 31` (rejected)             |
| `22 09 05`, `22 09 62`                   | 7 zero bytes / `00`               |
| `22 06 4E`, `22 06 70`, `22 06 71`       | `7F 22 31` (rejected)             |

What routine `0xF009` does is UNKNOWN. Note it is a *start routine* call
(`31 01`) issued once a second, not a results query.

### Open questions / TODO

- **`0x94 Charging` record.** The `0x0900`–`0x0902` cluster turned out to
  be Hlss (contactor) state, so the source of the `Charging 0x94` columns
  is open again. Candidates: `0x4000` for conn / output V, A / elapsed,
  the Charge info tab DIDs for CC / CP / port temps / elec lock. Needs a
  charging capture with the Charge info tab open.
- **`0x4000` interpretation — UDAN `0x87` mapping is incorrect or partial.**
  The above capture shows `0x4000` is dominated by charger telemetry
  (bytes 5..8 mirror FF50 `data[0..3]`, byte 10 is a 1-Hz tick, bytes
  6/8/9/11/12 carry numeric or dynamic values) rather than 31 severity-per-
  category bytes. Open: identify the actual Alarm-state DID (candidates:
  UDAN tag `0x99` "Charging state / ChgState — UNKNOWN" might in fact
  point at `0x4000`, and the real Alarm DID is unpolled), and lock down
  the byte-to-CSV-column order for the 76-category alarm CSV. The
  newer XLSX export *does* contain rich alarm history (2,942 rows
  with `Alarm number > 0` across 8 categories: LowSoc Lvl 3, ChgOV,
  ChgPackOV, DchgTdiff, DchgOV, DchgPackOV, ChargerComm, ChgTdiff),
  but the unknown RTC offset of those rows blocks
  timestamp-based alignment to a wire trace. Resolving the byte
  order requires a *time-aligned* dual capture where a fault
  transitions live on both the diagnostic-port frame and either
  broadcast `F108F3` or the iBMS UI.
- **Bootstrap RequestDownload payload.** Confirmed static across sessions
  (see above); remaining open question is what the blob *is*.
- **Routine `0xF009`.** Trigger is known (force-control page); function is not.
- **Sys. para vs Cal. para.** Which of each even / odd `0x30xx` pair is which.
- **Remaining tentative payload fields:** which of `0x4000` bytes 0..4 is
  which state field; `0x0902` current scale (still all zero during a 39 A
  charge); the all-`FF` Charge info blocks
  (`0x0EA0`/`0x0EA1`, `0x2803`/`0x2804`); Hall column order in `0x0E70`;
  `0x2810` bytes 2..3; `0x0620` DTU layout; the Signal-detection DIDs.
  The byte-10 / byte-9 state code in `0x2800`/`0x2810`, once read as
  50/51/52 = discharge/idle/charge, is still UNKNOWN — see the `0x2800`
  byte 10 note above.
- **Unmapped UDAN tags** from the iBMSUpper symbol table:
  - `0x0A` Heat and Pole Temperatures, `0x0B` Heat Pole MOS Temperatures —
    likely **features absent** on the Solectrac pack (no heat-pole MOS
    observed).
  - `0x79`, `0x86` Balancing state — UNKNOWN, but **no balancing visible
    in the capture** (cell delta < 7 mV), so possibly inactive rather than
    not implemented.
  - `0x88` (Dis)charged energy, `0x9A` Voltages, `0x9B` Peak data —
    likely **alt names** for already-mapped data (`0x89` → `0x2810`,
    `0x08` → `0x0101`, `0x06` → `0x2820`/`0x2828`/`0x2830`/`0x2838`).
  - `0x97` Enable/disable data — UNKNOWN.
  - `0x99` Charging state / ChgState — UNKNOWN; possibly `0x4000`.

  Net: most are probably duplicate names or absent features. Indirect
  support: the BMS's own historical XLSX export contains exactly 10
  sheets — the 8 per-second telemetry sheets (`0x06`, `0x08`, `0x09`,
  `0x87`, `0x89`, `0x93`, `0x94`, `0x95`) plus low-cadence `Device
  info. 0x92` and `Device list 0x82` — no sheet for any of the
  unmapped tags above. The pack itself doesn't log these tags.
  Definitive confirmation still needs (a) an active-charge /
  active-fault / balancing capture, and (b) an attempt to read each
  unmapped UDAN tag's likely DID range to see what (if anything)
  responds.
- **F700 sibling family** (informational): which hardware variants use
  TestModeSwitch alt registers `0x0EDC` / `0x0E13`.
