/*
 * Solectrac CAN monitor for ESP32
 *
 * Reads J1939 CAN frames from the Solectrac 25G tractor (250 kbit/s) via the
 * ESP32's built-in TWAI peripheral, decodes all known signals, and serves
 * them as JSON over a simple HTTP endpoint.
 *
 * Hardware:
 *   Connect a CAN transceiver (SN65HVD230, TJA1050, MCP2551) between the
 *   ESP32 and the CAN bus. Adjust CAN_TX_PIN and CAN_RX_PIN below to match
 *   your wiring.
 *
 * Endpoints:
 *   GET    /                    — mobile-friendly dashboard (auto-refreshing)
 *   GET    /json                — raw JSON snapshot of decoded signals
 *   GET    /config              — build/board/WiFi/feature info as JSON
 *   GET    /kelly/config        — Kelly pump flash config: raw hex + decoded parameters (ENABLE_KELLY only)
 *   GET    /sd                  — SD-card session browser (BOARD_REJSACAN only)
 *   GET    /sd/status           — SD logging status JSON (BOARD_REJSACAN only)
 *   GET    /sd/sessions         — list recorded sessions JSON (BOARD_REJSACAN only)
 *   GET    /sd/sessions/{id}    — download one session as a USTAR tar stream (BOARD_REJSACAN only)
 *   DELETE /sd/sessions/{id}    — delete one (non-active) recorded session (BOARD_REJSACAN only)
 *   (the same four operations are available over USB as the `sd` console command)
 *   anything else 302-redirects to / on the soft-AP (captive-portal auto-open)
 *                and 404s on the station interface
 *
 * Non-HTTP: also exposes decoded frames over BLE (Nordic UART Service) and,
 * on BOARD_REJSACAN, raw CAN over USB SLCAN and socketcand.
 */

#include <Arduino.h>
#include <stdarg.h>   // logLine() varargs
#include <vector>
#include <WiFi.h>
#include <esp_mac.h>
#include <Preferences.h>
#include <ESPmDNS.h>
#include <DNSServer.h>
#include <WebServer.h>
#include <uri/UriBraces.h>
#include <ArduinoJson.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include "driver/twai.h"
#include <sys/select.h>
#if defined(BOARD_LILYGO_T2CAN)
  #include <SPI.h>
  #include <ACAN2515.h>
#endif
#if defined(BOARD_REJSACAN)
  // Onboard microSD session logging (see the "SD-card session logging" section).
  #include <SPI.h>
  #include <SD.h>
  #include <sd_diskio.h>   // sdcard_init/uninit for the boot-failure probe
  #include "ff.h"
  #include <esp_timer.h>
  #include <esp_heap_caps.h>
  #include "freertos/stream_buffer.h"
  #include "session_name.h"   // pure session-dir naming (host-tested)
#endif
// Energy-saving deep sleep is on by default; build with -DNO_AUTOSHUTDOWN to
// keep the board fully awake through CAN-bus silence.
#if !defined(NO_AUTOSHUTDOWN) && !defined(AUTOSHUTDOWN)
  #define AUTOSHUTDOWN
#endif
#if defined(AUTOSHUTDOWN)
  #include <esp_sleep.h>
  #include "driver/gpio.h"   // gpio_hold_en() etc. — only called on BOARD_REJSACAN, but cheap to include for all
#endif

// ── Configuration ─────────────────────────────────────────────────────────────

// WiFi identity overrides (WIFI_SSID / WIFI_PASS / AP_SSID / AP_PASS /
// MDNS_NAME env vars), generated into the build dir by
// inject_build_overrides.py. Absent when no override is set.
#if __has_include("wifi_overrides.h")
#include "wifi_overrides.h"
#endif

// Optional home network the board also joins (for bench use). Leave unset to
// run AP-only — the board still broadcasts its own hotspot (see AP_SSID below),
// which is the stable default for field use. Set both to join a network.
#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif
#ifndef WIFI_PASS
#define WIFI_PASS ""
#endif

// ── CAN transmit / bus mode ───────────────────────────────────────────────────
// Safe by default: both CAN controllers come up in *listen-only* mode, so the
// hardware physically cannot drive the bus — no ACKs, no error frames, no
// injection. This makes the stock firmware a true passive tap; a bug in a
// transmit path can't perturb the bus because the silicon never drives a bit.
//
// Build with -DCAN_ALLOW_TX to switch both controllers to NORMAL mode. That
// makes them ACK received frames AND arms every transmit path — SLCAN t/T
// injection over USB and socketcand `< send >` over WiFi. Only build this way
// when you intend to write to the bus. Note: in listen-only mode a two-node
// bench setup gets no ACKs (the lone talker retransmits and eventually goes
// bus-off); on the tractor's four-ECU bus the real nodes ACK each other.
#if defined(CAN_ALLOW_TX)
  #define CAN_TX_ENABLED 1
#else
  #define CAN_TX_ENABLED 0
#endif

// ── CANopen SDO poller (opt-in) ───────────────────────────────────────────────
// -DCANOPEN_POLL sweeps the Curtis motor controller's CANopen dictionary
// (node 0x28, table in canopen_objects.h) with expedited SDO uploads on
// 0x628 while the controller is alive. The 0x5A8 replies are self-describing
// (index/sub in bytes 1-3) and reach every RX consumer — SD raw log, SLCAN,
// socketcand — timestamped alongside the J1939 traffic; no separate file.
// TWAI does not loop back our own TX, so the requests themselves are not
// logged. Requires CAN_ALLOW_TX.
#if defined(CANOPEN_POLL)
  #if !CAN_TX_ENABLED
    #error "CANOPEN_POLL needs -DCAN_ALLOW_TX (the poller transmits SDO requests)"
  #endif
  #ifndef CANOPEN_NODE
  #define CANOPEN_NODE          0x28
  #endif
  #define CANOPEN_SDO_REQ_ID    (0x600 + CANOPEN_NODE)
  #define CANOPEN_SDO_RESP_ID   (0x580 + CANOPEN_NODE)
  #ifndef CANOPEN_POLL_GAP_MS
    #if defined(CANOPEN_FAST)
    #define CANOPEN_POLL_GAP_MS 0     // back-to-back: short table, maximise sweep rate
    #else
    #define CANOPEN_POLL_GAP_MS 5     // pause after each reply/timeout; ~2 frames per poll
    #endif
  #endif
  #ifndef CANOPEN_POLL_TIMEOUT_MS
  #define CANOPEN_POLL_TIMEOUT_MS 50  // controller answers in a few ms; python tool used 60
  #endif
  #define CANOPEN_ALIVE_MS      2000  // poll only while FF21CA from SA 0xCA is this fresh
  #ifndef CANOPEN_RELOCK_MISS
  #define CANOPEN_RELOCK_MISS   16    // consecutive timeouts before scanning for a moved node
  #endif
#endif

// Per-board pin map. Selected via -DBOARD_* in platformio.ini.
#if defined(BOARD_ADAFRUIT_FEATHER_S3)
  #define CAN_TX_PIN       GPIO_NUM_8
  #define CAN_RX_PIN       GPIO_NUM_14
  #define LED_PIN          GPIO_NUM_33
  #define LED_POWER_PIN    GPIO_NUM_21
  #define LED_IS_NEOPIXEL  1
#elif defined(BOARD_LILYGO_T2CAN)
  // LilyGo T-2CAN exposes both CAN ports: CAN B is the ESP32-S3's native TWAI
  // on GPIO 6/7; CAN A is an MCP2515 on SPI. We stream both buses out
  // over socketcand as channels can0 (TWAI) and can1 (MCP2515).
  // pin_config.h documents no user-controllable LED.
  #define CAN_TX_PIN       GPIO_NUM_7
  #define CAN_RX_PIN       GPIO_NUM_6
  #define MCP2515_CS_PIN   GPIO_NUM_10
  #define MCP2515_SCK_PIN  GPIO_NUM_12
  #define MCP2515_MOSI_PIN GPIO_NUM_11
  #define MCP2515_MISO_PIN GPIO_NUM_13
  #define MCP2515_INT_PIN  GPIO_NUM_8
  // Active-low hardware reset, wired to the MCP2515 RESET pin. The ESP32 must
  // drive this high to bring the chip out of reset; left undriven the MCP2515
  // never answers SPI and ACAN2515::begin() returns kNoMCP2515 (err bit 0).
  #define MCP2515_RST_PIN  GPIO_NUM_9
  // MCP2515 crystal frequency. The LilyGo T-2CAN populates a 16 MHz can (the
  // stock firmware calls setBitrate() with the default 16 MHz clock).
  #define MCP2515_QUARTZ_HZ (16UL * 1000UL * 1000UL)
  #define HAS_MCP2515      1
  #define LED_IS_NEOPIXEL  0
#elif defined(BOARD_REJSACAN)
  // RejsaCAN-ESP32-S3 v3.x: ESP32-S3-WROOM-1-N16R8 driving a TJA1051-style
  // transceiver. Pin numbers come from the vendor's getall_s3.ino example.
  #define CAN_TX_PIN       GPIO_NUM_14
  #define CAN_RX_PIN       GPIO_NUM_13
  // CAN_RS controls the transceiver's mode: LOW = high-speed normal,
  // HIGH = listen-only/low-power. Leaving it floating puts the transceiver in
  // slope-control mode, which silently mangles 250/500 kbit/s frames.
  #define CAN_RS_PIN       GPIO_NUM_38
  // FORCE_ON keeps the auto-shutdown circuit from cutting power once the host
  // 12 V drops (the board is designed to ride out engine cranking / key-off).
  // Driving it high here means the firmware decides when to shut down, not the
  // hardware — convenient for continuous tractor capture.
  #define FORCE_ON_PIN     GPIO_NUM_17
  // Two user LEDs, named for their physical colour because their roles differ.
  // Yellow: No-WiFi warning, plus the Kelly serial heartbeat on ENABLE_KELLY
  // builds. Blue: CAN-bus activity. Each is independently controlled — the
  // board's third LED is a hard-wired green power indicator we can't drive.
  #define YELLOW_LED_PIN   GPIO_NUM_11
  #define BLUE_LED_PIN     GPIO_NUM_10
  #define LED_IS_DUAL_GPIO 1
  #define LED_IS_NEOPIXEL  0
  // 12 V input sense: an R18(120K)/R6(33K) divider off the protected VCC rail
  // feeds GPIO 9 (ADC1_CH8). Vin = Vadc × (R18+R6)/R6 = Vadc × 153/33 ≈ ×4.636.
  // With the default 12 dB attenuation the ADC saturates around ~14.4 V at the
  // VIN terminal — plenty for a 12 V tractor accessory rail.
  #define VIN_SENSE_PIN    GPIO_NUM_9
  #define VIN_DIVIDER_NUM  153    // (R18 + R6) in kΩ
  #define VIN_DIVIDER_DEN  33     // R6 in kΩ
  #define HAS_VIN_SENSE    1
  // Kelly e-hydraulic pump controller serial port (opt-in, -DENABLE_KELLY).
  // On GPIO47/48 — NOT the board's rear "RXD"/"TXD" pads. Those pads are the
  // ESP32-S3 UART0 console pins (GPIO44/43), and receiving the Kelly on GPIO44
  // corrupted the waveform (framing errors, and a baud measurement skewed high).
  // GPIO47/48 are plain GPIOs — free on the WROOM-1-N16R8, not strapping pins —
  // and read cleanly. The Kelly is 5 V TTL: the green (Kelly Tx) wire needs a
  // ~1–2.2 kΩ series resistor into KELLY_RXD_PIN (see kelly/README.md); blue
  // (Kelly Rx) drives KELLY_TXD_PIN directly, black to GND, red (12 V) left
  // unconnected.
  #define KELLY_RXD_PIN    GPIO_NUM_47   // <- Kelly Tx (green), via resistor
  #define KELLY_TXD_PIN    GPIO_NUM_48   // -> Kelly Rx (blue)
  // Onboard microSD reader on a dedicated SPI bus. Pins verified against the
  // vendor's s3-sdcard.ino example and "RejsaCAN v3.4 - Pinout.h". They avoid
  // GPIO33–37, which the N16R8 module's octal PSRAM occupies — using those
  // would guru-meditate at boot. CS is the only signal unique to the card;
  // nothing else on this board is on SPI.
  #define SD_SCK_PIN       GPIO_NUM_39
  #define SD_MOSI_PIN      GPIO_NUM_40
  #define SD_MISO_PIN      GPIO_NUM_41
  #define SD_CS_PIN        GPIO_NUM_45
  #define HAS_SD           1
#else
  #error "Define a board: BOARD_ADAFRUIT_FEATHER_S3, BOARD_LILYGO_T2CAN, or BOARD_REJSACAN"
#endif

#ifndef LED_IS_DUAL_GPIO
  #define LED_IS_DUAL_GPIO 0
#endif

// Kelly e-hydraulic pump monitor is RejsaCAN-only (it needs GPIO47/48 wired to
// the controller's serial port). Fail loudly if enabled elsewhere.
#if defined(ENABLE_KELLY) && !defined(BOARD_REJSACAN)
  #error "ENABLE_KELLY requires BOARD_REJSACAN"
#endif

// WiFi runs in dual AP+STA mode: the board always broadcasts its own hotspot
// (so it's reachable in the field), and concurrently tries to join the
// configured home network for bench use. AP IP is 192.168.4.1. MDNS_NAME is
// the mDNS hostname the board advertises (MDNS_NAME.local).
//
// AP_SSID/AP_PASS/MDNS_NAME default to the values below. They can optionally
// be overridden at build time via environment variables (see .env.example);
// when unset, the build is unchanged.
#ifndef AP_SSID
#define AP_SSID "tractor"
#endif
#ifndef AP_PASS
#define AP_PASS "electricity"
#endif
#ifndef MDNS_NAME
#define MDNS_NAME "tractor"
#endif

// ── J1939 source addresses ────────────────────────────────────────────────────

#define SRC_BMS         0xF3   // BMS broadcast
#define SRC_BMS_CHGR_IF 0xF4   // BMS charger-interface role (sends 0x000600)
#define SRC_CHARGER     0xE5   // External charger
#define SRC_VEHICLE     0xD0   // Vehicle controller
#define SRC_MOTOR       0xCA   // Motor / drive ECU
#define SRC_DASH        0x12   // Dashboard heartbeat

// ── PGN constants ─────────────────────────────────────────────────────────────

#define PGN_CELL_FIRST  0xF113   // BMS cell voltage frames (4 cells each)
#define PGN_CELL_LAST   0xF13C
#define PGN_TEMP_FIRST  0xF155   // BMS module temp frames (8 temps each)
#define PGN_TEMP_LAST   0xF15E
#define PGN_F100        0xF100   // Pack status: V, I, SoC
#define PGN_F102        0xF102   // Cell min/max summary
#define PGN_F104        0xF104   // Temp min/max summary
#define PGN_F106        0xF106   // BMS state flags
#define PGN_F107        0xF107   // BMS current limits
#define PGN_F108        0xF108   // BMS active fault bitmap
#define PGN_FF50        0xFF50   // Charger telemetry
#define PGN_FF21        0xFF21   // Motor telemetry / dash heartbeat
#define PGN_FECA        0xFECA   // DM1 (Active Diagnostic Trouble Codes)
#define PGN_PROP_0600   0x0600   // BMS→charger command (PDU1, dest 0xE5)

// ── Decode constants ──────────────────────────────────────────────────────────

#define NUM_CELLS               20
#define NUM_TEMPS               7
#define TEMP_OFFSET_C           40
#define PACK_CURRENT_BIAS_RAW   0x7D00   // raw u16 value at 0 A
#define PACK_CURRENT_LSB_A      0.1f     // A per bit
#define PACK_VOLTAGE_LSB_V      0.1f     // V per bit (F100F3 / FF50E5 bytes 0-1 BE)
#define RPM_BIAS                0x0C80   // raw u16 value at 0 RPM
#define LIMIT_CURRENT_LSB_A     0.01f    // A per bit for F107 limits
#define LIMIT_POWER_EXTRA_LSB_W 10.0f    // W per bit for F107 charge allowance above 100 A baseline
#define CHARGER_I_LSB_A         0.1f     // A per bit for charger current

// FF50E5 byte 4: Elcon/TC charger fault flags. 0x00 = actively delivering.
#define CHGR_FLAG_HW_FAIL       0x01     // hardware failure
#define CHGR_FLAG_OVER_TEMP     0x02     // charger over-temperature
#define CHGR_FLAG_NO_AC         0x04     // input (AC) voltage abnormal / absent
#define CHGR_FLAG_NO_BATTERY    0x08     // battery voltage not detected at output
#define CHGR_FLAG_COMM_TIMEOUT  0x10     // no 1806E5F4 command received
#define PACK_CAPACITY_WH        25000.0f // nominal usable pack energy (Solectrac e25 spec)

// ── BMS fault code tables ─────────────────────────────────────────────────────
// Bytes 0–6: each element maps one bit (LSB first) to a vendor fault code.
// 0 = silent (no code on dashboard for this bit).
// Based on injection sweep 2026-05-10.

static const uint8_t FAULT_BYTES_0_TO_6[7][8] = {
    {100, 100, 101, 101, 102, 102, 103, 103},   // byte 0
    {104, 104, 105, 105, 106, 106, 107, 107},   // byte 1
    {108, 108, 109, 109, 110, 110, 111, 111},   // byte 2
    {112, 112, 113, 113,   0,   0,   0,   0},   // byte 3 (114/115 reserved)
    {116, 117, 118, 119, 120, 121, 122, 123},   // byte 4
    {124, 125, 126, 127,   0,   0,   0,   0},   // byte 5
    {  0,   0,   0,   0,   0,   0,   0,   0},   // byte 6 (all silent)
};

// Byte 7: bit → code. 0 = silent. Bit 5 and bit 6 both map to 144 (confirmed
// duplicate). Code 146 does NOT appear in F108.
static const uint8_t FAULT_BYTE7[8] = {140, 0, 0, 142, 143, 144, 144, 145};

// ── State structs ─────────────────────────────────────────────────────────────

struct PackState {
    float   voltage_v  = NAN;
    float   current_a  = NAN;
    int32_t current_raw = -1;
    float   power_w    = NAN;
    uint8_t soc_raw    = 0;
    float   soc_pct    = NAN;
    // F102
    int16_t cell_max_mv   = -1;
    int16_t cell_min_mv   = -1;
    int16_t cell_spread_mv = -1;
    uint8_t cell_max_n    = 0;
    uint8_t cell_min_n    = 0;
    int16_t cell_spread_mv_reported = -1;
    float   v_estimate    = NAN;
    // F104
    int8_t  temp_max_c   = INT8_MIN;
    int8_t  temp_min_c   = INT8_MIN;
    uint8_t temp_max_n   = 0;
    uint8_t temp_min_n   = 0;
    int8_t  temp_spread_c = -1;
};

// Raw F106 state bitmaps. The individual bits are decoded downstream (see
// dashboard.html B0_NAMES/B1_NAMES and solecan_proto F106), not here.
struct BmsStateFlags {
    uint8_t byte0 = 0, byte1 = 0;
    bool    valid = false;
};

struct BmsLimits {
    float    discharge_a   = NAN;
    float    charge_a      = NAN;
    float    charge_power_extra_w = NAN;
    uint8_t  mode          = 0;
    uint8_t  byte5         = 0;
    bool     valid         = false;
    uint32_t last_seen_ms  = 0;
};

struct BmsFaults {
    uint8_t  bytes[8]          = {};
    uint64_t active_codes_mask = 0;  // bit (code-100) set if code active
    bool     any_fault         = false;
};

struct MotorState {
    int16_t  rpm_signed    = 0;
    uint16_t rpm_magnitude = 0;
    int8_t   direction     = 0;
    uint8_t  range    = 1;
    // LE u16: commanded effort magnitude; peaks past 255 under hard
    // acceleration (observed 262), so a single byte would wrap.
    uint16_t current_a   = 0;   // motor RMS current, 1 A/bit (FF21CA bytes 0-1)
    int8_t   controller_temp_c = INT8_MIN;
    int8_t   motor_temp_c      = INT8_MIN;
    bool     valid             = false;
    uint32_t last_seen_ms      = 0;
};

struct ChargerState {
    uint8_t  flags    = 0;
    uint16_t v_raw    = 0;
    uint16_t i_raw    = 0;
    float    voltage_v = NAN;
    float    current_a = NAN;
    bool     valid    = false;
};

struct ChgrCmdState {
    float    voltage_v = NAN;
    float    current_a = NAN;
    uint8_t  enable    = 1;
    uint16_t v_raw     = 0;
    uint16_t i_raw     = 0;
    bool     valid     = false;
};

struct Dm1State {
    uint8_t  lamp_byte0 = 0, lamp_byte1 = 0;
    uint32_t dtc_spn    = 0;
    uint8_t  dtc_fmi    = 0, dtc_cm = 0, dtc_oc = 0;
    bool     valid      = false;
};

#if defined(ENABLE_KELLY)
// Decoded Kelly monitor block. Field offsets and raw semantics mirror
// kelly/solectrac-kelly-monitor.py Monitor.decode (offsets 0..21 defined; the
// rest of the 48-byte block is unknown). Values are kept raw, no scaling, to
// match the Python decode — see kelly/README.md for what's CONFIRMED vs
// TENTATIVE. `valid`/`last_seen_ms` drive JSON freshness like the CAN states.
struct KellyState {
    // All 19 fields the app's "AC Monitor" screen shows, in monitor-block
    // offset order. Only a subset is surfaced over BLE (see buildJson) but
    // every field is decoded and available in the full WiFi /json and the
    // dashboard's Kelly detail view.
    uint8_t  tps_pedal         = 0;   // off 0  — throttle AD (0..255; ~253 = hydraulic on)
    uint8_t  brake_pedal       = 0;   // off 1  — brake AD (0..255)
    uint8_t  brake_switch      = 0;   // off 2
    uint8_t  foot_switch       = 0;   // off 3
    uint8_t  forward_switch    = 0;   // off 4
    uint8_t  reverse_switch    = 0;   // off 5  — app labels this "Reversed"
    uint8_t  hall_a            = 0;   // off 6
    uint8_t  hall_b            = 0;   // off 7
    uint8_t  hall_c            = 0;   // off 8
    uint8_t  b_plus_v          = 0;   // off 9  — battery volts (raw byte)
    int16_t  motor_temp_c      = 0;   // off 10
    int16_t  controller_temp_c = 0;   // off 11
    uint8_t  set_direction     = 0;   // off 12 — 0 = forward
    uint8_t  actual_direction  = 0;   // off 13 — 0 = forward
    uint8_t  brake_switch2     = 0;   // off 14
    uint8_t  low_speed         = 0;   // off 15 — 1 = low setpoint (~2400), 0 = high (~2800)
    uint16_t error_status      = 0;   // off 16 — 16-bit fault bitmask (bit -> KELLY_ERROR_NAMES)
    uint16_t motor_speed_rpm   = 0;   // off 18
    uint16_t phase_current_a   = 0;   // off 20
    bool     valid             = false;
    uint32_t last_seen_ms      = 0;
};
#endif

// ── Global state ──────────────────────────────────────────────────────────────
// All updated from the CAN decode path inside loop(), read when building JSON
// from the same thread — no locking needed.

float       g_cell_v[NUM_CELLS];
float       g_temp_c[NUM_TEMPS];
PackState   g_pack;
BmsStateFlags g_bms_state;
BmsLimits   g_bms_limit;
BmsFaults   g_bms_faults;
MotorState  g_motor;
ChargerState g_charger;
ChgrCmdState g_chgr_cmd;
#if defined(ENABLE_KELLY)
KellyState  g_kelly;   // updated by kellyPoll() in loop(), read when building JSON
// OR of every error_status decoded since the last SD snapshot. The Kelly is
// polled ~14x/s but logged at SD_JSON_HZ, so faults that set and clear between
// log lines (e.g. "Locking" during a pump stall) would otherwise be lost.
uint16_t    g_kelly_err_seen = 0;
// Link-health counters, always exposed in /json under "kelly_link" so we can see the
// serial path even when no valid frame decodes: how many polls fired, how many
// bytes came back, and the raw hex of the last chunk received.
uint32_t    g_kelly_polls    = 0;   // query cycles started
uint32_t    g_kelly_rx_total = 0;   // total bytes ever read from the Kelly UART
uint8_t     g_kelly_last_rx[32];    // last raw chunk received
uint8_t     g_kelly_last_rx_len = 0;
// Flicker/reliability counters: how cleanly frames land.
uint32_t    g_kelly_frames_ok   = 0;      // replies that checksummed
uint32_t    g_kelly_frames_bad  = 0;      // bytes arrived but no frame checksummed
uint32_t    g_kelly_timeouts    = 0;      // no bytes at all (controller unpowered/absent)
uint32_t    g_kelly_blocks_ok   = 0;      // full 48-byte blocks decoded (a card update)
uint32_t    g_kelly_last_block_ms    = 0; // millis() of last full decode
uint32_t    g_kelly_last_frame_ms    = 0; // millis() of last good 16-byte reply (yellow LED heartbeat)
uint32_t    g_kelly_block_gap_max_ms = 0; // worst gap between full decodes (worst flicker)
#endif
uint8_t     g_vc_state   = 0xFF;   // 0xFF = never seen
uint8_t     g_dash_alive = 0xFF;
Dm1State    g_dm1;

// CAN bus health counters
uint32_t    g_frames_rx      = 0;   // total frames received
uint32_t    g_frames_decoded = 0;   // frames matching a known PGN/source
uint32_t    g_last_frame_ms  = 0;   // millis() at last received frame
uint32_t    g_last_http_ms   = 0;   // millis() at last served HTTP request (defers quiet sleep)
uint32_t    g_can_recoveries = 0;   // bus-off recoveries initiated since boot
uint32_t    g_socketcand_tx_dropped = 0;   // frames dropped on full client TCP buffers
uint32_t    g_slcan_tx_dropped = 0;   // frames dropped on a full USB-CDC TX buffer (stalled reader)

#if defined(CANOPEN_POLL)
#if defined(CANOPEN_FAST)
#include "canopen_fast.h"       // ~16 objects at ~15 Hz (experiment table)
#else
#include "canopen_objects.h"    // full dictionary, ~8 s per sweep
#endif
// One SDO upload in flight at a time, advanced by the 0x5A8 reply (seen in
// canServiceTick) or by timeout. Runs on the loop task; never blocks.
static struct {
    bool     enabled = true;      // runtime switch: USB console `canopen off|on`
    uint8_t  node    = CANOPEN_NODE;  // current target node; relocks if it moves
    uint16_t miss    = 0;         // consecutive timeouts (node-search trigger)
    uint16_t idx     = 0;         // next kCanopenObjects[] entry to request
    bool     pending = false;
    uint32_t sent_ms = 0;
    uint32_t sweeps = 0, sent = 0, replies = 0, timeouts = 0, tx_fail = 0;
} g_canopen;
#endif
bool        g_can_initialized = false;
bool        g_ap_running      = false;

