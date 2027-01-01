package com.mobridge.android.connection

import android.annotation.SuppressLint
import android.content.Context
import android.hardware.camera2.CameraCaptureSession
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraDevice
import android.hardware.camera2.CameraManager
import android.hardware.camera2.CaptureRequest
import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.PowerManager
import android.util.Log
import android.util.Range
import android.view.Surface
import com.mobridge.android.capability.DeviceCapabilityProbe
import com.mobridge.android.capability.DeviceCapabilityReport
import com.mobridge.android.microphone.MicrophoneSender
import com.mobridge.android.protocol.MbpProtocol
import com.mobridge.android.security.ResponderHandshake
import com.mobridge.android.security.SessionCipher
import com.mobridge.android.thermal.ThermalMonitor
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.DataInputStream
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.LinkedBlockingDeque
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong

/**
 * Prototype ADB-over-USB multiplexed MBP/1 server strictly bound to loopback `127.0.0.1:27183`.
 *
 * Uses zero Wi-Fi and zero hardcoded device/codec/camera names.
 * All three media pipelines run independently & concurrently:
 * 1. DISPLAY (Win -> And): HW H.264 MediaCodec decoder -> SurfaceView
 * 2. CAMERA  (And -> Win): Camera2 -> MediaCodec createInputSurface() -> Ch2 (16 KiB chunks)
 * 3. AUDIO   (And -> Win): AudioRecord 48 kHz mono s16le -> Ch3 (P1 priority over video)
 */
