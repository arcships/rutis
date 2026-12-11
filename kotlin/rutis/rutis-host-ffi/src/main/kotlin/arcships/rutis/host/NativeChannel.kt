package arcships.rutis.host

import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Owned native binary channel endpoint (`memory` or `shm-v1`) exposing
 * single-frame, zero-allocation `recvInto`, and batched `[u32_le len][bytes]...`
 * operations over `librutis_ffi`.
 */
class NativeChannel(
    private val backend: RutisBackend,
    val handle: Long,
) : AutoCloseable {
    private val channelClosed = AtomicBoolean(false)
    private val handleDropped = AtomicBoolean(false)

    fun send(frame: ByteArray) {
        backend.channelSend(handle, frame)
    }

    fun sendBatch(frames: List<ByteArray>): Int {
        if (frames.isEmpty()) return 0
        return sendBatchPacked(BatchCodec.pack(frames))
    }

    fun sendBatchPacked(packed: ByteArray): Int {
        if (packed.isEmpty()) return 0
        return backend.channelSendBatch(handle, packed)
    }

    /** Receive one frame, returning `null` on clean EOF. */
    fun recv(timeoutMs: Long = RutisFFI.TIMEOUT_INFINITE): ByteArray? =
        backend.channelRecv(handle, timeoutMs)

    /**
     * Zero-allocation receive directly into [buffer]. On [RecvIntoResult.TooSmall],
     * the frame remains unread in the channel so the caller can retry with
     * `ByteArray(result.needed)`.
     */
    fun recvInto(buffer: ByteArray, timeoutMs: Long = RutisFFI.TIMEOUT_INFINITE): RecvIntoResult =
        backend.channelRecvInto(handle, buffer, timeoutMs)

    /**
     * Receive into [initialBuffer], growing once to exact `needed` size on
     * [RecvIntoResult.TooSmall]. Returns `(buffer, length)` or `null` on clean EOF.
     */
    fun recvIntoGrowing(
        initialBuffer: ByteArray,
        timeoutMs: Long = RutisFFI.TIMEOUT_INFINITE,
    ): Pair<ByteArray, Int>? = when (val first = recvInto(initialBuffer, timeoutMs)) {
        is RecvIntoResult.Frame -> initialBuffer to first.length
        RecvIntoResult.Closed -> null
        is RecvIntoResult.TooSmall -> {
            val grown = ByteArray(first.needed)
            when (val second = recvInto(grown, timeoutMs)) {
                is RecvIntoResult.Frame -> grown to second.length
                RecvIntoResult.Closed -> null
                is RecvIntoResult.TooSmall -> throw RutisFFIException(
                    RutisOpsContract.ERR_BUFFER_TOO_SMALL,
                    "buffer_too_small",
                    "frame size grew beyond allocated ${grown.size} bytes (needed ${second.needed})",
                    retryable = true,
                )
            }
        }
    }

    /** Wait up to [timeoutMs] for at least one frame and drain ready frames in one FFI crossing. */
    fun recvBatch(
        timeoutMs: Long = RutisFFI.TIMEOUT_INFINITE,
        maxFrames: Int = DEFAULT_MAX_BATCH_FRAMES,
        maxBytes: Int = DEFAULT_MAX_BATCH_BYTES,
    ): List<ByteArray>? {
        val packed = backend.channelRecvBatch(handle, timeoutMs, maxFrames, maxBytes) ?: return null
        return BatchCodec.unpack(packed)
    }

    /** Non-blocking batch drain: returns `emptyList()` when open with zero frames, or `null` on EOF. */
    fun tryRecvBatch(
        maxFrames: Int = DEFAULT_MAX_BATCH_FRAMES,
        maxBytes: Int = DEFAULT_MAX_BATCH_BYTES,
    ): List<ByteArray>? {
        val packed = backend.channelTryRecvBatch(handle, maxFrames, maxBytes) ?: return null
        return BatchCodec.unpack(packed)
    }

    /** Close the channel endpoint with `"done"`, `"replaced"`, or `"rejected"` reason. */
    fun close(kind: String, reason: String? = null) {
        if (channelClosed.compareAndSet(false, true)) {
            val params = buildJsonObject {
                put("kind", kind)
                if (reason != null) put("reason", reason)
            }.toString()
            backend.call(handle, RutisOpsContract.OP_CHANNEL_CLOSE, params)
        }
    }

    override fun close() {
        try {
            if (channelClosed.compareAndSet(false, true)) {
                try {
                    backend.call(handle, RutisOpsContract.OP_CHANNEL_CLOSE, """{"kind":"done"}""")
                } catch (_: RutisFFIException) {
                }
            }
        } finally {
            if (handleDropped.compareAndSet(false, true)) {
                backend.drop(handle)
            }
        }
    }

    companion object {
        const val DEFAULT_MAX_BATCH_FRAMES: Int = 64
        const val DEFAULT_MAX_BATCH_BYTES: Int = 8 * 1024 * 1024

        fun memoryPair(backend: RutisBackend): Pair<NativeChannel, NativeChannel> {
            val raw = backend.call(RutisOpsContract.GLOBAL_HANDLE, RutisOpsContract.OP_CHANNEL_MEMORY_PAIR, "{}")
            return parsePair(backend, raw)
        }

        fun shmPair(backend: RutisBackend, ringCapacity: Int? = null): Pair<NativeChannel, NativeChannel> {
            val params = buildJsonObject {
                if (ringCapacity != null) put("ringCapacity", ringCapacity)
            }.toString()
            val raw = backend.call(RutisOpsContract.GLOBAL_HANDLE, RutisOpsContract.OP_CHANNEL_SHM_PAIR, params)
            return parsePair(backend, raw)
        }

        fun shmCreate(backend: RutisBackend, ringCapacity: Int? = null): ShmCreatedChannel {
            val params = buildJsonObject {
                if (ringCapacity != null) put("ringCapacity", ringCapacity)
            }.toString()
            val raw = backend.call(RutisOpsContract.GLOBAL_HANDLE, RutisOpsContract.OP_CHANNEL_SHM_CREATE, params)
            val obj = rutisJson.parseToJsonElement(raw).jsonObject
            val hostCh = NativeChannel(backend, parseHandleId(obj.getValue("hostChannel").jsonPrimitive.content))
            return ShmCreatedChannel(
                hostChannel = hostCh,
                shmFd = obj.getValue("shmFd").jsonPrimitive.content.toInt(),
                peerSendWakeFd = obj.getValue("peerSendWakeFd").jsonPrimitive.content.toInt(),
                peerRecvWakeFd = obj.getValue("peerRecvWakeFd").jsonPrimitive.content.toInt(),
            )
        }

        fun shmAttach(
            backend: RutisBackend,
            shmFd: Int,
            sendWakeFd: Int,
            recvWakeFd: Int,
        ): NativeChannel {
            val params = buildJsonObject {
                put("shmFd", shmFd)
                put("sendWakeFd", sendWakeFd)
                put("recvWakeFd", recvWakeFd)
            }.toString()
            val raw = backend.call(RutisOpsContract.GLOBAL_HANDLE, RutisOpsContract.OP_CHANNEL_SHM_ATTACH, params)
            val obj = rutisJson.parseToJsonElement(raw).jsonObject
            return NativeChannel(backend, parseHandleId(obj.getValue("channel").jsonPrimitive.content))
        }

        private fun parsePair(backend: RutisBackend, raw: String): Pair<NativeChannel, NativeChannel> {
            val obj = rutisJson.parseToJsonElement(raw).jsonObject
            val left = parseHandleId(obj.getValue("left").jsonPrimitive.content)
            val right = parseHandleId(obj.getValue("right").jsonPrimitive.content)
            return NativeChannel(backend, left) to NativeChannel(backend, right)
        }
    }
}