// STA join telemetry for /config. Written by the WiFi event callback, which
// runs on the system event task rather than the loop task — hence volatile
// single-word values (torn reads aren't possible at word width or below).
volatile uint32_t g_sta_disconnects = 0;
volatile uint8_t  g_sta_last_disconnect_reason = 0;   // 0 = never disconnected

// Runtime STA credentials — the single source of truth for the station join.
// Seeded from NVS if provisioned, else from the compiled WIFI_SSID/WIFI_PASS
// defaults. Written by the /wifi POST handler.
char g_sta_ssid[33] = "";
char g_sta_pass[64] = "";
static Preferences g_prefs;

static inline bool staConfigured() { return g_sta_ssid[0] != '\0'; }

// STA reconnection is throttled, not continuous. The AP and STA share one radio;
// Arduino's default auto-reconnect makes an absent home network scan every
// channel forever, which drags the soft-AP beacon off-channel so the "tractor"
// SSID appears briefly then vanishes. Instead we disable auto-reconnect and fire
// one connect burst every STA_RETRY_INTERVAL_MS from loop(); between bursts the
// radio parks on the AP channel and the AP stays solid. A burst still causes a
// brief (~1-2 s) beacon blip while it scans — unavoidable on a single radio.
#define STA_RETRY_INTERVAL_MS 60000
static uint32_t g_sta_last_attempt_ms = 0;

// Kick off (or retry) the station join and stamp the attempt time. Auto-reconnect
// stays off so the only STA scans are the ones staRetryTick() schedules.
static void staBeginJoin() {
    WiFi.begin(g_sta_ssid, g_sta_pass);
    WiFi.setAutoReconnect(false);
    g_sta_last_attempt_ms = millis();
}

// One throttled reconnect burst per interval while the configured home network
// is out of range. No-op when STA isn't configured or is already connected.
static void staRetryTick() {
    if (!staConfigured() || WiFi.status() == WL_CONNECTED) return;
    if (millis() - g_sta_last_attempt_ms < STA_RETRY_INTERVAL_MS) return;
    staBeginJoin();
}

// ── USB port role ─────────────────────────────────────────────────────────────
// The native USB-CDC port has a runtime-selectable role. Boots to LOGGING (enum
// 0); RAM-only, so a power cycle always returns to logging. Switched via the
// /usb control page (POST) or a `mode` command typed over the USB console.
//   logging — USB streams device debug/status lines (usbLoggingPoll)
//   slcan   — USB is the SLCAN CAN channel (slcanPoll)
//   kelly   — transparent USB<->Kelly bridge (ENABLE_KELLY only); suspends the
//             regular Kelly monitor polling while active
enum UsbMode { USB_LOGGING = 0, USB_SLCAN, USB_KELLY };
static UsbMode g_usb_mode = USB_LOGGING;

static const char* usbModeName(UsbMode m) {
    switch (m) {
        case USB_SLCAN:   return "slcan";
        case USB_KELLY:   return "kelly";
        case USB_LOGGING: default: return "logging";
    }
}

// Parse a mode name into `out`. Rejects "kelly" unless this is an ENABLE_KELLY
// build, so non-Kelly boards can never select the bridge.
static bool usbModeFromName(const String& s, UsbMode& out) {
    if (s == "logging") { out = USB_LOGGING; return true; }
    if (s == "slcan")   { out = USB_SLCAN;   return true; }
#if defined(ENABLE_KELLY)
    if (s == "kelly")   { out = USB_KELLY;   return true; }
#endif
    return false;
}

// Defined near the SLCAN section (they print over Serial / read device state).
static bool tryModeCommand(const char* line);
static bool tryWifiCommand(const char* line);
static bool trySdCommand(const char* line);
static bool tryCanopenCommand(const char* line);
void usbLoggingPoll();

// NVS 'wifi' namespace overrides the compiled defaults; an absent 'ssid' key
// means "never provisioned", so fall back to the baked-in defaults (keeps the
// default build's behavior). Call once, before WiFi bring-up.
static void loadStaCreds() {
    g_prefs.begin("wifi", /*readOnly=*/true);
    if (g_prefs.isKey("ssid")) {
        g_prefs.getString("ssid", g_sta_ssid, sizeof(g_sta_ssid));
        g_prefs.getString("pass", g_sta_pass, sizeof(g_sta_pass));
    } else {
        strlcpy(g_sta_ssid, WIFI_SSID, sizeof(g_sta_ssid));
        strlcpy(g_sta_pass, WIFI_PASS, sizeof(g_sta_pass));
    }
    g_prefs.end();
}

static void saveStaCreds(const char* ssid, const char* pass) {
    g_prefs.begin("wifi", /*readOnly=*/false);
    g_prefs.putString("ssid", ssid);
    g_prefs.putString("pass", pass);
    g_prefs.end();
}

// Length-independent compare so a wrong AP password can't be timing-probed.
static bool secretEquals(const String& got, const char* want) {
    size_t wl = strlen(want);
    uint8_t diff = (got.length() != wl) ? 1 : 0;
    for (size_t i = 0; i < got.length(); i++)
        diff |= (uint8_t)got[i] ^ (uint8_t)(i < wl ? want[i] : 0);
    return diff == 0;
}

// Minimal HTML-escape for reflecting the current SSID into the form.
static String htmlEscape(const char* s) {
    String out;
    for (const char* p = s; *p; p++) {
        switch (*p) {
            case '&': out += "&amp;";  break;
            case '<': out += "&lt;";   break;
            case '>': out += "&gt;";   break;
            case '"': out += "&quot;"; break;
            default:  out += *p;       break;
        }
    }
    return out;
}

#if defined(HAS_MCP2515)
bool        g_mcp_initialized = false;
uint32_t    g_mcp_init_err    = 0xFFFFFFFFUL;   // sentinel: never attempted
uint32_t    g_mcp_frames_rx   = 0;
// MCP2515: external classic-CAN 2.0B controller wired to SPI, run at 250 kbit/s
// to match the J1939 main bus. The library's RX buffers are drained from
// loop(); frames are forwarded to socketcand as channel can1. Crystal frequency
// is board-dependent — see MCP2515_QUARTZ_HZ if can1 stays silent.
static ACAN2515 g_mcp(MCP2515_CS_PIN, SPI, MCP2515_INT_PIN);
#endif

#if defined(HAS_VIN_SENSE)
float       g_vin_v = NAN;   // most recent 12 V supply reading, averaged
#endif

#if defined(AUTOSHUTDOWN)
esp_sleep_wakeup_cause_t g_wake_cause = ESP_SLEEP_WAKEUP_UNDEFINED;   // set once in setup()
#endif

// Session energy tracking (integrated power since boot)
uint32_t    g_session_last_ms   = 0;
uint32_t    g_session_active_ms = 0;   // sum of valid dt's — excludes bus-silent gaps
float       g_session_wh_drawn  = 0.0f;
float       g_session_wh_charged = 0.0f;
// First BMS-published SOC seen this session; current - start = session ΔSOC.
float       g_session_soc_start_pct = NAN;

WebServer server(80);
DNSServer  dns_server;

// Dashboard HTML, embedded at build time via board_build.embed_txtfiles in
// platformio.ini. The linker generates these symbols from the file path:
// src/dashboard.html → _binary_src_dashboard_html_{start,end}. The data is
// null-terminated (embed_txtfiles), so the start pointer is usable as a
// C-string for server.send_P().
extern const uint8_t dashboard_html_start[] asm("_binary_src_dashboard_html_start");
extern const uint8_t dashboard_html_end[]   asm("_binary_src_dashboard_html_end");

// ── Vector ASCII (.asc) formatting ───────────────────────────────────────────
// Shared by the SD logger and the GET /can.asc stream.

// Header. The ESP32 has no RTC/NTP, so the wall-clock date is nominal; what
// matters to the readers is "base hex" + "timestamps absolute" and monotonic
// per-line timestamps (which are relative to the start of the log).
static void writeAscHeader(Print& out) {
    out.print("date Thu Jan 1 00:00:00.000 1970\n");
    out.print("base hex  timestamps absolute\n");
    out.print("internal events logged\n");
    out.print("   0.000000 Start of measurement\n");
}

// Format one frame as a newline-terminated data line; `chan` is the 1-based
// ASC channel. Returns the length.
static int formatAscLine(char* line, size_t cap, const twai_message_t& msg,
                         double ts, unsigned chan) {
    int n = snprintf(line, cap, " %.6f %u  %0*lX%s   Rx   d %u",
                     ts, chan, msg.extd ? 8 : 3, (unsigned long)msg.identifier,
                     msg.extd ? "x" : "", (unsigned)msg.data_length_code);
    for (int i = 0; i < msg.data_length_code && n < (int)cap - 4; i++)
        n += snprintf(line + n, cap - n, " %02X", msg.data[i]);
    if (n < (int)cap - 1) line[n++] = '\n';
    return n;
}

// ── SD-card session logging (RejsaCAN) ──────────────────────────────────────────
// Records two streams to the onboard microSD whenever a card is present at boot.
// The card is mounted at boot, but the session directory is only created on the
// first received CAN frame: a USB-powered bench boot with no bus attached leaves
// no empty session behind.
//
//   /sNNNNN/can_PP.asc    every received CAN frame, Vector ASCII — replayable by
//                         solecan-analyze.py / solecan-stream.py --replay unchanged
//   /sNNNNN/data_PP.jsonl one buildJson() snapshot per line at SD_JSON_HZ (default 1)
//
// Design (see also the plan): loop() (core 1) only *formats* bytes and pushes them
// into two PSRAM ring buffers; a dedicated writer task (core 0) does every SD I/O.
// This keeps the decoded-state globals single-threaded — buildJson() and the .asc
// formatter both run on the loop task, and only opaque bytes cross to the writer —
// and it keeps SD stalls (block erase) off the CAN drain: a full ring drops whole
// lines (counted) rather than blocking loop(). Mid-session SD failures are
// handled by remount-and-resume (see sdRecoverOrFail); only repeated back-to-back
// failures latch "error" until reboot. No hot-insert: the card is probed once at
// boot; if it isn't there, the whole feature stays dormant (reboot to use a card
// inserted later).
#if defined(HAS_SD)

// ── Tunables ──
#ifndef SD_JSON_HZ
#define SD_JSON_HZ          1                         // decoded-snapshot cadence
#endif
// SPI clock for the card. The SD library defaults to a very conservative 4 MHz;
// the SD spec allows 25 MHz in SPI mode, and the ESP32-S3's integer divider of
// 80 MHz makes 20 MHz the highest in-spec setting. The RejsaCAN wires the slot
// straight to the module (no level shifter, no series resistors, short traces),
// so nothing on the board limits it below the chip. GPIO39/40/41 go through the
// GPIO matrix, which Espressif rates identical to IO_MUX up to 40 MHz; 40 MHz is
// out of SD spec (relies on the card's MISO output delay being better than the
// 14 ns it's allowed) — bench-verify before shipping it. Override with
// -DSD_SPI_HZ=40000000.
#ifndef SD_SPI_HZ
#define SD_SPI_HZ           20000000
#endif
#define SD_MAX_PART_BYTES   (64ULL * 1024 * 1024)     // roll raw/json parts at this size
#define SD_MIN_FREE_BYTES   (512ULL * 1024 * 1024)    // reap oldest sessions below this
#define SD_FLUSH_MS         1000                      // fsync cadence → ≤~1 s lost on power cut
#define SD_RAW_RING_BYTES   (1024UL * 1024)           // PSRAM ring for raw .asc
#define SD_JSON_RING_BYTES  (256UL * 1024)            // PSRAM ring for json lines
#define SD_FREE_CHECK_MS    10000                     // usedBytes() is slow — poll sparingly
#define SD_RECOVER_ATTEMPTS 5                         // remount tries before latching error
#define SD_RECOVER_DELAY_MS 250                       // backoff base between remount tries
#define SD_WRITE_CHUNK_BYTES 8192                     // batch writes into bursts this size

struct SdState {
    const char* state = "no_card";     // no_card | disk_error | no_filesystem | mount_err_N
                                       // | waiting | logging | error
    uint32_t          session   = 0;
    char              dir[24]   = "";  // active session dir, e.g. "/s00001" or
                                       // "/s00001-42" once the SOC suffix lands
    volatile uint32_t kb_written = 0;  // writer task (core 0) owns these two
    volatile uint32_t free_mb    = 0;
    const char*       fail_op  = "";     // which SD call failed (state == "error")
    volatile uint32_t fail_kb  = 0;      // KB written when it failed
    volatile uint32_t recoveries = 0;    // successful remount-and-resume cycles
};
static SdState g_sd;

// Set true once at boot after a successful mount; gates the producer in loop()
// and the /sd/* handlers. Only ever cleared again (card failure), never
// re-armed until reboot. Cross-core rule for this flag and the status fields in
// SdState/SdStream: every field has exactly one writer, and readers (buildJson)
// tolerate a torn multi-field snapshot — no control flow crosses the core
// boundary except this flag; the writer task otherwise sees nothing but bytes
// in the ring buffers.
volatile bool g_sd_active = false;

// Session open is deferred to the first CAN frame so bus-less (USB bench) boots
// leave no empty /sNNNNN/ behind. The loop task sets this once, with the log
// t=0 timestamp, when the first frame arrives; the writer task then opens the
// session (SD I/O stays on core 0) and drains the rings that buffered the
// frames in the meantime. Until then the card sits mounted in state "waiting".
volatile bool g_sd_session_wanted = false;

// Start-of-session SOC folder rename request. The loop task (core 1) sets these
// once, when the first BMS SOC frame of the session is decoded; the writer task
// (core 0) performs the SD.rename under the mutex and clears the flag — always
// after the deferred session open above, since the writer handles the open
// first in the same loop pass. Aligned volatiles: core 1 is the sole writer of
// the pending SOC and only ever raises the flag, the writer only ever lowers it
// — no read-modify-write races.
volatile bool    g_sd_rename_pending = false;
volatile int16_t g_sd_pending_soc    = -1;   // 0..100, or -1 if SOC unknown

// Serializes every SD/SPI touch between the writer task (core 0) and the
// /sd/* HTTP handlers (loop task, core 1). The writer holds it per
// drain/flush/roll burst; HTTP holds it per operation — and per read chunk
// while streaming a tar — so a download stalls logging only briefly and the
// PSRAM rings absorb it. sdFail() must release it before self-deleting.
static SemaphoreHandle_t g_sd_mutex = nullptr;

// Session id currently being streamed as a tar by handleSdSessionGet (0 = none;
// session numbering starts at 1). The free-space reaper (sdScanSessions)
// excludes it so it can never SD.remove() a file of a session an HTTP client has
// open mid-download — illegal under FatFs FS_LOCK=0 and a volume-corruption
// risk. Set/cleared only on the loop task; volatile because the writer task
// reads it under the mutex.
static volatile uint32_t g_sd_http_stream_session = 0;

struct SdLock {
    SdLock()  { xSemaphoreTake(g_sd_mutex, portMAX_DELAY); }
    ~SdLock() { xSemaphoreGive(g_sd_mutex); }
};

// RAII guard for g_sd_http_stream_session so every early return from the tar
// handler clears the reaper exclusion.
struct SdStreamGuard {
    explicit SdStreamGuard(uint32_t id) { g_sd_http_stream_session = id; }
    ~SdStreamGuard() { g_sd_http_stream_session = 0; }
};

// One logged stream: a PSRAM ring fed by loop() (core 1) and drained to the
// current part file by the writer task (core 0). The raw .asc and the json
// .jsonl are two instances; everything that touches a stream goes through the
// shared helpers below so the two lifecycles can't drift apart.
struct SdStream {
    const char*          name_fmt;    // "<name>_%02u.<ext>" (part) — joined to g_sd.dir
    const char*          write_op;    // fail_op tag for a failed write
    const char*          open_op;     // fail_op tag for a failed part open
    bool                 asc_header;  // new parts get the Vector ASCII header
    size_t               ring_bytes;
    StreamBufferHandle_t sb = nullptr;
    StaticStreamBuffer_t sb_struct;
    uint8_t*             storage = nullptr;
    File                 file;            // writer task (core 0) owns these two
    uint64_t             part_bytes = 0;
    volatile uint16_t    part = 0;
    volatile uint32_t    dropped = 0;     // producer (core 1) owns this
};
static SdStream g_sd_raw  = { "can_%02u.asc",    "raw_write",  "raw_open",  true,  SD_RAW_RING_BYTES };
static SdStream g_sd_json = { "data_%02u.jsonl", "json_write", "json_open", false, SD_JSON_RING_BYTES };

static int64_t g_sd_session_start_us = 0;   // esp_timer µs at session open (log t=0)

// ── Producer side (runs on the loop task, core 1) ──

// Format one frame as a Vector ASCII data line and push it to the raw ring.
// Line-atomic: if the whole line doesn't fit, drop it and count it rather than
// write a fragment or block the CAN drain.
static inline void sdEnqueueRaw(const twai_message_t& msg) {
    char line[96];
    double ts = (esp_timer_get_time() - g_sd_session_start_us) / 1e6;
    int n = formatAscLine(line, sizeof line, msg, ts, 1);
    if (xStreamBufferSpacesAvailable(g_sd_raw.sb) >= (size_t)n)
        xStreamBufferSend(g_sd_raw.sb, line, n, 0);
    else
        g_sd_raw.dropped = g_sd_raw.dropped + 1;
}

// Push one JSON snapshot (built by the caller) as a line to the json ring. Only a
// single producer touches the ring, so the space check can't race with a shrink
// (the consumer only frees space), making the two sends effectively atomic.
static inline void sdEnqueueJson(const String& js) {
    size_t len = js.length();
    if (xStreamBufferSpacesAvailable(g_sd_json.sb) >= len + 1) {
        xStreamBufferSend(g_sd_json.sb, js.c_str(), len, 0);
        xStreamBufferSend(g_sd_json.sb, "\n", 1, 0);
    } else {
        g_sd_json.dropped = g_sd_json.dropped + 1;
    }
}

// ── Writer side (runs on the dedicated task, core 0) ──

// Basename of a directory entry — e.name() may or may not carry a leading path
// depending on core version.
static const char* sdBasename(const char* name) {
    const char* slash = strrchr(name, '/');
    return slash ? slash + 1 : name;
}

// Session-dir parsing/naming lives in session_name.h (sessionParse, etc.) so it
// can be host-tested; sessionParse tolerates the "-socSS" SOC suffix.

// One walk of the root directory serving both consumers: the highest session
// index (next session number = highest + 1, monotonic per card, survives
// reaping and card swaps with no counter file) and the lowest index excluding
// the active session (the reaper's victim). 0 / UINT32_MAX when none exist.
static void sdScanSessions(uint32_t& lowest_other, uint32_t& highest) {
    lowest_other = UINT32_MAX;
    highest = 0;
    File root = SD.open("/");
    if (!root) return;
    for (File e = root.openNextFile(); e; e = root.openNextFile()) {
        uint32_t n;
        if (e.isDirectory() && sessionParse(sdBasename(e.name()), n)) {
            if (n > highest) highest = n;
            if (n < lowest_other && n != g_sd.session &&
                n != g_sd_http_stream_session) lowest_other = n;
        }
        e.close();
    }
    root.close();
}

// Open the stream's current part file (fresh — FILE_WRITE truncates) and reset
// its size accounting.
static bool sdOpenPart(SdStream& s) {
    char name[24], path[48];
    snprintf(name, sizeof name, s.name_fmt, s.part);
    snprintf(path, sizeof path, "%s/%s", g_sd.dir, name);
    s.file = SD.open(path, FILE_WRITE);
    if (!s.file) return false;
    if (s.asc_header) writeAscHeader(s.file);
    s.part_bytes = 0;
    return true;
}

// Writer task only. t=0 (g_sd_session_start_us) is set by the producer when it
// requests the session, so the frames buffered before this runs stamp correctly.
static bool sdStartSession() {
    uint32_t lowest, highest;
    sdScanSessions(lowest, highest);
    g_sd.session   = highest + 1;
    g_sd_raw.part  = 0;
    g_sd_json.part = 0;
    // Born without a SOC suffix — it's appended by a rename once the first BMS
    // SOC frame is decoded (see sdApplyRename).
    sessionDirName(g_sd.dir, sizeof g_sd.dir, g_sd.session);
    if (!SD.mkdir(g_sd.dir)) return false;
    if (!sdOpenPart(g_sd_raw)) return false;
    if (!sdOpenPart(g_sd_json)) { g_sd_raw.file.close(); return false; }
    return true;
}

// Delete a session directory. Sessions hold only flat files (can_PP.asc /
// data_PP.jsonl), so remove them one at a time — re-opening the dir each pass
// avoids invalidating the FatFS iterator by deleting during a walk.
static bool sdRemoveSessionDir(const char* path) {
    for (;;) {
        File d = SD.open(path);
        if (!d) return false;
        File e = d.openNextFile();
        if (!e) { d.close(); break; }
        char child[80];
        snprintf(child, sizeof child, "%s/%s", path, sdBasename(e.name()));
        e.close();
        d.close();
        if (!SD.remove(child)) return false;
    }
    return SD.rmdir(path);
}

// Resolve a session number to its actual on-disk directory path, which may carry
// a "-socSS" SOC suffix, so callers can't just rebuild "/sNNNNN". One root walk,
// same dir filter as the reaper. Returns false if no such session exists. Caller
// must hold g_sd_mutex (every caller already operates under SdLock).
static bool sdResolveDir(uint32_t session, char* out, size_t cap) {
    File root = SD.open("/");
    if (!root) return false;
    bool found = false;
    for (File e = root.openNextFile(); e; e = root.openNextFile()) {
        uint32_t n;
        if (e.isDirectory() && sessionParse(sdBasename(e.name()), n) && n == session) {
            snprintf(out, cap, "/%s", sdBasename(e.name()));
            found = true;
            e.close();
            break;
        }
        e.close();
    }
    root.close();
    return found;
}

// Reap the oldest session dir, never the active one. Returns false when there's
// nothing else to delete.
static bool sdReapOldest() {
    uint32_t oldest, highest;
    sdScanSessions(oldest, highest);
    if (oldest == UINT32_MAX) return false;
    char path[24];
    if (!sdResolveDir(oldest, path, sizeof path)) return false;
    return sdRemoveSessionDir(path);
}

// Refresh free-space figure and reap oldest sessions until we're back above the
// threshold (or only the active session remains).
static void sdUpdateFree() {
    uint64_t total = SD.totalBytes();
    uint64_t used  = SD.usedBytes();
    uint64_t freeb = total > used ? total - used : 0;
    while (freeb < SD_MIN_FREE_BYTES) {
        if (!sdReapOldest()) break;
        used  = SD.usedBytes();
        freeb = total > used ? total - used : 0;
    }
    g_sd.free_mb = (uint32_t)(freeb >> 20);
}

// Total bytes written this session, both streams. Writer task (core 0) owns it.
static uint64_t sd_total_bytes = 0;

// Give up logging for the rest of this boot. The CAN tap keeps running. `op` and
// the running byte count are kept for the /json status so a field failure is
// diagnosable. Self-deletes the calling task — only callable from the writer
// task; boot-time failures latch their error in sdInit() instead.
static void sdFail(const char* op) {
    g_sd.fail_op = op;
    g_sd.fail_kb = (uint32_t)(sd_total_bytes >> 10);
    g_sd_active  = false;
    g_sd.state   = "error";
    if (g_sd_raw.file)  g_sd_raw.file.close();
    if (g_sd_json.file) g_sd_json.file.close();
    xSemaphoreGive(g_sd_mutex);   // held by the writer's burst — free it or HTTP deadlocks
    vTaskDelete(nullptr);
}

// An SD call failed mid-session. Observed failure mode on the RejsaCAN: the card
// stops answering CMD13 (SEND_STATUS) under sustained write load — on two
// different cards and both Arduino cores — and a reboot always brings it back.
// So instead of latching "error" on the first bad write, remount and resume the
// same session with fresh part files (bounded attempts, linear backoff). The
// failed chunk is still in the caller's buffer and is re-written after we
// return; the rings keep absorbing frames while we're remounting, so a
// sub-second recovery usually loses nothing.
//
// A stream whose file was open when the failure hit moves to a fresh part — its
// on-card tail ends at the last fsync, possibly mid-line, so appending is
// unsafe. A stream whose file was already closed (a part-roll open that failed)
// retries the same, never-created part number instead of skipping one.
static void sdRecoverOrFail(const char* op) {
    if (g_sd_raw.file)  g_sd_raw.part = g_sd_raw.part + 1;
    if (g_sd_json.file) g_sd_json.part = g_sd_json.part + 1;
    for (int attempt = 1; attempt <= SD_RECOVER_ATTEMPTS; attempt++) {
        g_sd_raw.file.close();
        g_sd_json.file.close();
        SD.end();
        vTaskDelay(pdMS_TO_TICKS(SD_RECOVER_DELAY_MS * attempt));
        if (!SD.begin(SD_CS_PIN, SPI, SD_SPI_HZ)) continue;
        if (!sdOpenPart(g_sd_raw))  continue;
        if (!sdOpenPart(g_sd_json)) continue;
        g_sd.recoveries = g_sd.recoveries + 1;
        return;
    }
    sdFail(op);   // never returns
}

// Drain one stream: pull a chunk from its ring and write it. Batch: drain only
// once a full chunk is waiting, or when the flush deadline arrives (so trickle
// data still lands within ~1 s). Short write bursts leave the card idle between
// them, instead of the continuous 512-byte-at-a-time program cycle that
// provoked mid-write card lockups. If a write fails, the chunk is still in buf
// after the remount, so the retry re-lands it — no data lost.
static bool sdDrainStream(SdStream& s, bool flush_due, uint8_t* buf) {
    if (!flush_due && xStreamBufferBytesAvailable(s.sb) < SD_WRITE_CHUNK_BYTES)
        return false;
    size_t n = xStreamBufferReceive(s.sb, buf, SD_WRITE_CHUNK_BYTES, 0);
    if (!n) return false;
    if (s.file.write(buf, n) != n) {
        sdRecoverOrFail(s.write_op);
        if (s.file.write(buf, n) != n) sdFail(s.write_op);
    }
    s.part_bytes += n;
    sd_total_bytes += n;
    return true;
}

