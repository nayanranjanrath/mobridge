package com.mobridge.android.security

import org.bouncycastle.crypto.digests.SHA256Digest
import org.bouncycastle.crypto.generators.HKDFBytesGenerator
import org.bouncycastle.crypto.modes.ChaCha20Poly1305
import org.bouncycastle.crypto.params.AEADParameters
import org.bouncycastle.crypto.params.HKDFParameters
import org.bouncycastle.crypto.params.KeyParameter
import org.bouncycastle.crypto.params.X25519PrivateKeyParameters
import org.bouncycastle.crypto.params.X25519PublicKeyParameters
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.SecureRandom
import java.util.Arrays

/**
 * Wire-compatible Kotlin implementation of `crates/security/src/lib.rs` using
 * BouncyCastle audited primitives — ZERO custom cryptographic algorithms:
 *   - Key agreement: Ephemeral X25519 (RFC 7748, rejects all-zero shared secret)
 *   - KDF: HKDF-SHA256 bound to full handshake transcript
 *   - Transport AEAD: ChaCha20-Poly1305 (RFC 8439) with strict monotonic 64-bit counters
 *   - 6-digit SAS code: visual OOB MITM verification ONLY (never a key or password).
 */
class ResponderHandshake {
    private val rng = SecureRandom()
    private val secret = X25519PrivateKeyParameters(rng)
    val publicKeyBytes: ByteArray = secret.generatePublicKey().encoded
    val localNonce: ByteArray = ByteArray(32).also { rng.nextBytes(it) }

    fun complete(initiatorPubKey: ByteArray, initiatorNonce: ByteArray): SessionCipher {
        require(initiatorPubKey.size == 32) { "Invalid initiator public key length" }
        require(initiatorNonce.size == 32) { "Invalid initiator nonce length" }

        val peerPk = X25519PublicKeyParameters(initiatorPubKey, 0)
        val shared = ByteArray(32)
        secret.generateSecret(peerPk, shared, 0)
        require(shared.any { it.toInt() != 0 }) { "Rejected low-order X25519 public key" }

        val sha = SHA256Digest()
        val label = "MOBRIDGE-MBP1-X25519-HKDF-V1".toByteArray(Charsets.US_ASCII)
        sha.update(label, 0, label.size)
        sha.update(initiatorPubKey, 0, 32)
        sha.update(publicKeyBytes, 0, 32)
        sha.update(initiatorNonce, 0, 32)
        sha.update(localNonce, 0, 32)
        val transcriptHash = ByteArray(32)
        sha.doFinal(transcriptHash, 0)

        fun expand(info: String, len: Int): ByteArray {
            val hkdf = HKDFBytesGenerator(SHA256Digest())
            hkdf.init(HKDFParameters(shared, transcriptHash, info.toByteArray(Charsets.US_ASCII)))
            val out = ByteArray(len)
            hkdf.generateBytes(out, 0, len)
            return out
        }

        val initKey = expand("initiator-to-responder-key", 32)
        val respKey = expand("responder-to-initiator-key", 32)
        val initSalt = expand("initiator-nonce-salt", 4)
        val respSalt = expand("responder-nonce-salt", 4)
        val sasBytes = expand("oob-sas-verification", 4)
        val sasVal = ByteBuffer.wrap(sasBytes).order(ByteOrder.BIG_ENDIAN).int.toLong() and 0xFFFFFFFFL
        val sasCode = String.format("%06d", sasVal % 1_000_000L)

        // Wipe raw shared secret from memory.
        Arrays.fill(shared, 0.toByte())

        // Responder transmits with respKey/respSalt, receives with initKey/initSalt.
        return SessionCipher(
            txKey = respKey,
            rxKey = initKey,
            txSalt = respSalt,
            rxSalt = initSalt,
            sasCode = sasCode,
        )
    }
}

class SessionCipher(
    private val txKey: ByteArray,
    private val rxKey: ByteArray,
    private val txSalt: ByteArray,
    private val rxSalt: ByteArray,
    val sasCode: String,
) {
    private var txCounter: Long = 0L
    private var expectedRxCounter: Long = 0L

    private fun buildNonce(salt: ByteArray, counter: Long): ByteArray {
        val n = ByteArray(12)
        System.arraycopy(salt, 0, n, 0, 4)
        ByteBuffer.wrap(n, 4, 8).order(ByteOrder.LITTLE_ENDIAN).putLong(counter)
        return n
    }

    @Synchronized
    fun seal(aad: ByteArray, plaintext: ByteArray): Pair<Long, ByteArray> {
        val counter = txCounter
        check(counter >= 0L) { "TX counter exhausted" }
        txCounter = counter + 1L
        val cipher = ChaCha20Poly1305()
        cipher.init(true, AEADParameters(KeyParameter(txKey), 128, buildNonce(txSalt, counter), aad))
        val out = ByteArray(cipher.getOutputSize(plaintext.size))
        val len = cipher.processBytes(plaintext, 0, plaintext.size, out, 0)
        cipher.doFinal(out, len)
        return Pair(counter, out)
    }

    @Synchronized
    fun open(counter: Long, aad: ByteArray, ciphertext: ByteArray): ByteArray {
        check(counter == expectedRxCounter) {
            "Replay/reorder detected: expected $expectedRxCounter, got $counter"
        }
        val cipher = ChaCha20Poly1305()
        cipher.init(false, AEADParameters(KeyParameter(rxKey), 128, buildNonce(rxSalt, counter), aad))
        val out = ByteArray(cipher.getOutputSize(ciphertext.size))
        val len = cipher.processBytes(ciphertext, 0, ciphertext.size, out, 0)
        cipher.doFinal(out, len)
        expectedRxCounter = counter + 1L
        return out
    }

    fun wipe() {
        Arrays.fill(txKey, 0.toByte())
        Arrays.fill(rxKey, 0.toByte())
    }
}
