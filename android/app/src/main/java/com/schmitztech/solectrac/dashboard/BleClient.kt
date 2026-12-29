package com.schmitztech.solectrac.dashboard

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.BluetoothStatusCodes
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.ParcelUuid
import android.os.SystemClock
import android.util.Log
import androidx.core.content.ContextCompat
import org.json.JSONObject
import java.nio.ByteBuffer
import java.util.UUID

/**
 * Connects to the ESP32 over BLE and forwards reassembled JSON snapshots to a Listener.
 *
 * Scans for advertisers exposing [NUS_SVC], connects to the one that last
 * delivered dashboard data (else the strongest signal), negotiates a 517-byte MTU, subscribes to the TX characteristic, and
 * reassembles length-prefixed framed messages from the notification stream.
 *
 * Reconnects automatically when disconnected, with exponential backoff.
 *
 * Threading: GATT callbacks arrive on binder threads, so all mutable state
 * (gatt, rxBuffer, reconnectAttempts, wantConnected) is confined to the main
 * thread — callbacks post to [handler] before touching it. Public methods
 * must be called from the main thread.
 */
@SuppressLint("MissingPermission")
class BleClient(
    private val context: Context,
    private val listener: Listener
) {

    interface Listener {
        /** Called on main thread. */
        fun onStateChange(state: State, detail: String)
        /** Called on main thread with one reassembled JSON message. */
        fun onJson(json: String)
    }

    enum class State { IDLE, SCANNING, CONNECTING, CONNECTED, DISCONNECTED, BT_OFF, ERROR }

    private val handler = Handler(Looper.getMainLooper())
    private val adapter: BluetoothAdapter? =
        (context.getSystemService(Context.BLUETOOTH_SERVICE) as? BluetoothManager)?.adapter

    private var scanCallback: ScanCallback? = null
    private var gatt: BluetoothGatt? = null

    private val rxBuffer = FrameBuffer()
    private var reconnectAttempts = 0
    private var wantConnected = false
    private var lastScanStartMs = -MIN_SCAN_INTERVAL_MS

    // Device selection. knownAddress is the last device that actually delivered
    // dashboard JSON (persisted); rejected holds devices that connected but
    // never did, so the next scan skips them.
    private val prefs = context.getSharedPreferences("ble", Context.MODE_PRIVATE)
    private var knownAddress: String? = prefs.getString(PREF_ADDRESS, null)
    private val rejected = HashSet<String>()
    private var bestCandidate: ScanResult? = null
    private var gotData = false

    // Not every Android version delivers a GATT disconnect when the adapter is
    // switched off, so watch the adapter itself. Delivered on the main thread.
    private val adapterReceiver = object : BroadcastReceiver() {
        override fun onReceive(c: Context, intent: Intent) {
            when (intent.getIntExtra(BluetoothAdapter.EXTRA_STATE, BluetoothAdapter.ERROR)) {
                BluetoothAdapter.STATE_OFF -> {
                    handler.removeCallbacks(reconnectRunnable)
                    stopScanInternal()
                    closeGatt()
                    notifyState(State.BT_OFF, "Bluetooth is off")
                }
                BluetoothAdapter.STATE_ON -> if (wantConnected && gatt == null) beginScan()
            }
        }
    }

    fun start() {
        wantConnected = true
        ContextCompat.registerReceiver(
            context, adapterReceiver, IntentFilter(BluetoothAdapter.ACTION_STATE_CHANGED),
            ContextCompat.RECEIVER_NOT_EXPORTED
        )
        beginScan()
    }

    fun stop() {
        wantConnected = false
        try { context.unregisterReceiver(adapterReceiver) } catch (_: IllegalArgumentException) {}
        handler.removeCallbacks(reconnectRunnable)
        stopScanInternal()
        closeGatt()
        notifyState(State.IDLE, "Stopped")
    }

    /** User-triggered: cancel any in-flight connection and start a fresh scan. */
    fun rescan() {
        handler.removeCallbacks(reconnectRunnable)
        closeGatt()
        rejected.clear()
        reconnectAttempts = 0
        wantConnected = true
        beginScan()
    }

    // ── Scanning ──────────────────────────────────────────────────────────────

    private fun beginScan() {
        // Re-fetch scanner each time: BT stack restarts or adapter toggles can
        // invalidate the cached reference, leading to silent scan failures.
        val s = adapter?.bluetoothLeScanner
        if (adapter?.isEnabled != true || s == null) {
            // wantConnected stays set: adapterReceiver resumes when BT comes on.
            notifyState(State.BT_OFF, "Bluetooth is off")
            return
        }
        // A scan already running is as good as a new one, and restarting it
        // would only run into the spacing below (e.g. the enable-Bluetooth
        // prompt and adapterReceiver both asking at once).
        if (scanCallback != null) return
        stopScanInternal()

        // Android allows 5 scan starts per 30 s; past that a scan silently
        // returns nothing (or fails with code 6 on API 30+). Reconnect backoff
        // and Scan taps can easily exceed it, so space the starts out.
        val wait = lastScanStartMs + MIN_SCAN_INTERVAL_MS - SystemClock.elapsedRealtime()
        if (wait > 0) {
            notifyState(State.SCANNING, "Scanning for tractor…")
            handler.postDelayed(delayedScan, wait)
            return
        }
        lastScanStartMs = SystemClock.elapsedRealtime()

        val filter = ScanFilter.Builder()
            .setServiceUuid(ParcelUuid(NUS_SVC))
            .build()
        val settings = ScanSettings.Builder()
            .setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY)
            .build()

        val cb = object : ScanCallback() {
            override fun onScanResult(callbackType: Int, result: ScanResult) {
                val dev = result.device ?: return
                // Guard against duplicate results racing into connectTo.
                if (gatt != null || dev.address in rejected) return
                Log.i(TAG, "Found ${dev.address} rssi=${result.rssi}")
                if (dev.address == knownAddress) {
                    stopScanInternal()
                    connectTo(dev)
                    return
                }
                // The NUS UUID is generic — plenty of unrelated gadgets use it.
                // For a device we have never had dashboard data from, collect
                // for a moment and take the strongest signal, not the first.
                val best = bestCandidate
                if (best == null) handler.postDelayed(pickCandidate, CANDIDATE_WINDOW_MS)
                if (best == null || result.rssi > best.rssi) bestCandidate = result
            }
            override fun onScanFailed(errorCode: Int) {
                Log.w(TAG, "Scan failed code=$errorCode")
                stopScanInternal()
                wantConnected = false
                notifyState(State.ERROR, "Scan failed ($errorCode)")
            }
        }
        scanCallback = cb
        notifyState(State.SCANNING, "Scanning for tractor…")
        try {
            s.startScan(listOf(filter), settings, cb)
        } catch (t: Throwable) {
            Log.w(TAG, "startScan threw", t)
            scanCallback = null
            wantConnected = false
            notifyState(State.ERROR, "Scan start failed")
            return
        }

        // Safety timeout: stop scan after 20 s and back off.
        handler.postDelayed(scanTimeout, 20_000)
    }

    private val scanTimeout = Runnable {
        if (gatt == null && wantConnected) {
            stopScanInternal()
            // No auto-retry: device may simply be off. Wait for the user to
            // tap Scan rather than burning battery scanning forever.
            wantConnected = false
            notifyState(State.DISCONNECTED, "No device found")
        }
    }

    private val delayedScan = Runnable { if (wantConnected) beginScan() }

    private val pickCandidate = Runnable {
        val dev = bestCandidate?.device
        stopScanInternal()
        if (dev != null && gatt == null) connectTo(dev)
    }

    private fun stopScanInternal() {
        handler.removeCallbacks(scanTimeout)
        handler.removeCallbacks(pickCandidate)
        bestCandidate = null
        handler.removeCallbacks(delayedScan)
        scanCallback?.let { cb ->
            try { adapter?.bluetoothLeScanner?.stopScan(cb) } catch (_: Throwable) {}
        }
        scanCallback = null
    }

    // ── Connect & GATT ────────────────────────────────────────────────────────

    private fun connectTo(device: BluetoothDevice) {
        notifyState(State.CONNECTING, "Connecting to ${device.address}")
        gatt = device.connectGatt(context, false, gattCallback, BluetoothDevice.TRANSPORT_LE)
        handler.postDelayed(setupTimeout, SETUP_TIMEOUT_MS)
    }

    // A GATT setup step whose callback never arrives (busy stack, peripheral
    // that stops answering) would otherwise leave us in CONNECTING forever.
    private val setupTimeout = Runnable {
        if (gatt != null) dropAndRetry("Connection timed out")
    }

    // The firmware pushes at least every 2 s (BLE_HEARTBEAT_MS), so a device
    // that stays silent this long after subscribing is not the tractor.
    private val dataTimeout = Runnable {
        val g = gatt ?: return@Runnable
        rejected += g.device.address
        dropAndRetry("No dashboard data from ${g.device.address}")
    }

    private fun closeGatt() {
        handler.removeCallbacks(setupTimeout)
        handler.removeCallbacks(dataTimeout)
        gotData = false
        gatt?.disconnect()
        gatt?.close()
        gatt = null
        rxBuffer.reset()
    }

    /** Tears down the current connection and lets the backoff path retry. */
    private fun dropAndRetry(detail: String) {
        Log.w(TAG, detail)
        closeGatt()
        listener.onStateChange(State.DISCONNECTED, detail)
        if (wantConnected) scheduleReconnect()
    }

    /**
     * Runs [block] on the main thread, unless [g] is no longer the current
     * connection by then: a stop()/rescan() may have replaced it, and work
     * queued by the old link must not touch the new one's state.
     */
    private fun onMain(g: BluetoothGatt, block: () -> Unit) {
        handler.post { if (gatt === g) block() }
    }

    private val gattCallback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            when (newState) {
                BluetoothProfile.STATE_CONNECTED -> onMain(g) {
                    listener.onStateChange(State.CONNECTING, "Negotiating MTU")
                    if (!g.requestMtu(517)) dropAndRetry("MTU request failed")
                }
                BluetoothProfile.STATE_DISCONNECTED ->
                    onMain(g) { dropAndRetry("Disconnected (status $status)") }
            }
        }

        override fun onMtuChanged(g: BluetoothGatt, mtu: Int, status: Int) = onMain(g) {
            Log.i(TAG, "MTU=$mtu status=$status")
            // The firmware always notifies BLE_CHUNK_BYTES (180) at a time, and
            // a notification longer than MTU-3 is truncated rather than split,
            // so a smaller MTU silently loses bytes from every frame.
            if (status != BluetoothGatt.GATT_SUCCESS || mtu < MIN_MTU) {
                dropAndRetry("MTU negotiation failed (mtu $mtu, status $status)")
                return@onMain
            }
            if (!g.discoverServices()) dropAndRetry("Service discovery failed to start")
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) = onMain(g) {
            if (status != BluetoothGatt.GATT_SUCCESS) {
                dropAndRetry("Service discovery failed ($status)")
                return@onMain
            }
            val tx = g.getService(NUS_SVC)?.getCharacteristic(NUS_TX)
            if (tx == null) {
                dropAndRetry("NUS service not found")
                return@onMain
            }
            val cccd = tx.getDescriptor(CCCD_UUID)
            if (cccd == null) {
                dropAndRetry("CCCD descriptor missing")
                return@onMain
            }
            val subscribed = g.setCharacteristicNotification(tx, true) &&
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    g.writeDescriptor(cccd, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE) ==
                        BluetoothStatusCodes.SUCCESS
                } else {
                    @Suppress("DEPRECATION")
                    cccd.value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                    @Suppress("DEPRECATION")
                    g.writeDescriptor(cccd)
                }
            if (!subscribed) dropAndRetry("Notify subscribe failed to start")
        }

        override fun onDescriptorWrite(
            g: BluetoothGatt, descriptor: BluetoothGattDescriptor, status: Int
        ) {
            if (descriptor.uuid != CCCD_UUID) return
            onMain(g) {
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    // Without notifications the connection is useless; drop it and
                    // let the reconnect path retry from a fresh scan.
                    dropAndRetry("Notify subscribe failed ($status)")
                    return@onMain
                }
                handler.removeCallbacks(setupTimeout)
                handler.postDelayed(dataTimeout, DATA_TIMEOUT_MS)
                reconnectAttempts = 0
                listener.onStateChange(State.CONNECTED, "Connected")
            }
        }

        // API 33+ hands the payload straight to the callback. The two-arg
        // overload below also still fires there, so it must bail out on 33+
        // to avoid double-processing.
        override fun onCharacteristicChanged(
            g: BluetoothGatt, characteristic: BluetoothGattCharacteristic, value: ByteArray
        ) {
            onNotification(g, characteristic, value)
        }

        @Deprecated("Deprecated in Java")
        override fun onCharacteristicChanged(
            g: BluetoothGatt, characteristic: BluetoothGattCharacteristic
        ) {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) return
            // Pre-33 the payload must be read out of the characteristic, which
            // the stack reuses across notifications — copy it before the next
            // notification overwrites it.
            @Suppress("DEPRECATION")
            val value = characteristic.value ?: return
            onNotification(g, characteristic, value.copyOf())
        }
    }

    private fun onNotification(
        g: BluetoothGatt, characteristic: BluetoothGattCharacteristic, value: ByteArray
    ) {
        if (characteristic.uuid != NUS_TX) return
        onMain(g) {
            rxBuffer.append(value)
            drainFrames()
        }
    }

    /** Main thread only. */
    private fun drainFrames() {
        while (true) {
            val frame = rxBuffer.takeFrame() ?: return
            val s = String(frame, Charsets.UTF_8)
            // A dropped chunk desyncs the length prefix; a failed parse is the
            // signal to drop the buffer and resync on the next 200ms push.
            try {
                JSONObject(s)
            } catch (_: Throwable) {
                Log.w(TAG, "frame failed JSON parse — resyncing")
                rxBuffer.reset()
                return
            }
            if (!gotData) {
                gotData = true
                handler.removeCallbacks(dataTimeout)
                val addr = gatt?.device?.address
                if (addr != null && addr != knownAddress) {
                    knownAddress = addr
                    prefs.edit().putString(PREF_ADDRESS, addr).apply()
                }
            }
            listener.onJson(s)
        }
    }

    // ── Backoff ───────────────────────────────────────────────────────────────

    private val reconnectRunnable = Runnable {
        // Prefer fresh scan over reusing cached device — handles MAC randomization.
        if (wantConnected) beginScan()
    }

    private fun scheduleReconnect() {
        if (!wantConnected) return
        reconnectAttempts++
        // 1s, 2s, 4s, 8s, capped at 15s.
        val delayMs = (1000L shl minOf(reconnectAttempts - 1, 4)).coerceAtMost(15_000L)
        handler.removeCallbacks(reconnectRunnable)
        handler.postDelayed(reconnectRunnable, delayMs)
    }

    private fun notifyState(state: State, detail: String) {
        handler.post { listener.onStateChange(state, detail) }
    }

    companion object {
        private const val TAG = "BleClient"
        private const val SETUP_TIMEOUT_MS = 15_000L
        private const val DATA_TIMEOUT_MS = 10_000L
        private const val CANDIDATE_WINDOW_MS = 2_000L
        private const val PREF_ADDRESS = "address"
        // 30 s / 5 starts = 6 s; a little over to stay clear of the limit.
        private const val MIN_SCAN_INTERVAL_MS = 7_000L
        // Firmware BLE_CHUNK_BYTES (180) + 3-byte ATT notification header.
        private const val MIN_MTU = 183
        val NUS_SVC: UUID = UUID.fromString("6E400001-B5A3-F393-E0A9-E50E24DCCA9E")
        val NUS_TX:  UUID = UUID.fromString("6E400003-B5A3-F393-E0A9-E50E24DCCA9E")
        val CCCD_UUID: UUID = UUID.fromString("00002902-0000-1000-8000-00805F9B34FB")
    }
}