// Roll to the next part once the current one reaches SD_MAX_PART_BYTES, so no
// single file grows unbounded.
static void sdRollIfDue(SdStream& s) {
    if (s.part_bytes < SD_MAX_PART_BYTES) return;
    s.file.flush();
    s.file.close();
    s.part = s.part + 1;
    if (!sdOpenPart(s)) sdRecoverOrFail(s.open_op);
}

// Append the session's start SOC to the folder name, requested by the loop task
// once the first BMS SOC frame was decoded. Both parts are closed first —
// renaming a directory with files open under it is unsafe on FatFs — and bumped
// to a fresh part so reopening (FILE_WRITE truncates) can't wipe the part just
// written. If the rename itself fails, logging continues under the old name: the
// suffix is a browsing convenience, not correctness. Writer task, under mutex.
static void sdApplyRename() {
    int soc = g_sd_pending_soc;
    g_sd_rename_pending = false;
    if (soc < 0) return;
    char newdir[24];
    sessionDirNameSoc(newdir, sizeof newdir, g_sd.session, soc);

    g_sd_raw.file.flush();  g_sd_raw.file.close();
    g_sd_json.file.flush(); g_sd_json.file.close();
    g_sd_raw.part  = g_sd_raw.part + 1;
    g_sd_json.part = g_sd_json.part + 1;
    if (SD.rename(g_sd.dir, newdir))
        strlcpy(g_sd.dir, newdir, sizeof g_sd.dir);
    // sdOpenPart now targets g_sd.dir (renamed on success, unchanged on failure).
    if (!sdOpenPart(g_sd_raw))  sdRecoverOrFail(g_sd_raw.open_op);
    if (!sdOpenPart(g_sd_json)) sdRecoverOrFail(g_sd_json.open_op);
}

static void sdWriterTask(void*) {
    static uint8_t buf[SD_WRITE_CHUNK_BYTES];   // static — doesn't fit the task stack
    uint32_t last_flush = millis();
    uint32_t last_free  = millis() - SD_FREE_CHECK_MS;   // check on first idle

    bool session_open = false;

    for (;;) {
        if (!session_open) {
            if (!g_sd_session_wanted) { vTaskDelay(pdMS_TO_TICKS(20)); continue; }
            xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
            if (!sdStartSession()) sdFail("start_session");   // never returns
            session_open = true;
            g_sd.state   = "logging";
            xSemaphoreGive(g_sd_mutex);
        }
        bool flush_due = (millis() - last_flush >= SD_FLUSH_MS);

        xSemaphoreTake(g_sd_mutex, portMAX_DELAY);
        if (g_sd_rename_pending) sdApplyRename();
        bool did = sdDrainStream(g_sd_raw, flush_due, buf);
        did     |= sdDrainStream(g_sd_json, flush_due, buf);
        g_sd.kb_written = (uint32_t)(sd_total_bytes >> 10);

        sdRollIfDue(g_sd_raw);
        sdRollIfDue(g_sd_json);

        if (flush_due) {
            last_flush = millis();
            g_sd_raw.file.flush();
            g_sd_json.file.flush();
        }
        if (millis() - last_free >= SD_FREE_CHECK_MS) {
            last_free = millis();
            sdUpdateFree();
        }
        xSemaphoreGive(g_sd_mutex);

        if (!did) vTaskDelay(pdMS_TO_TICKS(20));   // both rings empty — yield
    }
}

static bool sdInitRing(SdStream& s) {
    s.storage = (uint8_t*) heap_caps_malloc(s.ring_bytes + 1, MALLOC_CAP_SPIRAM);
    if (!s.storage) return false;
    s.sb = xStreamBufferCreateStatic(s.ring_bytes, 1, s.storage, &s.sb_struct);
    return s.sb != nullptr;
}

// SD.begin() collapses every failure into `false`. Re-run the mount by hand
// to get FatFs's FRESULT and tell "nothing answered" apart from a card that
// answers but can't be read or has no FAT volume. exFAT isn't compiled into
// the Arduino core, so factory-formatted SDXC (>32 GB) cards land on
// no_filesystem. State names follow the FRESULT (FR_DISK_ERR → disk_error).
// Returns nullptr if the mount succeeds on this second try.
static const char* sdProbeFailure() {
    static char other[16];
    uint8_t pdrv = sdcard_init(SD_CS_PIN, &SPI, SD_SPI_HZ);
    if (pdrv == 0xFF) return "no_card";
    FATFS* fs = (FATFS*) malloc(sizeof(FATFS));   // ~4.6 KB: keep off setup's stack
    FRESULT r = FR_NOT_ENOUGH_CORE;
    char drv[3] = {(char)('0' + pdrv), ':', 0};
    if (fs) { r = f_mount(fs, drv, 1); f_mount(nullptr, drv, 0); free(fs); }
    sdcard_uninit(pdrv);
    switch (r) {
        case FR_OK:            return nullptr;          // mounted this time — retry SD.begin
        case FR_NOT_READY:     return "no_card";        // card init failed / no card
        case FR_DISK_ERR:      return "disk_error";     // answered, sector read failed
        case FR_NO_FILESYSTEM: return "no_filesystem";  // unformatted or exFAT
        default:
            snprintf(other, sizeof other, "mount_err_%d", (int) r);
            return other;
    }
}

