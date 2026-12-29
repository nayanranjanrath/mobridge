package com.mobridge.android.capability

import android.app.ActivityManager
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.camera2.CameraCharacteristics
import android.hardware.camera2.CameraManager
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.MediaCodec
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.BatteryManager
import android.os.Build
import android.os.PowerManager
import android.util.Size
import org.json.JSONArray
import org.json.JSONObject

data class CodedVideoDimensions(
    val visibleWidth: Int,
    val visibleHeight: Int,
    val codedWidth: Int,
    val codedHeight: Int,
    val cropRight: Int,
    val cropBottom: Int,
)

data class VideoSizeOption(
    val visibleWidth: Int,
    val visibleHeight: Int,
    val codedWidth: Int,
    val codedHeight: Int,
    val cropRight: Int,
    val cropBottom: Int,
    val supportedFps: List<Int>,
    val compatibility: String = "HardwareSupported",
)

data class AvcCodecSummary(
    val name: String,
    val mime: String,
    val isEncoder: Boolean,
    val isHardwareAccelerated: Boolean,
    val widthAlignment: Int,
    val heightAlignment: Int,
    val minWidth: Int,
    val maxWidth: Int,
    val minHeight: Int,
    val maxHeight: Int,
    val maxInstances: Int,
    val performancePoints: List<String>,
)

data class CameraSummary(
    val cameraId: String,
    val lensFacing: String,
    val hardwareLevel: String,
    val sensorOrientationDeg: Int,
    val fpsRanges: List<Pair<Int, Int>>,
    val sizes: List<VideoSizeOption>,
)

data class AudioCapabilitySummary(
    val sampleRatesHz: List<Int>,
    val monoSupported: Boolean,
    val stereoSupported: Boolean,
    val opusEncoderAvailable: Boolean,
)

data class DeviceCapabilityReport(
    val model: String,
    val androidRelease: String,
    val sdkInt: Int,
    val totalRamMb: Long,
    val availRamMb: Long,
    val isLowRamDevice: Boolean,
    val thermalStatus: Int,
    val batteryPct: Int,
    val batteryCharging: Boolean,
    val avcEncoders: List<AvcCodecSummary>,
    val avcDecoders: List<AvcCodecSummary>,
    val cameras: List<CameraSummary>,
    val audio: AudioCapabilitySummary,
) {
    val pcm48kMonoSupported: Boolean
        get() = audio.monoSupported && audio.sampleRatesHz.contains(48_000)

    fun toJsonString(): String {
        val root = JSONObject()
        root.put("schema_version", 1)
        root.put("device_model", model)
        root.put("android_release", androidRelease)
        root.put("sdk_int", sdkInt)
        root.put("total_ram_mb", totalRamMb)
        root.put("avail_ram_mb", availRamMb)
        root.put("is_low_ram_device", isLowRamDevice)
        root.put("thermal_status", thermalStatus)
        root.put("battery_pct", batteryPct)
        root.put("battery_charging", batteryCharging)
        root.put("usb_only_capable", true)

        val camsArr = JSONArray()
        for (c in cameras) {
            val co = JSONObject()
            co.put("camera_id", c.cameraId)
            co.put("lens", if (c.lensFacing == "FRONT") "Front" else "Rear")
            co.put("hardware_level", c.hardwareLevel)
            co.put("sensor_orientation_deg", c.sensorOrientationDeg)
            val fpsArr = JSONArray()
            for (r in c.fpsRanges) {
                fpsArr.put(JSONArray().put(r.first).put(r.second))
            }
            co.put("fps_ranges", fpsArr)
            val sizesArr = JSONArray()
            for (s in c.sizes) {
                val so = JSONObject()
                so.put("visible_width", s.visibleWidth)
                so.put("visible_height", s.visibleHeight)
                so.put("coded_width", s.codedWidth)
                so.put("coded_height", s.codedHeight)
                so.put("crop_right", s.cropRight)
                so.put("crop_bottom", s.cropBottom)
                so.put("supported_fps", JSONArray(s.supportedFps))
                so.put("compatibility", s.compatibility)
                sizesArr.put(so)
            }
            co.put("sizes", sizesArr)
            camsArr.put(co)
        }
        root.put("cameras", camsArr)

        fun codecListToJson(list: List<AvcCodecSummary>): JSONArray {
            val arr = JSONArray()
            for (k in list) {
                val ko = JSONObject()
                ko.put("name", k.name)
                ko.put("mime", k.mime)
                ko.put("is_encoder", k.isEncoder)
                ko.put("is_hardware_accelerated", k.isHardwareAccelerated)
                ko.put("width_alignment", k.widthAlignment)
                ko.put("height_alignment", k.heightAlignment)
                ko.put("min_width", k.minWidth)
                ko.put("max_width", k.maxWidth)
                ko.put("min_height", k.minHeight)
                ko.put("max_height", k.maxHeight)
                ko.put("max_instances", k.maxInstances)
                ko.put("performance_points", JSONArray(k.performancePoints))
                arr.put(ko)
            }
            return arr
        }

        root.put("video_encoders", codecListToJson(avcEncoders))
        root.put("video_decoders", codecListToJson(avcDecoders))

        val ao = JSONObject()
        ao.put("sample_rates_hz", JSONArray(audio.sampleRatesHz))
        ao.put("mono_supported", audio.monoSupported)
        ao.put("stereo_supported", audio.stereoSupported)
        ao.put("opus_encoder_available", audio.opusEncoderAvailable)
        root.put("audio", ao)

        return root.toString()
    }
}