/**
 * Reassembles length-prefixed messages from arbitrarily-sliced BLE notifications.
 *
 * Wire format: [u16 big-endian length] [length bytes of payload].
 * Notifications may carry any byte boundary, so we buffer and emit whole frames.
 * Not thread-safe: confined to the main thread by BleClient.
 */
private class FrameBuffer {
    private val buf: ByteBuffer = ByteBuffer.allocate(MAX_BUFFER)   // always in write mode

    fun append(data: ByteArray) {
        // If a dropped notification has left us with garbage that keeps growing
        // without ever yielding a valid frame, cut our losses and resync on the
        // next push instead of buffering unboundedly.
        if (buf.remaining() < data.size) {
            android.util.Log.w("BleClient", "rxBuffer overflow — resyncing")
            buf.clear()
            if (data.size > buf.capacity()) return
        }
        buf.put(data)
    }

    fun reset() { buf.clear() }

    /** Returns the next complete payload, or null if not enough bytes buffered. */
    fun takeFrame(): ByteArray? {
        if (buf.position() < 2) return null
        val len = buf.getShort(0).toInt() and 0xFFFF
        // Joining the stream mid-frame (the firmware starts pushing before our
        // subscribe completes) puts JSON text where the header should be. Two
        // bytes of minified JSON are both >= 0x20, so they read as a length of
        // at least 0x2020 — above MAX_FRAME_LEN, hence rejected here at once
        // instead of waiting for thousands of bytes. Every frame starts a fresh
        // notification, so dropping chunk by chunk realigns on the next frame.
        if (len == 0 || len > MAX_FRAME_LEN ||
            (buf.position() > 2 && buf.get(2) != '{'.code.toByte())
        ) {
            android.util.Log.w("BleClient", "implausible frame len=$len — resyncing")
            buf.clear()
            return null
        }
        if (buf.position() < 2 + len) return null
        val out = ByteArray(len)
        buf.flip()
        buf.position(2)
        buf.get(out)
        buf.compact()
        return out
    }

    companion object {
        // Firmware limit (g_ble_tx_buf in esp32-s3/src/main.cpp). Must stay
        // below 0x2020 for the mid-frame detection in takeFrame to hold.
        private const val MAX_FRAME_LEN = 8192
        private const val MAX_BUFFER    = 32 * 1024
    }
}