// Probe the card once and, only on success, mount + spawn the writer
// (the session itself opens on the first CAN frame — see g_sd_session_wanted).
// Called from setup(); leaves the feature dormant (g_sd_active stays false) on
// any failure so the firmware behaves exactly as a card-less tap. Boot failures
// latch state="error" with a fail_op right here — sdFail() self-deletes the
// calling task, so it must never run on the setup/loop task.
static void sdInit() {
    g_sd_mutex = xSemaphoreCreateMutex();
    if (!g_sd_mutex || !sdInitRing(g_sd_raw) || !sdInitRing(g_sd_json)) {
        g_sd.fail_op = "ring_alloc";
        g_sd.state   = "error";
        return;
    }

    SPI.begin(SD_SCK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
    if (!SD.begin(SD_CS_PIN, SPI, SD_SPI_HZ)) {
        const char* why = sdProbeFailure();
        if (why || !SD.begin(SD_CS_PIN, SPI, SD_SPI_HZ)) {
            g_sd.state = why ? why : "no_card";
            return;
        }
    }

    g_sd.state = "waiting";
    xTaskCreatePinnedToCore(sdWriterTask, "sdwriter", 8192, nullptr, 1, nullptr, 0);
    g_sd_active = true;   // arm the producer last, once everything is ready
}

#endif  // HAS_SD

// ── LED status indicator ──────────────────────────────────────────────────────
// Single-LED boards (Adafruit Feather S3 NeoPixel) colour-code state on one
// pixel:
//   Red blink     — CAN driver failed to initialize
//   Amber blink   — No Wi-Fi up at all (AP failed and STA not connected)
//   Dim white     — Alive, no CAN frames received recently
//   Green blink   — CAN frames arriving (toggles on bus activity)
//
// Dual-LED boards (RejsaCAN-ESP32-S3) split the state across two pins:
//   Yellow slow blink — No Wi-Fi (takes priority over the Kelly heartbeat)
//   Yellow flicker    — Kelly serial traffic arriving (ENABLE_KELLY builds only)
//   Yellow off        — Network OK, no Kelly traffic (or non-Kelly build)
//   Blue blink        — CAN frames arriving
//   Blue off          — No frames recently (green power LED still shows alive)
//
// On boards without any user LED (LilyGo T-2CAN), the calls are no-ops.

#define LED_BLINK_MS         50
#define LED_ACTIVE_MS        200
#define WARN_BLINK_SLOW_MS   500   // no WiFi

static uint32_t g_led_last_toggle = 0;
static bool     g_led_on = false;

static inline void ledInit() {
#if LED_IS_NEOPIXEL
    pinMode(LED_POWER_PIN, OUTPUT);
    digitalWrite(LED_POWER_PIN, HIGH);   // enable NeoPixel power rail
#elif LED_IS_DUAL_GPIO
    pinMode(YELLOW_LED_PIN, OUTPUT);
    pinMode(BLUE_LED_PIN, OUTPUT);
    digitalWrite(YELLOW_LED_PIN, LOW);
    digitalWrite(BLUE_LED_PIN, LOW);
#endif
}

static inline void ledWrite(uint8_t r, uint8_t g, uint8_t b) {
#if LED_IS_NEOPIXEL
  #if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
    rgbLedWrite(LED_PIN, r, g, b);
  #else
    neopixelWrite(LED_PIN, r, g, b);
  #endif
#else
    // Dual-GPIO and no-LED boards: updateLed() drives the pins directly (dual)
    // or there's nothing to drive (none).
    (void)r; (void)g; (void)b;
#endif
}

void updateLed() {
#if LED_IS_DUAL_GPIO
    uint32_t now = millis();

    // Yellow channel. Slow-blinks the one warning worth keeping (No-WiFi);
    // otherwise, on Kelly builds, mirrors the blue channel as a Kelly serial
    // heartbeat. No-WiFi wins when both apply.
    uint32_t warn_period_ms = 0;
#if !defined(NO_WIFI)
    if (!g_ap_running && WiFi.status() != WL_CONNECTED) {
        warn_period_ms = WARN_BLINK_SLOW_MS;
    }
#endif
    static uint32_t warn_last_toggle = 0;
    static bool     warn_on = false;
    if (warn_period_ms > 0) {
        if (now - warn_last_toggle >= warn_period_ms) {
            warn_last_toggle = now;
            warn_on = !warn_on;
        }
        digitalWrite(YELLOW_LED_PIN, warn_on ? HIGH : LOW);
    } else {
        warn_on = false;
#if defined(ENABLE_KELLY)
        // Kelly heartbeat: same active/toggle pattern as the blue CAN channel,
        // driven by the last good 16-byte reply instead of a CAN frame.
        bool kelly_active = (g_kelly_frames_ok > 0) &&
                            (now - g_kelly_last_frame_ms < LED_ACTIVE_MS);
        static uint32_t kelly_led_toggle = 0;
        static bool     kelly_led_on = false;
        if (kelly_active) {
            if (now - kelly_led_toggle >= LED_BLINK_MS) {
                kelly_led_toggle = now;
                kelly_led_on = !kelly_led_on;
            }
            digitalWrite(YELLOW_LED_PIN, kelly_led_on ? HIGH : LOW);
        } else {
            digitalWrite(YELLOW_LED_PIN, LOW);
            kelly_led_on = false;
        }
#else
        digitalWrite(YELLOW_LED_PIN, LOW);
#endif
    }

    // Blue activity channel. The board's green power LED already signals
    // "alive", so blue stays off until bus traffic appears.
    bool active = (g_frames_rx > 0) && (now - g_last_frame_ms < LED_ACTIVE_MS);
    static uint32_t act_last_toggle = 0;
    static bool     act_on = false;
    if (active) {
        if (now - act_last_toggle >= LED_BLINK_MS) {
            act_last_toggle = now;
            act_on = !act_on;
        }
        digitalWrite(BLUE_LED_PIN, act_on ? HIGH : LOW);
    } else {
        digitalWrite(BLUE_LED_PIN, LOW);
        act_on = false;
    }
    return;
#else
    uint32_t now = millis();
    bool toggle = (now - g_led_last_toggle) >= LED_BLINK_MS;

    if (!g_can_initialized) {
        if (toggle) { g_led_last_toggle = now; g_led_on = !g_led_on; }
        ledWrite(g_led_on ? 32 : 0, 0, 0);
        return;
    }
#if !defined(NO_WIFI)
    if (!g_ap_running && WiFi.status() != WL_CONNECTED) {
        if (toggle) { g_led_last_toggle = now; g_led_on = !g_led_on; }
        ledWrite(g_led_on ? 24 : 0, g_led_on ? 12 : 0, 0);
        return;
    }
#endif
    bool active = (g_frames_rx > 0) && (now - g_last_frame_ms < LED_ACTIVE_MS);
    if (!active) {
        ledWrite(4, 4, 4);
        g_led_on = false;
        g_led_last_toggle = now;
        return;
    }
    if (toggle) {
        g_led_last_toggle = now;
        g_led_on = !g_led_on;
    }
    ledWrite(0, g_led_on ? 32 : 0, 0);
#endif
}

#if defined(HAS_VIN_SENSE)
// Sample the 12 V input rail every ~500 ms. analogReadMilliVolts() applies
// the ADC's eFuse calibration; we oversample 16× to knock the LSB noise down.
// The divider scales the pin reading back up to the actual VCC.
static void updateVinSense() {
    static uint32_t last_ms = 0;
    uint32_t now = millis();
    if (now - last_ms < 500) return;
    last_ms = now;
    uint32_t sum_mv = 0;
    for (int i = 0; i < 16; i++) sum_mv += analogReadMilliVolts(VIN_SENSE_PIN);
    float pin_mv = sum_mv / 16.0f;
    g_vin_v = (pin_mv * VIN_DIVIDER_NUM / VIN_DIVIDER_DEN) / 1000.0f;
}
#endif

// ── CAN bus-off recovery ──────────────────────────────────────────────────────
// Sustained bus errors (shorted wiring, bitrate mismatch while transmitting)
// drive the TWAI controller bus-off, where it stays until software intervenes
// — without this, capture is dead until a power cycle. Poll the driver state
// and walk it back: BUS_OFF → initiate recovery (the controller waits out
// 128×11 recessive bits), which completes into STOPPED → start again.
//
// The MCP2515 (can1) deliberately has no equivalent. Both controllers are
// listen-only by default (§ above) and can't reach bus-off at all in that
// mode. The gap only matters under -DCAN_ALLOW_TX, where both can transmit:
// there, the MCP2515 recovers from bus-off automatically in hardware, while
// the TWAI peripheral needs this software-initiated recovery step. Its error
// state is observable via tec/rec/eflg in the /json mcp2515 block.

static void canRecoveryTick() {
    static uint32_t last_ms = 0;
    uint32_t now = millis();
    if (!g_can_initialized || now - last_ms < 1000) return;
    last_ms = now;
    twai_status_info_t si;
    if (twai_get_status_info(&si) != ESP_OK) return;
    if (si.state == TWAI_STATE_BUS_OFF) {
        if (twai_initiate_recovery() == ESP_OK) g_can_recoveries++;
    } else if (si.state == TWAI_STATE_STOPPED) {
        twai_start();
    }
}

#if defined(AUTOSHUTDOWN)
// ── Energy-saving deep sleep ──────────────────────────────────────────────────
// A parked tractor (or bench setup) produces no CAN traffic, so there's
// nothing to log. Deep sleep + wake-on-CAN needs nothing board-specific: any
// board's CAN_RX_PIN can be an ext0 wake source (0–21 are RTC-capable on the
// S3, and every board map here picks one in that range).
//
// Wake source is CAN traffic only (ext0 on CAN_RX: the first dominant bit
// pulls the line low). There is deliberately no voltage-rise wake: on the
// RejsaCAN, the tractor's measured 12 V rail is ~12.4 V key-off / ~12.7 V
// key-on (issue #41 comments), both below the comparator's assumed on/off
// thresholds (~13.0/13.7 V for the genuine R4=91k board), so SENSE_V_DIG would
// not reliably fire even at key-on, let alone during a charge session. CAN
// wake covers both cases: ECUs broadcast at key-on, and the charger/BMS
// broadcast during charging.
//
// TENTATIVE: assumes gpio_hold_en() holds a non-RTC digital output through
// deep sleep on the S3, and that ext0 wakes with the transceiver left in
// normal mode (RS held LOW, not standby) — neither is bench-verified yet.
#define CAN_QUIET_SLEEP_MS   (10UL * 60UL * 1000UL)   // 10 min of silence

static void checkCanQuietSleep() {
    uint32_t now = millis();
    if (now - g_last_frame_ms < CAN_QUIET_SLEEP_MS) return;
    // A live web client defers sleep too: pulling files off the card over WiFi
    // is exactly the parked-tractor case, and CAN is silent then, so without
    // this the board would sleep out from under a download. handleNotFound is
    // excluded (see noteHttpActivity), so idle captive-portal probes don't pin
    // it awake.
    if (now - g_last_http_ms < CAN_QUIET_SLEEP_MS) return;

    WiFi.mode(WIFI_OFF);
    BLEDevice::deinit(true);
    twai_stop();
    twai_driver_uninstall();

#if defined(BOARD_REJSACAN)
    // RejsaCAN-only: these pins are firmware-driven and float during deep
    // sleep unless held, which would cause real problems on this board —
    // CAN_RS floating drops the transceiver into slope-control mode (mangles
    // frames, including the one meant to wake us) and FORCE_ON floating risks
    // a spurious auto-shutdown edge. The other boards don't define these pins
    // (transceiver mode is fixed in hardware, no auto-shutdown circuit), so
    // there's nothing to hold there.
    digitalWrite(YELLOW_LED_PIN, LOW);
    digitalWrite(BLUE_LED_PIN, LOW);
    gpio_hold_en(CAN_RS_PIN);
    gpio_hold_en(FORCE_ON_PIN);
    gpio_hold_en(YELLOW_LED_PIN);
    gpio_hold_en(BLUE_LED_PIN);
    gpio_deep_sleep_hold_en();
#endif

    esp_sleep_enable_ext0_wakeup(CAN_RX_PIN, 0 /*wake when pulled LOW*/);
    esp_deep_sleep_start();
    // Never returns — waking from deep sleep is a full reboot back into setup().
}
#endif

// ── Helpers ───────────────────────────────────────────────────────────────────

static inline uint16_t be16(uint8_t hi, uint8_t lo) {
    return ((uint16_t)hi << 8) | lo;
}

static inline uint16_t le16(uint8_t lo, uint8_t hi) {
    return ((uint16_t)hi << 8) | lo;
}

static bool allZero(const uint8_t* d) {
    for (int i = 0; i < 8; i++) if (d[i]) return false;
    return true;
}

// ── CAN decoder ───────────────────────────────────────────────────────────────

void decodeCAN(uint32_t can_id, const uint8_t* raw, uint8_t len) {
    uint8_t d[8] = {};
    memcpy(d, raw, len < 8 ? len : 8);

    uint8_t  src = can_id & 0xFF;
    uint8_t  pf  = (can_id >> 16) & 0xFF;
    uint8_t  ps  = (can_id >> 8)  & 0xFF;
    uint16_t pgn = ((uint16_t)pf << 8) | (pf >= 0xF0 ? ps : 0);

    // Count any frame from a known source as decoded, before the per-PGN
    // decoders below — they often early-return on all-zero idle frames.
    if (src == SRC_BMS || src == SRC_BMS_CHGR_IF || src == SRC_CHARGER ||
        src == SRC_VEHICLE || src == SRC_MOTOR || src == SRC_DASH)
        g_frames_decoded++;

    if (src == SRC_BMS) {

        if (pgn >= PGN_CELL_FIRST && pgn <= PGN_CELL_LAST) {
            if (allZero(d)) return;
            int base = (pgn - PGN_CELL_FIRST) * 4;
            for (int slot = 0; slot < 4; slot++) {
                int idx = base + slot;
                if (idx >= NUM_CELLS) break;
                uint16_t mv = be16(d[2*slot], d[2*slot+1]);
                if (mv && mv != 0xFFFF)
                    g_cell_v[idx] = mv / 1000.0f;
            }

        } else if (pgn >= PGN_TEMP_FIRST && pgn <= PGN_TEMP_LAST) {
            if (allZero(d)) return;
            int base = (pgn - PGN_TEMP_FIRST) * 8;
            for (int slot = 0; slot < 8; slot++) {
                int idx = base + slot;
                if (idx >= NUM_TEMPS) break;
                if (d[slot] && d[slot] != 0xFF)
                    g_temp_c[idx] = (float)(d[slot] - TEMP_OFFSET_C);
            }

        } else if (pgn == PGN_F100) {
            if (allZero(d)) return;
            uint16_t raw_cur = be16(d[2], d[3]);
            // Sign convention: positive = charging, negative = discharging.
            float amps  = -((int32_t)raw_cur - PACK_CURRENT_BIAS_RAW) * PACK_CURRENT_LSB_A;
            // Pack voltage is one BE-16 field at 0.1 V/bit. The 60-84 V
            // operating window keeps d[0] at 0x02/0x03, which can make it
            // masquerade as a range-selector byte plus 8-bit voltage.
            float volts = be16(d[0], d[1]) * PACK_VOLTAGE_LSB_V;
            g_pack.voltage_v   = volts;
            g_pack.current_raw = raw_cur;
            g_pack.current_a   = amps;
            g_pack.power_w     = volts * amps;
            g_pack.soc_raw     = d[4];
            g_pack.soc_pct     = d[4] * 0.4f - 0.8f;
            if (isnan(g_session_soc_start_pct)) {
                g_session_soc_start_pct = g_pack.soc_pct;
#if defined(HAS_SD)
                // Ask the writer task to append this start SOC to the folder
                // name (see sdApplyRename). Once per session; a no-op if the
                // card isn't logging.
                if (g_sd_active && !g_sd_rename_pending) {
                    g_sd_pending_soc    = socToSuffix(g_pack.soc_pct);
                    g_sd_rename_pending = true;
                }
#endif
            }

            // Integrate power into session energy counters
            uint32_t now = millis();
            if (g_session_last_ms != 0) {
                uint32_t dt_ms = now - g_session_last_ms;
                float dt_s = dt_ms / 1000.0f;
                if (dt_s > 0 && dt_s < 5.0f) {   // sanity: skip bus-silent gaps
                    g_session_active_ms += dt_ms;
                    // power_w: positive = charging, negative = discharging
                    float wh = g_pack.power_w * dt_s / 3600.0f;
                    if (wh > 0) g_session_wh_charged += wh;
                    else        g_session_wh_drawn   += -wh;
                }
            }
            g_session_last_ms = now;

        } else if (pgn == PGN_F102) {
            if (allZero(d)) return;
            uint16_t max_mv = be16(d[0], d[1]);
            uint16_t min_mv = be16(d[2], d[3]);
            if (!max_mv || !min_mv) return;
            g_pack.cell_max_mv             = max_mv;
            g_pack.cell_min_mv             = min_mv;
            g_pack.cell_spread_mv          = max_mv - min_mv;
            g_pack.cell_max_n              = d[4];
            g_pack.cell_min_n              = d[5];
            g_pack.cell_spread_mv_reported = d[7];
            g_pack.v_estimate = 20.0f * (max_mv + min_mv) / 2.0f / 1000.0f;

        } else if (pgn == PGN_F104) {
            if (allZero(d) || d[0] == 0xFF || d[1] == 0xFF) return;
            g_pack.temp_max_c   = (int8_t)(d[0] - TEMP_OFFSET_C);
            g_pack.temp_min_c   = (int8_t)(d[1] - TEMP_OFFSET_C);
            g_pack.temp_max_n   = d[2];
            g_pack.temp_min_n   = d[3];
            g_pack.temp_spread_c = (int8_t)d[4];

        } else if (pgn == PGN_F106) {
            if (allZero(d)) return;
            g_bms_state.byte0 = d[0];
            g_bms_state.byte1 = d[1];
            g_bms_state.valid = true;

        } else if (pgn == PGN_F107) {
            if (allZero(d)) return;
            g_bms_limit.last_seen_ms = millis();
            g_bms_limit.discharge_a = be16(d[0], d[1]) * LIMIT_CURRENT_LSB_A;
            g_bms_limit.charge_a    = be16(d[2], d[3]) * LIMIT_CURRENT_LSB_A;
            g_bms_limit.charge_power_extra_w = be16(d[6], d[7]) * LIMIT_POWER_EXTRA_LSB_W;
            g_bms_limit.mode  = d[4];
            g_bms_limit.byte5 = d[5];
            g_bms_limit.valid = true;

        } else if (pgn == PGN_F108) {
            // F108 is a continuous bitmap broadcast: an all-zero frame means
            // "no faults" and must clear previously latched codes, so there
            // is deliberately no allZero() skip here.
            memcpy(g_bms_faults.bytes, d, 8);
            g_bms_faults.active_codes_mask = 0;
            for (int bi = 0; bi < 7; bi++) {
                for (int bit = 0; bit < 8; bit++) {
                    uint8_t code = FAULT_BYTES_0_TO_6[bi][bit];
                    if (code && ((d[bi] >> bit) & 1))
                        g_bms_faults.active_codes_mask |= (1ULL << (code - 100));
                }
            }
            for (int bit = 0; bit < 8; bit++) {
                uint8_t code = FAULT_BYTE7[bit];
                if (code && ((d[7] >> bit) & 1))
                    g_bms_faults.active_codes_mask |= (1ULL << (code - 100));
            }
            g_bms_faults.any_fault = g_bms_faults.active_codes_mask != 0;
        }

    } else if (src == SRC_VEHICLE && pgn == PGN_F100) {
        g_vc_state = d[0];

    } else if (src == SRC_MOTOR && pgn == PGN_FF21) {
        uint16_t rpm_raw  = le16(d[2], d[3]);
        int      rpm_mag  = (int)rpm_raw - RPM_BIAS;
        // Raw can jitter a bit below the zero-RPM bias at standstill; without
        // the clamp the uint16_t cast below would wrap a small negative to
        // ~65000 RPM (and a garbage speed).
        if (rpm_mag < 0) rpm_mag = 0;
        uint8_t  fnr      = d[7] & 0x0F;
        int8_t   dir      = (fnr == 0x4) ? 1 : (fnr == 0x8) ? -1 : 0;
        g_motor.rpm_magnitude      = (uint16_t)rpm_mag;
        g_motor.rpm_signed         = dir * rpm_mag;
        g_motor.direction          = dir;
        g_motor.range         = ((d[7] >> 4) & 0x0F) + 1;
        g_motor.current_a        = le16(d[0], d[1]);
        if (d[4]) g_motor.controller_temp_c = (int8_t)(d[4] - TEMP_OFFSET_C);
        if (d[5]) g_motor.motor_temp_c      = (int8_t)(d[5] - TEMP_OFFSET_C);
        g_motor.valid = true;
        g_motor.last_seen_ms = millis();

    } else if (src == SRC_DASH && pgn == PGN_FF21) {
        g_dash_alive = d[0];

    } else if (src == SRC_MOTOR && pgn == PGN_FECA) {
        uint32_t spn = d[2] | ((uint32_t)d[3] << 8)
                       | (((uint32_t)(d[4] >> 5) & 0x07) << 16);
        uint8_t fmi = d[4] & 0x1F;
        bool active = (spn || fmi);
        if (!d[0] && !d[1] && !active) {
            // Healthy idle — clear any previously latched DTC so the JSON
            // reports "presently inactive", not "last fault ever observed".
            g_dm1 = Dm1State();
            return;
        }
        g_dm1.lamp_byte0 = d[0];
        g_dm1.lamp_byte1 = d[1];
        g_dm1.dtc_spn    = spn;
        g_dm1.dtc_fmi    = fmi;
        g_dm1.dtc_cm     = (d[5] >> 7) & 0x01;
        g_dm1.dtc_oc     = d[5] & 0x7F;
        g_dm1.valid      = true;

    } else if (src == SRC_CHARGER && pgn == PGN_FF50) {
        if (allZero(d)) return;
        // Standard Elcon/TC charger status frame: BE-16 output voltage and
        // BE-16 output current (0.1/bit each), then a fault-flag byte
        // (CHGR_FLAG_*; 0x00 = actively delivering). Voltage reads the
        // charger's own output terminals — it equals pack V only while
        // delivering, so consumers gate any pack-V use on flags == 0.
        g_charger.v_raw     = be16(d[0], d[1]);
        g_charger.i_raw     = be16(d[2], d[3]);
        g_charger.flags     = d[4];
        g_charger.voltage_v = g_charger.v_raw * PACK_VOLTAGE_LSB_V;
        g_charger.current_a = g_charger.i_raw * CHARGER_I_LSB_A;
        g_charger.valid = true;

    } else if (src == SRC_BMS_CHGR_IF && pgn == PGN_PROP_0600) {
        uint16_t v_set = be16(d[0], d[1]);
        uint16_t i_set = be16(d[2], d[3]);
        g_chgr_cmd.enable = d[4];
        if (v_set || i_set) {
            g_chgr_cmd.voltage_v = v_set * 0.1f;
            g_chgr_cmd.current_a = i_set * 0.1f;
            g_chgr_cmd.v_raw     = v_set;
            g_chgr_cmd.i_raw     = i_set;
        } else {
            // Idle frame: V=0, I=0, enable=1 — clear the setpoint so the JSON
            // emits enable only, instead of freezing on the last active values.
            g_chgr_cmd.voltage_v = NAN;
            g_chgr_cmd.current_a = NAN;
            g_chgr_cmd.v_raw     = 0;
            g_chgr_cmd.i_raw     = 0;
        }
        g_chgr_cmd.valid = true;
    }
}

// ── Kelly e-hydraulic pump monitor (opt-in) ─────────────────────────────────────
#if defined(ENABLE_KELLY)
// Read-only serial monitor for the Kelly KLS pump controller on UART1. Ports the
// ETS protocol from kelly/solectrac-kelly-monitor.py: 8N1, three zero-data
// monitor queries 0x3A/0x3B/0x3C, each answered by [CMD,0x10,<16 data>,CHK]; the
// three 16-byte replies concatenate into a 48-byte block. Polling is a
// cooperative state machine so loop() never blocks. See kelly/README.md.

// UART1 is the Kelly port and nothing else, so name it for what is on the far
// end rather than for the peripheral index.
static HardwareSerial &kelly = Serial1;

// The Kelly transmits at its documented 19200 baud — fixed, no sweep; CONFIRMED
// by sustained ~99% frame success. An earlier ~19,900 figure (crystal-referenced
// edge timing) was measured through a doubly-corrupted receive path — an
// Arduino core 2.0.x firmware bug (fixed by the pioarduino/core-3.x platform,
// see platformio.ini) on top of the noisy RXD0 console pad (GPIO44, since
// moved to GPIO47/48) — and is void. The full story is in kelly/README.md
// §"Actual line rate".
static const uint32_t KELLY_BAUD = 19200;
static const uint8_t  KELLY_MON_CMDS[3]      = {0x3A, 0x3B, 0x3C};
static const uint32_t KELLY_POLL_INTERVAL_MS = 40;     // gap between individual queries
static const uint32_t KELLY_CMD_TIMEOUT_MS   = 600;    // per-command reply wait
                                                       // (matches the Python
                                                       // monitor's 0.6 s; the
                                                       // Kelly's turnaround plus
                                                       // loop latency exceeds a
                                                       // short window)
static const uint32_t KELLY_STALE_MS         = 5000;   // JSON freshness window (a
                                                       // little headroom over the
                                                       // observed worst-case gap)
static const uint32_t KELLY_FLASH_TIMEOUT_MS = 250;    // per flash-read exchange
                                                       // (a live link answers in
                                                       // ms; short so the whole
                                                       // burst is bounded)

// Display-only fault names by error_status bit (0..15). Kept in the renderer per
// project convention; the encoding (BE u16 @ block offset 16) is the protocol
// fact. Mirrors ERROR_NAMES in solectrac-kelly-monitor.py.
static const char* const KELLY_ERROR_NAMES[16] = {
    "Identify Err", "Over Volt", "Low Volt", "Reserved",
    "Locking", "V+ Err", "Overtemp", "High Pedel",
    "Reserved", "Reset Error", "Pedel Error", "Hall Sensor Error",
    "Reserved", "Emergency Rev Err", "Motor OverTemp Err", "Current Meter Err",
};

// Read-only by construction. Only two command sets ever reach the wire:
//   * kellySendQuery below — the three zero-data monitor queries (0x3A/3B/3C).
//   * kellyReadFlash below — a flash-session OPEN (0xF1) and block READs (0xF2),
//     for the on-demand /kelly/config dump.
// The write/burn/erase commands (0xF3/0xF4/0xB1..0xB4) are never emitted, so the
// firmware can read configuration but cannot alter it — mirroring the allowlists
// in the Python monitor and dump-config tools. Opening a flash session is benign:
// the official app does it on every connect to detect the model, and it clears
// when the controller powers off (no close is sent — 0xF4 doubles as the burn).
static bool kellyIsMonitorCmd(uint8_t cmd) {
    return cmd == 0x3A || cmd == 0x3B || cmd == 0x3C;
}
static void kellySendQuery(uint8_t cmd) {
    if (!kellyIsMonitorCmd(cmd)) return;          // refuse anything else
    const uint8_t frame[3] = {cmd, 0x00, cmd};    // [CMD, LEN=0, CHK=CMD]
    kelly.write(frame, sizeof(frame));
}

// Decode the 48-byte block into g_kelly. Offsets and raw (unscaled) semantics
// mirror Monitor.decode; only offsets 0..21 are defined by the protocol.
static void kellyDecodeBlock(const uint8_t* b) {
    g_kelly.tps_pedal         = b[0];
    g_kelly.brake_pedal       = b[1];
    g_kelly.brake_switch      = b[2];
    g_kelly.foot_switch       = b[3];
    g_kelly.forward_switch    = b[4];
    g_kelly.reverse_switch    = b[5];
    g_kelly.hall_a            = b[6];
    g_kelly.hall_b            = b[7];
    g_kelly.hall_c            = b[8];
    g_kelly.b_plus_v          = b[9];
    g_kelly.motor_temp_c      = b[10];   // raw byte, as the Python decode leaves it
    g_kelly.controller_temp_c = b[11];
    g_kelly.set_direction     = b[12];
    g_kelly.actual_direction  = b[13];
    g_kelly.brake_switch2     = b[14];
    g_kelly.low_speed         = b[15];
    g_kelly.error_status      = (uint16_t(b[16]) << 8) | b[17];   // big-endian
    g_kelly_err_seen         |= g_kelly.error_status;
    g_kelly.motor_speed_rpm   = (uint16_t(b[18]) << 8) | b[19];
    g_kelly.phase_current_a   = (uint16_t(b[20]) << 8) | b[21];
    g_kelly.valid             = true;
    g_kelly.last_seen_ms      = millis();
}


void kellyInit() {
    // kelly.begin(baud, config, rxPin, txPin). The Kelly runs at a fixed 19200.
    kelly.begin(KELLY_BAUD, SERIAL_8N1, KELLY_RXD_PIN, KELLY_TXD_PIN);
}

// Fault-tolerant poller. Rotates through the monitor commands one at a time,
// caching each good reply in its own 16-byte slot with a timestamp. The decoded
// reading is rebuilt whenever every needed slot is recently fresh — so a single
// corrupted reply (EMI, a marginally-off baud) only delays that one slot instead
// of dropping the whole reading and flickering the card. Only 0x3A and 0x3B are
// polled: their 32 bytes carry every field kellyDecodeBlock reads (offsets
// 0..21); 0x3C's bytes are unused, so skipping it halves the frames per reading.
static const uint8_t KELLY_N_POLL = 2;   // poll KELLY_MON_CMDS[0..1] = 0x3A, 0x3B
void kellyPoll() {
    static enum { KIDLE, KWAIT } state = KIDLE;
    static uint8_t  block[KELLY_N_POLL * 16];
    static uint32_t slot_ms[KELLY_N_POLL] = {0};   // when each slot last refreshed
    static uint8_t  rxbuf[40];
    static uint8_t  rxlen  = 0;
    static uint8_t  cur    = 0;      // command index currently in flight
    static uint32_t next_ms = 0;     // earliest time to send the next query
    static uint32_t sent_ms = 0;     // when the current query went out
    static uint32_t sent_rx_total = 0;   // g_kelly_rx_total when the query went out

    uint32_t now = millis();

    if (state == KIDLE) {
        if (now < next_ms) return;
        rxlen = 0;
        while (kelly.available()) kelly.read();   // drop stale bytes
        g_kelly_polls++;
        kellySendQuery(KELLY_MON_CMDS[cur]);
        sent_ms = now;
        sent_rx_total = g_kelly_rx_total;
        state   = KWAIT;
        return;
    }

    // KWAIT: gather the reply for command `cur`, resync on [CMD, 0x10, <16>, CHK].
    while (kelly.available() && rxlen < sizeof(rxbuf)) {
        rxbuf[rxlen++] = (uint8_t)kelly.read();
        g_kelly_rx_total++;
    }
    if (rxlen > 0) {   // snapshot for /json kelly_link
        g_kelly_last_rx_len = rxlen < 32 ? rxlen : 32;
        memcpy(g_kelly_last_rx, rxbuf, g_kelly_last_rx_len);
    }
    uint8_t cmd = KELLY_MON_CMDS[cur];
    for (int i = 0; i + 19 <= rxlen; i++) {
        if (rxbuf[i] != cmd || rxbuf[i + 1] != 0x10) continue;
        uint16_t sum = cmd + 0x10;
        for (int j = 0; j < 16; j++) sum += rxbuf[i + 2 + j];
        if ((sum & 0xFF) != rxbuf[i + 18]) continue;   // bad frame: keep scanning
        // Good reply — cache this slot.
        g_kelly_frames_ok++;
        g_kelly_last_frame_ms = now;   // drives the yellow LED heartbeat
        memcpy(&block[cur * 16], &rxbuf[i + 2], 16);
        slot_ms[cur] = now ? now : 1;
        // Rebuild the reading if every slot is populated and recently fresh.
        bool all_fresh = true;
        for (uint8_t s = 0; s < KELLY_N_POLL; s++)
            if (!slot_ms[s] || (now - slot_ms[s]) >= KELLY_STALE_MS) all_fresh = false;
        if (all_fresh) {
            kellyDecodeBlock(block);
            g_kelly_blocks_ok++;
            if (g_kelly_last_block_ms != 0) {
                uint32_t gap = now - g_kelly_last_block_ms;
                if (gap > g_kelly_block_gap_max_ms) g_kelly_block_gap_max_ms = gap;
            }
            g_kelly_last_block_ms = now;
        }
        cur     = (cur + 1) % KELLY_N_POLL;   // next command
        next_ms = now + KELLY_POLL_INTERVAL_MS;
        state   = KIDLE;
        return;
    }
    // No match: slide the window instead of jamming. The Kelly's line can
    // carry a second continuous transmission (~19.9k stream) plus noise, so a
    // fixed snapshot fills with non-reply bytes before the reply arrives.
    // Every start position the scan just exhausted is dead; keep only the
    // tail that could still begin a frame, so the reply is found no matter
    // how much chatter precedes it.
    if (rxlen > 18) {
        memmove(rxbuf, rxbuf + rxlen - 18, 18);
        rxlen = 18;
    }
    if (now - sent_ms > KELLY_CMD_TIMEOUT_MS) {   // no valid reply this attempt
        if (g_kelly_rx_total == sent_rx_total)
            g_kelly_timeouts++;                   // silence: unpowered/absent, not corruption
        else
            g_kelly_frames_bad++;                 // one clean count per failed attempt
        cur     = (cur + 1) % KELLY_N_POLL;       // advance so a dead slot can't stall
        next_ms = now + KELLY_POLL_INTERVAL_MS;
        state   = KIDLE;
    }
}

// ── Kelly flash-config read (read-only, on-demand) ──────────────────────────
// Blocking read of the 512-byte configuration region, mirroring
// solectrac-kelly-dump-config.py. Unlike kellyPoll's cooperative state machine
// this runs to completion synchronously (inside the /kelly/config web handler),
// so the whole burst owns the UART with no monitor query interleaved. It is
// deliberately never called from loop() — only from a manual request.

// Read exactly n bytes from the Kelly, or false on timeout at `deadline`.
static bool kellyReadExact(uint8_t* buf, size_t n, uint32_t deadline) {
    int32_t left = (int32_t)(deadline - millis());   // wrap-safe
    if (left <= 0) return false;
    kelly.setTimeout((uint32_t)left);
    return kelly.readBytes(buf, n) == n;
}

// Read one checksum-valid ETS reply for `cmd`, resyncing on the echoed command
// byte. Fills out[len] (len<=16) and *out_len. False on timeout.
static bool kellyReadReply(uint8_t cmd, uint8_t* out, uint8_t* out_len) {
    const uint32_t deadline = millis() + KELLY_FLASH_TIMEOUT_MS;
    while ((int32_t)(millis() - deadline) < 0) {
        uint8_t b;
        if (!kellyReadExact(&b, 1, deadline)) return false;
        if (b != cmd) continue;                      // resync on echoed CMD
        uint8_t len;
        if (!kellyReadExact(&len, 1, deadline)) return false;
        if (len > 16) continue;                      // not a frame we expect
        uint8_t body[17];                            // len data bytes + checksum
        if (!kellyReadExact(body, (size_t)len + 1, deadline)) return false;
        uint16_t sum = (uint16_t)cmd + len;
        for (uint8_t j = 0; j < len; j++) sum += body[j];
        if ((uint8_t)(sum & 0xFF) != body[len]) continue;   // bad checksum: keep scanning
        if (out) memcpy(out, body, len);
        if (out_len) *out_len = len;
        return true;
    }
    return false;
}

// Fill flash[512] from the controller. Returns the number of 16-byte blocks
// successfully read (32 = full), or -1 if no flash session could be opened
// (controller unpowered/absent). Bounded to ~3 s total so a flaky or silent
// link can't stall the web handler indefinitely; unread blocks are zero-filled.
static int kellyReadFlash(uint8_t* flash) {
    const uint32_t start = millis();
    const uint32_t OVERALL_MS = 3000;
    while (kelly.available()) kelly.read();           // clear stale monitor bytes

    const uint8_t open_frame[3] = {0xF1, 0x00, 0xF1}; // [CMD, LEN=0, CHK=CMD]
    kelly.write(open_frame, sizeof(open_frame));
    uint8_t tmp[16], tlen;
    if (!kellyReadReply(0xF1, tmp, &tlen)) return -1;  // session never opened

    int ok = 0;
    for (int blk = 0; blk < 32; blk++) {
        uint16_t addr = (uint16_t)blk * 16;
        uint8_t lo = addr & 0xFF, hi = (addr >> 8) & 0xFF;
        // read frame: [0xF2, LEN=3, lo, 0x10 (count), hi, CHK]
        uint8_t chk = (uint8_t)(0xF2 + 0x03 + lo + 0x10 + hi);
        uint8_t frame[6] = {0xF2, 0x03, lo, 0x10, hi, chk};
        bool got = false;
        for (int attempt = 0; attempt < 2 && !got; attempt++) {
            if (millis() - start > OVERALL_MS) break;
            while (kelly.available()) kelly.read();
            kelly.write(frame, sizeof(frame));
            uint8_t data[16], dlen;
            if (kellyReadReply(0xF2, data, &dlen) && dlen == 16) {
                memcpy(flash + addr, data, 16);
                got = true;
            }
        }
        if (got) ok++;
        else memset(flash + addr, 0, 16);
        if (millis() - start > OVERALL_MS) {          // out of time: zero the rest
            for (int r = blk + 1; r < 32; r++) memset(flash + r * 16, 0, 16);
            break;
        }
    }
    return ok;
}
#endif  // ENABLE_KELLY

// ── JSON builder ──────────────────────────────────────────────────────────────

static void addFloat(JsonObject& obj, const char* key, float v, int decimals = 2) {
    if (!isnan(v)) {
        float factor = 1.0f;
        for (int i = 0; i < decimals; i++) factor *= 10.0f;
        obj[key] = roundf(v * factor) / factor;
    }
}

// `minimal` strips fields the HTML dashboard doesn't render — used to cut BLE
// payload size. The full set is still served at /json. Note the per-cell
// voltage/temperature arrays are NOT stripped: the cell-detail view renders
// them over BLE too.
String buildJson(bool pretty = true, bool minimal = false) {
    JsonDocument doc;

    doc["uptime"] = millis() / 1000.0;
#ifdef GIT_SHA
    doc["version"] = GIT_SHA;
#endif
#ifdef GIT_VERSION
    if (GIT_VERSION[0]) doc["release"] = GIT_VERSION;   // tag, on release builds only
#endif

    // CAN bus health
    auto can = doc["can"].to<JsonObject>();
    if (!g_can_initialized) {
        can["state"] = "not_initialized";
    } else {
        twai_status_info_t si;
        if (twai_get_status_info(&si) == ESP_OK) {
            switch (si.state) {
                case TWAI_STATE_STOPPED:    can["state"] = "stopped";    break;
                case TWAI_STATE_RUNNING:    can["state"] = "running";    break;
                case TWAI_STATE_BUS_OFF:    can["state"] = "bus_off";    break;
                case TWAI_STATE_RECOVERING: can["state"] = "recovering"; break;
                default:                    can["state"] = "unknown";    break;
            }
            if (!minimal) {
                can["tec"]        = si.tx_error_counter;
                can["rec"]        = si.rx_error_counter;
                can["rx_missed"]  = si.rx_missed_count;
                can["bus_errors"] = si.bus_error_count;
                can["bus_recoveries"] = g_can_recoveries;
            }
        }
    }
    can["frames_rx"]      = g_frames_rx;
    if (!minimal) can["mode"] = CAN_TX_ENABLED ? "normal" : "listen_only";
    if (!minimal) can["frames_decoded"] = g_frames_decoded;
    if (!minimal && g_socketcand_tx_dropped)
        can["socketcand_dropped"] = g_socketcand_tx_dropped;
    if (!minimal && g_slcan_tx_dropped)
        can["slcan_dropped"] = g_slcan_tx_dropped;
    if (g_frames_rx > 0)
        can["last_frame_age_s"] = (millis() - g_last_frame_ms) / 1000.0;
#if defined(HAS_MCP2515)
    auto mcp = can["mcp2515"].to<JsonObject>();
    mcp["initialized"] = g_mcp_initialized;
    mcp["init_err"]    = g_mcp_init_err;
    mcp["frames_rx"]   = g_mcp_frames_rx;
    if (!minimal && g_mcp_initialized) {
        // Error-state visibility for can1, matching can0's tec/rec above.
        // Each accessor is one short SPI register read. eflg is the raw EFLG
        // register: bit 5 TXBO (bus-off), bits 4/3 TXEP/RXEP (error-passive),
        // bits 7/6 RX1OVR/RX0OVR (RX buffer overflow).
        mcp["tec"]  = g_mcp.transmitErrorCounter();
        mcp["rec"]  = g_mcp.receiveErrorCounter();
        mcp["eflg"] = g_mcp.errorFlagRegister();
    }
#endif

    // Pack
    auto pack = doc["pack"].to<JsonObject>();
    addFloat(pack, "voltage_v",    g_pack.voltage_v, 2);
    addFloat(pack, "current_a",    g_pack.current_a, 1);
    if (!minimal && g_pack.current_raw >= 0) pack["current_raw"] = g_pack.current_raw;
    addFloat(pack, "power_w",      g_pack.power_w,   1);
    if (!minimal && g_pack.soc_raw) pack["soc_raw"] = g_pack.soc_raw;
    addFloat(pack, "soc_pct",      g_pack.soc_pct,   1);
    if (!minimal) addFloat(pack, "v_estimate", g_pack.v_estimate, 3);
    auto cells_obj = pack["cells"].to<JsonObject>();
    if (g_pack.cell_max_mv >= 0)   cells_obj["max_mv"]    = g_pack.cell_max_mv;
    if (g_pack.cell_min_mv >= 0)   cells_obj["min_mv"]    = g_pack.cell_min_mv;
    if (g_pack.cell_spread_mv >= 0)cells_obj["spread_mv"] = g_pack.cell_spread_mv;
    if (g_pack.cell_max_n)         cells_obj["max_n"]     = g_pack.cell_max_n;
    if (g_pack.cell_min_n)         cells_obj["min_n"]     = g_pack.cell_min_n;
    if (!minimal && g_pack.cell_spread_mv_reported >= 0)
        cells_obj["spread_mv_reported"] = g_pack.cell_spread_mv_reported;
    auto temp = cells_obj["temp_summary"].to<JsonObject>();
    if (g_pack.temp_max_c != INT8_MIN) temp["max_c"]    = g_pack.temp_max_c;
    if (g_pack.temp_min_c != INT8_MIN) temp["min_c"]    = g_pack.temp_min_c;
    if (!minimal) {
        if (g_pack.temp_max_n)             temp["max_n"]    = g_pack.temp_max_n;
        if (g_pack.temp_min_n)             temp["min_n"]    = g_pack.temp_min_n;
        if (g_pack.temp_spread_c >= 0)     temp["spread_c"] = g_pack.temp_spread_c;
    }

    // Session energy summary.
    // Convention: positive = into pack (net charge), negative = out (net draw).
    auto sess = doc["session"].to<JsonObject>();
    sess["wh_drawn"]   = roundf(g_session_wh_drawn   * 10.0f) / 10.0f;
    sess["wh_charged"] = roundf(g_session_wh_charged * 10.0f) / 10.0f;
    sess["wh_net"]     = roundf((g_session_wh_charged - g_session_wh_drawn) * 10.0f) / 10.0f;
    sess["wh_capacity"] = PACK_CAPACITY_WH;
    if (!isnan(g_session_soc_start_pct))
        sess["soc_start_pct"] = roundf(g_session_soc_start_pct * 10.0f) / 10.0f;

    // Session-average net power. Positive = net charging, negative = net drawing.
    // Uses *active* time (sum of valid dt's), so bus-silent gaps don't dilute it.
    float avg_power_w = NAN;
    float active_hours = g_session_active_ms / 3600000.0f;
    if (active_hours > 0.01f) {                            // ≥ ~36 s of data
        avg_power_w = (g_session_wh_charged - g_session_wh_drawn) / active_hours;
        if (!minimal) {
            sess["avg_power_w"] = roundf(avg_power_w * 10.0f) / 10.0f;
            sess["active_s"]    = g_session_active_ms / 1000;
        }
    }

    if (!isnan(g_pack.soc_pct)) {
        float remaining = g_pack.soc_pct * PACK_CAPACITY_WH / 100.0f;
        sess["wh_remaining"] = roundf(remaining * 10.0f) / 10.0f;
        // ETAs use session-average power so they don't jump with instantaneous load
        if (!isnan(avg_power_w)) {
            if (avg_power_w < -50.0f) {
                // Net drawing — extrapolate to empty.
                sess["eta_to_zero_s"] = (uint32_t)(remaining / -avg_power_w * 3600.0f);
            } else if (avg_power_w > 50.0f) {
                // Net charging — extrapolate to full.
                float headroom = PACK_CAPACITY_WH - remaining;
                if (headroom > 0)
                    sess["eta_to_full_s"] = (uint32_t)(headroom / avg_power_w * 3600.0f);
            }
        }
    }

    // Per-cell arrays (20 voltages, 7 temperatures; null if not yet received).
    // Emitted in the minimal/BLE payload too so the cell-detail view works over
    // Bluetooth as well as WiFi; costs ~200 B (a couple more BLE chunks).
    {
        auto cells = cells_obj["voltages"].to<JsonArray>();
        for (int i = 0; i < NUM_CELLS; i++) {
            if (!isnan(g_cell_v[i]))
                cells.add(roundf(g_cell_v[i] * 1000.0f) / 1000.0f);
            else
                cells.add(nullptr);
        }
        auto temps = cells_obj["temp_readings"].to<JsonArray>();
        for (int i = 0; i < NUM_TEMPS; i++) {
            if (!isnan(g_temp_c[i]))
                temps.add((int)g_temp_c[i]);
            else
                temps.add(nullptr);
        }
    }

    // BMS state
    if (g_bms_state.valid) {
        // Raw F106 bitmaps; the dashboard decodes the individual bits. Sent
        // in the minimal (BLE) payload too — the dashboard's BMS State panel
        // reads only these two bytes.
        auto st = doc["bms"]["state"].to<JsonObject>();
        st["byte0"] = g_bms_state.byte0;
        st["byte1"] = g_bms_state.byte1;
    }

    // BMS current limits
    if (g_bms_limit.valid) {
        auto lim = doc["bms"]["limit"].to<JsonObject>();
        addFloat(lim, "discharge_a", g_bms_limit.discharge_a, 2);
        addFloat(lim, "charge_a",    g_bms_limit.charge_a,    2);
        addFloat(lim, "charge_power_extra_w", g_bms_limit.charge_power_extra_w, 0);
        if (!minimal) {
            lim["mode"]  = g_bms_limit.mode;
            lim["byte5"] = g_bms_limit.byte5;
        }
    }

    // Combined fault codes (BMS + Motor Controller)
    auto faults = doc["faults"].to<JsonObject>();
    auto bms_codes = faults["bms"].to<JsonArray>();
    if (g_bms_faults.any_fault) {
        for (int code = 100; code <= 145; code++) {
            if (g_bms_faults.active_codes_mask & (1ULL << (code - 100)))
                bms_codes.add(code);
        }
    }
    auto mc_codes = faults["mc"].to<JsonArray>();
    if (g_dm1.valid && g_dm1.dtc_spn != 0)
        mc_codes.add(g_dm1.dtc_spn);

    // Motor — always emit so motor.alive is the canonical tractor-on signal.
    // FF21CA broadcasts at ~85 Hz; the MC stops within ~1s of key-off. The
    // 500 ms window catches brief key cycles without false-positiving on a
    // single dropped frame. last_seen_ms==0 means FF21CA has never been
    // heard in this boot — explicitly false rather than relying on a
    // millis()-rollover-from-zero accident.
    {
        auto mot = doc["motor"].to<JsonObject>();
        mot["alive"] = g_motor.last_seen_ms != 0
                       && (millis() - g_motor.last_seen_ms) < 500;
        if (g_motor.valid) {
            if (!minimal) mot["rpm_signed"] = g_motor.rpm_signed;
            mot["rpm_magnitude"] = g_motor.rpm_magnitude;
            mot["direction"]     = g_motor.direction;
            mot["range"]    = g_motor.range;
            mot["current_a"]  = g_motor.current_a;
            if (g_motor.controller_temp_c != INT8_MIN)
                mot["controller_temp_c"] = g_motor.controller_temp_c;
            if (g_motor.motor_temp_c != INT8_MIN)
                mot["motor_temp_c"] = g_motor.motor_temp_c;
        }
    }

    {
        uint32_t nowms = millis();
        bool mc_alive = g_motor.last_seen_ms != 0
                        && (nowms - g_motor.last_seen_ms) < 500;
        doc["tractor"] = mc_alive ? "on" : "off";
    }

#if defined(HAS_VIN_SENSE)
    if (!isnan(g_vin_v)) {
        doc["vin_v"] = roundf(g_vin_v * 10.0f) / 10.0f;
    }
#endif

#if defined(AUTOSHUTDOWN)
    switch (g_wake_cause) {
        case ESP_SLEEP_WAKEUP_EXT0:  doc["wake_cause"] = "can";      break;
        case ESP_SLEEP_WAKEUP_UNDEFINED: doc["wake_cause"] = "power_on"; break;
        default:                     doc["wake_cause"] = "other";    break;
    }
#endif

    // Charger
    if (g_charger.valid) {
        auto chg = doc["charger"].to<JsonObject>();
        chg["flags"] = g_charger.flags;
        if (!minimal) {
            chg["v_raw"]  = g_charger.v_raw;
            chg["i_raw"]  = g_charger.i_raw;
        }
        addFloat(chg, "voltage_v", g_charger.voltage_v, 2);
        addFloat(chg, "current_a", g_charger.current_a, 1);
    }

    // BMS→charger command
    if (g_chgr_cmd.valid) {
        auto cmd = doc["chgr_cmd"].to<JsonObject>();
        if (!minimal) cmd["enable"] = g_chgr_cmd.enable;
        addFloat(cmd, "voltage_v", g_chgr_cmd.voltage_v, 1);
        addFloat(cmd, "current_a", g_chgr_cmd.current_a, 1);
        if (!minimal && g_chgr_cmd.v_raw) cmd["v_raw"] = g_chgr_cmd.v_raw;
        if (!minimal && g_chgr_cmd.i_raw) cmd["i_raw"] = g_chgr_cmd.i_raw;
    }

#if defined(ENABLE_KELLY)
    // Kelly e-hydraulic pump controller. Emitted once we have ever decoded a
    // block this boot, so the card stays put (showing last-known values) when
    // the pump system is unpowered and the controller goes silent. The
    // dashboard dims on key-off, not on per-card freshness.
    // Key names match dashboard.html.
    if (g_kelly.valid) {
        auto k = doc["kelly"].to<JsonObject>();
        k["b_plus_v"]          = g_kelly.b_plus_v;
        k["motor_speed_rpm"]   = g_kelly.motor_speed_rpm;
        k["phase_current_a"]   = g_kelly.phase_current_a;
        k["motor_temp_c"]      = g_kelly.motor_temp_c;
        k["controller_temp_c"] = g_kelly.controller_temp_c;
        k["low_speed"]         = g_kelly.low_speed;
        k["error_status"]      = g_kelly.error_status;
        k["error_seen"]        = g_kelly_err_seen;   // sticky since last SD line
        // The remaining monitor fields are decoded but stripped from the BLE
        // (minimal) payload to keep it small; the full WiFi /json carries all
        // 19, which the dashboard's Kelly detail view renders.
        if (!minimal) {
            k["tps_pedal"]        = g_kelly.tps_pedal;
            k["brake_pedal"]      = g_kelly.brake_pedal;
            k["brake_switch"]     = g_kelly.brake_switch;
            k["foot_switch"]      = g_kelly.foot_switch;
            k["forward_switch"]   = g_kelly.forward_switch;
            k["reverse_switch"]   = g_kelly.reverse_switch;
            k["hall_a"]           = g_kelly.hall_a;
            k["hall_b"]           = g_kelly.hall_b;
            k["hall_c"]           = g_kelly.hall_c;
            k["set_direction"]    = g_kelly.set_direction;
            k["actual_direction"] = g_kelly.actual_direction;
            k["brake_switch2"]    = g_kelly.brake_switch2;
        }
        auto errs = k["errors"].to<JsonArray>();
        for (int b = 0; b < 16; b++) {
            if (g_kelly.error_status & (1 << b)) errs.add(KELLY_ERROR_NAMES[b]);
        }
    }
    // Serial-path diagnostics. polls should climb
    // (board is querying); rx_total > 0 means the Kelly is answering; frames_ok
    // vs frames_bad is the per-attempt success rate on a live link; timeouts
    // counts attempts with zero bytes back (controller unpowered, e.g. key-off);
    // block_gap_max_ms is the worst flicker; last_rx shows raw bytes for
    // framing/baud checks.
    if (!minimal) {
        auto kd = doc["kelly_link"].to<JsonObject>();
        kd["polls"]       = g_kelly_polls;
        kd["rx_total"]    = g_kelly_rx_total;
        kd["baud"]        = KELLY_BAUD;
        kd["frames_ok"]   = g_kelly_frames_ok;
        kd["frames_bad"]  = g_kelly_frames_bad;
        kd["timeouts"]    = g_kelly_timeouts;
        kd["blocks_ok"]   = g_kelly_blocks_ok;
        kd["block_gap_max_ms"] = g_kelly_block_gap_max_ms;
        kd["block_gap_ms"]     = g_kelly_last_block_ms ? (millis() - g_kelly_last_block_ms) : 0;
        kd["last_rx_len"] = g_kelly_last_rx_len;
        char hex[65];
        uint8_t n = g_kelly_last_rx_len < 32 ? g_kelly_last_rx_len : 32;
        for (uint8_t i = 0; i < n; i++) sprintf(hex + i * 2, "%02X", g_kelly_last_rx[i]);
        hex[n * 2] = '\0';
        kd["last_rx"] = hex;
    }
#endif  // ENABLE_KELLY

    if (!minimal) {
        // Vehicle controller
        if (g_vc_state != 0xFF)
            doc["vc"]["state"] = g_vc_state;

        // Dashboard
        if (g_dash_alive != 0xFF)
            doc["dash"]["alive"] = g_dash_alive;

        // DM1 (raw FMI/OC/CM and lamp bytes — fault code is also in faults.mc)
        if (g_dm1.valid) {
            auto dm1 = doc["dm1"].to<JsonObject>();
            dm1["lamp_byte0"] = g_dm1.lamp_byte0;
            dm1["lamp_byte1"] = g_dm1.lamp_byte1;
            dm1["dtc_spn"]    = g_dm1.dtc_spn;
            dm1["dtc_fmi"]    = g_dm1.dtc_fmi;
            dm1["dtc_cm"]     = g_dm1.dtc_cm;
            dm1["dtc_oc"]     = g_dm1.dtc_oc;
        }
    }

#if defined(HAS_SD)
    // SD session-logging status the dashboard renders. Always emitted (small,
    // and the phone app mirrors the dashboard). Full diagnostics (parts,
    // recoveries, fail_op) live on /sd/status.
    {
        auto sd = doc["sd"].to<JsonObject>();
        sd["state"] = g_sd.state;
        if (g_sd_active) {
            sd["session"]    = g_sd.session;
            sd["kb_written"] = g_sd.kb_written;
            sd["free_mb"]    = g_sd.free_mb;
        }
        if (g_sd_raw.dropped)  sd["raw_dropped"]  = g_sd_raw.dropped;
        if (g_sd_json.dropped) sd["json_dropped"] = g_sd_json.dropped;
    }
#endif
#if defined(CANOPEN_POLL)
    if (!minimal) {
        auto co = doc["canopen"].to<JsonObject>();
        co["enabled"]  = g_canopen.enabled;
        co["node"]     = g_canopen.node;
        co["objects"]  = (uint32_t)(sizeof kCanopenObjects / sizeof kCanopenObjects[0]);
        co["sweeps"]   = g_canopen.sweeps;
        co["sent"]     = g_canopen.sent;
        co["replies"]  = g_canopen.replies;
        co["timeouts"] = g_canopen.timeouts;
        if (g_canopen.tx_fail) co["tx_fail"] = g_canopen.tx_fail;
    }
#endif

    // Current USB port role (small, device-wide fact — emitted even in the
    // minimal/BLE snapshot so any client can see the mode).
    doc["usb"]["mode"] = usbModeName(g_usb_mode);

    String out;
    if (pretty) serializeJsonPretty(doc, out);
    else        serializeJson(doc, out);
    return out;
}

// ── HTTP handlers ─────────────────────────────────────────────────────────────

// Declared here (ahead of the "── SLCAN ──" section below, which owns and
// documents them) purely so handleWifiSave's boot-log line can test
// slcan_open before that section runs at file scope.
static char   slcan_buf[32];
static uint8_t slcan_len = 0;
static bool   slcan_open = false;

// ── Device log ring ───────────────────────────────────────────────────────────
// A small in-RAM ring of recent device-status lines, served at GET /logs so the
// log is readable over WiFi in any USB mode. logLine() also echoes to USB when
// the port isn't carrying a binary stream. Appends come from both the main loop
// and the WiFi event task, so the ring is guarded by a spinlock.
static portMUX_TYPE g_log_mux = portMUX_INITIALIZER_UNLOCKED;
static char   g_log_ring[3072];
static size_t g_log_head    = 0;
static bool   g_log_wrapped = false;

// USB text may be written only when the port isn't a binary channel — i.e. not
// mid-SLCAN-session and not the kelly bridge. (slcan_open only goes true in slcan
// mode, so logging and pre-session slcan both allow text.)
// True while `sd get` is streaming a tar over USB: mutes the log echo and SLCAN
// frame output so nothing can interleave with the announced byte count.
static volatile bool g_usb_sd_stream = false;

static inline bool usbTextAllowed() {
    return g_usb_mode != USB_KELLY && !slcan_open && !g_usb_sd_stream;
}

// Append one formatted line to the ring, and echo it to USB when allowed.
void logLine(const char* fmt, ...) {
    char buf[192];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof(buf) - 2) n = sizeof(buf) - 2;
    buf[n++] = '\r';
    buf[n++] = '\n';
    portENTER_CRITICAL(&g_log_mux);
    for (int i = 0; i < n; i++) {
        g_log_ring[g_log_head++] = buf[i];
        if (g_log_head >= sizeof(g_log_ring)) { g_log_head = 0; g_log_wrapped = true; }
    }
    portEXIT_CRITICAL(&g_log_mux);
    if (usbTextAllowed()) Serial.write((const uint8_t*)buf, n);
}

