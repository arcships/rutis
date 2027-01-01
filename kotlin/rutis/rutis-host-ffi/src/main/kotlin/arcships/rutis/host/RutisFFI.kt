package arcships.rutis.host

import com.sun.jna.Library
import com.sun.jna.Native
import com.sun.jna.Pointer
import com.sun.jna.Structure
import com.sun.jna.ptr.PointerByReference
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonElement
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicLong

/** C ABI `RutisBytes { uint8_t *ptr; size_t len; size_t cap; }`. */
open class RutisBytes : Structure {
    @JvmField var ptr: Pointer? = null
    @JvmField var len: SizeT = SizeT(0L)
    @JvmField var cap: SizeT = SizeT(0L)

    constructor() : super()
    constructor(p: Pointer) : super(p) {
        read()
    }

    override fun getFieldOrder(): List<String> = listOf("ptr", "len", "cap")

    fun toByteArray(): ByteArray {
        val size = len.toInt()
        val raw = ptr
        if (size <= 0 || raw == null) return ByteArray(0)
        return raw.getByteArray(0L, size)
    }

    fun toByValue(): ByValue = ByValue().also {
        it.ptr = this.ptr
        it.len = this.len
        it.cap = this.cap
    }

    class ByReference : RutisBytes(), Structure.ByReference
    class ByValue : RutisBytes(), Structure.ByValue
}

@Serializable
data class ErrorEnvelope(
    val code: Int,
    val kind: String,
    val message: String,
    val retryable: Boolean = false,
    val details: JsonElement? = null,
)

class RutisFFIException(
    val code: Int,
    val kind: String,
    message: String,
    val retryable: Boolean = false,
    val details: JsonElement? = null,
    val envelopeJson: String = "",
) : RuntimeException("[$code $kind] $message") {
    override val message: String get() = super.message ?: ""

    val errorName: String? get() = RutisOpsContract.ERROR_CODE_NAMES[code]

    companion object {
        fun fromEnvelopeJson(code: Int, fallbackMessage: String, json: String): RutisFFIException {
            if (json.isNotBlank()) {
                try {
                    val env = rutisJson.decodeFromString(ErrorEnvelope.serializer(), json)
                    return RutisFFIException(
                        code = env.code,
                        kind = env.kind,
                        message = env.message,
                        retryable = env.retryable,
                        details = env.details,
                        envelopeJson = json,
                    )
                } catch (_: Exception) {
                }
            }
            val kind = RutisOpsContract.ERROR_CODE_NAMES[code]?.lowercase() ?: "unknown_error"
            return RutisFFIException(
                code = code,
                kind = kind,
                message = fallbackMessage.ifEmpty { kind },
                retryable = false,
                details = null,
                envelopeJson = json,
            )
        }
    }
}

/** Packed `[u32_le len][bytes]...` frame codec shared by channel batch calls. */
object BatchCodec {
    fun pack(frames: List<ByteArray>): ByteArray {
        if (frames.isEmpty()) return ByteArray(0)
        var total = 0
        for (frame in frames) total += 4 + frame.size
        val buf = ByteBuffer.allocate(total).order(ByteOrder.LITTLE_ENDIAN)
        for (frame in frames) {
            buf.putInt(frame.size)
            buf.put(frame)
        }
        return buf.array()
    }

    fun pack(vararg frames: ByteArray): ByteArray = pack(frames.asList())

    fun unpack(packed: ByteArray): List<ByteArray> {
        if (packed.isEmpty()) return emptyList()
        val buf = ByteBuffer.wrap(packed).order(ByteOrder.LITTLE_ENDIAN)
        val out = ArrayList<ByteArray>()
        while (buf.hasRemaining()) {
            if (buf.remaining() < 4) {
                throw RutisFFIException(
                    RutisOpsContract.ERR_INVALID_PARAMS,
                    "invalid_params",
                    "truncated u32 frame header in packed batch",
                )
            }
            val rawLen = buf.int.toLong() and 0xFFFF_FFFFL
            if (rawLen > buf.remaining().toLong()) {
                throw RutisFFIException(
                    RutisOpsContract.ERR_INVALID_PARAMS,
                    "invalid_params",
                    "truncated frame payload in packed batch: expected $rawLen bytes, remaining ${buf.remaining()}",
                )
            }
            val frame = ByteArray(rawLen.toInt())
            buf.get(frame)
            out.add(frame)
        }
        return out
    }
}

