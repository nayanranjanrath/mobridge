package com.mobridge.android.security

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.security.KeyStore
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

data class TrustedHostEntry(
    val hostId: String,
    val label: String,
    val lastSas: String,
    val authorizedAtMs: Long,
)

/**
 * Local-only trusted Windows host store encrypted at rest using **Android Keystore AES-256-GCM**
 * (hardware-backed where the device supports it). Zero plaintext secrets on disk, zero cloud.
 */
class TrustedHostStore(context: Context) {
    private val keyAlias = "mobridge_trusted_hosts_aes_gcm_v1"
    private val storeFile = File(context.filesDir, "trusted_hosts.enc")

    private fun getOrCreateKey(): SecretKey {
        val ks = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
        val existing = ks.getKey(keyAlias, null) as? SecretKey
        if (existing != null) return existing

        val gen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore")
        val spec = KeyGenParameterSpec.Builder(
            keyAlias,
            KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT,
        )
            .setKeySize(256)
            .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
            .setRandomizedEncryptionRequired(true)
            .build()
        gen.init(spec)
        return gen.generateKey()
    }

    @Synchronized
    fun list(): List<TrustedHostEntry> {
        if (!storeFile.exists()) return emptyList()
        return runCatching {
            val raw = storeFile.readBytes()
            if (raw.size <= 13) return emptyList()
            val iv = raw.copyOfRange(0, 12)
            val ct = raw.copyOfRange(12, raw.size)
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.DECRYPT_MODE, getOrCreateKey(), GCMParameterSpec(128, iv))
            val json = String(cipher.doFinal(ct), Charsets.UTF_8)
            val arr = JSONArray(json)
            buildList {
                for (i in 0 until arr.length()) {
                    val o = arr.getJSONObject(i)
                    add(
                        TrustedHostEntry(
                            hostId = o.getString("host_id"),
                            label = o.optString("label", "Windows Host"),
                            lastSas = o.optString("last_sas", ""),
                            authorizedAtMs = o.optLong("authorized_at_ms", 0L),
                        ),
                    )
                }
            }
        }.getOrDefault(emptyList())
    }

    @Synchronized
    fun remember(hostId: String, label: String, sasCode: String) {
        val updated = list().filterNot { it.hostId == hostId }.toMutableList()
        updated += TrustedHostEntry(
            hostId = hostId,
            label = label,
            lastSas = sasCode,
            authorizedAtMs = System.currentTimeMillis(),
        )
        save(updated)
    }

    @Synchronized
    fun revoke(hostId: String): Boolean {
        val cur = list()
        val next = cur.filterNot { it.hostId == hostId }
        if (next.size == cur.size) return false
        save(next)
        return true
    }

    @Synchronized
    fun clearAll() {
        runCatching { if (storeFile.exists()) storeFile.delete() }
    }

    private fun save(entries: List<TrustedHostEntry>) {
        val arr = JSONArray()
        for (e in entries) {
            arr.put(
                JSONObject().apply {
                    put("host_id", e.hostId)
                    put("label", e.label)
                    put("last_sas", e.lastSas)
                    put("authorized_at_ms", e.authorizedAtMs)
                },
            )
        }
        val pt = arr.toString().toByteArray(Charsets.UTF_8)
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.ENCRYPT_MODE, getOrCreateKey())
        val iv = cipher.iv
        val ct = cipher.doFinal(pt)
        val out = ByteArray(iv.size + ct.size)
        System.arraycopy(iv, 0, out, 0, iv.size)
        System.arraycopy(ct, 0, out, iv.size, ct.size)
        val tmp = File(storeFile.parentFile, "trusted_hosts.enc.tmp")
        tmp.writeBytes(out)
        tmp.renameTo(storeFile)
    }
}