// Marks a served request so an active web client (dashboard poller, file
// download) defers the CAN-quiet deep sleep — see checkCanQuietSleep(). Called
// at the top of every real endpoint but deliberately NOT from handleNotFound:
// an idle phone joined to the AP fires captive-portal probes at unknown paths,
// and counting those would keep the board awake forever.
static inline void noteHttpActivity() { g_last_http_ms = millis(); }

void handleJson() {
    noteHttpActivity();
    server.send(200, "application/json", buildJson());
}

// Names for the STA disconnect reasons that come up when a credentials build
// goes wrong: auth_fail / handshake_timeout usually mean a wrong password,
// no_ap_found a wrong SSID or out-of-range network. Rare codes stay numeric.
static String staDisconnectReasonName(uint8_t reason) {
    switch (reason) {
        case WIFI_REASON_UNSPECIFIED:                return "unspecified";
        case WIFI_REASON_AUTH_EXPIRE:                return "auth_expire";
        case WIFI_REASON_AUTH_LEAVE:                 return "auth_leave";
        case WIFI_REASON_ASSOC_EXPIRE:               return "assoc_expire";
        case WIFI_REASON_ASSOC_TOOMANY:              return "assoc_toomany";
        case WIFI_REASON_NOT_AUTHED:                 return "not_authed";
        case WIFI_REASON_NOT_ASSOCED:                return "not_assoced";
        case WIFI_REASON_ASSOC_LEAVE:                return "assoc_leave";
        case WIFI_REASON_MIC_FAILURE:                return "mic_failure";
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:     return "4way_handshake_timeout";
        case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:   return "group_key_update_timeout";
        case WIFI_REASON_802_1X_AUTH_FAILED:         return "802_1x_auth_failed";
        case WIFI_REASON_STA_LEAVING:                return "sta_leaving";
        case WIFI_REASON_BEACON_TIMEOUT:             return "beacon_timeout";
        case WIFI_REASON_NO_AP_FOUND:                return "no_ap_found";
        case WIFI_REASON_AUTH_FAIL:                  return "auth_fail";
        case WIFI_REASON_ASSOC_FAIL:                 return "assoc_fail";
        case WIFI_REASON_HANDSHAKE_TIMEOUT:          return "handshake_timeout";
        case WIFI_REASON_CONNECTION_FAIL:            return "connection_fail";
        case WIFI_REASON_AP_TSF_RESET:               return "ap_tsf_reset";
        case WIFI_REASON_ROAMING:                    return "roaming";
        default:                                     return String(reason);
    }
}

// Build + WiFi diagnostics, deliberately separate from the /json telemetry.
// board/version/features and the AP identity are what was baked into the
// binary; the station (sta) fields report the *active* credentials, which come
// from NVS when set at runtime via /wifi and otherwise fall back to the
// compiled WIFI_SSID/WIFI_PASS defaults. The soft-AP is always up, so /config
// stays reachable at 192.168.4.1 even when the STA join failed — one request
// distinguishes "wrong password" from "wrong SSID" from "no station configured".
void handleConfig() {
    noteHttpActivity();
    JsonDocument doc;

    doc["uptime"] = millis() / 1000.0;
#ifdef GIT_SHA
    doc["version"] = GIT_SHA;
#endif
#ifdef GIT_VERSION
    if (GIT_VERSION[0]) doc["release"] = GIT_VERSION;   // tag, on release builds only
#endif
#if defined(BOARD_ADAFRUIT_FEATHER_S3)
    doc["board"] = "adafruit_feather_s3";
#elif defined(BOARD_LILYGO_T2CAN)
    doc["board"] = "lilygo_t2can";
#elif defined(BOARD_REJSACAN)
    doc["board"] = "rejsacan";
#endif
    doc["mdns"] = MDNS_NAME;

    auto features = doc["features"].to<JsonObject>();
    features["can_tx"]    = (bool)CAN_TX_ENABLED;
#if defined(HAS_MCP2515)
    features["mcp2515"]   = true;
#else
    features["mcp2515"]   = false;
#endif
#if defined(HAS_VIN_SENSE)
    features["vin_sense"] = true;
#else
    features["vin_sense"] = false;
#endif

    auto wifi = doc["wifi"].to<JsonObject>();

    auto sta = wifi["sta"].to<JsonObject>();
    const bool join_sta = staConfigured();
    sta["ssid"]     = g_sta_ssid;                   // active STA SSID (NVS or default)
    sta["pass_set"] = (g_sta_pass[0] != '\0');      // presence only, never the password
    sta["enabled"]  = join_sta;
    sta["mac"]      = WiFi.macAddress();            // what the router's client logs show
    sta["hostname"] = WiFi.getHostname();
    const bool sta_connected = join_sta && WiFi.status() == WL_CONNECTED;
    sta["status"] = !join_sta ? "disabled"
                  : sta_connected ? "connected" : "connecting";
    if (sta_connected) {
        sta["ip"]   = WiFi.localIP().toString();
        sta["rssi"] = WiFi.RSSI();
    }
    sta["disconnects"] = (uint32_t)g_sta_disconnects;
    if (g_sta_disconnects > 0)
        sta["last_disconnect_reason"] =
            staDisconnectReasonName(g_sta_last_disconnect_reason);

    auto ap = wifi["ap"].to<JsonObject>();
    ap["ssid"]    = AP_SSID;
    ap["mac"]     = WiFi.softAPmacAddress();
    ap["running"] = g_ap_running;
    if (g_ap_running) {
        ap["ip"]      = WiFi.softAPIP().toString();
        ap["clients"] = WiFi.softAPgetStationNum();
    }

    String out;
    serializeJsonPretty(doc, out);
    server.send(200, "application/json", out);
}

#if defined(ENABLE_KELLY)
// KBLS_0109 flash parameter map — a C++ mirror of PARAMS_KBLS_0109 in
// kelly/solectrac-kelly-dump-config.py, which stays the source of truth. It is
// duplicated here so /kelly/config decodes on-device (no companion script
// needed for a quick look); keep the two in sync. Encodings:
//   KP_BIT  → one bit at `pos` of the byte at `offset`      (value 0 or 1)
//   KP_BYTE → the single byte at `offset`
//   KP_WORD → `pos`+1 bytes at `offset`, big-endian
// fmt: KP_U unsigned number · KP_HEX lowercase hex string · KP_ASCII trimmed
// text. This is the version_word >= 265 map (this tractor reads 518); older
// firmware would need a different table — see the Python module.
enum : uint8_t { KP_BIT, KP_BYTE, KP_WORD };
enum : uint8_t { KP_U, KP_HEX, KP_ASCII };
struct KellyParam {
    const char* name;
    uint16_t    offset;
    uint8_t     size;
    uint8_t     pos;   // bit position (KP_BIT) or byte-count-1 (KP_WORD)
    uint8_t     fmt;
};
static const KellyParam KELLY_PARAMS[] = {
    {"Module Name",          0, KP_WORD, 7, KP_ASCII},
    {"User Name",            8, KP_WORD, 3, KP_ASCII},
    {"Serial Number",       12, KP_WORD, 3, KP_HEX},
    {"Software Version",     16, KP_WORD, 3, KP_HEX},
    {"Startup H-Pedel",     20, KP_BIT,  0, KP_U},
    {"Brake H-Pedel",       20, KP_BIT,  1, KP_U},
    {"NTL H-Pedel",         20, KP_BIT,  2, KP_U},
    {"Joystick",            20, KP_BIT,  4, KP_U},
    {"Three Gears Switch",  20, KP_BIT,  6, KP_U},
    {"Boost",               20, KP_BIT,  7, KP_U},
    {"Foot Switch",         21, KP_BIT,  0, KP_U},
    {"SW Level",            21, KP_BIT,  1, KP_U},
    {"0,HIM;1,KIM",         21, KP_BIT,  3, KP_U},
    {"Cruise",              21, KP_BIT,  4, KP_U},
    {"Anti-theft",          21, KP_BIT,  5, KP_U},
    {"Anti slip",           21, KP_BIT,  6, KP_U},
    {"Change Dir",          21, KP_BIT,  7, KP_U},
    {"Controller Volt",     23, KP_WORD, 1, KP_U},
    {"Low Volt",            25, KP_WORD, 1, KP_U},
    {"Over Volt",           27, KP_WORD, 1, KP_U},
    {"Hall Galvan Rate",    29, KP_WORD, 1, KP_U},
    {"PhaseCurr Max AD",    31, KP_WORD, 1, KP_U},
    {"Motor_Current%",      37, KP_BYTE, 0, KP_U},
    {"Batt_Current%",       38, KP_BYTE, 0, KP_U},
    {"Identify Angle",      56, KP_BYTE, 0, KP_U},
    {"Brake SW Level",      82, KP_BYTE, 0, KP_U},
    {"TPS Low",             92, KP_BYTE, 0, KP_U},
    {"TPS High",            93, KP_BYTE, 0, KP_U},
    {"TPS Type",            95, KP_BYTE, 0, KP_U},
    {"TPS Dead Low",        96, KP_BYTE, 0, KP_U},
    {"TPS Dead High",       97, KP_BYTE, 0, KP_U},
    {"TPS Forw MAP",        98, KP_BYTE, 0, KP_U},
    {"TPS Rev MAP",         99, KP_BYTE, 0, KP_U},
    {"Brake Type",         100, KP_BYTE, 0, KP_U},
    {"Brake Dead Low",     101, KP_BYTE, 0, KP_U},
    {"Brake Dead High",    102, KP_BYTE, 0, KP_U},
    {"Max Output Fre",     105, KP_WORD, 1, KP_U},
    {"Max Speed",          107, KP_WORD, 1, KP_U},
    {"Max Forw Speed%",    109, KP_BYTE, 0, KP_U},
    {"Max Rev Speed%",     110, KP_BYTE, 0, KP_U},
    {"MidSpeed Forw Speed",111, KP_BYTE, 0, KP_U},
    {"MidSpeed Rev Speed", 112, KP_BYTE, 0, KP_U},
    {"LowSpeed Forw Speed",113, KP_BYTE, 0, KP_U},
    {"LowSpeed Rev Speed", 114, KP_BYTE, 0, KP_U},
    {"Three Speed",        126, KP_BYTE, 0, KP_U},
    {"PWM frequency",      127, KP_BYTE, 0, KP_U},
    {"IQ Kp",              128, KP_WORD, 1, KP_U},
    {"IQ Ki",              130, KP_WORD, 1, KP_U},
    {"ID Kp",              134, KP_WORD, 1, KP_U},
    {"ID Ki",              136, KP_WORD, 1, KP_U},
    {"ID Err",             138, KP_WORD, 1, KP_U},
    {"HS_ACQR_Kp",         200, KP_WORD, 1, KP_U},
    {"HS_ACQR_Ki",         202, KP_WORD, 1, KP_U},
    {"HS_ACDR_Kp",         204, KP_WORD, 1, KP_U},
    {"HS_ACDR_Ki",         206, KP_WORD, 1, KP_U},
    {"BRK_AD Brk %#",      226, KP_BYTE, 0, KP_U},
    {"Anti-theft Curr#",   227, KP_BYTE, 0, KP_U},
    {"Brk_Speed Limit",    228, KP_WORD, 1, KP_U},
    {"RLS_TPS Brk Per%",   230, KP_BYTE, 0, KP_U},
    {"NTL Brk Per%",       231, KP_BYTE, 0, KP_U},
    {"Accel Time",         239, KP_BYTE, 0, KP_U},
    {"Accel Release Time", 240, KP_BYTE, 0, KP_U},
    {"Brake Time",         241, KP_BYTE, 0, KP_U},
    {"Brake Release Time", 242, KP_BYTE, 0, KP_U},
    {"BRK_SW Brk Per%",    243, KP_BYTE, 0, KP_U},
    {"Change Dir Brk%",    244, KP_BYTE, 0, KP_U},
    {"Compensation Per%",  245, KP_BYTE, 0, KP_U},
    {"IVT BRK Max",        246, KP_WORD, 1, KP_U},
    {"IVT BRK Min",        248, KP_WORD, 1, KP_U},
    {"Torque Speed Kp",    250, KP_WORD, 1, KP_U},
    {"Torque Speed Ki",    252, KP_WORD, 1, KP_U},
    {"Speed Err Limit",    254, KP_WORD, 1, KP_U},
    {"Motor Nominal Curr", 258, KP_WORD, 1, KP_U},
    {"Motor Poles",        268, KP_BYTE, 0, KP_U},
    {"Speed Sensor Type",  269, KP_BYTE, 0, KP_U},
    {"Resolver Poles",     272, KP_BYTE, 0, KP_U},
    {"Min Excitation Curr",310, KP_WORD, 1, KP_U},
    {"Motor Temp Sensor",  318, KP_BYTE, 0, KP_U},
    {"High Temp Cut C",    319, KP_BYTE, 0, KP_U},
    {"High Temp Resume",   320, KP_BYTE, 0, KP_U},
    {"High Temp Str C",    321, KP_BYTE, 0, KP_U},
    {"High Temp Week %",   322, KP_BYTE, 0, KP_U},
    {"Line Hall Zero",     332, KP_WORD, 1, KP_U},
    {"Line Hall amplitude",334, KP_WORD, 1, KP_U},
    {"Line Hall High Err", 336, KP_WORD, 1, KP_U},
    {"Line Hall Low Err",  338, KP_WORD, 1, KP_U},
    {"Swap Motor Phase",   340, KP_BYTE, 0, KP_U},
    {"Resolver init angle",341, KP_WORD, 1, KP_U},
    {"0 deg Hall",         343, KP_BYTE, 0, KP_U},
    {"60 deg Hall",        344, KP_BYTE, 0, KP_U},
    {"120 deg Hall",       345, KP_BYTE, 0, KP_U},
    {"180 deg Hall",       346, KP_BYTE, 0, KP_U},
    {"240 deg Hall",       347, KP_BYTE, 0, KP_U},
    {"300 deg Hall",       348, KP_BYTE, 0, KP_U},
    {"Forw A Rise Hall",   349, KP_BYTE, 0, KP_U},
    {"Forw A Fall Hall",   350, KP_BYTE, 0, KP_U},
    {"Rev A Rise Hall",    351, KP_BYTE, 0, KP_U},
    {"Rev A Fall Hall",    352, KP_BYTE, 0, KP_U},
};

// A whitespace/NUL byte that ASCII fields trim from both ends, matching the
// Python decoder's .strip("\x00").strip().
static bool kellyTrimByte(uint8_t c) {
    return c == 0x00 || c == ' ' || c == '\t' || c == '\n' ||
           c == '\r' || c == '\v' || c == '\f';
}

static String hexString(const uint8_t* b, size_t n) {
    static const char hexd[] = "0123456789abcdef";   // not HEX: that's an Arduino macro
    String out; out.reserve(n * 2);
    for (size_t i = 0; i < n; i++) { out += hexd[b[i] >> 4]; out += hexd[b[i] & 0x0F]; }
    return out;
}

