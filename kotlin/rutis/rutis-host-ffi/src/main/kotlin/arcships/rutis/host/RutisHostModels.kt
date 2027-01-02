package arcships.rutis.host

import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import java.util.concurrent.atomic.AtomicBoolean

internal val rutisJson: Json = Json {
    ignoreUnknownKeys = true
    explicitNulls = false
    encodeDefaults = false
}

internal fun formatHandleId(handle: Long): String = handle.toULong().toString()

internal fun parseHandleId(raw: String): Long = raw.toULong().toLong()

sealed interface RecvIntoResult {
    data class Frame(val length: Int) : RecvIntoResult
    data object Closed : RecvIntoResult
    data class TooSmall(val needed: Int) : RecvIntoResult
}

sealed interface FastBailResult {
    data class Value(val length: Int) : FastBailResult
    data object NoResult : FastBailResult
    data class TooSmall(val needed: Int) : FastBailResult
}

sealed interface FastCallIntoResult {
    data class Value(val length: Int) : FastCallIntoResult
    data class TooSmall(val needed: Int) : FastCallIntoResult
}

/**
 * Low-level backend contract implemented by [RutisFFI] over `librutis_ffi` and
 * by in-memory test doubles.
 */
interface RutisBackend {
    fun abiVersion(): Int
    fun manifestJson(): String
    fun call(handle: Long, op: String, paramsJson: String = "{}"): String
    fun streamOpen(handle: Long, op: String, paramsJson: String = "{}"): Long
    fun streamNext(stream: Long, timeoutMs: Long = RutisFFI.TIMEOUT_INFINITE): String?
    fun streamFree(stream: Long)
    fun stream(handle: Long, op: String, paramsJson: String = "{}", onFrame: (String) -> Unit)

    fun channelSend(channel: Long, frame: ByteArray)
    fun channelSendBatch(channel: Long, packed: ByteArray): Int
    fun channelRecv(channel: Long, timeoutMs: Long = RutisFFI.TIMEOUT_INFINITE): ByteArray?
    fun channelRecvInto(channel: Long, buffer: ByteArray, timeoutMs: Long = RutisFFI.TIMEOUT_INFINITE): RecvIntoResult
    fun channelRecvBatch(
        channel: Long,
        timeoutMs: Long = RutisFFI.TIMEOUT_INFINITE,
        maxFrames: Int = NativeChannel.DEFAULT_MAX_BATCH_FRAMES,
        maxBytes: Int = NativeChannel.DEFAULT_MAX_BATCH_BYTES,
    ): ByteArray?
    fun channelTryRecvBatch(
        channel: Long,
        maxFrames: Int = NativeChannel.DEFAULT_MAX_BATCH_FRAMES,
        maxBytes: Int = NativeChannel.DEFAULT_MAX_BATCH_BYTES,
    ): ByteArray?

    fun fastOnSync(host: Long, event: String, listener: (ByteArray) -> ByteArray?): Long
    fun fastOff(host: Long, listenerId: Long)
    fun fastBailInto(host: Long, event: String, payload: ByteArray, outBuf: ByteArray): FastBailResult
    fun fastEmit(host: Long, event: String, payload: ByteArray)
    fun fastServiceRegister(host: Long, service: String, handler: (method: String, payload: ByteArray) -> ByteArray)
    fun fastServiceRegisterMethods(host: Long, service: String, methods: List<String>, handler: (String, ByteArray) -> ByteArray) {
        require(methods.isEmpty()) { "this binding cannot publish explicit service methods" }
        fastServiceRegister(host, service, handler)
    }
    fun fastServiceUnregister(host: Long, service: String)
    fun fastServiceCallInto(
        host: Long,
        service: String,
        method: String,
        payload: ByteArray,
        outBuf: ByteArray,
    ): FastCallIntoResult

    fun abort(abortHandle: Long)
    fun drop(handle: Long)

    fun ping(): PingResponse {
        val raw = call(RutisOpsContract.GLOBAL_HANDLE, RutisOpsContract.OP_SYSTEM_PING, "{}")
        return rutisJson.decodeFromString(PingResponse.serializer(), raw)
    }

    fun createAbort(): AbortHandle {
        val raw = call(RutisOpsContract.GLOBAL_HANDLE, RutisOpsContract.OP_ABORT_CREATE, "{}")
        val obj = rutisJson.parseToJsonElement(raw).jsonObject
        val id = parseHandleId(obj.getValue("abort").jsonPrimitive.content)
        return AbortHandle(this, id)
    }
}

/** Cancellation handle created via `abort.create` and triggered via `rutis_abort`. */
class AbortHandle(
    private val backend: RutisBackend,
    val handle: Long,
) : AutoCloseable {
    private val dropped = AtomicBoolean(false)

    fun cancel() {
        backend.abort(handle)
    }

    override fun close() {
        if (dropped.compareAndSet(false, true)) {
            backend.drop(handle)
        }
    }
}