/** Thread-safe Kotlin adapter over [RutisNativeLibrary] managing native memory and callbacks. */
class RutisFFI(val native: RutisNativeLibrary) : RutisBackend {
    private val nextStreamToken = AtomicLong(1L)
    private val streams = ConcurrentHashMap<Long, Pointer>()
    private val eventCallbacks = ConcurrentHashMap<Long, Pair<Long, RutisFastEventCallback>>()
    private val serviceCallbacks = ConcurrentHashMap<Pair<Long, String>, RutisFastServiceCallback>()

    override fun abiVersion(): Int = native.rutis_abi_version()

    override fun manifestJson(): String = takeOwnedString(native.rutis_manifest_json())

    override fun call(handle: Long, op: String, paramsJson: String): String {
        val errRef = PointerByReference()
        val raw = native.rutis_call(handle, op, paramsJson, errRef)
            ?: throw takeError(errRef, "rutis_call($op) failed")
        return takeOwnedString(raw)
    }

    override fun streamOpen(handle: Long, op: String, paramsJson: String): Long {
        val errRef = PointerByReference()
        val ptr = native.rutis_stream_open(handle, op, paramsJson, errRef)
            ?: throw takeError(errRef, "rutis_stream_open($op) failed")
        val token = nextStreamToken.getAndIncrement()
        streams[token] = ptr
        return token
    }

    override fun streamNext(stream: Long, timeoutMs: Long): String? {
        val ptr = streams[stream] ?: throw RutisFFIException(
            RutisOpsContract.ERR_INVALID_HANDLE,
            "invalid_handle",
            "stream $stream is closed or unknown",
        )
        val errRef = PointerByReference()
        val raw = native.rutis_stream_next(ptr, timeoutMs, errRef)
        if (raw == null) {
            if (errRef.value != null) throw takeError(errRef, "rutis_stream_next failed")
            return null
        }
        return takeOwnedString(raw)
    }

    override fun streamFree(stream: Long) {
        streams.remove(stream)?.let { native.rutis_stream_free(it) }
    }

    override fun stream(handle: Long, op: String, paramsJson: String, onFrame: (String) -> Unit) {
        val errRef = PointerByReference()
        val cb = RutisStreamCallback { frameJson, _ ->
            if (frameJson != null) onFrame(frameJson.getString(0L, "UTF-8"))
        }
        val rc = native.rutis_stream(handle, op, paramsJson, cb, null, errRef)
        if (rc != 0) throw takeError(errRef, "rutis_stream($op) failed with status $rc")
    }

    override fun channelSend(channel: Long, frame: ByteArray) {
        val errRef = PointerByReference()
        val rc = native.rutis_channel_send(channel, frame.takeIf { it.isNotEmpty() }, SizeT(frame.size.toLong()), errRef)
        if (rc != 0) throw takeError(errRef, "rutis_channel_send failed with status $rc")
    }

    override fun channelSendBatch(channel: Long, packed: ByteArray): Int {
        val outCount = SizeTByReference()
        val errRef = PointerByReference()
        val rc = native.rutis_channel_send_batch(
            channel,
            packed.takeIf { it.isNotEmpty() },
            SizeT(packed.size.toLong()),
            outCount,
            errRef,
        )
        if (rc != 0) throw takeError(errRef, "rutis_channel_send_batch failed with status $rc")
        return outCount.getValue().toInt()
    }