// Store `p`'s decoded value under its name: a bare number for KP_U and KP_BIT,
// a hex or trimmed-ASCII string otherwise. Mirrors read_param() in the Python
// dumper (non-ASCII bytes become U+FFFD, like decode("ascii", "replace")).
static void kellySetParam(JsonObject o, const uint8_t* f, const KellyParam& p) {
    if (p.size == KP_BIT) { o[p.name] = (f[p.offset] >> p.pos) & 1; return; }
    uint8_t n = (p.size == KP_BYTE) ? 1 : (uint8_t)(p.pos + 1);
    if (p.fmt == KP_HEX) {
        o[p.name] = hexString(f + p.offset, n);
    } else if (p.fmt == KP_ASCII) {
        int lo = p.offset, hi = p.offset + n;                 // half-open [lo, hi)
        while (lo < hi && kellyTrimByte(f[lo])) lo++;
        while (hi > lo && kellyTrimByte(f[hi - 1])) hi--;
        String v;
        for (int i = lo; i < hi; i++) {
            if (f[i] >= 0x80) v += "\xEF\xBF\xBD"; else v += (char)f[i];
        }
        o[p.name] = v;
    } else {                                                  // KP_U: big-endian unsigned
        uint32_t v = 0;
        for (uint8_t i = 0; i < n; i++) v = (v << 8) | f[p.offset + i];
        o[p.name] = v;
    }
}

// GET /kelly/config — one-shot, read-only dump of the Kelly pump's 512-byte
// flash configuration (the app's "AC Calibration" parameters). Static data, so
// it is fetched only on demand, never polled. The read blocks ~0.2 s (live
// link) up to ~3 s (flaky link), pausing CAN/monitor servicing for the burst —
// acceptable for a rare manual call.
//
// Returns the raw block as hex, the parsed version word, and the decoded
// KBLS_0109 parameters (KELLY_PARAMS above). blocks_read < 32 means the dump is
// partial: the missing 16-byte blocks read back as zeros, so their decoded
// fields are 0/empty.
void handleKellyConfig() {
    noteHttpActivity();
    static uint8_t flash[512];
    int ok = kellyReadFlash(flash);
    if (ok < 0) {
        server.send(503, "application/json",
                    "{\"error\":\"no flash session (Kelly unpowered or absent)\"}");
        return;
    }
    JsonDocument doc;
    doc["blocks_read"]  = ok;
    doc["blocks_total"] = 32;
    doc["version_word"] = (uint16_t(flash[16]) << 8) | flash[17];
    JsonObject params = doc["parameters"].to<JsonObject>();
    for (const KellyParam& p : KELLY_PARAMS) kellySetParam(params, flash, p);
    doc["raw"] = hexString(flash, sizeof(flash));
    String out;
    serializeJson(doc, out);
    server.send(200, "application/json", out);
}
#endif  // ENABLE_KELLY

// Human-facing STA WiFi form. Shows the current SSID and whether a password is
// set (never the password itself). Served on the always-up AP as well as STA,
// so it is reachable to fix a bad join.
void handleWifiForm() {
    noteHttpActivity();
    String body = F("<!doctype html><meta charset=utf-8><meta name=viewport "
                    "content='width=device-width,initial-scale=1'>"
                    "<title>WiFi setup</title><h2>SoleCAN WiFi</h2><p>Current SSID: <b>");
    body += staConfigured() ? htmlEscape(g_sta_ssid) : String("(none \xE2\x80\x94 AP only)");
    body += F("</b><br>Password set: ");
    body += g_sta_pass[0] ? F("yes") : F("no");
    body += F("</p><form method=post action=/wifi>"
              "<p>SSID (blank = AP only):<br><input name=ssid maxlength=32></p>"
              "<p>Password:<br><input name=pass type=password maxlength=63></p>"
              "<p>AP password (required):<br><input name=ap_pass type=password></p>"
              "<button type=submit>Save &amp; re-join</button></form>"
              "<p><a href=/>&lsaquo; Dashboard</a></p>");
    server.send(200, "text/html", body);
}

// Parse the desired USB mode from a `mode` query arg, a form-urlencoded field,
// or a `mode=…` plain body. Returns false if absent or not a valid mode.
static bool usbWantedMode(UsbMode& out) {
    String want = server.hasArg("mode") ? server.arg("mode") : String();
    if (want.length() == 0 && server.hasArg("plain")) {   // parse `mode=…` body
        String b = server.arg("plain");
        int i = b.indexOf("mode=");
        if (i >= 0) {
            want = b.substring(i + 5);
            int amp = want.indexOf('&');
            if (amp >= 0) want = want.substring(0, amp);
        }
    }
    return usbModeFromName(want, out);
}

// The selectable USB modes, in display order. kelly only when compiled in.
static const UsbMode kUsbModes[] = {
    USB_LOGGING, USB_SLCAN,
#if defined(ENABLE_KELLY)
    USB_KELLY,
#endif
};

// GET /usb — small self-contained, JS-free control page. Each mode is a POST
// form; submitting sets the mode and 303-redirects back here so the page
// re-renders with the active button marked (and a refresh doesn't re-submit).
void handleUsbPage() {
    noteHttpActivity();
    String body = F(
        "<!doctype html><meta charset=utf-8>"
        "<meta name=viewport content='width=device-width,initial-scale=1'>"
        "<title>USB mode</title><style>"
        "body{font-family:system-ui,sans-serif;max-width:420px;margin:0 auto;padding:16px;"
        "background:#f0f2f5;color:#212121}h2{font-size:1.1em}form{margin:0}"
        "button{display:block;width:100%;padding:14px;margin:8px 0;border:0;border-radius:10px;"
        "font-size:1em;background:#fff;box-shadow:0 1px 2px rgba(0,0,0,.1);cursor:pointer}"
        "button.on{background:#c8e6c9;color:#1b5e20;font-weight:600}"
        ".d{color:#757575;font-size:.85em}a{color:#1976d2}</style>"
        "<h2>USB port mode</h2>");
    for (UsbMode m : kUsbModes) {
        const char* name = usbModeName(m);
        bool on = (m == g_usb_mode);
        body += F("<form method=post action=/usb><button name=mode value=");
        body += name;
        if (on) body += F(" class=on");
        body += F(">");
        body += name;
        if (on) body += F(" \xE2\x9C\x93");   // ✓
        body += F("</button></form>");
    }
    body += F("<p class=d>logging = device debug logging messages<br>"
        "slcan = CAN adapter over USB"
#if defined(ENABLE_KELLY)
        "<br>kelly = hydraulic Kelly controller bridge over USB"
#endif
        "</p>");
    server.send(200, "text/html", body);
}

// POST /usb — the one mode-setting endpoint, for both the page's form buttons
// and scripting. Sets the mode from a submitted form field or query arg, then
// 303-redirects back to GET /usb so the page re-renders with the new state (and
// a refresh doesn't re-submit). Scripting: curl -L -X POST '.../usb?mode=slcan'.
// An unknown/unavailable mode is a 400; the buttons only ever submit valid ones.
void handleUsbPost() {
    noteHttpActivity();
    UsbMode m;
    if (!usbWantedMode(m)) {
        server.send(400, "text/plain", "unknown or unavailable mode\r\n");
        return;
    }
    g_usb_mode = m;
    server.sendHeader("Location", "/usb");
    server.send(303, "text/plain", "");
}

// GET /logs — dump the recent device-log ring (oldest -> newest) as text. The ring
// bytes are snapshotted under the spinlock into a local buffer, then sent outside
// the critical section (no heap work while interrupts are masked).
void handleLog() {
    noteHttpActivity();
    static char snap[sizeof(g_log_ring) + 1];
    size_t len;
    portENTER_CRITICAL(&g_log_mux);
    if (g_log_wrapped) {
        size_t tail = sizeof(g_log_ring) - g_log_head;
        memcpy(snap, g_log_ring + g_log_head, tail);
        memcpy(snap + tail, g_log_ring, g_log_head);
        len = sizeof(g_log_ring);
    } else {
        memcpy(snap, g_log_ring, g_log_head);
        len = g_log_head;
    }
    portEXIT_CRITICAL(&g_log_mux);
    snap[len] = '\0';
    server.send(200, "text/plain", len ? snap : "(no log yet)\r\n");
}

// Apply new STA credentials: AP-password gated, validated, persisted to NVS,
// then live re-join (no reboot). The soft-AP stays up throughout.
void handleWifiSave() {
    noteHttpActivity();
    if (!secretEquals(server.arg("ap_pass"), AP_PASS)) {
        server.send(401, "text/plain", "wrong AP password\n");
        return;
    }
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");
    if (ssid.length() > 32) {
        server.send(400, "text/plain", "SSID too long (max 32)\n");
        return;
    }
    if (pass.length() != 0 && (pass.length() < 8 || pass.length() > 63)) {
        server.send(400, "text/plain",
                    "password must be empty or 8-63 chars (WPA2)\n");
        return;
    }

    strlcpy(g_sta_ssid, ssid.c_str(), sizeof(g_sta_ssid));
    strlcpy(g_sta_pass, pass.c_str(), sizeof(g_sta_pass));
    saveStaCreds(g_sta_ssid, g_sta_pass);

    WiFi.mode(staConfigured() ? WIFI_AP_STA : WIFI_AP);
    WiFi.disconnect(false);
    if (staConfigured()) staBeginJoin();

    logLine("WiFi: STA reconfigured to \"%s\" (pass %u chars)",
            g_sta_ssid, (unsigned)strlen(g_sta_pass));

    String msg = staConfigured()
        ? String("saved; re-joining \"") + g_sta_ssid + "\"\n"
        : String("saved; STA disabled (AP only)\n");
    server.send(200, "text/plain", msg);
}

void handleRoot() {
    noteHttpActivity();
    // HTML lives in src/dashboard.html; embedded via board_build.embed_txtfiles.
    // Length excludes the trailing null byte that embed_txtfiles appends.
    size_t len = dashboard_html_end - dashboard_html_start - 1;
    server.send_P(200, "text/html", (PGM_P)dashboard_html_start, len);
}

#if defined(HAS_SD)
// ── SD file access API ────────────────────────────────────────────────────────
// See "Pulling files over WiFi" in esp32-s3/README.md. /sd/status is
// in-RAM only (poll freely); /sd/sessions, /sd/sessions/{id} GET (tar) and DELETE
// touch the card under g_sd_mutex and answer 503 unless a session is logging.

