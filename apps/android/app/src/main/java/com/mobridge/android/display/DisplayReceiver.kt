package com.mobridge.android.display

import android.media.MediaCodec
import android.media.MediaFormat
import android.os.Build
import android.view.Surface

/**
 * Hardware H.264 display receiver rendering directly to a `SurfaceView` (zero CPU copy).
 * Always releases the codec immediately on stop/disconnect.
 */
class DisplayReceiver {
    private var codec: MediaCodec? = null
    private var running = false

    fun start(surface: Surface, width: Int, height: Int) {
        stop()
        val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height).apply {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
            }
        }
        val decoder = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
        decoder.configure(format, surface, null, 0)
        decoder.start()
        codec = decoder
        running = true
    }

    fun submitAccessUnit(data: ByteArray, ptsUs: Long, isConfig: Boolean, isKeyFrame: Boolean) {
        val decoder = codec ?: return
        if (!running) return
        val inIdx = decoder.dequeueInputBuffer(4_000)
        if (inIdx >= 0) {
            val buf = decoder.getInputBuffer(inIdx) ?: return
            buf.clear()
            val copyLen = data.size.coerceAtMost(buf.remaining())
            buf.put(data, 0, copyLen)
            var flags = 0
            if (isConfig) flags = flags or MediaCodec.BUFFER_FLAG_CODEC_CONFIG
            if (isKeyFrame) flags = flags or MediaCodec.BUFFER_FLAG_KEY_FRAME
            decoder.queueInputBuffer(inIdx, 0, copyLen, ptsUs, flags)
        }
        drainOutputs(decoder)
    }

    private fun drainOutputs(decoder: MediaCodec) {
        val info = MediaCodec.BufferInfo()
        while (true) {
            val outIdx = decoder.dequeueOutputBuffer(info, 0)
            if (outIdx >= 0) {
                // Render directly to SurfaceView; drop stale buffers in Phase 2 queue if behind.
                decoder.releaseOutputBuffer(outIdx, true)
            } else {
                break
            }
        }
    }

    fun stop() {
        running = false
        val decoder = codec
        codec = null
        if (decoder != null) {
            runCatching { decoder.stop() }
            runCatching { decoder.release() }
        }
    }
}
