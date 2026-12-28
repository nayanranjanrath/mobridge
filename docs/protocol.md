# Multiplexed Communication Protocol (`MBP/1`)

MoBridge uses a lightweight, versioned, transport-independent binary protocol designed for low CPU overhead, zero head-of-line blocking across streams, and bounded memory usage over a single USB link.

---

## 1. Frame Header (Fixed 16 Bytes, Little-Endian)

Every packet on the multiplexed wire starts with a fixed 16-byte header followed by `payload_len` bytes (and authenticated encryption framing when wrapped by the TLS 1.3 / AEAD transport layer).

```text
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|   Magic (0x4D, 0x42)          | Version (0x01)| Flags         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  Channel ID   |  Msg Type     |          Reserved (0)         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                        Sequence Number                        |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                        Payload Length                         |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   Payload (0 .. MAX_PAYLOAD)                  |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

- **Magic:** `0x4D 0x42` (`"MB"`) for fast resynchronization/validation on stream transports.
- **Version:** `0x01`. Unknown major versions are rejected immediately with `ERR_UNSUPPORTED_VERSION`.
- **Flags (8 bits):**
  - `0x01` `FLAG_KEYFRAME`: Video payload contains an IDR / sync frame (must preserve SPS/PPS/VPS).
  - `0x02` `FLAG_CONFIG`: Codec config packet (SPS/PPS or Opus header).
  - `0x04` `FLAG_END_OF_FRAME`: Final fragment of a fragmented access unit.
  - `0x08` `FLAG_PRIORITY`: Expedited scheduling hint (always set on Audio and Control).
  - `0x10` `FLAG_DROPPABLE`: Safe to drop under congestion without stalling the stream (non-reference frames or stale queue eviction).
- **Sequence Number:** Per-channel monotonically increasing `u32` (wraps safely via modular arithmetic).
- **Payload Length:** Bounded per channel to prevent OOM DoS:
  - Control: max `64 KiB`
  - Audio: max `16 KiB`
  - Video (Display / Camera): max `2 MiB` per AU, segmented into **max `16 KiB` wire chunks** during scheduling so a large IDR frame never blocks an audio packet!

---

## 2. Logical Channels & Priority Scheduling

| Channel ID | Name | Direction | Codec / Format | Queue Capacity | Priority Tier | Drop Policy |
| :---: | --- | --- | --- | --- | :---: | --- |
| `0x00` | `CONTROL` | Bidirectional | CBOR / compact binary | 64 msgs | **P0 (Highest)** | Never drop; backpressure or disconnect |
| `0x03` | `AUDIO` | Android → Windows | PCM s16le (48 kHz mono) or Opus | 80 ms (~8 chunks) | **P1 (Real-Time)** | Drop oldest if > 80 ms |
| `0x02` | `CAMERA` | Android → Windows | H.264 Annex-B (SPS/PPS + AU) | 2 frames / ≤ 512 KiB | **P2** | Drop queued P-frames + send `KEYFRAME_REQ` |
| `0x01` | `DISPLAY` | Windows → Android | H.264 Annex-B (SPS/PPS + AU) | 2 frames / ≤ 1 MiB | **P3** | Drop queued P-frames + send `KEYFRAME_REQ` |
| `0x04` | `TELEMETRY` | Bidirectional | Compact binary metrics | 8 msgs | **P4 (Lowest)** | Coalesce / overwrite latest |

### Eliminating Head-of-Line Blocking

Even over a single stream-oriented USB transport (e.g., ADB forward TCP socket or AOA bulk pipe):

1. **Chunk Interleaving:** Video access units are sliced into ≤ `16 KiB` wire chunks before entering the scheduler.
2. **Preemptive Priority Dequeue:** Before transmitting the next chunk, the mux checks `P0 (CONTROL) → P1 (AUDIO) → P2/P3 (Weighted Fair Video) → P4 (TELEMETRY)`.
3. **Worst-Case Audio Serialization Delay:** On USB 2.0 effective throughput of ~200 Mbps (25 MB/s), a `16 KiB` video chunk takes **~0.65 ms** to serialize — well below a 10 ms audio frame interval. Even on a heavily degraded 25 Mbps link, one `16 KiB` chunk adds only ~5.2 ms worst-case jitter (tunable down to `8 KiB` chunks if measured latency spikes).
4. **Independent Session Sub-Transport Option:** On USB tethering (IP-over-USB), Control can run on TCP while Audio/Video can run on separate TCP sockets (eliminating kernel-level socket buffer HoL) or framed UDP. All three sit behind the same `Transport` Rust trait.

---

## 3. Media Payload Headers

### 3.1 Video Chunk Sub-Header (`DISPLAY` / `CAMERA`, 24 bytes)

| Field | Type | Description |
| --- | --- | --- |
| `frame_id` | `u32` | Logical frame/access-unit ID |
| `pts_us` | `u64` | Monotonic capture timestamp in microseconds |
| `width` | `u16` | Encoded frame width (px) |
| `height` | `u16` | Encoded frame height (px) |
| `rotation_deg` | `u16` | `0`, `90`, `180`, or `270` (camera orientation metadata) |
| `frag_offset` | `u16` | Fragment index within AU |
| `frag_count` | `u16` | Total fragments in AU |

### 3.2 Audio Packet Sub-Header (`AUDIO`, 16 bytes)

| Field | Type | Description |
| --- | --- | --- |
| `pts_us` | `u64` | Monotonic capture timestamp in microseconds |
| `sample_rate` | `u32` | e.g., `48000` |
| `channels` | `u8` | `1` (mono) or `2` (stereo) |
| `codec` | `u8` | `0` = PCM s16le, `1` = Opus |
| `frame_samples` | `u16` | Samples per channel (e.g., `480` = 10 ms @ 48 kHz) |

---

## 4. Control Channel Messages (`Channel 0x00`)

| Msg Type | Name | Direction | Purpose |
| :---: | --- | --- | --- |
| `0x01` | `HELLO` | Both | Protocol version, device ID, nonce, public key fingerprint |
| `0x02` | `PAIR_REQUEST` / `PAIR_RESPONSE` | Both | Explicit user authorization handshake + key exchange |
| `0x03` | `SESSION_INIT` / `SESSION_ACK` | Both | Establish `session_id` (`u64`), heartbeat interval, max chunk size |
| `0x10` | `CAP_REQUEST` | Win → And | Request full runtime hardware capability report |
| `0x11` | `CAP_REPORT` | And → Win | JSON/CBOR report: RAM, cameras, FPS ranges, codecs, performance points, thermal API level |
| `0x20` | `SERVICE_START` | Either | Target service (`DISPLAY`/`CAMERA`/`MIC`), desired config |
| `0x21` | `SERVICE_STOP` | Either | Target service, reason (`USER`, `THERMAL`, `ERROR`) |
| `0x22` | `SERVICE_STATE` | Either | State transition (`STOPPED`/`STARTING`/`ACTIVE`/`RECONFIGURING`/`ERROR`), negotiated actual config |
| `0x23` | `SERVICE_RECONFIG` | Either | Dynamic quality update (resolution, FPS, bitrate, lens facing, orientation, gain) |
| `0x30` | `KEYFRAME_REQUEST` | Receiver → Sender | Request immediate IDR frame after packet drop or start |
| `0x31` | `BITRATE_HINT` | Receiver/Host → Sender | Adaptive bandwidth target bitrate in bps |
| `0x40` | `PING` / `PONG` | Both | RTT measurement & keepalive (2 s interval while connected; **off** if disconnected) |
| `0x50` | `THERMAL_STATUS` | And → Win | Android `PowerManager` thermal status enum, trend, active mitigation level |
| `0x51` | `BATTERY_STATUS` | And → Win | Level %, charging state, USB power source type if exposed |
| `0x60` | `ERROR` | Both | Structured error code, service ID, human-readable message, recoverable flag |
| `0x70` | `DISCONNECT` | Either | Graceful shutdown |

---

## 5. Error & Reconnection Semantics

- **Heartbeat timeout:** 3 missed `PONG` frames (6 seconds) triggers `RECOVERING` state (not immediate hard teardown).
- **Reconnect session resumption:** Within a configurable grace window (e.g., 15 seconds), re-authenticating resumes the previous `session_id` and restores whichever services the user had enabled.
- **Session ID validation:** Every control/media action validates the active `session_id` so stale packets from a dropped transport instance are ignored cleanly.