    override fun channelRecv(channel: Long, timeoutMs: Long): ByteArray? {
        val outFrame = RutisBytes.ByReference()
        val errRef = PointerByReference()
        return when (val rc = native.rutis_channel_recv(channel, timeoutMs, outFrame, errRef)) {
            0 -> takeOwnedBytes(outFrame)
            1 -> null
            else -> throw takeError(errRef, "rutis_channel_recv failed with status $rc")
        }
    }

    override fun channelRecvInto(channel: Long, buffer: ByteArray, timeoutMs: Long): RecvIntoResult {
        val outLen = SizeTByReference()
        val errRef = PointerByReference()
        val rc = native.rutis_channel_recv_into(
            channel, timeoutMs, buffer.takeIf { it.isNotEmpty() }, SizeT(buffer.size.toLong()), outLen, errRef,
        )
        return when {
            rc == 0 -> RecvIntoResult.Frame(outLen.getValue().toInt())
            rc == 1 -> RecvIntoResult.Closed
            consumeIfBufferTooSmall(errRef) -> RecvIntoResult.TooSmall(outLen.getValue().toInt())
            else -> throw takeError(errRef, "rutis_channel_recv_into failed with status $rc")
        }
    }

    override fun channelRecvBatch(channel: Long, timeoutMs: Long, maxFrames: Int, maxBytes: Int): ByteArray? {
        val outPacked = RutisBytes.ByReference()
        val errRef = PointerByReference()
        val rc = native.rutis_channel_recv_batch(
            channel, timeoutMs, SizeT(maxFrames.toLong()), SizeT(maxBytes.toLong()), outPacked, errRef,
        )
        return when (rc) {
            0 -> takeOwnedBytes(outPacked)
            1 -> null
            else -> throw takeError(errRef, "rutis_channel_recv_batch failed with status $rc")
        }
    }

    override fun channelTryRecvBatch(channel: Long, maxFrames: Int, maxBytes: Int): ByteArray? {
        val outPacked = RutisBytes.ByReference()
        val errRef = PointerByReference()
        val rc = native.rutis_channel_try_recv_batch(
            channel, SizeT(maxFrames.toLong()), SizeT(maxBytes.toLong()), outPacked, errRef,
        )
        return when (rc) {
            0 -> takeOwnedBytes(outPacked)
            1 -> null
            else -> throw takeError(errRef, "rutis_channel_try_recv_batch failed with status $rc")
        }
    }

    override fun fastOnSync(host: Long, event: String, listener: (ByteArray) -> ByteArray?): Long {
        val cb = RutisFastEventCallback { payloadPtr, payloadLen, _, outResult ->
            try {
                val result = listener(readPayload(payloadPtr, payloadLen))
                    ?: return@RutisFastEventCallback RutisOpsContract.FAST_NO_RESULT
                writeOutBytes(outResult, result)
                RutisOpsContract.FAST_OK
            } catch (_: Throwable) {
                -1
            }
        }
        val errRef = PointerByReference()
        val id = native.rutis_fast_on_sync(host, event, cb, null, errRef)
        if (id == 0L) throw takeError(errRef, "rutis_fast_on_sync($event) failed")
        eventCallbacks[id] = host to cb
        return id
    }

    override fun fastOff(host: Long, listenerId: Long) {
        val errRef = PointerByReference()
        val rc = native.rutis_fast_off(host, listenerId, errRef)
        if (rc != 0) throw takeError(errRef, "rutis_fast_off($listenerId) failed with status $rc")
        eventCallbacks.remove(listenerId)
    }

    override fun fastBailInto(host: Long, event: String, payload: ByteArray, outBuf: ByteArray): FastBailResult {
        val outLen = SizeTByReference()
        val errRef = PointerByReference()
        val rc = native.rutis_fast_bail_into(
            host, event, payload.takeIf { it.isNotEmpty() }, SizeT(payload.size.toLong()),
            outBuf.takeIf { it.isNotEmpty() }, SizeT(outBuf.size.toLong()), outLen, errRef,
        )
        return when {
            rc == 0 -> FastBailResult.Value(outLen.getValue().toInt())
            rc == 1 -> FastBailResult.NoResult
            consumeIfBufferTooSmall(errRef) -> FastBailResult.TooSmall(outLen.getValue().toInt())
            else -> throw takeError(errRef, "rutis_fast_bail_into($event) failed with status $rc")
        }
    }