// Minimal built-in browser UI at /sd: shows /sd/status and the /sd/sessions
// inventory, each session with a download link (its tar). Self-contained — no embedded
// asset, no external resources — so it costs only this string in flash. It
// fetches the two JSON endpoints once on load (Refresh re-fetches); it does not
// poll, so an open tab won't keep the board awake past the download.
static const char SD_INDEX_HTML[] PROGMEM = R"HTML(<!doctype html>
<meta charset=utf-8>
<meta name=viewport content="width=device-width,initial-scale=1">
<title>SD sessions</title>
<style>
 body{font:14px/1.5 system-ui,sans-serif;margin:1rem;max-width:760px}
 h1{font-size:1.1rem}
 #status{margin:.5rem 0;padding:.5rem .7rem;border:1px solid #ccc;border-radius:6px}
 table{border-collapse:collapse;width:100%}
 th,td{text-align:left;padding:.35rem .5rem;border-bottom:1px solid #ddd}
 td.num,th.num{text-align:right;font-variant-numeric:tabular-nums}
 .muted{color:#777}
 button{font:inherit;padding:.2rem .7rem}
 @media (prefers-color-scheme:dark){
  body{background:#111;color:#ddd}#status{border-color:#444}
  th,td{border-color:#333}a{color:#6bf}}
</style>
<h1>SD sessions</h1>
<p><a href=/>&lsaquo; Dashboard</a></p>
<div id=status class=muted>Loading&hellip;</div>
<p><button onclick=load()>Refresh</button> <span id=err class=muted></span></p>
<table><thead><tr><th>Session<th class=num>Files<th class=num>Size<th>Download</thead>
<tbody id=rows></tbody></table>
<script>
function mb(kb){return((kb||0)/1024).toFixed(1)+' MB'}
function human(b){if(b==null)return'';var u=['B','KB','MB','GB'],i=0;b=+b;
 while(b>=1024&&i<u.length-1){b/=1024;i++}return b.toFixed(i?1:0)+' '+u[i]}
function pad(n){return 's'+String(n).padStart(5,'0')}
async function jget(u){var r=await fetch(u);if(!r.ok)throw Error(u+' → '+r.status);return r.json()}
async function loadStatus(){var el=document.getElementById('status');
 try{var s=await jget('/sd/status'),t=s.state;
  if(s.state==='logging')t='logging '+(s.dir||pad(s.session))+' · '+mb(s.kb_written)+
   ' written · '+human((s.free_mb||0)*1048576)+' free';
  el.textContent=t;el.className='';
 }catch(e){el.textContent='status: '+e.message;el.className='muted'}}
async function loadList(){var tb=document.getElementById('rows'),err=document.getElementById('err');
 try{var d=await jget('/sd/sessions');err.textContent='';
  tb.innerHTML=(d.sessions||[]).sort(function(a,b){return b.id-a.id}).map(function(s){
   var nm=s.dir||pad(s.id);return '<tr><td>'+nm+(s.active?' <span class=muted>(active)</span>':'')+
    '<td class=num>'+((s.files||[]).length)+'<td class=num>'+human(s.bytes)+
    '<td><a href="/sd/sessions/'+s.id+'" download>'+nm+'.tar</a>';
  }).join('')||'<tr><td colspan=4 class=muted>No sessions</td></tr>';
 }catch(e){err.textContent=e.message}}
function load(){loadStatus();loadList()}
load();
</script>
)HTML";

static void handleSdIndex() {
    noteHttpActivity();
    server.send_P(200, "text/html", SD_INDEX_HTML);
}

static void sdSendError(int code, const char* msg) {
    server.send(code, "application/json",
                String("{\"error\":\"") + msg + "\"}");
}

// Cheap logging status + the diagnostics that used to ride along in /json
// (raw_part, json_part, recoveries, fail_op, fail_kb). No mutex, no card I/O.
static void sdStatusJson(JsonDocument& doc) {
    doc["state"] = g_sd.state;
    if (g_sd_active) {
        doc["session"]    = g_sd.session;
        doc["dir"]        = g_sd.dir + 1;   // "sNNNNN" or "sNNNNN-socSS"
        doc["raw_part"]   = g_sd_raw.part;
        doc["json_part"]  = g_sd_json.part;
        doc["kb_written"] = g_sd.kb_written;
        doc["free_mb"]    = g_sd.free_mb;
    }
    if (g_sd_raw.dropped)  doc["raw_dropped"]  = g_sd_raw.dropped;
    if (g_sd_json.dropped) doc["json_dropped"] = g_sd_json.dropped;
    if (g_sd.recoveries)   doc["recoveries"]   = g_sd.recoveries;
    if (g_sd.fail_op[0]) {
        doc["fail_op"] = g_sd.fail_op;
        doc["fail_kb"] = g_sd.fail_kb;
    }
}

static void handleSdStatus() {
    noteHttpActivity();
    JsonDocument doc;
    sdStatusJson(doc);
    String out;
    serializeJsonPretty(doc, out);
    server.send(200, "application/json", out);
}

// Session/file inventory: one mutex-guarded walk of the card. Only /sNNNNN
// directories are listed (same sessionParse() filter as the reaper).
static bool sdListJson(JsonDocument& doc) {
    auto sessions = doc["sessions"].to<JsonArray>();
    bool open_ok = true;
    {
        SdLock lock;
        File root = SD.open("/");
        if (!root) { open_ok = false; }
        else {
        for (File e = root.openNextFile(); e; e = root.openNextFile()) {
            uint32_t n;
            if (e.isDirectory() && sessionParse(sdBasename(e.name()), n)) {
                auto s = sessions.add<JsonObject>();
                s["id"]     = n;
                s["dir"]    = sdBasename(e.name());   // "sNNNNN" or "sNNNNN-SS"
                s["active"] = (n == g_sd.session);
                uint64_t total = 0;
                char path[24];
                snprintf(path, sizeof path, "/%s", sdBasename(e.name()));
                auto files = s["files"].to<JsonArray>();
                File d = SD.open(path);
                if (d) {
                    for (File f = d.openNextFile(); f; f = d.openNextFile()) {
                        if (!f.isDirectory()) {
                            auto fo = files.add<JsonObject>();
                            fo["name"] = sdBasename(f.name());   // ArduinoJson 7 copies
                            fo["size"] = (uint32_t)f.size();
                            total += f.size();
                        }
                        f.close();
                    }
                    d.close();
                }
                s["bytes"] = total;
            }
            e.close();
        }
        root.close();
        }
    }
    return open_ok;
}

static void handleSdList() {
    noteHttpActivity();
    if (!g_sd_active) { sdSendError(503, "sd_unavailable"); return; }
    JsonDocument doc;
    if (!sdListJson(doc)) { sdSendError(500, "open_root"); return; }
    String out;
    serializeJsonPretty(doc, out);
    server.send(200, "application/json", out);
}

// Minimal USTAR header for one regular file. `name` ("s00042/can_00.asc") is
// far below the 100-byte field. mtime is 0 — the ESP32 has no RTC, matching
// the nominal date in the .asc header.
static void tarFillHeader(uint8_t hdr[512], const char* name, uint32_t size) {
    memset(hdr, 0, 512);
    strncpy((char*)hdr, name, 99);                 // name
    memcpy(hdr + 100, "0000644", 8);               // mode
    memcpy(hdr + 108, "0000000", 8);               // uid
    memcpy(hdr + 116, "0000000", 8);               // gid
    char oct[13];
    snprintf(oct, sizeof oct, "%011lo", (unsigned long)size);
    memcpy(hdr + 124, oct, 12);                    // size
    memcpy(hdr + 136, "00000000000", 12);          // mtime
    hdr[156] = '0';                                // typeflag: regular file
    memcpy(hdr + 257, "ustar", 6);                 // magic (NUL-terminated)
    memcpy(hdr + 263, "00", 2);                    // version
    memset(hdr + 148, ' ', 8);                     // checksum: spaces while summing
    uint32_t sum = 0;
    for (int i = 0; i < 512; i++) sum += hdr[i];
    snprintf(oct, sizeof oct, "%06lo", (unsigned long)sum);
    memcpy(hdr + 148, oct, 6);
    hdr[154] = '\0';
    hdr[155] = ' ';
}

// Push `n` bytes to the client, tolerating partial writes. Bounded retries so
// a wedged socket can't hang the loop task forever.
static bool sdClientWrite(WiFiClient& client, const uint8_t* p, size_t n) {
    int stalls = 0;
    while (n) {
        if (!client.connected()) return false;
        size_t w = client.write(p, n);
        if (w == 0) {
            if (++stalls > 50) return false;
            delay(2);
            continue;
        }
        stalls = 0;
        p += w;
        n -= w;
    }
    return true;
}

// Parse the {id} path segment as a plain decimal session number.
// Returns false on empty/garbage (→ 404, matching a nonexistent session).
static bool sdParseIdArg(uint32_t& id) {
    String arg = server.pathArg(0);
    if (arg.isEmpty()) return false;
    char* end = nullptr;
    id = strtoul(arg.c_str(), &end, 10);
    return end && *end == '\0';
}

// Drain the CAN controllers and emit the periodic snapshot. Called from loop()
// and, per chunk, from the tar streamer so a multi-MB download never starves
// the sole CAN consumer.
static void canServiceTick();

// A session as one uncompressed USTAR stream, shared by GET /sd/sessions/{id}
// and the USB `sd get` command. Member sizes freeze at plan time, so the
// active session yields a consistent snapshot ≤~1 s stale. If a member reads
// short of its frozen size (read error / file gone), the stream is truncated,
// so the receiver detects a short read against the announced length rather
// than receiving a byte-perfect zero-filled file. The mutex is held per chunk,
// never across sink I/O. Callers hold an SdStreamGuard for the whole transfer
// so the reaper cannot delete the session mid-stream.
struct SdTarMember { String name; uint32_t size; };
typedef bool (*SdSink)(void* ctx, const uint8_t* p, size_t n);   // false = receiver gone

// Freeze the member list and compute the exact archive size. False = no such
// session. `dir` (≥ 24 bytes) receives the on-disk path resolved under the
// lock — it may carry a "-socSS" SOC suffix, so callers can't rebuild "/sNNNNN".
static bool sdTarPlan(uint32_t id, char* dir, size_t dir_cap,
                      std::vector<SdTarMember>& members, uint64_t& total) {
    {
        SdLock lock;
        if (!sdResolveDir(id, dir, dir_cap)) return false;
        File d = SD.open(dir);
        if (!d || !d.isDirectory()) {
            if (d) d.close();
            return false;
        }
        for (File f = d.openNextFile(); f; f = d.openNextFile()) {
            if (!f.isDirectory())
                members.push_back({ String(sdBasename(f.name())),
                                    (uint32_t)f.size() });
            f.close();
        }
        d.close();
    }
    total = 1024;   // end-of-archive: two zero blocks
    for (auto& m : members)
        total += 512 + (((uint64_t)m.size + 511) / 512) * 512;
    return true;
}

// Push the planned archive through `sink`. False = truncated (sink refused a
// write, or a member read short); the caller decides how to drop the connection.
static bool sdTarStream(const char* dir, const std::vector<SdTarMember>& members,
                        SdSink sink, void* ctx) {
    static uint8_t buf[4096];   // loop-task stack is tight; single-threaded caller
    for (auto& m : members) {
        char arcname[48], path[48];
        snprintf(arcname, sizeof arcname, "%s/%s", dir + 1, m.name.c_str());
        snprintf(path,    sizeof path,    "%s/%s", dir,     m.name.c_str());
        uint8_t hdr[512];
        tarFillHeader(hdr, arcname, m.size);
        if (!sink(ctx, hdr, 512)) return false;

        File f;
        { SdLock lock; f = SD.open(path, FILE_READ); }
        uint32_t sent = 0;
        bool ok = true;
        while (sent < m.size) {
            size_t want = m.size - sent;
            if (want > sizeof buf) want = sizeof buf;
            int n;
            { SdLock lock; n = f ? f.read(buf, want) : -1; }
            if (n <= 0 || !sink(ctx, buf, n)) { ok = false; break; }
            sent += n;
            canServiceTick();    // keep draining CAN between chunks; not under SdLock
            noteHttpActivity();  // a multi-minute download keeps deferring quiet sleep
        }
        { SdLock lock; if (f) f.close(); }
        if (!ok) return false;

        size_t pad = (512 - (m.size % 512)) % 512;
        if (pad) {
            memset(buf, 0, pad);
            if (!sink(ctx, buf, pad)) return false;
        }
    }
    memset(buf, 0, 1024);
    return sink(ctx, buf, 1024);   // end-of-archive trailer
}

static bool sdHttpSink(void* ctx, const uint8_t* p, size_t n) {
    return sdClientWrite(*static_cast<WiFiClient*>(ctx), p, n);
}

// GET /sd/sessions/{id} — see sdTarPlan/sdTarStream. Content-Length is exact,
// and a truncated stream closes the socket so the client sees the short read.
static void handleSdSessionGet() {
    noteHttpActivity();
    if (!g_sd_active) { sdSendError(503, "sd_unavailable"); return; }
    uint32_t id;
    if (!sdParseIdArg(id)) { sdSendError(404, "not_found"); return; }

    SdStreamGuard stream_guard(id);   // clears g_sd_http_stream_session on any return
    char dir[24];
    std::vector<SdTarMember> members;
    uint64_t total;
    if (!sdTarPlan(id, dir, sizeof dir, members, total)) { sdSendError(404, "not_found"); return; }
    if (total > UINT32_MAX) { sdSendError(507, "too_large"); return; }

    server.setContentLength((size_t)total);
    server.sendHeader("Content-Disposition",
                      String("attachment; filename=") + (dir + 1) + ".tar");   // sNNNNN[-socSS].tar
    server.send(200, "application/x-tar", "");
    WiFiClient client = server.client();
    if (!sdTarStream(dir, members, sdHttpSink, &client)) client.stop();
}

// DELETE /sd/sessions/{id} — recursively remove a session directory via the
// reaper's helper. The active session is never deletable. free_mb is
// recomputed here (usedBytes() is slow, but deletes are rare) so the response
// reflects the space just reclaimed.
static const char* sdDeleteSession(uint32_t id, uint32_t& free_mb) {
    if (id == g_sd.session) return "active_session";
    // Cannot race on the single-threaded WebServer, but refuse deleting a
    // session an HTTP client is streaming — one line, future-proof.
    if (id == g_sd_http_stream_session) return "streaming";

    char dir[24];   // resolved under the lock — may carry a "-socSS" SOC suffix

    enum Result { OK, NOT_FOUND, REMOVE_FAILED } result = OK;
    free_mb = 0;
    {
        SdLock lock;
        if (!sdResolveDir(id, dir, sizeof dir)) {
            result = NOT_FOUND;
        } else {
            if (!sdRemoveSessionDir(dir)) {
                result = REMOVE_FAILED;
            } else {
                uint64_t total = SD.totalBytes();
                uint64_t used  = SD.usedBytes();
                g_sd.free_mb = (uint32_t)((total > used ? total - used : 0) >> 20);
                free_mb = g_sd.free_mb;
            }
        }
    }
    if (result == NOT_FOUND)     return "not_found";
    if (result == REMOVE_FAILED) return "remove_failed";
    return nullptr;
}

static void handleSdSessionDelete() {
    noteHttpActivity();
    if (!g_sd_active) { sdSendError(503, "sd_unavailable"); return; }
    uint32_t id;
    if (!sdParseIdArg(id)) { sdSendError(404, "not_found"); return; }
    uint32_t free_mb;
    const char* err = sdDeleteSession(id, free_mb);
    if (err) {
        int code = !strcmp(err, "not_found") ? 404
                 : !strcmp(err, "remove_failed") ? 500 : 409;
        sdSendError(code, err);
        return;
    }
    server.send(200, "application/json",
                String("{\"free_mb\":") + free_mb + "}");
}
#endif  // HAS_SD

void handleNotFound() {
    // The soft-AP's wildcard DNS lands every hostname here, including phone
    // connectivity probes (generate_204 / hotspot-detect.html). Answering
    // those with a redirect — not a 404 — makes the OS classify the AP as a
    // captive portal and auto-open the dashboard when someone joins.
    // localIP() is the board's address on whichever interface the request
    // arrived on, so it also tells AP requests apart from station ones: on the
    // bench network there's no wildcard DNS and no portal to satisfy, so a
    // mistyped path should say 404 rather than silently bounce to the root.
    IPAddress local = server.client().localIP();
    if (local != WiFi.softAPIP()) {
        server.send(404, "text/plain", "Not found: " + server.uri() + "\n");
        return;
    }
    server.sendHeader("Location", "http://" + local.toString() + "/");
    server.send(302, "text/plain", "");
}

// ── USB mode: console `mode` command + logging-mode input/heartbeat ───────────
// Recognizes a `mode` line typed over the USB console. `mode` alone reports the
// current + available modes; `mode <name>` switches. Returns true if the line was
// a mode command, so the SLCAN handler can consume it before its own parsing.
static bool tryModeCommand(const char* line) {
    if (strncmp(line, "mode", 4) != 0) return false;
    const char* p = line + 4;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') {                       // bare `mode` -> report
        Serial.printf("usb mode: %s (available: logging slcan"
#if defined(ENABLE_KELLY)
                      " kelly"
#endif
                      ")\r\n", usbModeName(g_usb_mode));
        return true;
    }
    char name[16]; size_t n = 0;            // first whitespace-delimited token
    while (p[n] && p[n] != ' ' && p[n] != '\t' && n < sizeof(name) - 1) {
        name[n] = p[n]; n++;
    }
    name[n] = '\0';
    UsbMode m;
    if (usbModeFromName(String(name), m)) {
        g_usb_mode = m;
        Serial.printf("usb mode -> %s\r\n", usbModeName(m));
    } else {
        Serial.printf("usb mode: unknown '%s'\r\n", name);
    }
    return true;
}

// Recognizes a `wifi` line over the USB console. Wired into both the logging poll
// and the SLCAN dispatch, so it works in any USB role. `wifi` alone reports the
// station SSID and link state; `wifi clear` erases the stored STA credentials and
// drops to a solid AP-only radio — the field reset when a stale/out-of-range STA
// network keeps dragging the soft-AP beacon off-channel. Returns true if the line
// was a wifi command, so the SLCAN handler consumes it before its own parsing.
static bool tryWifiCommand(const char* line) {
    if (strncmp(line, "wifi", 4) != 0) return false;
#if defined(NO_WIFI)
    Serial.printf("wifi: disabled in this build (-DNO_WIFI)\r\n");
    return true;                            // never touch the radio in a silent build
#else
    const char* p = line + 4;
    while (*p == ' ' || *p == '\t') p++;
    if (strcmp(p, "clear") == 0) {
        g_sta_ssid[0] = g_sta_pass[0] = '\0';
        saveStaCreds(g_sta_ssid, g_sta_pass);   // persist blank -> AP-only after reboot too
        // Tear down the live STA link *before* dropping to AP-only. Order matters:
        // WiFi.mode(WIFI_AP) removes the STA interface, so a disconnect issued
        // after it never deauths — the radio stays associated (sta=connected) until
        // reboot. eraseap=true also wipes the driver's remembered AP so it can't
        // silently reassociate.
        WiFi.disconnect(/*wifioff=*/true, /*eraseap=*/true);
        WiFi.mode(WIFI_AP);
        Serial.printf("wifi: STA cleared -> AP-only\r\n");
    } else if (*p == '\0') {
        Serial.printf("wifi: ssid=\"%s\" sta=%s\r\n", g_sta_ssid,
                      WiFi.status() == WL_CONNECTED ? "connected" : "down");
    } else {
        Serial.printf("wifi: unknown '%s' (try: wifi | wifi clear)\r\n", p);
    }
    return true;
#endif
}

// `canopen` / `canopen off` / `canopen on` over the USB console, in any USB
// role. Pausing the poller frees the Curtis's single SDO server for a host tool
// (canopen/sdo_write.py, canopen_dump.py) that needs undisturbed request/reply.
// Not persisted: a reboot re-enables it.
static bool tryCanopenCommand(const char* line) {
    if (strncmp(line, "canopen", 7) != 0) return false;
#if !defined(CANOPEN_POLL)
    Serial.printf("canopen: poller not in this build (-DCANOPEN_POLL)\r\n");
#else
    const char* p = line + 7;
    while (*p == ' ' || *p == '\t') p++;
    if      (strcmp(p, "off") == 0) g_canopen.enabled = false;
    else if (strcmp(p, "on")  == 0) g_canopen.enabled = true;
    else if (*p != '\0') { Serial.printf("canopen: unknown '%s' (try: canopen | canopen off | canopen on)\r\n", p); return true; }
    Serial.printf("canopen: %s  node=%u sent=%lu replies=%lu timeouts=%lu\r\n",
                  g_canopen.enabled ? "on" : "off", (unsigned)g_canopen.node,
                  (unsigned long)g_canopen.sent, (unsigned long)g_canopen.replies,
                  (unsigned long)g_canopen.timeouts);
#endif
    return true;
}

#if defined(HAS_SD)
// Never hand HWCDC more than its free ring space. Its SOF-watchdog "plugged"
// state flaps for a few ms even on a healthy link, and a write that arrives
// during a flap takes the not-connected path: if the write is larger than the
// ring it keeps only the ring's worth of it, drops the rest, and still reports
// the full size — observed on the bench as a 19 MB pull landing ~3.8 KB short
// with a splice mid-file. A write that fits the free space is simply queued on
// that path, so sizing each write to availableForWrite() makes a flap harmless.
static bool sdUsbSink(void*, const uint8_t* p, size_t n) {
    uint32_t stall_ms = 0;
    while (n) {
        size_t room = Serial.availableForWrite();
        size_t w = room ? Serial.write(p, room < n ? room : n) : 0;
        if (w == 0) {                       // ring full: host is behind (or gone)
            if (++stall_ms > 2000) return false;
            delay(1);
            continue;
        }
        stall_ms = 0;
        p += w;
        n -= w;
    }
    return true;
}
#endif

// Recognizes an `sd` line over the USB console: the /sd/* HTTP API without WiFi,
// for pulling sessions over the (much faster) USB cable. Wired into both the
// logging poll and the SLCAN dispatch like `wifi`. Every reply starts with
// "sd: " so a host can skip interleaved log lines. See esp32-s3/sd-pull.py.
//   sd           -> sd: {status json}        (GET /sd/status)
//   sd list      -> sd: {sessions json}      (GET /sd/sessions)
//   sd get N     -> sd: tar N <bytes>\r\n then exactly <bytes> of USTAR
//                   (GET /sd/sessions/N; a short stream = the same truncation)
//   sd delete N  -> sd: deleted N free_mb=M  (DELETE /sd/sessions/N)
//   errors       -> sd: error <tag>          (the HTTP API's tags)
static bool trySdCommand(const char* line) {
    if (strncmp(line, "sd", 2) != 0) return false;
    if (line[2] != '\0' && line[2] != ' ' && line[2] != '\t') return false;
#if !defined(HAS_SD)
    Serial.printf("sd: error no_sd_reader\r\n");   // board has no card slot
    return true;
#else
    const char* p = line + 2;
    while (*p == ' ' || *p == '\t') p++;
    JsonDocument doc;
    String out;
    if (*p == '\0') {
        sdStatusJson(doc);
        serializeJson(doc, out);
        Serial.printf("sd: %s\r\n", out.c_str());   // one write: no log line can split it
        return true;
    }
    if (!g_sd_active) { Serial.printf("sd: error sd_unavailable\r\n"); return true; }
    if (strcmp(p, "list") == 0) {
        if (!sdListJson(doc)) { Serial.printf("sd: error open_root\r\n"); return true; }
        serializeJson(doc, out);
        Serial.printf("sd: %s\r\n", out.c_str());
        return true;
    }
    bool get = strncmp(p, "get ", 4) == 0, del = strncmp(p, "delete ", 7) == 0;
    const char* num = p + (get ? 4 : 7);
    char* end = nullptr;
    uint32_t id = (get || del) ? strtoul(num, &end, 10) : 0;
    if (!(get || del) || !end || *end != '\0' || end == num) {
        Serial.printf("sd: error bad_command (try: sd | sd list | sd get N | sd delete N)\r\n");
        return true;
    }
    if (del) {
        uint32_t free_mb;
        const char* err = sdDeleteSession(id, free_mb);
        if (err) Serial.printf("sd: error %s\r\n", err);
        else     Serial.printf("sd: deleted %lu free_mb=%lu\r\n",
                               (unsigned long)id, (unsigned long)free_mb);
        return true;
    }
    SdStreamGuard stream_guard(id);   // reaper must not delete it mid-stream
    char dir[24];
    std::vector<SdTarMember> members;
    uint64_t total;
    if (!sdTarPlan(id, dir, sizeof dir, members, total)) { Serial.printf("sd: error not_found\r\n"); return true; }
    if (total > UINT32_MAX)             { Serial.printf("sd: error too_large\r\n"); return true; }
    g_usb_sd_stream = true;            // mute log echo + SLCAN frames until done
    Serial.printf("sd: tar %lu %lu\r\n", (unsigned long)id, (unsigned long)total);
    sdTarStream(dir, members, sdUsbSink, nullptr);  // short stream = truncation, as HTTP
    Serial.flush();
    g_usb_sd_stream = false;
    return true;
#endif
}

// Runs each loop iteration while in LOGGING mode: accepts a `mode` command typed
// over USB (other input discarded) and emits a ~10 s device-status heartbeat.
void usbLoggingPoll() {
    static char    buf[24];
    static uint8_t len = 0;
    while (Serial.available()) {            // (a) line-buffered `mode` command
        char c = Serial.read();
        if (c == '\r' || c == '\n') {
            if (len > 0) {
                buf[len] = '\0';
                if (!tryModeCommand(buf) && !tryWifiCommand(buf) && !tryCanopenCommand(buf)) trySdCommand(buf);
                len = 0;
            }
        } else if (len < sizeof(buf) - 1) {
            buf[len++] = c;
        } else {
            len = 0;                        // overlong line: reset (commands are short)
        }
    }

    static uint32_t next = 0;               // (b) periodic heartbeat
    uint32_t now = millis();
    if (now < next) return;
    next = now + 10000;
    uint32_t age = g_frames_rx ? (now - g_last_frame_ms) : 0;
    char msg[160];
    int w = snprintf(msg, sizeof(msg),
        "[%lus] usb=logging  can:%lu rx last %lus  wifi=%s  heap=%u",
        (unsigned long)(now / 1000), (unsigned long)g_frames_rx,
        (unsigned long)(age / 1000),
        WiFi.status() == WL_CONNECTED ? "sta" : (g_ap_running ? "ap" : "down"),
        (unsigned)ESP.getFreeHeap());
#if defined(ENABLE_KELLY)
    if (g_kelly.valid && w > 0 && w < (int)sizeof(msg))
        snprintf(msg + w, sizeof(msg) - w, "  kelly:%lu rx last %lus",
                 (unsigned long)g_kelly_blocks_ok,
                 (unsigned long)((now - g_kelly.last_seen_ms) / 1000));
#endif
    logLine("%s", msg);
}

// ── SLCAN ─────────────────────────────────────────────────────────────────────
// Presents the CAN bus as an SLCAN device over USB CDC serial.
// python-can: interface='slcan', channel='/dev/cu.usbmodem...'
// Receive always works; transmit (t/T commands) is gated on -DCAN_ALLOW_TX and
// routes to can0 (the native TWAI controller) only — SLCAN has no channel
// concept, so it never reaches the MCP2515 (can1). A listen-only build answers
// every t/T with BELL.

// slcan_buf/slcan_len/slcan_open are declared near the top of the
// "── HTTP handlers ──" section (main.cpp:1902-1904, ahead of this section)
// so handleWifiSave's boot-log line can reference slcan_open before this
// section runs at file scope.

void slcanSendFrame(const twai_message_t& msg) {
    if (!slcan_open || g_usb_sd_stream) return;
    char line[32];
    // 'T' + 8 hex ID digits for 29-bit frames, 't' + 3 for 11-bit.
    int n = msg.extd
        ? snprintf(line, sizeof(line), "T%08" PRIX32 "%u",
                   msg.identifier, msg.data_length_code)
        : snprintf(line, sizeof(line), "t%03" PRIX32 "%u",
                   msg.identifier, msg.data_length_code);
    // Bound n so the two hex digits and the trailing '\r' always fit: if n
    // ever passed sizeof(line), the sizeof(line) - n below would underflow
    // and line[n++] would land out of bounds. Unreachable while loop()
    // clamps DLC to 8, but the formatter shouldn't lean on that.
    for (int i = 0; i < msg.data_length_code && n < (int)sizeof(line) - 3; i++)
        n += snprintf(line + n, sizeof(line) - n, "%02X", msg.data[i]);
    line[n++] = '\r';
    // Never block the CAN drain on a stalled USB host: if the CDC TX buffer
    // can't take the whole line, drop it (like the SD ring and the socketcand
    // tap) rather than stall loop() per frame. A reader that opened the SLCAN
    // tap but stopped draining — e.g. the bench soak, which holds the port open
    // while flooding the bus — would otherwise make every Serial.write() block,
    // starving HTTP/BLE and overflowing the RX queue under load.
    if (Serial.availableForWrite() >= n)
        Serial.write((uint8_t*)line, n);
    else
        g_slcan_tx_dropped++;
}

// Single hex digit -> 0..15, or -1 if not a hex character.
static int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

#if CAN_TX_ENABLED
// Inject a frame onto can0 (native TWAI). Shared by the SLCAN t/T handler and
// the socketcand channel-0 `< send >` so the two TX paths can't drift. Returns
// true if the driver queued the frame. Only compiled when TX is enabled — in a
// listen-only build there is no code that can reach the bus.
static bool canTransmit0(uint32_t id, bool extd, uint8_t dlc, const uint8_t* data) {
    twai_message_t tx = {};
    tx.identifier       = id;
    tx.extd             = extd ? 1 : 0;
    tx.data_length_code = dlc;
    memcpy(tx.data, data, dlc);
    return twai_transmit(&tx, pdMS_TO_TICKS(10)) == ESP_OK;
}
#endif

#if defined(CANOPEN_POLL)
static inline void canopenOnFrame(const twai_message_t& msg) {
    // Any SDO response (upload, or an abort for a missing object) from the
    // current node counts as "node is here" and clears the search state.
    if (!msg.extd && msg.identifier == (uint32_t)(0x580 + g_canopen.node) && g_canopen.pending) {
        g_canopen.pending = false;
        g_canopen.replies++;
        g_canopen.miss = 0;
    }
}

static void canopenPollTick() {
    uint32_t now = millis();
    if (g_canopen.pending) {
        if (now - g_canopen.sent_ms < CANOPEN_POLL_TIMEOUT_MS) return;
        g_canopen.pending = false;
        g_canopen.timeouts++;
        // The controller's CANopen node ID has been observed to change across a
        // key cycle (40 -> 39). Once we lose it, walk every node ID (one poll
        // each) until a response returns, then lock on. 11-bit SDO requests
        // don't touch the 29-bit J1939 traffic, so scanning is harmless here.
        if (++g_canopen.miss >= CANOPEN_RELOCK_MISS)
            g_canopen.node = g_canopen.node >= 127 ? 1 : g_canopen.node + 1;
    }
    if (now - g_canopen.sent_ms < CANOPEN_POLL_GAP_MS) return;
    if (!g_canopen.enabled) return;
    if (!g_motor.last_seen_ms || now - g_motor.last_seen_ms > CANOPEN_ALIVE_MS) return;
    uint16_t index = kCanopenObjects[g_canopen.idx];
    uint8_t req[8] = { 0x40, (uint8_t)(index & 0xFF), (uint8_t)(index >> 8), 0x00, 0, 0, 0, 0 };
    g_canopen.sent_ms = now;
    if (!canTransmit0(0x600 + g_canopen.node, false, 8, req)) { g_canopen.tx_fail++; return; }
    g_canopen.sent++;
    g_canopen.pending = true;
    if (++g_canopen.idx >= sizeof kCanopenObjects / sizeof kCanopenObjects[0]) {
        g_canopen.idx = 0;
        g_canopen.sweeps++;
    }
}
#endif  // CANOPEN_POLL

void slcanHandleCommand(const char* cmd) {
    // A `mode …`, `wifi …` or `sd …` line is consumed here first; none collides
    // with SLCAN's single-letter commands (SLCAN's `s` takes hex, never `sd`),
    // so python-can is unaffected.
    if (tryModeCommand(cmd)) return;
    if (tryWifiCommand(cmd)) return;
    if (tryCanopenCommand(cmd)) return;
    if (trySdCommand(cmd)) return;
    switch (cmd[0]) {
        case 'O': slcan_open = true;  Serial.write('\r'); break;
        case 'C': slcan_open = false; Serial.write('\r'); break;
        case 'S': Serial.write('\r'); break;   // speed — fixed at 250k
        case 'V': Serial.print("V1013\r"); break;
        case 'N': Serial.print("NA000\r"); break;
        case 'F': Serial.print("F00\r");   break;
        // Transmit: t<iii><l><dd..> (11-bit) / T<iiiiiiii><l><dd..> (29-bit).
        // Reply CR on success, BELL (\a) on any parse/TX error — the Lawicel
        // convention python-can tolerates. Only functional when built with
        // -DCAN_ALLOW_TX; a listen-only build rejects every frame with BELL.
        case 't':
        case 'T': {
#if !CAN_TX_ENABLED
            Serial.write('\a');   // listen-only build: injection disabled
#else
            if (!slcan_open) { Serial.write('\a'); break; }
            bool extd = (cmd[0] == 'T');
            int idlen = extd ? 8 : 3;
            size_t len = strlen(cmd);
            if (len < (size_t)(1 + idlen + 1)) { Serial.write('\a'); break; }
            bool bad = false;
            uint32_t id = 0;
            for (int i = 0; i < idlen && !bad; i++) {
                int nib = hexNibble(cmd[1 + i]);
                if (nib < 0) bad = true; else id = (id << 4) | (uint32_t)nib;
            }
            int dlc = hexNibble(cmd[1 + idlen]);
            if (bad || dlc < 0 || dlc > 8) { Serial.write('\a'); break; }
            if (len < (size_t)(1 + idlen + 1 + dlc * 2)) { Serial.write('\a'); break; }
            id &= extd ? 0x1FFFFFFFUL : 0x7FFUL;
            uint8_t data[8] = {0};
            const char* dp = cmd + 1 + idlen + 1;
            for (int i = 0; i < dlc && !bad; i++) {
                int hi = hexNibble(dp[i * 2]), lo = hexNibble(dp[i * 2 + 1]);
                if (hi < 0 || lo < 0) bad = true; else data[i] = (uint8_t)((hi << 4) | lo);
            }
            if (bad) { Serial.write('\a'); break; }
            Serial.write(canTransmit0(id, extd, (uint8_t)dlc, data) ? '\r' : '\a');
#endif
            break;
        }
        default:  Serial.write('\r'); break;
    }
}

void slcanPoll() {
    while (Serial.available()) {
        char c = Serial.read();
        if (c == '\r' || c == '\n') {
            if (slcan_len > 0) {
                slcan_buf[slcan_len] = '\0';
                slcanHandleCommand(slcan_buf);
                slcan_len = 0;
            }
        } else if (slcan_len < sizeof(slcan_buf) - 1) {
            slcan_buf[slcan_len++] = c;
        }
    }
}

// ── socketcand ────────────────────────────────────────────────────────────────
// Streams raw CAN frames over WiFi using the socketcand ASCII protocol.
// python-can: interface='socketcand', host='tractor.local', port=28600,
//             channel='can0'
//
// One slot per channel — a client picks its bus with `< open canN >`. On the
// T-2CAN both buses are streamed (can0 = TWAI, can1 = MCP2515); on the
// Feather only can0 is available. Two clients can be connected at once on the
// T-2CAN, one per channel. A new connection that arrives while every slot is
// taken is rejected (the existing clients are kept).

#define SOCKETCAND_PORT 28600
// A client that connects but never completes the open/rawmode handshake would
// pin its slot forever; reclaim the slot after this long.
#define SOCKETCAND_HANDSHAKE_MS 10000

#if defined(HAS_MCP2515)
  #define SOCKETCAND_NUM_CHANNELS 2
#else
  #define SOCKETCAND_NUM_CHANNELS 1
#endif

enum SocketcandState {
    SC_DISCONNECTED,
    SC_WAITING_OPEN,
    SC_WAITING_RAWMODE,
    SC_RAWMODE,
};

struct SocketcandSlot {
    WiFiClient      client;
    SocketcandState state   = SC_DISCONNECTED;
    char            buf[64];
    uint8_t         len     = 0;
    int8_t          channel = -1;   // set when `< open canN >` is parsed
    uint32_t        opened_ms = 0;  // millis() when the TCP connection arrived
};

static WiFiServer     socketcand_server(SOCKETCAND_PORT);
static SocketcandSlot socketcand_slots[SOCKETCAND_NUM_CHANNELS];

static void socketcandCloseSlot(SocketcandSlot& slot) {
    slot.client.stop();
    slot.state   = SC_DISCONNECTED;
    slot.len     = 0;
    slot.channel = -1;
}

// True if the client's socket can take a write right now. WiFiClient::write
// has no non-blocking form — on a stalled client (phone out of range, no FIN)
// it select()s up to 1 s per call, which would stall CAN RX and every other
// service behind one dead peer. lwIP reports a socket writable only when at
// least TCP_SNDLOWAT (~half the send buffer) is free, so a whole frame line
// always fits once this returns true.
static bool socketcandWritable(WiFiClient& client) {
    int fd = client.fd();
    if (fd < 0) return false;
    fd_set wset;
    FD_ZERO(&wset);
    FD_SET(fd, &wset);
    struct timeval tv = {0, 0};
    return select(fd + 1, nullptr, &wset, nullptr, &tv) > 0;
}

void socketcandSendFrame(const twai_message_t& msg, int8_t channel) {
    uint32_t now_ms = millis();
    uint32_t secs   = now_ms / 1000;
    uint32_t usecs  = (now_ms % 1000) * 1000;
    // EFF flag (bit 31) marks the ID as 29-bit extended — python-can expects this.
    uint32_t id_wire = msg.identifier | (msg.extd ? 0x80000000UL : 0);
    char line[80];
    int n = snprintf(line, sizeof(line), "< frame %lX %lu.%06lu ",
                     (unsigned long)id_wire,
                     (unsigned long)secs, (unsigned long)usecs);
    for (int i = 0; i < msg.data_length_code && n < (int)sizeof(line) - 4; i++)
        n += snprintf(line + n, sizeof(line) - n, "%02X", msg.data[i]);
    n += snprintf(line + n, sizeof(line) - n, " >");
    for (auto& slot : socketcand_slots) {
        if (slot.state == SC_RAWMODE && slot.channel == channel) {
            if (socketcandWritable(slot.client))
                slot.client.write((const uint8_t*)line, n);
            else
                g_socketcand_tx_dropped++;
        }
    }
}

// Parse "< send <idhex> <dlc> <b0> <b1> ... >" (rawmode TX) and inject the frame
// onto this slot's CAN controller. We accept both extended-ID encodings seen in
// the wild: standard socketcand/python-can distinguishes 29-bit frames purely by
// id-field width (3 hex chars => 11-bit, otherwise extended, no flag bit), while
// some clients also OR the EFF flag into bit 31 — either marks the frame
// extended here. Byte tokens may be 1 or 2 hex digits; the dlc (0..8) reads the
// same in decimal or hex. Anything unparseable is dropped, like a real daemon.
static void socketcandHandleSend(SocketcandSlot& slot, const char* cmd) {
#if !CAN_TX_ENABLED
    (void)slot; (void)cmd;              // listen-only build: injection disabled
#else
    const char* p = cmd + 7;            // past "< send "
    char* end = nullptr;
    unsigned long id_val = strtoul(p, &end, 16);
    if (end == p) return;
    int id_len = (int)(end - p);
    p = end;
    long dlc = strtol(p, &end, 16);
    if (end == p || dlc < 0 || dlc > 8) return;
    p = end;
    uint8_t data[8] = {0};
    int got = 0;
    while (got < dlc) {
        long b = strtol(p, &end, 16);
        if (end == p) break;            // fewer tokens than dlc — leave zero-padded
        data[got++] = (uint8_t)(b & 0xFF);
        p = end;
    }
    bool extended = (id_val & 0x80000000UL) != 0 || id_len > 3;
    uint32_t id = extended ? (id_val & 0x1FFFFFFFUL) : (id_val & 0x7FFUL);

    if (slot.channel == 0) {
        canTransmit0(id, extended, (uint8_t)dlc, data);
    }
#if defined(HAS_MCP2515)
    else if (slot.channel == 1 && g_mcp_initialized) {
        CANMessage tx;
        tx.id  = id;
        tx.ext = extended;
        tx.rtr = false;
        tx.len = (uint8_t)dlc;
        memcpy(tx.data, data, (size_t)dlc);
        g_mcp.tryToSend(tx);
    }
#endif
#endif  // CAN_TX_ENABLED
}

static void socketcandHandleCommand(SocketcandSlot& slot, const char* cmd) {
    if (slot.state == SC_WAITING_OPEN && strncmp(cmd, "< open ", 7) == 0) {
        // Parse "< open canN >": after "< open " expect "canN" then space-or-'>'.
        const char* arg = cmd + 7;
        if (strncmp(arg, "can", 3) == 0 && arg[3] >= '0' && arg[3] <= '9'
                && (arg[4] == ' ' || arg[4] == '>')) {
            int ch = arg[3] - '0';
            if (ch < SOCKETCAND_NUM_CHANNELS) {
                slot.channel = (int8_t)ch;
                slot.state   = SC_WAITING_RAWMODE;
                slot.client.print("< ok >");
                return;
            }
        }
        slot.client.print("< error >");
    } else if (slot.state == SC_WAITING_RAWMODE && strcmp(cmd, "< rawmode >") == 0) {
        slot.client.print("< ok >");
        slot.state = SC_RAWMODE;
    } else if (slot.state == SC_RAWMODE && strncmp(cmd, "< send ", 7) == 0) {
        socketcandHandleSend(slot, cmd);
    }
    // bcmmode/isotpmode/echo/statistics are intentionally unsupported.
}

void socketcandPoll() {
    WiFiClient new_client = socketcand_server.accept();
    if (new_client) {
        int free_idx = -1;
        for (int i = 0; i < SOCKETCAND_NUM_CHANNELS; i++) {
            if (socketcand_slots[i].state == SC_DISCONNECTED) { free_idx = i; break; }
        }
        if (free_idx >= 0) {
            SocketcandSlot& slot = socketcand_slots[free_idx];
            slot.client  = new_client;
            slot.client.setNoDelay(true);
            slot.client.print("< hi >");
            slot.state   = SC_WAITING_OPEN;
            slot.len     = 0;
            slot.channel = -1;
            slot.opened_ms = millis();
        } else {
            new_client.stop();   // pool full — keep the existing clients
        }
    }
    for (auto& slot : socketcand_slots) {
        if (slot.state != SC_DISCONNECTED && !slot.client.connected()) {
            socketcandCloseSlot(slot);
        }
        if ((slot.state == SC_WAITING_OPEN || slot.state == SC_WAITING_RAWMODE)
                && millis() - slot.opened_ms > SOCKETCAND_HANDSHAKE_MS) {
            socketcandCloseSlot(slot);
        }
        while (slot.client && slot.client.available()) {
            char c = slot.client.read();
            if (c == '<') {
                slot.len = 0;
                slot.buf[slot.len++] = c;
            } else if (slot.len > 0 && slot.len < sizeof(slot.buf) - 1) {
                slot.buf[slot.len++] = c;
                if (c == '>') {
                    slot.buf[slot.len] = '\0';
                    socketcandHandleCommand(slot, slot.buf);
                    slot.len = 0;
                }
            }
        }
    }
}

// ── GET /can.asc — live raw CAN as a Vector ASCII stream ───────────────────────
// `curl http://tractor.local/can.asc -o capture.asc` records every received
// frame until curl is stopped; Ctrl-C keeps everything written so far. The
// WebServer is single-threaded and can't hold a request open, so the handler
// writes the response head and parks a copy of the socket here (the server only
// drops its own reference afterwards, it doesn't close it). canServiceTick()
// then feeds it with the same non-blocking write as socketcand: a client that
// can't keep up loses frames rather than stalling the CAN drain. One stream at
// a time — a new request replaces the old one. Optional `?minutes=N` ends the
// stream (cleanly, so the download completes) after N minutes; default is
// until the client disconnects.
static WiFiClient g_can_stream;
static int64_t    g_can_stream_start_us = 0;
static int64_t    g_can_stream_end_us   = 0;   // 0 = no time limit

static void handleCanStream() {
    noteHttpActivity();
    uint32_t minutes = 0;
    if (server.hasArg("minutes")) {
        String arg = server.arg("minutes");
        char* end = nullptr;
        minutes = strtoul(arg.c_str(), &end, 10);
        // strtoul() accepts a sign and wraps "-1" to UINT32_MAX — digits only.
        if (!isdigit((unsigned char)arg[0]) || *end || minutes == 0) {
            server.send(400, "text/plain", "minutes must be a positive integer\n");
            return;
        }
    }
    g_can_stream.stop();
    WiFiClient client = server.client();
    client.print("HTTP/1.1 200 OK\r\n"
                 "Content-Type: text/plain\r\n"
                 "Content-Disposition: attachment; filename=can.asc\r\n"
                 "Connection: close\r\n\r\n");
    writeAscHeader(client);
    g_can_stream_start_us = esp_timer_get_time();
    g_can_stream_end_us   = minutes ? g_can_stream_start_us + minutes * 60000000LL : 0;
    g_can_stream = client;
}

// Called from loop(), not per frame, so the limit still fires on a silent bus.
static void canStreamTick() {
    if (g_can_stream_end_us && esp_timer_get_time() >= g_can_stream_end_us) {
        g_can_stream.stop();
        g_can_stream_end_us = 0;
    }
}

// `chan` is the 1-based ASC channel (1 = TWAI, 2 = MCP2515).
static void canStreamFrame(const twai_message_t& msg, unsigned chan) {
    if (!g_can_stream.connected() || !socketcandWritable(g_can_stream)) return;
    char line[96];
    double ts = (esp_timer_get_time() - g_can_stream_start_us) / 1e6;
    int n = formatAscLine(line, sizeof line, msg, ts, chan);
    g_can_stream.write((const uint8_t*)line, n);
}

// ── BLE (Nordic UART Service) ─────────────────────────────────────────────────
// Pushes a compact (minimal) JSON snapshot to a single BLE central — every
// BLE_PUSH_INTERVAL_MS while CAN frames are arriving, dropping to a slow
// BLE_HEARTBEAT_MS cadence on a quiet bus. The heartbeat exists because some
// fields change with time rather than with frames (uptime, last_frame_age_s,
// the tractor on/off flag): the client must still see those move after the
// bus goes silent. Framing on the wire is:
//
//     [u16 big-endian length] [length bytes of JSON]
//
// sent across N notifications of up to BLE_CHUNK_BYTES each. The Android
// client reassembles by counting bytes against the length prefix. Connection
// is unpaired — anyone in range with the NUS UUID can subscribe.
//
// MTU: we request 517 server-side; the actual MTU is whatever the client
// negotiates. BLE_CHUNK_BYTES is conservative so a default-MTU client (23)
// would still receive valid (if smaller) packets — but the Android app calls
// requestMtu(517) on connect.
//
// RX characteristic is exposed for future command/control (e.g. reset session
// counters); currently writes are accepted and ignored.

#define NUS_SVC_UUID  "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"
#define NUS_TX_UUID   "6E400003-B5A3-F393-E0A9-E50E24DCCA9E"
#define NUS_RX_UUID   "6E400002-B5A3-F393-E0A9-E50E24DCCA9E"

#define BLE_CHUNK_BYTES        180
#define BLE_PUSH_INTERVAL_MS   200    // push cadence while CAN frames are arriving
#define BLE_HEARTBEAT_MS       2000   // idle cadence — keeps time-derived fields fresh

#define BLE_INTER_CHUNK_DELAY  5      // min ms between chunk notifies (paced by bleTick)

static BLEServer*         g_ble_server = nullptr;
static BLECharacteristic* g_ble_tx     = nullptr;
static volatile bool      g_ble_connected  = false;
static volatile bool      g_ble_force_push = false;
static uint32_t           g_ble_last_push_ms = 0;
static uint32_t           g_ble_frames_at_push = 0;   // g_frames_rx at last push

class BleServerCb : public BLEServerCallbacks {
    // These callbacks run on the Bluedroid task, not loop() — they may only
    // touch the volatile flags, never heap-backed state the loop task owns.
    void onConnect(BLEServer*) override {
        g_ble_connected  = true;
        g_ble_force_push = true;   // full snapshot immediately on (re)connect
    }
    void onDisconnect(BLEServer* s) override {
        g_ble_connected = false;
        s->getAdvertising()->start();   // resume advertising for the next client
    }
};

void bleInit() {
    BLEDevice::init(MDNS_NAME);
    BLEDevice::setMTU(517);

    g_ble_server = BLEDevice::createServer();
    g_ble_server->setCallbacks(new BleServerCb());

    BLEService* svc = g_ble_server->createService(NUS_SVC_UUID);
    // NimBLE adds the 0x2902 CCC descriptor automatically for NOTIFY
    // characteristics; adding one manually is deprecated.
    g_ble_tx = svc->createCharacteristic(NUS_TX_UUID, BLECharacteristic::PROPERTY_NOTIFY);
    svc->createCharacteristic(NUS_RX_UUID,
        BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
    svc->start();

    BLEAdvertising* adv = BLEDevice::getAdvertising();
    adv->addServiceUUID(NUS_SVC_UUID);
    adv->setScanResponse(true);
    BLEDevice::startAdvertising();
}

// In-flight framed payload, drained one chunk per bleTick() call so the loop
// never sleeps on BLE (the previous blocking send cost ~25 ms per push).
// 8 KB scratch is plenty: minimal JSON for this dashboard runs ~800 B
// (incl. the per-cell voltage/temperature arrays).
static uint8_t  g_ble_tx_buf[2 + 8192];
static size_t   g_ble_tx_len = 0;   // framed bytes queued; == off when idle
static size_t   g_ble_tx_off = 0;   // next byte to notify
static uint32_t g_ble_chunk_ms = 0; // millis() of the last chunk sent

static void bleQueueFramed(const String& payload) {
    size_t total = payload.length();
    if (total > 65535 || total + 2 > sizeof(g_ble_tx_buf)) return;
    g_ble_tx_buf[0] = (uint8_t)((total >> 8) & 0xFF);
    g_ble_tx_buf[1] = (uint8_t)(total & 0xFF);
    memcpy(g_ble_tx_buf + 2, payload.c_str(), total);
    g_ble_tx_len = 2 + total;
    g_ble_tx_off = 0;
}

void bleTick() {
    // Log connect/disconnect edges here rather than in the callbacks: those run
    // on the Bluedroid task and logLine() may echo to Serial.
    static bool was_connected = false;
    if (g_ble_connected != was_connected) {
        was_connected = g_ble_connected;
        logLine("BLE: client %s", was_connected ? "connected" : "disconnected");
    }
    if (!g_ble_connected || !g_ble_tx) {
        g_ble_tx_len = g_ble_tx_off = 0;   // abort any in-flight frame
        return;
    }
    uint32_t now = millis();

    // Drain the in-flight frame first — one chunk per tick, keeping the
    // 5 ms inter-chunk spacing on the wire. No new payload is built until
    // the frame completes, so frames are never interleaved.
    if (g_ble_tx_off < g_ble_tx_len) {
        if (now - g_ble_chunk_ms < BLE_INTER_CHUNK_DELAY) return;
        size_t n = g_ble_tx_len - g_ble_tx_off;
        if (n > BLE_CHUNK_BYTES) n = BLE_CHUNK_BYTES;
        g_ble_tx->setValue(g_ble_tx_buf + g_ble_tx_off, n);
        g_ble_tx->notify();
        g_ble_tx_off += n;
        g_ble_chunk_ms = now;
        return;
    }

    // Adaptive cadence, keyed on frame arrival rather than a payload diff —
    // frames_rx is in the payload, so any received frame changes the JSON
    // and a diff could never suppress a push on an active bus anyway.
    bool bus_active = g_frames_rx != g_ble_frames_at_push;
    uint32_t interval = bus_active ? BLE_PUSH_INTERVAL_MS : BLE_HEARTBEAT_MS;
    if (!g_ble_force_push && now - g_ble_last_push_ms < interval) return;
    g_ble_force_push     = false;
    g_ble_last_push_ms   = now;
    g_ble_frames_at_push = g_frames_rx;
    bleQueueFramed(buildJson(false /*pretty*/, true /*minimal*/));
}

// ── Setup & loop ──────────────────────────────────────────────────────────────

void setup() {
    Serial.begin(115200);
    Serial.setTxBufferSize(8192);   // USB CDC TX ring (default 256 B): `sd get` writes ring-sized pieces

    ledInit();
    ledWrite(4, 4, 4);   // dim white the moment firmware starts running

#if defined(AUTOSHUTDOWN)
    // A wake from deep sleep is a full reboot, so this runs on every wake too.
    // Capture the cause for /json before anything else touches the RTC state.
    g_wake_cause = esp_sleep_get_wakeup_cause();

#if defined(BOARD_REJSACAN)
    // Release the pins checkCanQuietSleep() held through the previous sleep
    // (no-op on a cold boot / power-on reset) before reconfiguring them below.
    gpio_hold_dis(CAN_RS_PIN);
    gpio_hold_dis(FORCE_ON_PIN);
    gpio_hold_dis(YELLOW_LED_PIN);
    gpio_hold_dis(BLUE_LED_PIN);
    gpio_deep_sleep_hold_dis();
#endif
#endif

#if defined(BOARD_REJSACAN)
    // Drive the transceiver into high-speed normal mode (RS=LOW) and assert
    // the auto-shutdown override so the board stays on across vehicle/key
    // cycles. Both must happen before the TWAI driver starts — otherwise the
    // bus floats and the first frames after boot are lost.
    pinMode(CAN_RS_PIN, OUTPUT);
    digitalWrite(CAN_RS_PIN, LOW);
    pinMode(FORCE_ON_PIN, OUTPUT);
    digitalWrite(FORCE_ON_PIN, HIGH);
#endif

#if defined(ENABLE_KELLY)
    kellyInit();   // Kelly pump monitor on UART1 (GPIO47/48)
#endif

    for (int i = 0; i < NUM_CELLS; i++) g_cell_v[i] = NAN;
    for (int i = 0; i < NUM_TEMPS; i++) g_temp_c[i] = NAN;

    // CAN at 250 kbit/s (J1939 standard). Default rx_queue_len is 5, which
    // overflows whenever the loop stalls — serving the ~26 KB dashboard over
    // HTTP is the longest single handler. A saturated 250 kbit/s bus is
    // ~1800 frames/s, so 512 frames buffer ~280 ms of worst-case traffic
    // (longer at realistic bus load) for ~10 KB of DRAM.
    //
    // Bus mode is set by CAN_TX_ENABLED (see -DCAN_ALLOW_TX up top). Default is
    // LISTEN_ONLY: the controller never transmits — no ACKs, no error frames —
    // so it is electrically incapable of perturbing other nodes, and every TX
    // path (SLCAN injection, socketcand client->bus send) is dead at the
    // silicon level. -DCAN_ALLOW_TX selects NORMAL, which ACKs frames and arms
    // those TX paths.
#if CAN_TX_ENABLED
    const twai_mode_t kCanMode = TWAI_MODE_NORMAL;
#else
    const twai_mode_t kCanMode = TWAI_MODE_LISTEN_ONLY;
#endif
    twai_general_config_t can_cfg = TWAI_GENERAL_CONFIG_DEFAULT(
        CAN_TX_PIN, CAN_RX_PIN, kCanMode);
    can_cfg.rx_queue_len = 512;
    can_cfg.tx_queue_len = 32;
    twai_timing_config_t  tim_cfg = TWAI_TIMING_CONFIG_250KBITS();
    twai_filter_config_t  flt_cfg = TWAI_FILTER_CONFIG_ACCEPT_ALL();
    esp_err_t err = twai_driver_install(&can_cfg, &tim_cfg, &flt_cfg);
    if (err == ESP_OK) {
        err = twai_start();
        if (err == ESP_OK) g_can_initialized = true;
    }

#if !defined(NO_WIFI)
    // Bring up the soft-AP first so the board is always reachable in the field
    // at 192.168.4.1 even if there's no home network in range. STA connect
    // happens in the background; we don't block boot waiting on it.
    //
    // Only enable the station when a home network is actually configured. The
    // AP and STA share one radio, so an absent home network must not be scanned
    // for continuously — that drags the soft-AP beacon off-channel. staBeginJoin()
    // disables auto-reconnect and staRetryTick() (in loop) fires one connect burst
    // per STA_RETRY_INTERVAL_MS, so the AP only blips briefly during a scan
    // instead of vanishing. Build with an empty WIFI_SSID for a pure AP-only setup
    // (no blips at all); set it to also join a bench network.
    // Record STA join outcomes for /config and the serial log. Registered
    // before begin() so even the very first failure is captured. The callback
    // runs on the WiFi event task; it only writes the volatile g_sta_* words.
    // Serial output is suppressed while an SLCAN session is open — the USB
    // serial port is the SLCAN channel, and a stray text line would corrupt
    // the frame stream a python-can client is parsing.
    WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
        if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
            g_sta_last_disconnect_reason = info.wifi_sta_disconnected.reason;
            g_sta_disconnects = g_sta_disconnects + 1;
            logLine("WiFi: STA disconnected, reason %u (%s)",
                    info.wifi_sta_disconnected.reason,
                    staDisconnectReasonName(
                        info.wifi_sta_disconnected.reason).c_str());
        } else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
            logLine("WiFi: STA connected, IP %s",
                    WiFi.localIP().toString().c_str());
        }
    });

    loadStaCreds();
    const bool join_sta = staConfigured();
    // DHCP hostname, i.e. the name in the router's client list. The core
    // default is esp32s3-XXXXXX from the base MAC; keep that exact suffix so a
    // board keeps its identity and two boards stay distinguishable. Must be
    // set before WiFi.mode().
    static char hostname[16];
    uint8_t mac[6];
    esp_base_mac_addr_get(mac);
    snprintf(hostname, sizeof hostname, "solecan-%02X%02X%02X", mac[3], mac[4], mac[5]);
    WiFi.setHostname(hostname);
    // The core default (WIFI_FAST_SCAN) joins the first AP on the lowest
    // channel that carries the SSID, however weak — on a multi-AP network that
    // can be a distant AP (auth_expire). Scan all channels and take the
    // strongest. Costs ~2-3 s per join attempt; the board doesn't roam after.
    WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
    WiFi.mode(join_sta ? WIFI_AP_STA : WIFI_AP);
    g_ap_running = WiFi.softAP(AP_SSID, AP_PASS);
    if (join_sta) staBeginJoin();

    if (join_sta)
        logLine("WiFi: AP \"%s\" %s; STA joining \"%s\" (pass %u chars)",
                AP_SSID, g_ap_running ? "up" : "FAILED",
                g_sta_ssid, (unsigned)strlen(g_sta_pass));
    else
        logLine("WiFi: AP \"%s\" %s; STA disabled (no SSID configured)",
                AP_SSID, g_ap_running ? "up" : "FAILED");

    // Wildcard DNS on the soft-AP: any hostname (tractor.local, tractor,
    // captive-portal probes, etc.) resolves to the board's AP IP. Needed
    // because phones generally don't do mDNS over an AP with no internet.
    if (g_ap_running) dns_server.start(53, "*", WiFi.softAPIP());

    MDNS.begin(MDNS_NAME);

    server.on("/",       handleRoot);
    server.on("/json",   handleJson);
    server.on("/config", handleConfig);
    server.on("/usb", HTTP_GET, handleUsbPage);   // USB-mode control page
    server.on("/usb", HTTP_POST, handleUsbPost);  // set USB mode -> 303 to /usb
    server.on("/logs", HTTP_GET, handleLog);      // recent device log (any mode)
    server.on("/can.asc", HTTP_GET, handleCanStream);   // live raw CAN, Vector ASCII
#if defined(ENABLE_KELLY)
    server.on("/kelly/config", handleKellyConfig);
#endif
    server.on("/wifi", HTTP_GET,  handleWifiForm);
    server.on("/wifi", HTTP_POST, handleWifiSave);
#if defined(HAS_SD)
    server.on("/sd",        HTTP_GET, handleSdIndex);
    server.on("/sd/status", HTTP_GET, handleSdStatus);
    server.on("/sd/sessions",   HTTP_GET, handleSdList);
    server.on(UriBraces("/sd/sessions/{}"), HTTP_GET, handleSdSessionGet);
    server.on(UriBraces("/sd/sessions/{}"), HTTP_DELETE, handleSdSessionDelete);
#endif
    server.onNotFound(handleNotFound);
    server.begin();
    MDNS.addService("http", "tcp", 80);

    socketcand_server.begin();
    socketcand_server.setNoDelay(true);
    MDNS.addService("socketcand", "tcp", SOCKETCAND_PORT);
#endif  // !NO_WIFI

#if defined(HAS_MCP2515)
    // Release the MCP2515 from hardware reset before any SPI traffic. RESET is
    // active-low; pulse it low then high and let the oscillator settle. Without
    // this the chip stays held in reset and begin() returns kNoMCP2515.
    pinMode(MCP2515_RST_PIN, OUTPUT);
    digitalWrite(MCP2515_RST_PIN, LOW);
    delay(10);
    digitalWrite(MCP2515_RST_PIN, HIGH);
    delay(10);

    // Do NOT pass the CS pin to SPI.begin — Arduino-ESP32 would attach it as
    // hardware-SS and fight the library's software-CS control. The ACAN2515
    // library drives CS itself (it calls pinMode(CS, OUTPUT) in begin()).
    SPI.begin(MCP2515_SCK_PIN, MCP2515_MISO_PIN, MCP2515_MOSI_PIN);

    // ACAN2515Settings(quartz_Hz, bitrate). begin() issues the MCP2515 reset,
    // configures bit timing, installs the ISR, and returns 0 on success (a
    // non-zero code is a bitmask of configuration errors — e.g. an impossible
    // bitrate for the given crystal). Default filters accept every frame, which
    // is what we want for a sniffer. Mode tracks CAN_TX_ENABLED so can1 gets the
    // same passive-tap guarantee as can0: ListenOnly by default, Normal only
    // under -DCAN_ALLOW_TX.
    ACAN2515Settings mcp_cfg(MCP2515_QUARTZ_HZ, 250UL * 1000UL);
#if !CAN_TX_ENABLED
    mcp_cfg.mRequestedMode = ACAN2515Settings::ListenOnlyMode;
#endif
    g_mcp_init_err    = g_mcp.begin(mcp_cfg, [] { g_mcp.isr(); });
    g_mcp_initialized = (g_mcp_init_err == 0);
#endif

#if defined(HAS_SD)
    // Probe the microSD once. On success this arms g_sd_active and spawns the
    // writer task; on no-card/failure it's a no-op and the firmware runs as a
    // pure tap. Must precede loop(), which is where the producer is gated.
    sdInit();
#endif

#if !defined(NO_BLE)
    bleInit();
#endif
}

