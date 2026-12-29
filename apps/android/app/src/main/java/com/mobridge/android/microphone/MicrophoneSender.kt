package com.mobridge.android.microphone

import android.annotation.SuppressLint
import android.media.AudioFormat
import android.media.AudioRecord
import android.media.MediaRecorder
import android.os.SystemClock
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch

/**
 * Independent 16-bit PCM AudioRecord capture pipeline supporting dynamic sample rate
 * (48 kHz / 44.1 kHz / 16 kHz) and mono/stereo channel selection based on device capabilities.
 * Reuses a fixed buffer to prevent GC churn on budget devices.
 */
class MicrophoneSender(
    private val sampleRateHz: Int = 48_000,
    private val channels: Int = 1,
    private val gainDb: Int = 0,
    private val onPcmPacket: (ByteArray, Int, Long) -> Unit,
) {
    private var recorder: AudioRecord? = null
    private var job: Job? = null

    @SuppressLint("MissingPermission")
    fun start(scope: CoroutineScope) {
        stop()
        val channelCfg = if (channels == 2) AudioFormat.CHANNEL_IN_STEREO else AudioFormat.CHANNEL_IN_MONO
        val encoding = AudioFormat.ENCODING_PCM_16BIT
        val minBuf = AudioRecord.getMinBufferSize(sampleRateHz, channelCfg, encoding)
        require(minBuf > 0) { "${sampleRateHz}Hz ${channels}ch PCM AudioRecord unsupported on this device" }

        // 10 ms frame = sampleRate/100 frames * channels * 2 bytes/sample.
        val chunkBytes = (sampleRateHz / 100) * channels * 2
        val rec = AudioRecord(
            MediaRecorder.AudioSource.MIC,
            sampleRateHz,
            channelCfg,
            encoding,
            maxOf(minBuf, chunkBytes * 4),
        )
        rec.startRecording()
        recorder = rec

        job = scope.launch(Dispatchers.IO) {
            val reusableBuf = ByteArray(chunkBytes)
            while (isActive && rec.recordingState == AudioRecord.RECORDSTATE_RECORDING) {
                val read = rec.read(reusableBuf, 0, reusableBuf.size)
                if (read > 0) {
                    val ptsUs = SystemClock.elapsedRealtimeNanos() / 1_000L
                    onPcmPacket(reusableBuf, read, ptsUs)
                }
            }
        }
    }

    fun stop() {
        job?.cancel()
        job = null
        val rec = recorder
        recorder = null
        if (rec != null) {
            runCatching { rec.stop() }
            runCatching { rec.release() }
        }
    }

    fun currentGainDb(): Int = gainDb
    fun currentChannels(): Int = channels
    fun currentSampleRateHz(): Int = sampleRateHz
}