class TriStreamUsbServer(
    private val context: Context,
    private val getDisplaySurface: () -> Surface?,
    private val onVideoFormatChanged: (Int, Int) -> Unit = { _, _ -> },
    private val onCameraLensSynced: (String) -> Unit = {},
    private val onDisplayConfigSynced: (Int, Int, Int, Int) -> Unit = { _, _, _, _ -> },
    private val onSasPrompt: (String?) -> Unit = {},
    private val onThermalNotice: (Int, String) -> Unit = { _, _ -> },
    private val onStatusUpdate: (String) -> Unit,
) {
    private val tag = "MoBridgeUSB"
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val running = AtomicBoolean(false)
    private var serverSocket: ServerSocket? = null

    // Bounded priority outgoing queues (strictly capped to prevent lag accumulation!).
    private val controlQ = LinkedBlockingDeque<MbpProtocol.Frame>(32)
    private val audioQ = LinkedBlockingDeque<MbpProtocol.Frame>(12)
    private val cameraQ = LinkedBlockingDeque<MbpProtocol.Frame>(48) // Fits full 1080p IDR chunks safely
    private val telemetryQ = LinkedBlockingDeque<MbpProtocol.Frame>(4)

    private val ctrlSeq = AtomicInteger(0)
    private val audioSeq = AtomicInteger(0)
    private val camSeq = AtomicInteger(0)
    private val camFrameId = AtomicInteger(0)
    private val telSeq = AtomicInteger(0)

    // Live runtime telemetry counters
    private val displayFramesDecoded = AtomicLong(0)
    private val displayBytesRecv = AtomicLong(0)
    private val cameraFramesEncoded = AtomicLong(0)
    private val cameraBytesSent = AtomicLong(0)
    private val cameraDrops = AtomicLong(0)
    private val audioPacketsSent = AtomicLong(0)
    private val audioBytesSent = AtomicLong(0)
    private val audioDrops = AtomicLong(0)

    // Active pipeline handles
    private var displayDecoder: MediaCodec? = null
    private var displayDrainJob: Job? = null
    private val displayReasm = HashMap<Int, ByteArrayOutputStreamWithPts>()
    private var cameraDevice: CameraDevice? = null
    private var cameraSession: CameraCaptureSession? = null
    private var cameraEncoder: MediaCodec? = null
    private var cameraSurface: Surface? = null
    private var cameraThread: HandlerThread? = null
    private var cameraDrainJob: Job? = null
    private var micSender: MicrophoneSender? = null
    private var telemetryJob: Job? = null

    private var activeCamConfig = "OFF"
    private var activeDispConfig = "OFF"
    private var activeAudioConfig = "OFF"
    private var currentLens = "Rear"
    private var currentCamWidth = 800
    private var currentCamHeight = 480
    private var currentCamFps = 30
    private var currentCamBitrateKbps = 1200
    private var currentCamSmoothFps = true
    private var currentDispWidth = 1280
    private var currentDispHeight = 720
    private var currentDispFps = 30
    private var currentDispBitrateKbps = 2500
    private var currentMicRateHz = 48_000
    private var currentMicChannels = 1
    private var currentMicGainDb = 0
    private var lastReport: DeviceCapabilityReport? = null
    private var lastCamReq: JSONObject? = null
    private var lastMicReq: JSONObject? = null
    @Volatile private var activeSocket: Socket? = null
    @Volatile private var sessionApproved: Boolean = false
    @Volatile private var activeSasCode: String? = null
    private val thermalMonitor = ThermalMonitor(context) { tier, status, action ->
        handleThermalTierChange(tier, status, action)
    }

    fun approveCurrentSession() {
        sessionApproved = true
        onSasPrompt(null)
        val sas = activeSasCode ?: ""
        onStatusUpdate("Session approved (SAS $sas) · Ready for streaming")
        Log.i(tag, "User approved USB session SAS=$sas")
    }

    fun rejectCurrentSession() {
        sessionApproved = false
        onSasPrompt(null)
        Log.w(tag, "User rejected USB session — disconnecting immediately")
        stopAllMedia()
        runCatching { activeSocket?.close() }
        activeSocket = null
        onStatusUpdate("Session rejected — waiting on USB loopback")
    }

    fun setThermalAutoMode(enabled: Boolean) {
        thermalMonitor.automaticMode = enabled
    }

    private fun handleThermalTierChange(tier: Int, status: Int, action: String) {
        val label = ThermalMonitor.statusLabel(status)
        Log.w(tag, "THERMAL tier=T$tier status=$label action=$action")
        onThermalNotice(tier, if (tier == 0) "" else "Thermal T$tier ($label): $action")

        if (tier <= 0) return
        val rep = lastReport
        when (tier) {
            1 -> {
                if (cameraEncoder != null && rep != null) {
                    val nextKbps = ((currentCamBitrateKbps * 4) / 5).coerceAtLeast(400)
                    if (nextKbps < currentCamBitrateKbps) {
                        applyCameraConfig(bitrateKbps = nextKbps)
                    }
                }
            }
            2 -> {
                if (cameraEncoder != null && rep != null) {
                    val nextKbps = currentCamBitrateKbps.coerceAtMost(600).coerceAtLeast(400)
                    if (nextKbps < currentCamBitrateKbps) {
                        applyCameraConfig(bitrateKbps = nextKbps)
                    }
                }
            }
            3 -> {
                if (cameraEncoder != null && rep != null && currentCamFps > 15) {
                    applyCameraConfig(fps = 15, bitrateKbps = currentCamBitrateKbps.coerceAtMost(500))
                }
            }
            4 -> {
                if (cameraEncoder != null && rep != null && currentCamHeight > 360) {
                    applyCameraConfig(width = 640, height = 360, fps = 15, bitrateKbps = 400)
                }
            }
            5 -> {
                if (displayDecoder != null) {
                    requestDisplayQuality(width = 1280, height = 720, fps = 30, bitrateKbps = 1500)
                }
                if (cameraEncoder != null && rep != null) {
                    applyCameraConfig(width = 640, height = 360, fps = 15, bitrateKbps = 350)
                }
            }
            else -> {
                // Emergency safety safeguard (always enforced even in Manual mode):
                // stop video pipelines, keep Microphone alive if OS permits.
                stopCamera()
                stopDisplay()
                onStatusUpdate("EMERGENCY THERMAL (T$tier $label): Video paused; Mic preserved if allowed")
            }
        }
    }

    fun requestDisplayQuality(
        width: Int = currentDispWidth,
        height: Int = currentDispHeight,
        fps: Int = currentDispFps,
        bitrateKbps: Int = currentDispBitrateKbps,
    ) {
        currentDispWidth = width
        currentDispHeight = height
        currentDispFps = fps
        currentDispBitrateKbps = bitrateKbps
        val req = JSONObject().apply {
            put("service", "DISPLAY")
            put("width", width)
            put("height", height)
            put("fps", fps)
            put("bitrate_kbps", bitrateKbps)
        }
        Log.i(tag, "Requesting Windows DISPLAY reconfig -> ${width}x${height}@${fps} ${bitrateKbps}kbps")
        enqueueControl(0x23, req.toString().toByteArray(Charsets.UTF_8))
    }

    fun applyCameraConfig(
        lens: String = currentLens,
        width: Int = currentCamWidth,
        height: Int = currentCamHeight,
        fps: Int = currentCamFps,
        bitrateKbps: Int = currentCamBitrateKbps,
        smoothFps: Boolean = currentCamSmoothFps,
    ) {
        currentLens = if (lens.equals("Front", true)) "Front" else "Rear"
        currentCamWidth = width
        currentCamHeight = height
        currentCamFps = fps
        currentCamBitrateKbps = bitrateKbps
        currentCamSmoothFps = smoothFps
        val rep = lastReport ?: return
        val req = JSONObject().apply {
            put("service", "CAMERA")
            put("lens", currentLens)
            put("width", width)
            put("height", height)
            put("fps", fps)
            put("bitrate_kbps", bitrateKbps)
            put("smooth_fps", smoothFps)
        }
        Log.i(tag, "Reconfiguring CAMERA -> ${currentLens} ${width}x${height}@${fps} ${bitrateKbps}kbps smooth=$smoothFps")
        scope.launch { startCameraNegotiated(req, rep) }
    }

    fun applyMicrophoneConfig(
        sampleRateHz: Int = currentMicRateHz,
        channels: Int = currentMicChannels,
        gainDb: Int = currentMicGainDb,
    ) {
        currentMicRateHz = sampleRateHz
        currentMicChannels = channels.coerceIn(1, 2)
        currentMicGainDb = gainDb.coerceIn(-12, 12)
        val rep = lastReport ?: return
        val req = JSONObject().apply {
            put("service", "MICROPHONE")
            put("sample_rate_hz", currentMicRateHz)
            put("channels", currentMicChannels)
            put("gain_db", currentMicGainDb)
        }
        Log.i(tag, "Reconfiguring MICROPHONE -> ${currentMicRateHz}Hz ${currentMicChannels}ch gain=${currentMicGainDb}dB")
        scope.launch { startAudioNegotiated(req, rep) }
    }

    fun switchCameraLens() {
        val nextLens = if (currentLens.equals("Rear", true)) "Front" else "Rear"
        applyCameraConfig(lens = nextLens)
    }

    fun currentCameraLens(): String = currentLens
    fun currentCameraBitrateKbps(): Int = currentCamBitrateKbps
    fun currentCameraFps(): Int = currentCamFps
    fun currentMicGain(): Int = currentMicGainDb
    fun currentMicRate(): Int = currentMicRateHz
    fun currentMicChannels(): Int = currentMicChannels

    fun start(port: Int = 27183) {
        if (!running.compareAndSet(false, true)) return
        thermalMonitor.start()
        scope.launch {
            try {
                // Bind strictly to loopback — prototype USB-only transport via `adb forward`.
                val server = ServerSocket(port, 1, InetAddress.getByName("127.0.0.1"))
                serverSocket = server
                onStatusUpdate("USB loopback listening on 127.0.0.1:$port")
                Log.i(tag, "Listening on 127.0.0.1:$port (ADB-over-USB prototype)")

                while (isActive && running.get()) {
                    val client = runCatching { server.accept() }.getOrNull() ?: break
                    client.tcpNoDelay = true
                    Log.i(tag, "Windows host connected over USB loopback")
                    onStatusUpdate("Host connected — probing capabilities")
                    handleClient(client)
                    stopAllMedia()
                    onStatusUpdate("Disconnected — waiting on 127.0.0.1:$port")
                }
            } catch (e: Exception) {
                Log.e(tag, "Server loop error", e)
                onStatusUpdate("USB server error: ${e.message}")
            } finally {
                running.set(false)
            }
        }
    }

    fun stop() {
        running.set(false)
        thermalMonitor.stop()
        onSasPrompt(null)
        stopAllMedia()
        runCatching { activeSocket?.close() }
        activeSocket = null
        runCatching { serverSocket?.close() }
        serverSocket = null
        scope.cancel()
    }

    private fun handleClient(socket: Socket) {
        resetCounters()
        val report = DeviceCapabilityProbe.collect(context)
        lastReport = report
        Log.i(
            tag,
            "CAP_REPORT model=${report.model} enc=${report.avcEncoders.count { it.isHardwareAccelerated }} dec=${report.avcDecoders.count { it.isHardwareAccelerated }} cams=${report.cameras.size} ram=${report.totalRamMb}MB",
        )

        val outStream = BufferedOutputStream(socket.getOutputStream(), 32 * 1024)
        val inStream = DataInputStream(BufferedInputStream(socket.getInputStream(), 64 * 1024))
        val sessionAlive = AtomicBoolean(true)

        // 1. Perform X25519 + HKDF-SHA256 handshake BEFORE sending any capability or media bytes.
        val cipher: SessionCipher = try {
            val peerHello = ByteArray(64)
            inStream.readFully(peerHello)
            val hs = ResponderHandshake()
            val ourHello = ByteArray(64)
            System.arraycopy(hs.publicKeyBytes, 0, ourHello, 0, 32)
            System.arraycopy(hs.localNonce, 0, ourHello, 32, 32)
            outStream.write(ourHello)
            outStream.flush()
            val peerPk = peerHello.copyOfRange(0, 32)
            val peerNonce = peerHello.copyOfRange(32, 64)
            hs.complete(peerPk, peerNonce).also {
                activeSocket = socket
                activeSasCode = it.sasCode
                sessionApproved = false
                Log.i(tag, "Encrypted session active (X25519+ChaCha20-Poly1305) SAS=${it.sasCode}")
                onStatusUpdate("Verify SAS ${it.sasCode} on phone to approve")
                onSasPrompt(it.sasCode)
            }
        } catch (e: Exception) {
            Log.e(tag, "Handshake failed", e)
            runCatching { socket.close() }
            return
        }

        // Priority writer coroutine: CONTROL (P0) -> AUDIO (P1) -> CAMERA (P2) -> TELEMETRY (P4)
        // Coalesces [4B len][8B counter][ct] into one write and flushes immediately when drained.
        val emptyAad = ByteArray(0)
        val writerJob = scope.launch {
            while (isActive && sessionAlive.get()) {
                val frame = controlQ.pollFirst()
                    ?: audioQ.pollFirst()
                    ?: cameraQ.pollFirst()
                    ?: telemetryQ.pollFirst()
                if (frame != null) {
                    runCatching {
                        val (counter, ct) = cipher.seal(emptyAad, frame.encode())
                        val pkt = ByteArray(12 + ct.size)
                        val bb = ByteBuffer.wrap(pkt).order(ByteOrder.LITTLE_ENDIAN)
                        bb.putInt(ct.size)
                        bb.putLong(counter)
                        System.arraycopy(ct, 0, pkt, 12, ct.size)
                        outStream.write(pkt)
                        if (controlQ.isEmpty() && audioQ.isEmpty() && cameraQ.isEmpty()) {
                            outStream.flush()
                        }
                    }.onFailure {
                        sessionAlive.set(false)
                    }
                } else {
                    outStream.flush()
                    delay(1)
                }
            }
        }

        // Send device-independent CAP_REPORT immediately upon connect
        enqueueControl(0x11, report.toJsonString().toByteArray(Charsets.UTF_8))

        // Start 1 Hz telemetry loop (strictly metrics — zero media bytes)
        telemetryJob = scope.launch {
            val pm = context.getSystemService(Context.POWER_SERVICE) as PowerManager
            while (isActive && sessionAlive.get()) {
                delay(1000)
                val fresh = DeviceCapabilityProbe.collect(context)
                val tel = JSONObject().apply {
                    put("thermal_status", pm.currentThermalStatus)
                    put("thermal_tier", thermalMonitor.tier.value)
                    put("thermal_action", thermalMonitor.currentAction())
                    put("battery_pct", fresh.batteryPct)
                    put("battery_charging", fresh.batteryCharging)
                    put("avail_ram_mb", fresh.availRamMb)
                    put("display_frames_decoded", displayFramesDecoded.get())
                    put("display_bytes_recv", displayBytesRecv.get())
                    put("camera_frames_encoded", cameraFramesEncoded.get())
                    put("camera_bytes_sent", cameraBytesSent.get())
                    put("camera_drops", cameraDrops.get())
                    put("audio_packets_sent", audioPacketsSent.get())
                    put("audio_bytes_sent", audioBytesSent.get())
                    put("audio_drops", audioDrops.get())
                    put("active_display", activeDispConfig)
                    put("active_camera", activeCamConfig)
                    put("active_audio", activeAudioConfig)
                }
                enqueueTelemetry(tel.toString().toByteArray(Charsets.UTF_8))
            }
        }

        // Encrypted reader loop: [u32 LE ct_len][u64 LE counter][ChaCha20-Poly1305 ct+tag]
        val envHdr = ByteArray(12)
        try {
            while (sessionAlive.get() && running.get()) {
                inStream.readFully(envHdr)
                val ebb = ByteBuffer.wrap(envHdr).order(ByteOrder.LITTLE_ENDIAN)
                val ctLen = ebb.int
                val counter = ebb.long
                require(ctLen in 1..(128 * 1024)) { "Invalid encrypted envelope len: $ctLen" }
                val ct = ByteArray(ctLen)
                inStream.readFully(ct)
                val plaintext = cipher.open(counter, emptyAad, ct)
                val (channel, msgType, payloadLen) = MbpProtocol.decodeHeader(plaintext)
                val flags = plaintext[3].toInt() and 0xFF
                val payload = plaintext.copyOfRange(MbpProtocol.HEADER_LEN, MbpProtocol.HEADER_LEN + payloadLen)

                when (channel) {
                    MbpProtocol.Channel.CONTROL -> handleControl(msgType, payload, report)
                    MbpProtocol.Channel.DISPLAY -> handleDisplayChunk(flags, payload)
                    else -> Unit
                }
            }
        } catch (e: Exception) {
            Log.i(tag, "Client disconnected: ${e.message}")
        } finally {
            sessionAlive.set(false)
            sessionApproved = false
            activeSasCode = null
            activeSocket = null
            onSasPrompt(null)
            telemetryJob?.cancel()
            writerJob.cancel()
            cipher.wipe()
            runCatching { socket.close() }
        }
    }

    private fun handleControl(msgType: Int, payload: ByteArray, report: DeviceCapabilityReport) {
        val text = if (payload.isNotEmpty()) String(payload, Charsets.UTF_8) else "{}"
        when (msgType) {
            0x10 -> enqueueControl(0x11, report.toJsonString().toByteArray(Charsets.UTF_8))
            0x20 -> {
                val req = JSONObject(text)
                val service = req.optString("service", "")
                if (!sessionApproved) {
                    Log.w(tag, "Blocked SERVICE_START $service until user approves SAS")
                    enqueueControl(
                        0x22,
                        JSONObject().apply {
                            put("service", service)
                            put("accepted", false)
                            put("error", "Awaiting user SAS approval on Android phone")
                        }.toString().toByteArray(Charsets.UTF_8),
                    )
                    return
                }
                Log.i(tag, "SERVICE_START req=$service payload=$text")
                when (service) {
                    "DISPLAY" -> startDisplayNegotiated(req, report)
                    "CAMERA" -> startCameraNegotiated(req, report)
                    "MICROPHONE" -> startAudioNegotiated(req, report)
                }
            }
            0x21 -> {
                val req = JSONObject(text)
                when (req.optString("service", "")) {
                    "DISPLAY" -> stopDisplay()
                    "CAMERA" -> stopCamera()
                    "MICROPHONE" -> stopAudio()
                    "ALL" -> stopAllMedia()
                }
            }
            0x40 -> enqueueControl(0x41, payload) // PING -> PONG
            0x70 -> stopAllMedia()
        }
    }

    private fun startDisplayNegotiated(req: JSONObject, report: DeviceCapabilityReport) {
        var surface = getDisplaySurface()
        var waits = 0
        while ((surface == null || !surface.isValid) && waits < 40) {
            Thread.sleep(50)
            surface = getDisplaySurface()
            waits++
        }
        if (surface == null || !surface.isValid) {
            enqueueControl(
                0x22,
                JSONObject().apply {
                    put("service", "DISPLAY")
                    put("accepted", false)
                    put("error", "SurfaceView not ready on phone screen")
                }.toString().toByteArray(Charsets.UTF_8),
            )
            return
        }
        val hwDec = report.avcDecoders.firstOrNull { it.isHardwareAccelerated }
        if (hwDec == null) {
            enqueueControl(
                0x22,
                JSONObject().apply {
                    put("service", "DISPLAY")
                    put("accepted", false)
                    put("error", "No hardware H.264 decoder reported")
                }.toString().toByteArray(Charsets.UTF_8),
            )
            return
        }
        val reqW = req.optInt("width", 1280)
        val reqH = req.optInt("height", 720)
        val reqFps = req.optInt("fps", 30)
        val reqKbps = req.optInt("bitrate_kbps", currentDispBitrateKbps)
        currentDispWidth = reqW
        currentDispHeight = reqH
        currentDispFps = reqFps
        currentDispBitrateKbps = reqKbps
        onDisplayConfigSynced(reqW, reqH, reqFps, reqKbps)
        val coded = DeviceCapabilityProbe.computeCodedDimensions(
            reqW, reqH, hwDec.widthAlignment, hwDec.heightAlignment,
        )

        stopDisplay()
        runCatching {
            val format = MediaFormat.createVideoFormat(
                MediaFormat.MIMETYPE_VIDEO_AVC,
                coded.codedWidth,
                coded.codedHeight,
            ).apply {
                setInteger(MediaFormat.KEY_PRIORITY, 0) // Realtime priority
                setInteger(MediaFormat.KEY_OPERATING_RATE, maxOf(reqFps * 2, 60))
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                }
            }
            val dec = MediaCodec.createByCodecName(hwDec.name)
            dec.configure(format, surface, null, 0)
            dec.setVideoScalingMode(MediaCodec.VIDEO_SCALING_MODE_SCALE_TO_FIT)
            dec.start()
            displayDecoder = dec
            // Dedicated drain coroutine: renders decoded frames the INSTANT they complete (zero extra 33ms wait!).
            displayDrainJob = scope.launch {
                val info = MediaCodec.BufferInfo()
                while (isActive && displayDecoder === dec) {
                    val outIdx = runCatching { dec.dequeueOutputBuffer(info, 10_000) }.getOrDefault(-1)
                    if (outIdx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                        val fmt = dec.outputFormat
                        val fw = fmt.getInteger(MediaFormat.KEY_WIDTH)
                        val fh = fmt.getInteger(MediaFormat.KEY_HEIGHT)
                        val stride = if (fmt.containsKey(MediaFormat.KEY_STRIDE)) fmt.getInteger(MediaFormat.KEY_STRIDE) else -1
                        val sliceH = if (fmt.containsKey(MediaFormat.KEY_SLICE_HEIGHT)) fmt.getInteger(MediaFormat.KEY_SLICE_HEIGHT) else -1
                        val cropL = if (fmt.containsKey("crop-left")) fmt.getInteger("crop-left") else 0
                        val cropT = if (fmt.containsKey("crop-top")) fmt.getInteger("crop-top") else 0
                        val cropR = if (fmt.containsKey("crop-right")) fmt.getInteger("crop-right") else fw - 1
                        val cropB = if (fmt.containsKey("crop-bottom")) fmt.getInteger("crop-bottom") else fh - 1
                        val cf = if (fmt.containsKey(MediaFormat.KEY_COLOR_FORMAT)) fmt.getInteger(MediaFormat.KEY_COLOR_FORMAT) else -1
                        val visW = cropR - cropL + 1
                        val visH = cropB - cropT + 1
                        Log.i(tag, "DISPLAY INFO_OUTPUT_FORMAT_CHANGED: raw=${fw}x${fh} visible=${visW}x${visH} stride=$stride sliceH=$sliceH crop=($cropL,$cropT,$cropR,$cropB) colorFmt=$cf")
                        onVideoFormatChanged(visW, visH)
                    } else if (outIdx >= 0) {
                        // Drain any additional ready frame immediately — render only newest to prevent lag buildup.
                        var latestIdx = outIdx
                        while (true) {
                            val nextIdx = runCatching { dec.dequeueOutputBuffer(info, 0) }.getOrDefault(-1)
                            if (nextIdx >= 0) {
                                runCatching { dec.releaseOutputBuffer(latestIdx, false) }
                                displayFramesDecoded.incrementAndGet()
                                latestIdx = nextIdx
                            } else {
                                break
                            }
                        }
                        runCatching { dec.releaseOutputBuffer(latestIdx, true) }
                        displayFramesDecoded.incrementAndGet()
                    }
                }
            }
            onVideoFormatChanged(coded.visibleWidth, coded.visibleHeight)
            activeDispConfig = "${coded.visibleWidth}x${coded.visibleHeight}@$reqFps (${hwDec.name})"
            onStatusUpdate("Display: $activeDispConfig | Cam: $activeCamConfig | Mic: $activeAudioConfig")
            enqueueControl(
                0x22,
                JSONObject().apply {
                    put("service", "DISPLAY")
                    put("accepted", true)
                    put("codec_name", hwDec.name)
                    put("visible_width", coded.visibleWidth)
                    put("visible_height", coded.visibleHeight)
                    put("coded_width", coded.codedWidth)
                    put("coded_height", coded.codedHeight)
                    put("fps", reqFps)
                    put("compatibility", "RuntimeNegotiated")
                }.toString().toByteArray(Charsets.UTF_8),
            )
            Log.i(tag, "DISPLAY started: $activeDispConfig")
        }.onFailure { err ->
            Log.e(tag, "DISPLAY start failed", err)
            enqueueControl(
                0x22,
                JSONObject().apply {
                    put("service", "DISPLAY")
                    put("accepted", false)
                    put("error", err.message ?: "decoder init failed")
                }.toString().toByteArray(Charsets.UTF_8),
            )
        }
    }

    @SuppressLint("MissingPermission")
    private fun startCameraNegotiated(req: JSONObject, report: DeviceCapabilityReport) {
        val hwEnc = report.avcEncoders.firstOrNull { it.isHardwareAccelerated }
        val camMgr = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
        val wantedLens = req.optString("lens", currentLens)
        currentLens = if (wantedLens.equals("Front", true)) "Front" else "Rear"
        onCameraLensSynced(currentLens)
        lastCamReq = JSONObject(req.toString())
        val camSummary = report.cameras.firstOrNull {
            if (wantedLens.equals("Front", true)) it.lensFacing == "FRONT" else it.lensFacing == "REAR"
        } ?: report.cameras.firstOrNull()

        if (hwEnc == null || camSummary == null) {
            enqueueControl(
                0x22,
                JSONObject().apply {
                    put("service", "CAMERA")
                    put("accepted", false)
                    put("error", "Missing hardware H.264 encoder or camera")
                }.toString().toByteArray(Charsets.UTF_8),
            )
            return
        }

        val targetW = req.optInt("width", currentCamWidth)
        val targetH = req.optInt("height", currentCamHeight)
        val targetFps = req.optInt("fps", currentCamFps)
        val bitrateKbps = req.optInt("bitrate_kbps", currentCamBitrateKbps).coerceIn(250, 12_000)
        val bitrateBps = bitrateKbps * 1000
        val smoothFps = req.optBoolean("smooth_fps", currentCamSmoothFps)
        currentCamWidth = targetW
        currentCamHeight = targetH
        currentCamFps = targetFps
        currentCamBitrateKbps = bitrateKbps
        currentCamSmoothFps = smoothFps

        val sizeOpt = DeviceCapabilityProbe.findBestSupportedSize(camSummary.sizes, targetW, targetH)
        if (sizeOpt == null) {
            enqueueControl(
                0x22,
                JSONObject().apply {
                    put("service", "CAMERA")
                    put("accepted", false)
                    put("error", "No supported camera video output sizes")
                }.toString().toByteArray(Charsets.UTF_8),
            )
            return
        }

        val chosenFps = sizeOpt.supportedFps.filter { it <= targetFps }.maxOrNull()
            ?: sizeOpt.supportedFps.firstOrNull()
            ?: 30

        val coded = DeviceCapabilityProbe.computeCodedDimensions(
            sizeOpt.visibleWidth, sizeOpt.visibleHeight, hwEnc.widthAlignment, hwEnc.heightAlignment,
        )

        stopCamera()
        runCatching {
            val format = MediaFormat.createVideoFormat(
                MediaFormat.MIMETYPE_VIDEO_AVC,
                coded.codedWidth,
                coded.codedHeight,
            ).apply {
                setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
                setInteger(MediaFormat.KEY_BIT_RATE, bitrateBps)
                setInteger(MediaFormat.KEY_FRAME_RATE, chosenFps)
                setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
                setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR)
                setInteger(MediaFormat.KEY_PRIORITY, 0) // Realtime priority
                setInteger(MediaFormat.KEY_OPERATING_RATE, chosenFps)
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0)
                }
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    setInteger(MediaFormat.KEY_LATENCY, 0)
                }
            }
            val enc = MediaCodec.createByCodecName(hwEnc.name)
            enc.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            val surface = enc.createInputSurface()
            enc.start()
            cameraEncoder = enc
            cameraSurface = surface

            val thread = HandlerThread("MoBridgeCam").also { it.start() }
            cameraThread = thread
            val handler = Handler(thread.looper)

            // Drain encoded H.264 access units directly into bounded chunked Ch2 queue
            cameraDrainJob = scope.launch {
                val info = MediaCodec.BufferInfo()
                var spsPps: ByteArray? = null
                while (isActive && cameraEncoder === enc) {
                    val outIdx = runCatching { enc.dequeueOutputBuffer(info, 10_000) }.getOrDefault(-1)
                    if (outIdx >= 0) {
                        val buf = enc.getOutputBuffer(outIdx)
                        if (buf != null && info.size > 0) {
                            buf.position(info.offset)
                            buf.limit(info.offset + info.size)
                            val data = ByteArray(info.size)
                            buf.get(data)
                            val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                            val isKey = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0
                            if (isConfig) {
                                spsPps = data
                            } else {
                                val au = if (isKey && spsPps != null) spsPps!! + data else data
                                enqueueVideoChunks(
                                    au,
                                    info.presentationTimeUs,
                                    coded.visibleWidth,
                                    coded.visibleHeight,
                                    camSummary.sensorOrientationDeg,
                                    isKey,
                                )
                                cameraFramesEncoded.incrementAndGet()
                                cameraBytesSent.addAndGet(au.size.toLong())
                            }
                        }
                        runCatching { enc.releaseOutputBuffer(outIdx, false) }
                    }
                }
            }

            // Honour user's Smooth FPS vs brighter Low-Light exposure preference dynamically.
            val ch = camMgr.getCameraCharacteristics(camSummary.cameraId)
            val aeRanges = ch.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES) ?: emptyArray()
            val fpsRange = if (smoothFps) {
                aeRanges.firstOrNull { it.lower == chosenFps && it.upper == chosenFps }
                    ?: aeRanges.firstOrNull { it.lower in 15..24 && it.upper == chosenFps }
                    ?: aeRanges.firstOrNull { it.upper == chosenFps }
                    ?: aeRanges.maxByOrNull { it.upper }
                    ?: Range(chosenFps, chosenFps)
            } else {
                aeRanges.firstOrNull { it.lower <= 15 && it.upper == chosenFps }
                    ?: aeRanges.firstOrNull { it.upper == chosenFps }
                    ?: aeRanges.maxByOrNull { it.upper }
                    ?: Range(5, chosenFps)
            }

            camMgr.openCamera(
                camSummary.cameraId,
                object : CameraDevice.StateCallback() {
                    override fun onOpened(device: CameraDevice) {
                        cameraDevice = device
                        val reqBuilder = device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD).apply {
                            addTarget(surface)
                            set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO)
                            set(CaptureRequest.CONTROL_AE_MODE, CaptureRequest.CONTROL_AE_MODE_ON)
                            set(CaptureRequest.CONTROL_AWB_MODE, CaptureRequest.CONTROL_AWB_MODE_AUTO)
                            set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO)
                            set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, fpsRange)
                        }
                        @Suppress("DEPRECATION")
                        device.createCaptureSession(
                            listOf(surface),
                            object : CameraCaptureSession.StateCallback() {
                                override fun onConfigured(session: CameraCaptureSession) {
                                    cameraSession = session
                                    session.setRepeatingRequest(reqBuilder.build(), null, handler)
                                    Log.i(tag, "CAMERA repeating session active ${coded.visibleWidth}x${coded.visibleHeight}@$fpsRange")
                                }

                                override fun onConfigureFailed(session: CameraCaptureSession) {
                                    Log.e(tag, "Camera session configure failed")
                                }
                            },
                            handler,
                        )
                    }

                    override fun onDisconnected(device: CameraDevice) {
                        device.close()
                    }

                    override fun onError(device: CameraDevice, error: Int) {
                        Log.e(tag, "CameraDevice error=$error")
                        device.close()
                    }
                },
                handler,
            )

            activeCamConfig = "${coded.visibleWidth}x${coded.visibleHeight}@$chosenFps (${hwEnc.name})"
            onStatusUpdate("Display: $activeDispConfig | Cam: $activeCamConfig | Mic: $activeAudioConfig")
            enqueueControl(
                0x22,
                JSONObject().apply {
                    put("service", "CAMERA")
                    put("accepted", true)
                    put("codec_name", hwEnc.name)
                    put("camera_id", camSummary.cameraId)
                    put("visible_width", coded.visibleWidth)
                    put("visible_height", coded.visibleHeight)
                    put("coded_width", coded.codedWidth)
                    put("coded_height", coded.codedHeight)
                    put("crop_right", coded.cropRight)
                    put("crop_bottom", coded.cropBottom)
                    put("fps", chosenFps)
                    put("bitrate_kbps", bitrateBps / 1000)
                    put("compatibility", "RuntimeNegotiated")
                }.toString().toByteArray(Charsets.UTF_8),
            )
        }.onFailure { err ->
            Log.e(tag, "CAMERA start failed", err)
            enqueueControl(
                0x22,
                JSONObject().apply {
                    put("service", "CAMERA")
                    put("accepted", false)
                    put("error", err.message ?: "camera init failed")
                }.toString().toByteArray(Charsets.UTF_8),
            )
        }
    }

    private fun startAudioNegotiated(req: JSONObject, report: DeviceCapabilityReport) {
        val sampleRate = req.optInt("sample_rate_hz", currentMicRateHz)
            .takeIf { report.audio.sampleRatesHz.contains(it) }
            ?: report.audio.sampleRatesHz.firstOrNull()
            ?: run {
                enqueueControl(
                    0x22,
                    JSONObject().apply {
                        put("service", "MICROPHONE")
                        put("accepted", false)
                        put("error", "No supported PCM AudioRecord sample rate")
                    }.toString().toByteArray(Charsets.UTF_8),
                )
                return
            }
        val reqChannels = req.optInt("channels", currentMicChannels)
        val channels = if (reqChannels == 2 && report.audio.stereoSupported) 2 else 1
        val gainDb = req.optInt("gain_db", currentMicGainDb).coerceIn(-12, 12)
        currentMicRateHz = sampleRate
        currentMicChannels = channels
        currentMicGainDb = gainDb
        lastMicReq = JSONObject(req.toString())

        stopAudio()
        val sender = MicrophoneSender(
            sampleRateHz = sampleRate,
            channels = channels,
            gainDb = gainDb,
        ) { buf, len, ptsUs ->
            val payload = ByteArray(16 + len)
            val bb = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
            bb.putLong(ptsUs)
            bb.putInt(sampleRate)
            bb.put(channels.toByte())
            bb.put(gainDb.toByte()) // signed gain dB carried inline to Windows audio host!
            bb.putShort((len / (2 * channels)).toShort())
            System.arraycopy(buf, 0, payload, 16, len)

            val frame = MbpProtocol.Frame(
                channel = MbpProtocol.Channel.AUDIO,
                msgType = 1,
                flags = MbpProtocol.FLAG_PRIORITY,
                sequence = audioSeq.getAndIncrement(),
                payload = payload,
            )
            if (!audioQ.offerLast(frame)) {
                audioQ.pollFirst()
                audioQ.offerLast(frame)
                audioDrops.incrementAndGet()
            }
            audioPacketsSent.incrementAndGet()
            audioBytesSent.addAndGet(len.toLong())
        }
        runCatching {
            sender.start(scope)
            micSender = sender
            val chLabel = if (channels == 2) "stereo" else "mono"
            activeAudioConfig = "${sampleRate}Hz $chLabel ${if (gainDb >= 0) "+" else ""}${gainDb}dB PCM"
            onStatusUpdate("Display: $activeDispConfig | Cam: $activeCamConfig | Mic: $activeAudioConfig")
            enqueueControl(
                0x22,
                JSONObject().apply {
                    put("service", "MICROPHONE")
                    put("accepted", true)
                    put("sample_rate_hz", sampleRate)
                    put("channels", channels)
                    put("gain_db", gainDb)
                    put("codec", "PCM_S16LE")
                    put("compatibility", "RuntimeNegotiated")
                }.toString().toByteArray(Charsets.UTF_8),
            )
            Log.i(tag, "MICROPHONE started: $activeAudioConfig")
        }.onFailure { err ->
            Log.e(tag, "MICROPHONE start failed", err)
            enqueueControl(
                0x22,
                JSONObject().apply {
                    put("service", "MICROPHONE")
                    put("accepted", false)
                    put("error", err.message ?: "AudioRecord init failed")
                }.toString().toByteArray(Charsets.UTF_8),
            )
        }
    }

    private fun handleDisplayChunk(flags: Int, payload: ByteArray) {
        if (payload.size < 22) return
        displayBytesRecv.addAndGet(payload.size.toLong())
        val bb = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
        val frameId = bb.int
        val ptsUs = bb.long
        bb.short // width
        bb.short // height
        bb.short // rotation
        val fragIdx = bb.short.toInt() and 0xFFFF
        val fragCount = bb.short.toInt() and 0xFFFF

        val bodyLen = payload.size - 22
        val entry = displayReasm.getOrPut(frameId) {
            if (displayReasm.size > 2) displayReasm.clear()
            ByteArrayOutputStreamWithPts(ptsUs, fragCount)
        }
        entry.chunks[fragIdx] = payload.copyOfRange(22, 22 + bodyLen)

        if ((flags and MbpProtocol.FLAG_END_OF_FRAME) != 0 || entry.isComplete()) {
            displayReasm.remove(frameId)
            val fullAu = entry.assemble() ?: return
            val dec = displayDecoder ?: return
            runCatching {
                val inIdx = dec.dequeueInputBuffer(5_000)
                if (inIdx >= 0) {
                    val inBuf = dec.getInputBuffer(inIdx) ?: return@runCatching
                    inBuf.clear()
                    if (fullAu.size > inBuf.remaining()) {
                        Log.e(tag, "DISPLAY AU truncated: ${fullAu.size} > ${inBuf.remaining()}")
                    }
                    val n = fullAu.size.coerceAtMost(inBuf.remaining())
                    inBuf.put(fullAu, 0, n)
                    var codecFlags = 0
                    if ((flags and MbpProtocol.FLAG_KEYFRAME) != 0) {
                        codecFlags = codecFlags or MediaCodec.BUFFER_FLAG_KEY_FRAME
                    }
                    dec.queueInputBuffer(inIdx, 0, n, ptsUs, codecFlags)
                } else {
                    Log.w(tag, "DISPLAY decoder input buffer unavailable (frameId=$frameId)")
                }
            }.onFailure { err ->
                Log.e(tag, "DISPLAY decode input error frameId=$frameId", err)
            }
        }
    }

    private fun enqueueVideoChunks(
        au: ByteArray,
        ptsUs: Long,
        width: Int,
        height: Int,
        rotationDeg: Int,
        isKey: Boolean,
    ) {
        val fid = camFrameId.getAndIncrement()
        val cap = MbpProtocol.MAX_VIDEO_CHUNK_LEN
        val total = ((au.size + cap - 1) / cap).coerceAtLeast(1)
        for (i in 0 until total) {
            val start = i * cap
            val len = minOf(cap, au.size - start)
            val payload = ByteArray(22 + len)
            val bb = ByteBuffer.wrap(payload).order(ByteOrder.LITTLE_ENDIAN)
            bb.putInt(fid)
            bb.putLong(ptsUs)
            bb.putShort(width.toShort())
            bb.putShort(height.toShort())
            bb.putShort(rotationDeg.toShort())
            bb.putShort(i.toShort())
            bb.putShort(total.toShort())
            System.arraycopy(au, start, payload, 22, len)
            var flags = if (isKey) MbpProtocol.FLAG_KEYFRAME else MbpProtocol.FLAG_DROPPABLE
            if (i + 1 == total) flags = flags or MbpProtocol.FLAG_END_OF_FRAME

            val frame = MbpProtocol.Frame(
                channel = MbpProtocol.Channel.CAMERA,
                msgType = 1,
                flags = flags,
                sequence = camSeq.getAndIncrement(),
                payload = payload,
            )
            if (!cameraQ.offerLast(frame)) {
                cameraQ.pollFirst()
                cameraQ.offerLast(frame)
                cameraDrops.incrementAndGet()
            }
        }
    }

    private fun enqueueControl(msgType: Int, payload: ByteArray) {
        val f = MbpProtocol.Frame(
            channel = MbpProtocol.Channel.CONTROL,
            msgType = msgType,
            flags = MbpProtocol.FLAG_PRIORITY,
            sequence = ctrlSeq.getAndIncrement(),
            payload = payload,
        )
        controlQ.offerLast(f)
    }

    private fun enqueueTelemetry(payload: ByteArray) {
        val f = MbpProtocol.Frame(
            channel = MbpProtocol.Channel.TELEMETRY,
            msgType = 1,
            flags = 0,
            sequence = telSeq.getAndIncrement(),
            payload = payload,
        )
        if (!telemetryQ.offerLast(f)) {
            telemetryQ.pollFirst()
            telemetryQ.offerLast(f)
        }
    }

    private fun stopDisplay() {
        displayDrainJob?.cancel()
        displayDrainJob = null
        val dec = displayDecoder
        displayDecoder = null
        displayReasm.clear()
        if (dec != null) {
            runCatching { dec.stop() }
            runCatching { dec.release() }
        }
        activeDispConfig = "OFF"
    }

    private fun stopCamera() {
        cameraDrainJob?.cancel()
        cameraDrainJob = null
        runCatching { cameraSession?.close() }
        cameraSession = null
        runCatching { cameraDevice?.close() }
        cameraDevice = null
        val enc = cameraEncoder
        cameraEncoder = null
        if (enc != null) {
            runCatching { enc.stop() }
            runCatching { enc.release() }
        }
        runCatching { cameraSurface?.release() }
        cameraSurface = null
        runCatching { cameraThread?.quitSafely() }
        cameraThread = null
        activeCamConfig = "OFF"
    }

    private fun stopAudio() {
        micSender?.stop()
        micSender = null
        activeAudioConfig = "OFF"
    }

    private fun stopAllMedia() {
        stopDisplay()
        stopCamera()
        stopAudio()
    }

    private fun resetCounters() {
        displayFramesDecoded.set(0)
        displayBytesRecv.set(0)
        cameraFramesEncoded.set(0)
        cameraBytesSent.set(0)
        cameraDrops.set(0)
        audioPacketsSent.set(0)
        audioBytesSent.set(0)
        audioDrops.set(0)
    }

    private class ByteArrayOutputStreamWithPts(val ptsUs: Long, val totalChunks: Int) {
        val chunks = arrayOfNulls<ByteArray>(totalChunks.coerceAtLeast(1))
        fun isComplete(): Boolean = chunks.all { it != null }
        fun assemble(): ByteArray? {
            if (!isComplete()) return null
            var totalLen = 0
            for (c in chunks) totalLen += c!!.size
            val out = ByteArray(totalLen)
            var pos = 0
            for (c in chunks) {
                System.arraycopy(c!!, 0, out, pos, c.size)
                pos += c.size
            }
            return out
        }
    }
}
