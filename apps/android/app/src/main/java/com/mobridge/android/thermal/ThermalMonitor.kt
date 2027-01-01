package com.mobridge.android.thermal

import android.content.Context
import android.os.PowerManager
import android.os.SystemClock
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow

/**
 * 6-step Smart Thermal adaptation ladder driven by Android PowerManager Thermal API.
 * Uses hysteresis, cooldown periods, and gradual 1-tier recovery (no hardcoded Celsius thresholds).
 * Emergency safeguards (SEVERE / CRITICAL+) remain enforced even when `automaticMode` is disabled.
 */
class ThermalMonitor(
    context: Context,
    private val onTierChanged: (tier: Int, status: Int, action: String) -> Unit = { _, _, _ -> },
) {
    private val pm = context.getSystemService(Context.POWER_SERVICE) as PowerManager

    private val _status = MutableStateFlow(pm.currentThermalStatus)
    val status: StateFlow<Int> = _status

    private val _tier = MutableStateFlow(0)
    val tier: StateFlow<Int> = _tier

    var automaticMode: Boolean = true

    private var lastChangeMs: Long = 0L
    private var coolSinceMs: Long = 0L
    private var registered = false

    private val listener = PowerManager.OnThermalStatusChangedListener { newStatus ->
        _status.value = newStatus
        evaluate(newStatus, SystemClock.elapsedRealtime())
    }

    fun start() {
        if (registered) return
        registered = true
        val initial = pm.currentThermalStatus
        _status.value = initial
        evaluate(initial, SystemClock.elapsedRealtime())
        pm.addThermalStatusListener(listener)
    }

    fun stop() {
        if (!registered) return
        registered = false
        runCatching { pm.removeThermalStatusListener(listener) }
    }

    fun currentAction(): String = actionForTier(_tier.value)

    /**
     * Tier mapping:
     * 0 = Nominal,
     * 1 = Gentle (trim camera bitrate ~20%),
     * 2 = Moderate (trim camera bitrate <= 600 kbps),
     * 3 = Camera FPS step-down (15 FPS),
     * 4 = Camera Resolution step-down (360p/480p),
     * 5 = Display step-down (720p@30, 1500 kbps),
     * 6 = Emergency video stop (keep microphone alive if OS permits).
     */
    private fun evaluate(thermalStatus: Int, nowMs: Long) {
        val currentTier = _tier.value
        val desiredTier = when {
            thermalStatus >= PowerManager.THERMAL_STATUS_CRITICAL -> 6
            thermalStatus >= PowerManager.THERMAL_STATUS_SEVERE -> 5
            thermalStatus >= PowerManager.THERMAL_STATUS_MODERATE -> if (automaticMode) 2 else 0
            thermalStatus >= PowerManager.THERMAL_STATUS_LIGHT -> if (automaticMode) 1 else 0
            else -> 0
        }

        if (desiredTier > currentTier) {
            val emergency = thermalStatus >= PowerManager.THERMAL_STATUS_SEVERE
            val cooldownElapsed = lastChangeMs == 0L || (nowMs - lastChangeMs >= 20_000L)
            if (emergency || cooldownElapsed) {
                val next = if (emergency) desiredTier else currentTier + 1
                _tier.value = next
                lastChangeMs = nowMs
                coolSinceMs = 0L
                onTierChanged(next, thermalStatus, actionForTier(next))
            }
        } else if (desiredTier < currentTier) {
            if (coolSinceMs == 0L) {
                coolSinceMs = nowMs
            } else if (nowMs - coolSinceMs >= 60_000L && nowMs - lastChangeMs >= 45_000L) {
                // Recover one tier at a time to prevent oscillation.
                val next = (currentTier - 1).coerceAtLeast(0)
                _tier.value = next
                lastChangeMs = nowMs
                coolSinceMs = nowMs
                onTierChanged(next, thermalStatus, actionForTier(next))
            }
        } else {
            coolSinceMs = 0L
        }
    }

    companion object {
        fun actionForTier(tier: Int): String = when (tier) {
            0 -> "nominal"
            1 -> "camera_bitrate_trim_20pct"
            2 -> "camera_bitrate_cap_600kbps"
            3 -> "camera_fps_cap_15"
            4 -> "camera_res_step_down_360p"
            5 -> "display_step_down_720p30"
            else -> "emergency_stop_video_keep_mic"
        }

        fun statusLabel(status: Int): String = when (status) {
            PowerManager.THERMAL_STATUS_NONE -> "NONE"
            PowerManager.THERMAL_STATUS_LIGHT -> "LIGHT"
            PowerManager.THERMAL_STATUS_MODERATE -> "MODERATE"
            PowerManager.THERMAL_STATUS_SEVERE -> "SEVERE"
            PowerManager.THERMAL_STATUS_CRITICAL -> "CRITICAL"
            PowerManager.THERMAL_STATUS_EMERGENCY -> "EMERGENCY"
            PowerManager.THERMAL_STATUS_SHUTDOWN -> "SHUTDOWN"
            else -> "UNKNOWN"
        }
    }
}