    override fun fastEmit(host: Long, event: String, payload: ByteArray) {
        val errRef = PointerByReference()
        val rc = native.rutis_fast_emit(host, event, payload.takeIf { it.isNotEmpty() }, SizeT(payload.size.toLong()), errRef)
        if (rc != 0) throw takeError(errRef, "rutis_fast_emit($event) failed with status $rc")
    }

    override fun fastServiceRegister(host: Long, service: String, handler: (String, ByteArray) -> ByteArray) =
        fastServiceRegisterMethods(host, service, emptyList(), handler)

    override fun fastServiceRegisterMethods(host: Long, service: String, methods: List<String>, handler: (String, ByteArray) -> ByteArray) {
        val cb = RutisFastServiceCallback { methodPtr, methodLen, payloadPtr, payloadLen, _, outResult ->
            try {
                val method = String(readPayload(methodPtr, methodLen), Charsets.UTF_8)
                writeOutBytes(outResult, handler(method, readPayload(payloadPtr, payloadLen)))
                RutisOpsContract.FAST_OK
            } catch (_: Throwable) {
                -1
            }
        }
        val errRef = PointerByReference()
        val rc = if (methods.isEmpty()) native.rutis_fast_service_register(host, service, cb, null, errRef)
        else native.rutis_fast_service_register_methods(host, service, Json.encodeToString(methods), cb, null, errRef)
        if (rc != 0) throw takeError(errRef, "rutis_fast_service_register($service) failed with status $rc")
        serviceCallbacks[host to service] = cb
    }

    override fun fastServiceUnregister(host: Long, service: String) {
        val errRef = PointerByReference()
        val rc = native.rutis_fast_service_unregister(host, service, errRef)
        if (rc != 0) throw takeError(errRef, "rutis_fast_service_unregister($service) failed with status $rc")
        serviceCallbacks.remove(host to service)
    }

    override fun fastServiceCallInto(
        host: Long,
        service: String,
        method: String,
        payload: ByteArray,
        outBuf: ByteArray,
    ): FastCallIntoResult {
        val outLen = SizeTByReference()
        val errRef = PointerByReference()
        val rc = native.rutis_fast_service_call_into(
            host, service, method, payload.takeIf { it.isNotEmpty() }, SizeT(payload.size.toLong()),
            outBuf.takeIf { it.isNotEmpty() }, SizeT(outBuf.size.toLong()), outLen, errRef,
        )
        if (rc == 0) return FastCallIntoResult.Value(outLen.getValue().toInt())
        if (consumeIfBufferTooSmall(errRef)) return FastCallIntoResult.TooSmall(outLen.getValue().toInt())
        throw takeError(errRef, "rutis_fast_service_call_into($service.$method) failed with status $rc")
    }

    override fun abort(abortHandle: Long) = native.rutis_abort(abortHandle)

    override fun drop(handle: Long) {
        native.rutis_drop(handle)
        eventCallbacks.entries.removeIf { it.value.first == handle }
        serviceCallbacks.keys.removeIf { it.first == handle }
    }

    private fun readPayload(ptr: Pointer?, len: SizeT): ByteArray {
        val size = len.toInt()
        return if (size <= 0 || ptr == null) ByteArray(0) else ptr.getByteArray(0L, size)
    }

    private fun writeOutBytes(outResult: Pointer?, bytes: ByteArray) {
        if (outResult == null) return
        val slot = RutisBytes(outResult)
        native.rutis_bytes_alloc_into(SizeT(bytes.size.toLong()), slot)
        if (bytes.isNotEmpty() && slot.ptr != null) slot.ptr!!.write(0L, bytes, 0, bytes.size)
    }

