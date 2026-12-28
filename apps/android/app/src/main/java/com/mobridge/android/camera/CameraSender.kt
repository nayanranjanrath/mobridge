package com.mobridge.android.camera

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaFormat
import android.os.Bundle
import android.view.Surface

/**
 * Zero-copy hardware H.264 camera encoder using `createInputSurface()`.
 * CameraX/Camera2 renders frames straight into this Surface without CPU YUV copies.
 */
class CameraSender(
    private val onEncodedPacket: (ByteArray, Long, Boolean, Boolean) -> Unit,
) {
    private var encoder: MediaCodec? = null
    var inputSurface: Surface? = null
        private set

    fun start(width: Int, height: Int, fps: Int, bitrateBps: Int) {
        stop()
        val format = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, width, height).apply {
            setInteger(
                MediaFormat.KEY_COLOR_FORMAT,
                MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface,
            )
            setInteger(MediaFormat.KEY_BIT_RATE, bitrateBps)
            setInteger(MediaFormat.KEY_FRAME_RATE, fps)
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2)
            setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR)
        }
        val codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC)
        codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
        inputSurface = codec.createInputSurface()
        codec.start()
        encoder = codec
    }

    fun requestKeyFrame() {
        val params = Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0) }
        encoder?.setParameters(params)
    }

    fun updateBitrate(bitrateBps: Int) {
        val params = Bundle().apply { putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, bitrateBps) }
        encoder?.setParameters(params)
    }

    fun drainOnce() {
        val codec = encoder ?: return
        val info = MediaCodec.BufferInfo()
        while (true) {
            val outIdx = codec.dequeueOutputBuffer(info, 0)
            if (outIdx >= 0) {
                val buf = codec.getOutputBuffer(outIdx)
                if (buf != null && info.size > 0) {
                    buf.position(info.offset)
                    buf.limit(info.offset + info.size)
                    val out = ByteArray(info.size)
                    buf.get(out)
                    val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                    val isKey = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0
                    onEncodedPacket(out, info.presentationTimeUs, isConfig, isKey)
                }
                codec.releaseOutputBuffer(outIdx, false)
            } else {
                break
            }
        }
    }

    fun stop() {
        val codec = encoder
        encoder = null
        inputSurface?.release()
        inputSurface = null
        if (codec != null) {
            runCatching { codec.stop() }
            runCatching { codec.release() }
        }
    }
}
