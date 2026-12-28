package com.mobridge.android.protocol

import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Bit-compatible Kotlin implementation of the MBP/1 multiplexed binary protocol
 * matching `crates/protocol/src/lib.rs`.
 */
object MbpProtocol {
    const val MAGIC_0: Byte = 0x4D
    const val MAGIC_1: Byte = 0x42
    const val VERSION: Byte = 0x01
    const val HEADER_LEN: Int = 16
    const val MAX_VIDEO_CHUNK_LEN: Int = 16 * 1024

    const val FLAG_KEYFRAME: Int = 0x01
    const val FLAG_CONFIG: Int = 0x02
    const val FLAG_END_OF_FRAME: Int = 0x04
    const val FLAG_PRIORITY: Int = 0x08
    const val FLAG_DROPPABLE: Int = 0x10

    enum class Channel(val id: Byte, val maxPayloadLen: Int) {
        CONTROL(0x00, 64 * 1024),
        DISPLAY(0x01, 22 + MAX_VIDEO_CHUNK_LEN),
        CAMERA(0x02, 22 + MAX_VIDEO_CHUNK_LEN),
        AUDIO(0x03, 16 * 1024),
        TELEMETRY(0x04, 16 * 1024);

        companion object {
            fun fromByte(v: Byte): Channel =
                entries.firstOrNull { it.id == v }
                    ?: throw IllegalArgumentException("Unknown MBP channel: $v")
        }
    }

    data class Frame(
        val channel: Channel,
        val msgType: Int,
        val flags: Int,
        val sequence: Int,
        val payload: ByteArray,
    ) {
        fun encode(): ByteArray {
            val out = ByteArray(HEADER_LEN + payload.size)
            val bb = ByteBuffer.wrap(out).order(ByteOrder.LITTLE_ENDIAN)
            bb.put(MAGIC_0)
            bb.put(MAGIC_1)
            bb.put(VERSION)
            bb.put((flags and 0xFF).toByte())
            bb.put(channel.id)
            bb.put((msgType and 0xFF).toByte())
            bb.putShort(0)
            bb.putInt(sequence)
            bb.putInt(payload.size)
            bb.put(payload)
            return out
        }
    }

    fun decodeHeader(headerBytes: ByteArray): Triple<Channel, Int, Int> {
        require(headerBytes.size >= HEADER_LEN) { "Incomplete MBP header" }
        require(headerBytes[0] == MAGIC_0 && headerBytes[1] == MAGIC_1) { "Bad MBP magic" }
        require(headerBytes[2] == VERSION) { "Unsupported MBP version: ${headerBytes[2]}" }
        val bb = ByteBuffer.wrap(headerBytes).order(ByteOrder.LITTLE_ENDIAN)
        val channel = Channel.fromByte(headerBytes[4])
        val msgType = headerBytes[5].toInt() and 0xFF
        val payloadLen = bb.getInt(12)
        require(payloadLen in 0..channel.maxPayloadLen) {
            "Payload too large on $channel: $payloadLen"
        }
        return Triple(channel, msgType, payloadLen)
    }
}