// Drain both CAN controllers and fan out to every consumer (J1939 decode,
// SLCAN, socketcand, SD raw ring), then emit the 1 Hz decoded jsonl snapshot.
// This is the *sole* CAN consumer, so it must run frequently even while a long
// HTTP handler monopolizes the loop task; the tar streamer calls it once per
// chunk for exactly that reason. Runs only on the loop task and never calls
// server.handleClient(), so it is single-threaded and not reentrant.
//
// The per-tick drain cap is a runaway-safety bound, not the fix for the
// device-test --sd-soak starvation — that was slcanSendFrame() blocking on a
// full USB-CDC buffer, now dropped non-blockingly like the other taps. The cap
// only guarantees the loop always returns to server.handleClient()/bleTick()
// even if a future per-frame consumer turns slow again. It equals the driver
// RX queue depth (rx_queue_len, see setup) so it drains the whole queue in one
// pass — capping *below* the queue would leave frames sitting that the loop
// could have taken, adding needless occupancy and rx_missed pressure — while
// still bounding the pathological "queue refills as fast as we drain" case at
// one queue's worth per tick.
#define CAN_RX_MAX_PER_TICK 512
static void canServiceTick() {
    twai_message_t msg;
    for (uint16_t drained = 0;
         drained < CAN_RX_MAX_PER_TICK && twai_receive(&msg, 0) == ESP_OK;
         drained++) {
        // Classic CAN allows DLC 9–15 on the wire (still only 8 data bytes)
        // and the driver passes the raw value through (flagged
        // TWAI_MSG_FLAG_DLC_NON_COMP). Clamp before fan-out so the SLCAN /
        // socketcand formatters never index past msg.data[].
        if (msg.data_length_code > 8) msg.data_length_code = 8;
        g_frames_rx++;
        g_last_frame_ms = millis();
        // J1939 decode applies only to 29-bit frames, but the raw taps
        // forward 11-bit frames too — the TWAI channel may be tapped onto a
        // standard-ID bus (e.g. the BMS UDS port at 0x740/0x748).
        if (msg.extd)
            decodeCAN(msg.identifier, msg.data, msg.data_length_code);
        slcanSendFrame(msg);
        socketcandSendFrame(msg, /*channel=*/0);
        canStreamFrame(msg, 1);
#if defined(HAS_SD)
        if (g_sd_active) {
            if (!g_sd_session_wanted) {          // first frame: open the session
                g_sd_session_start_us = esp_timer_get_time();
                g_sd_session_wanted   = true;
            }
            sdEnqueueRaw(msg);
        }
#endif
#if defined(CANOPEN_POLL)
        canopenOnFrame(msg);
#endif
    }
#if defined(HAS_MCP2515)
    if (g_mcp_initialized) {
        CANMessage frame;
        // Same per-tick drain bound as the TWAI loop above: never let a
        // saturated CAN B (with, say, a back-pressuring socketcand client)
        // spin here forever and starve handleClient()/bleTick()/updateLed().
        // The ACAN2515 driver's own RX FIFO absorbs bursts between passes.
        for (uint16_t drained = 0;
             drained < CAN_RX_MAX_PER_TICK && g_mcp.receive(frame);
             drained++) {
            g_mcp_frames_rx++;
            // Counts as bus activity for the quiet-sleep timer too: the board
            // must not deep-sleep while CAN A still carries traffic (ext0 wake
            // only watches the TWAI RX pin, so a sleep here would be terminal
            // until CAN B traffic resumes).
            g_last_frame_ms = millis();
            twai_message_t fwd = {};
            fwd.identifier       = frame.id;
            fwd.extd             = frame.ext ? 1 : 0;
            fwd.data_length_code = frame.len <= 8 ? frame.len : 8;
            memcpy(fwd.data, frame.data, fwd.data_length_code);
            socketcandSendFrame(fwd, /*channel=*/1);
            canStreamFrame(fwd, 2);
        }
    }
#endif
#if defined(HAS_SD)
    // Periodic decoded snapshot at SD_JSON_HZ (default 1 Hz), independent of any
    // client — buildJson() only runs on HTTP/BLE demand otherwise, so an
    // unattended session would log no JSON. Built here on the loop task, so the
    // decoded globals stay single-threaded; only the serialized line crosses to
    // the writer.
    if (g_sd_active && g_sd_session_wanted) {
        static uint32_t last_json_ms = 0;
        uint32_t now = millis();
        if (now - last_json_ms >= 1000 / SD_JSON_HZ) {
            last_json_ms = now;
            sdEnqueueJson(buildJson(/*pretty=*/false, /*minimal=*/false));
#if defined(ENABLE_KELLY)
            g_kelly_err_seen = 0;
#endif
        }
    }
#endif
}

void loop() {
    canServiceTick();
    canRecoveryTick();
#if defined(CANOPEN_POLL)
    canopenPollTick();
#endif

    // USB port role (g_usb_mode). slcan parses USB as SLCAN; logging streams
    // device status + accepts a `mode` command; kelly is a transparent
    // USB<->Kelly bridge. `Serial` on the S3 is HWCDCSerial (native USB CDC).
    if      (g_usb_mode == USB_SLCAN)   slcanPoll();
    else if (g_usb_mode == USB_LOGGING) usbLoggingPoll();
#if defined(ENABLE_KELLY)
    else if (g_usb_mode == USB_KELLY) {
        while (Serial.available()) kelly.write(Serial.read());
        while (kelly.available())  Serial.write(kelly.read());
    }
#endif

#if !defined(NO_WIFI)
    socketcandPoll();
    canStreamTick();
    staRetryTick();
    dns_server.processNextRequest();
    server.handleClient();
#endif
#if !defined(NO_BLE)
    bleTick();
#endif
    updateLed();
#if defined(HAS_VIN_SENSE)
    updateVinSense();
#endif
#if defined(ENABLE_KELLY)
    // Suspend the regular Kelly monitor queries only while the USB is bridged to
    // the Kelly, so the firmware isn't a second master on that single-master bus.
    if (g_usb_mode != USB_KELLY)
        kellyPoll();
#endif
#if defined(AUTOSHUTDOWN)
    checkCanQuietSleep();
#endif
}