/**
 * Universal, manufacturer-independent runtime hardware probe.
 * Uses only Android Camera2, MediaCodecList, ActivityManager, BatteryManager,
 * PowerManager, and AudioRecord APIs — zero device-name checks or OEM assumptions.
 */
object DeviceCapabilityProbe {
    private val CANDIDATE_FPS = listOf(15, 24, 30, 60)
    private val CANDIDATE_RATES = listOf(48_000, 44_100, 16_000)

    fun collect(context: Context): DeviceCapabilityReport {
        val am = context.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager
        val memInfo = ActivityManager.MemoryInfo()
        am.getMemoryInfo(memInfo)

        val pm = context.getSystemService(Context.POWER_SERVICE) as PowerManager
        val thermal = pm.currentThermalStatus

        val battIntent = context.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        val level = battIntent?.getIntExtra(BatteryManager.EXTRA_LEVEL, -1) ?: -1
        val scale = (battIntent?.getIntExtra(BatteryManager.EXTRA_SCALE, 100) ?: 100).coerceAtLeast(1)
        val bStatus = battIntent?.getIntExtra(BatteryManager.EXTRA_STATUS, -1) ?: -1
        val batteryPct = if (level >= 0) (level * 100) / scale else -1
        val charging = bStatus == BatteryManager.BATTERY_STATUS_CHARGING ||
            bStatus == BatteryManager.BATTERY_STATUS_FULL

        val codecs = MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos
        val encoders = mutableListOf<AvcCodecSummary>()
        val decoders = mutableListOf<AvcCodecSummary>()
        var opusEnc = false
        for (info in codecs) {
            if (info.isEncoder && info.supportedTypes.any { it.equals("audio/opus", true) }) {
                opusEnc = true
            }
            if (!info.supportedTypes.any { it.equals(MediaFormat.MIMETYPE_VIDEO_AVC, true) }) {
                continue
            }
            val caps = runCatching {
                info.getCapabilitiesForType(MediaFormat.MIMETYPE_VIDEO_AVC)
            }.getOrNull() ?: continue
            val vc = caps.videoCapabilities ?: continue
            val perfPoints = vc.supportedPerformancePoints?.map { it.toString() } ?: emptyList()
            val summary = AvcCodecSummary(
                name = info.name,
                mime = MediaFormat.MIMETYPE_VIDEO_AVC,
                isEncoder = info.isEncoder,
                isHardwareAccelerated = info.isHardwareAccelerated && !info.isSoftwareOnly,
                widthAlignment = vc.widthAlignment,
                heightAlignment = vc.heightAlignment,
                minWidth = vc.supportedWidths.lower,
                maxWidth = vc.supportedWidths.upper,
                minHeight = vc.supportedHeights.lower,
                maxHeight = vc.supportedHeights.upper,
                maxInstances = caps.maxSupportedInstances,
                performancePoints = perfPoints,
            )
            if (info.isEncoder) encoders += summary else decoders += summary
        }

        val primaryEnc = encoders.firstOrNull { it.isHardwareAccelerated } ?: encoders.firstOrNull()
        val wAlign = primaryEnc?.widthAlignment ?: 16
        val hAlign = primaryEnc?.heightAlignment ?: 16

        val camManager = context.getSystemService(Context.CAMERA_SERVICE) as CameraManager
        val cameras = camManager.cameraIdList.mapNotNull { id ->
            runCatching {
                val ch = camManager.getCameraCharacteristics(id)
                val facing = when (ch.get(CameraCharacteristics.LENS_FACING)) {
                    CameraCharacteristics.LENS_FACING_FRONT -> "FRONT"
                    CameraCharacteristics.LENS_FACING_BACK -> "REAR"
                    else -> "EXTERNAL"
                }
                val levelStr = when (ch.get(CameraCharacteristics.INFO_SUPPORTED_HARDWARE_LEVEL)) {
                    CameraCharacteristics.INFO_SUPPORTED_HARDWARE_LEVEL_LEGACY -> "LEGACY"
                    CameraCharacteristics.INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED -> "LIMITED"
                    CameraCharacteristics.INFO_SUPPORTED_HARDWARE_LEVEL_FULL -> "FULL"
                    CameraCharacteristics.INFO_SUPPORTED_HARDWARE_LEVEL_3 -> "LEVEL_3"
                    else -> "UNKNOWN"
                }
                val streamMap = ch.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP)
                val sizes: Array<Size> =
                    streamMap?.getOutputSizes(MediaCodec::class.java) ?: emptyArray()
                val fpsArr =
                    ch.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES) ?: emptyArray()
                val fpsPairs = fpsArr.map { Pair(it.lower, it.upper) }
                val maxRangeUpper = fpsPairs.maxOfOrNull { it.second } ?: 30

                val videoSizes = sizes
                    .filter { it.width in 320..3840 && it.height in 240..2160 }
                    .distinctBy { Pair(it.width, it.height) }
                    .sortedBy { it.width * it.height }
                    .mapNotNull { sz ->
                        val coded = computeCodedDimensions(sz.width, sz.height, wAlign, hAlign)
                        if (primaryEnc != null &&
                            (coded.codedWidth > primaryEnc.maxWidth || coded.codedHeight > primaryEnc.maxHeight)
                        ) {
                            return@mapNotNull null
                        }
                        val minDurNs = runCatching {
                            streamMap?.getOutputMinFrameDuration(MediaCodec::class.java, sz) ?: 0L
                        }.getOrDefault(0L)
                        val sensorMaxFps = if (minDurNs > 0L) (1_000_000_000.0 / minDurNs).toInt() else maxRangeUpper
                        val capFps = minOf(maxRangeUpper, sensorMaxFps)
                        val allowedFps = CANDIDATE_FPS.filter { it <= capFps }
                        if (allowedFps.isEmpty()) return@mapNotNull null
                        VideoSizeOption(
                            visibleWidth = coded.visibleWidth,
                            visibleHeight = coded.visibleHeight,
                            codedWidth = coded.codedWidth,
                            codedHeight = coded.codedHeight,
                            cropRight = coded.cropRight,
                            cropBottom = coded.cropBottom,
                            supportedFps = allowedFps,
                        )
                    }

                CameraSummary(
                    cameraId = id,
                    lensFacing = facing,
                    hardwareLevel = levelStr,
                    sensorOrientationDeg = ch.get(CameraCharacteristics.SENSOR_ORIENTATION) ?: 0,
                    fpsRanges = fpsPairs,
                    sizes = videoSizes,
                )
            }.getOrNull()
        }

        val supportedRates = CANDIDATE_RATES.filter { rate ->
            AudioRecord.getMinBufferSize(
                rate,
                AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT,
            ) > 0
        }
        val stereoOk = supportedRates.any { rate ->
            AudioRecord.getMinBufferSize(
                rate,
                AudioFormat.CHANNEL_IN_STEREO,
                AudioFormat.ENCODING_PCM_16BIT,
            ) > 0
        }

        val rawModel = Build.MODEL.trim()
        val rawMfr = Build.MANUFACTURER.trim()
        val cleanModel = if (rawModel.startsWith(rawMfr, ignoreCase = true)) rawModel else "$rawMfr $rawModel"

        return DeviceCapabilityReport(
            model = cleanModel,
            androidRelease = Build.VERSION.RELEASE,
            sdkInt = Build.VERSION.SDK_INT,
            totalRamMb = memInfo.totalMem / (1024 * 1024),
            availRamMb = memInfo.availMem / (1024 * 1024),
            isLowRamDevice = am.isLowRamDevice,
            thermalStatus = thermal,
            batteryPct = batteryPct,
            batteryCharging = charging,
            avcEncoders = encoders,
            avcDecoders = decoders,
            cameras = cameras,
            audio = AudioCapabilitySummary(
                sampleRatesHz = supportedRates,
                monoSupported = supportedRates.isNotEmpty(),
                stereoSupported = stereoOk,
                opusEncoderAvailable = opusEnc,
            ),
        )
    }

    /**
     * Pads requested dimensions UP to hardware encoder alignment so visible pixels
     * are never silently cropped (cropRight/cropBottom are stripped via crop rect).
     */
    fun computeCodedDimensions(
        visibleWidth: Int,
        visibleHeight: Int,
        widthAlignment: Int,
        heightAlignment: Int,
    ): CodedVideoDimensions {
        val wStep = widthAlignment.coerceAtLeast(1)
        val hStep = heightAlignment.coerceAtLeast(1)
        val codedW = ((visibleWidth + wStep - 1) / wStep) * wStep
        val codedH = ((visibleHeight + hStep - 1) / hStep) * hStep
        return CodedVideoDimensions(
            visibleWidth = visibleWidth,
            visibleHeight = visibleHeight,
            codedWidth = codedW,
            codedHeight = codedH,
            cropRight = codedW - visibleWidth,
            cropBottom = codedH - visibleHeight,
        )
    }

    /** Selects the best supported camera size for a target without silent cropping. */
    fun findBestSupportedSize(
        sizes: List<VideoSizeOption>,
        targetW: Int,
        targetH: Int,
    ): VideoSizeOption? {
        if (sizes.isEmpty()) return null
        sizes.firstOrNull { it.visibleWidth == targetW && it.visibleHeight == targetH }
            ?.let { return it }
        sizes.filter { it.visibleWidth >= targetW && it.visibleHeight >= targetH }
            .minByOrNull { it.visibleWidth * it.visibleHeight }
            ?.let { return it }
        return sizes.maxByOrNull { it.visibleWidth * it.visibleHeight }
    }
}