    private fun takeOwnedString(ptr: Pointer?): String = if (ptr == null) "" else try {
        ptr.getString(0L, "UTF-8")
    } finally {
        native.rutis_free_string(ptr)
    }

    private fun takeOwnedBytes(bytes: RutisBytes): ByteArray = try {
        bytes.toByteArray()
    } finally {
        native.rutis_bytes_free_ptr(bytes)
    }

    private fun consumeIfBufferTooSmall(errRef: PointerByReference): Boolean {
        val ptr = errRef.value ?: return false
        if (native.rutis_error_code(ptr) != RutisOpsContract.ERR_BUFFER_TOO_SMALL) return false
        native.rutis_error_free(ptr)
        errRef.value = null
        return true
    }

    private fun takeError(errRef: PointerByReference, fallback: String): RutisFFIException {
        val ptr = errRef.value ?: return RutisFFIException(RutisOpsContract.ERR_INTERNAL_ERROR, "internal_error", fallback)
        return try {
            val code = native.rutis_error_code(ptr)
            val msg = native.rutis_error_message(ptr)?.getString(0L, "UTF-8") ?: fallback
            val json = native.rutis_error_json(ptr)?.getString(0L, "UTF-8") ?: ""
            RutisFFIException.fromEnvelopeJson(code, msg, json)
        } finally {
            native.rutis_error_free(ptr)
            errRef.value = null
        }
    }

    companion object {
        const val TIMEOUT_INFINITE: Long = -1L

        fun findLibraryPath(explicitPath: String? = null): String? {
            explicitPath?.takeIf { it.isNotBlank() }?.let { if (File(it).isFile) return File(it).canonicalPath }
            System.getenv("RUTIS_FFI_LIB")?.takeIf { it.isNotBlank() }?.let { if (File(it).isFile) return File(it).canonicalPath }
            val os = System.getProperty("os.name", "").lowercase()
            val libName = when {
                os.contains("mac") || os.contains("darwin") -> "librutis_ffi.dylib"
                os.contains("win") -> "rutis_ffi.dll"
                else -> "librutis_ffi.so"
            }
            val cargoTarget = System.getenv("CARGO_TARGET_DIR")?.takeIf { it.isNotBlank() }
            if (cargoTarget != null) {
                for (profile in listOf("release", "debug")) {
                    val candidate = File(cargoTarget, "$profile/$libName")
                    if (candidate.isFile) return candidate.canonicalPath
                }
            }
            val roots = ArrayList<File>()
            System.getProperty("rutis.repo")?.takeIf { it.isNotBlank() }?.let { roots.add(File(it)) }
            var cursor: File? = File(System.getProperty("user.dir", ".")).canonicalFile
            repeat(5) { if (cursor != null) { roots.add(cursor!!); cursor = cursor!!.parentFile } }
            for (root in roots) {
                for (profile in listOf("release", "debug")) {
                    val candidate = File(root, "target/$profile/$libName")
                    if (candidate.isFile) return candidate.canonicalPath
                }
            }
            return null
        }

        fun load(libraryPath: String? = null): RutisFFI {
            val resolved = findLibraryPath(libraryPath) ?: libraryPath ?: "rutis_ffi"
            val native = Native.load(resolved, RutisNativeLibrary::class.java, mapOf(Library.OPTION_STRING_ENCODING to "UTF-8"))
            val ffi = RutisFFI(native)
            val abi = ffi.abiVersion()
            if (abi != RutisOpsContract.ABI_VERSION) {
                throw RutisFFIException(
                    RutisOpsContract.ERR_INTERNAL_ERROR,
                    "abi_mismatch",
                    "librutis_ffi ABI version $abi does not match contract ${RutisOpsContract.ABI_VERSION}",
                )
            }
            return ffi
        }
    }
}