@Serializable
data class PingResponse(
    val abiVersion: Int,
    val opsVersion: String,
    val manifestDigest: String,
)

@Serializable
enum class TransportKind {
    @SerialName("memory")
    MEMORY,

    @SerialName("shm")
    SHM,
}

@Serializable
data class LocalRuntimeSpec(
    val name: String,
    val anchor: String? = null,
    val npmDefault: Boolean = false,
)

data class HostStartOptions(
    val config: JsonObject? = null,
    val configPath: String? = null,
    val localRuntime: LocalRuntimeSpec? = null,
    val transport: TransportKind = TransportKind.MEMORY,
    val shmRingCapacity: Int? = null,
    val persistEdits: Boolean = false,
)

@Serializable
data class BoundListener(
    val name: String,
    val address: String,
)

@Serializable
data class LayerPatch(
    val name: String,
    val patches: List<JsonElement>,
)

@Serializable
data class FailureInfo(
    val id: String,
    val error: String,
)

@Serializable
data class ReconcileReport(
    val warnings: List<String> = emptyList(),
    val issues: List<String> = emptyList(),
    val newFailures: List<FailureInfo> = emptyList(),
    val failures: List<FailureInfo> = emptyList(),
)

@Serializable
data class HostEditResult(
    val id: String? = null,
    val report: ReconcileReport? = null,
)

@Serializable
data class HostReloadResult(
    val rows: Int,
    val stopped: List<String> = emptyList(),
    val warnings: List<String> = emptyList(),
)

@Serializable
data class StatusRow(
    val id: String,
    val instance: String? = null,
    val state: String,
    val reason: String? = null,
)

@Serializable
data class StatusService(
    val name: String,
    val provider: String? = null,
)

@Serializable
data class StatusRuntime(
    val name: String,
    val state: String,
    val reason: String? = null,
    val pid: Int? = null,
)

@Serializable
data class StatusCall(
    val from: String? = null,
    val to: String? = null,
    val service: String,
    val method: String,
    val elapsedMs: Long,
)

@Serializable
data class HostStatus(
    val text: String,
    val rows: List<StatusRow> = emptyList(),
    val services: List<StatusService> = emptyList(),
    val runtimes: List<StatusRuntime> = emptyList(),
    val calls: List<StatusCall> = emptyList(),
)

@Serializable
data class HostEntry(
    val id: String,
    val parent: String? = null,
    val status: String,
    val error: String? = null,
    val rejected: String? = null,
    val options: JsonElement = JsonNull,
    val schema: JsonElement? = null,
    val meta: JsonElement = JsonNull,
)

@Serializable
data class HostEntriesResponse(
    val entries: List<HostEntry> = emptyList(),
)

@Serializable
data class ObservabilitySummary(
    val mode: String,
    val metricsCount: Int,
    val samplesCount: Int,
    val sitesCount: Int,
)

@Serializable
data class HostDiagnostics(
    val shuttingDown: Boolean,
    val text: String,
    val pluginCount: Int,
    val bindingCount: Int,
    val backlogCount: Int,
    val rowDependencies: Map<String, List<String>> = emptyMap(),
    val observability: ObservabilitySummary? = null,
)

@Serializable
data class RowCheck(
    val id: String,
    val name: String,
    val status: String,
    val error: String? = null,
    val warnings: List<String> = emptyList(),
)

@Serializable
data class CheckReport(
    val ok: Boolean,
    val rows: List<RowCheck> = emptyList(),
    val issues: List<String> = emptyList(),
)

@Serializable
data class HostCallResult(
    val result: JsonElement,
)

@Serializable
data class HostShutdownResult(
    val clean: Boolean,
    val unfinished: String? = null,
    val stillRunning: List<String> = emptyList(),
    val waiting: Int = 0,
)

data class HostWatchOptions(
    val loader: Boolean = true,
    val services: Boolean = false,
    val fibers: Boolean = false,
    val errors: Boolean = true,
)

sealed interface HostWatchEvent {
    val seq: Long

    data class LoaderChanged(override val seq: Long, val detail: JsonElement) : HostWatchEvent
    data class ServiceChanged(override val seq: Long, val key: String, val change: String) : HostWatchEvent
    data class FiberStatus(
        override val seq: Long,
        val pluginId: Long,
        val from: String,
        val to: String,
    ) : HostWatchEvent
    data class KernelError(override val seq: Long, val message: String) : HostWatchEvent
    data class Unknown(override val seq: Long, val kind: String, val raw: JsonObject) : HostWatchEvent
}

data class ShmCreatedChannel(
    val hostChannel: NativeChannel,
    val shmFd: Int,
    val peerSendWakeFd: Int,
    val peerRecvWakeFd: Int,
)
