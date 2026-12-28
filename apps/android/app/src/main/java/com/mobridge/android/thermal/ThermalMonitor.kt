package com.mobridge.android.thermal

import android.content.Context
import android.os.PowerManager
import android.os.SystemClock
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow

/**
 * 6-step Smart Thermal adaptation ladder driven by Android PowerManager Thermal API.
 * Uses debounce, cooldown, and slow step-up recovery (no hardcoded Celsius thresholds).
 */
class ThermalMonitor(context: Context) {
    private val pm = context.getSystemService(Context.POWER_SERVICE) as PowerManager

    private val _status = MutableStateFlow(pm.currentThermalStatus)
    val status: StateFlow<Int> = _status

    private val _tier = MutableStateFlow(0)
    val tier: StateFlow<Int> = _tier

    var automaticMode: Boolean = true

    private var lastChangeMs: Long = 0L
    private var coolSinceMs: Long = 0L

    private val listener = PowerManager.OnThermalStatusChangedListener { newStatus ->
        _status.value = newStatus
        evaluate(newStatus, SystemClock.elapsedRealtime())
    }

    fun start() {
        pm.addThermalStatusListener(listener)
    }

    fun stop() {
        runCatching { pm.removeThermalStatusListener(listener) }
    }

    /**
     * Tier mapping:
     * 0 = Nominal, 1 = Gentle (trim preview/DSP), 2 = Bitrate Trim,
     * 3 = Camera FPS step-down, 4 = Camera Resolution step-down,
     * 5 = Display FPS/Res step-down, 6 = Emergency Video Stop (keep Mic if OS permits).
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
            val cooldownElapsed = nowMs - lastChangeMs >= 20_000L
            if (emergency || cooldownElapsed) {
                _tier.value = if (emergency) desiredTier else currentTier + 1
                lastChangeMs = nowMs
                coolSinceMs = 0L
            }
        } else if (desiredTier < currentTier) {
            if (coolSinceMs == 0L) {
                coolSinceMs = nowMs
            } else if (nowMs - coolSinceMs >= 60_000L && nowMs - lastChangeMs >= 45_000L) {
                // Recover one tier at a time to prevent oscillation.
                _tier.value = (currentTier - 1).coerceAtLeast(0)
                lastChangeMs = nowMs
                coolSinceMs = nowMs
            }
        }
    }
}
