package arcships.rutis.host

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.flow
import kotlinx.coroutines.flow.flowOn
import kotlinx.serialization.builtins.ListSerializer
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonObjectBuilder
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Embedded `rutis` Host controlling rows, services, diagnostics, streaming watch
 * events, binary channels, and in-process `EventBus` / `HostDispatch` fast paths.
 */
class RutisHost internal constructor(
    private val backend: RutisBackend,
    val handle: Long,
    val id: String,
    val localChannel: NativeChannel?,
    val listening: List<BoundListener>,
    val warnings: List<String>,
) : AutoCloseable {
    private val dropped = AtomicBoolean(false)
    private val shutDown = AtomicBoolean(false)

    fun waitReady(timeoutMs: Long? = null, abort: AbortHandle? = null): Boolean {
        val params = buildParams(abort) {
            if (timeoutMs != null) put("timeoutMs", timeoutMs)
        }
        val raw = backend.call(handle, RutisOpsContract.OP_HOST_WAIT_READY, params)
        return rutisJson.parseToJsonElement(raw).jsonObject.getValue("ready").jsonPrimitive.content.toBoolean()
    }

    fun reconcile(
        rows: List<JsonElement>? = null,
        layers: List<LayerPatch>? = null,
        editableLayer: String? = null,
        abort: AbortHandle? = null,
    ): ReconcileReport {
        val params = buildParams(abort) {
            if (rows != null) put("rows", JsonArray(rows))
            if (layers != null) put("layers", rutisJson.encodeToJsonElement(ListSerializer(LayerPatch.serializer()), layers))
            if (editableLayer != null) put("editableLayer", editableLayer)
        }
        val raw = backend.call(handle, RutisOpsContract.OP_HOST_RECONCILE, params)
        return rutisJson.decodeFromString(ReconcileReport.serializer(), raw)
    }

    fun edit(request: JsonObject, abort: AbortHandle? = null): HostEditResult {
        val params = withAbort(request, abort).toString()
        val raw = backend.call(handle, RutisOpsContract.OP_HOST_EDIT, params)
        return rutisJson.decodeFromString(HostEditResult.serializer(), raw)
    }

    fun editCreate(
        name: String,
        id: String? = null,
        config: JsonElement = JsonObject(emptyMap()),
        group: Boolean = false,
        instanced: Boolean = false,
        disabled: Boolean = false,
        inject: List<String> = emptyList(),
        isolate: Map<String, JsonElement> = emptyMap(),
        parent: String? = null,
        position: Int? = null,
        abort: AbortHandle? = null,
    ): HostEditResult = edit(
        buildJsonObject {
            put("action", "create")
            if (id != null) put("id", id)
            put("name", name)
            put("config", config)
            if (group) put("group", true)
            if (instanced) put("instanced", true)
            if (disabled) put("disabled", true)
            if (inject.isNotEmpty()) put("inject", JsonArray(inject.map(::JsonPrimitive)))
            if (isolate.isNotEmpty()) put("isolate", JsonObject(isolate))
            if (parent != null) put("parent", parent)
            if (position != null) put("position", position)
        },
        abort,
    )

    fun editUpdate(id: String, config: JsonElement, abort: AbortHandle? = null): HostEditResult = edit(
        buildJsonObject {
            put("action", "update")
            put("id", id)
            put("config", config)
        },
        abort,
    )

    fun editSetDisabled(id: String, disabled: Boolean, abort: AbortHandle? = null): HostEditResult = edit(
        buildJsonObject {
            put("action", "set_disabled")
            put("id", id)
            put("disabled", disabled)
        },
        abort,
    )

    fun editRemove(id: String, timeoutMs: Long? = null, abort: AbortHandle? = null): HostEditResult = edit(
        buildJsonObject {
            put("action", "remove")
            put("id", id)
            if (timeoutMs != null) put("timeout_ms", timeoutMs)
        },
        abort,
    )

    fun editReloadRow(id: String, timeoutMs: Long? = null, abort: AbortHandle? = null): HostEditResult = edit(
        buildJsonObject {
            put("action", "reload_row")
            put("id", id)
            if (timeoutMs != null) put("timeout_ms", timeoutMs)
        },
        abort,
    )

    fun reload(config: JsonObject, abort: AbortHandle? = null): HostReloadResult {
        val params = buildParams(abort) { put("config", config) }
        val raw = backend.call(handle, RutisOpsContract.OP_HOST_RELOAD, params)
        return rutisJson.decodeFromString(HostReloadResult.serializer(), raw)
    }

    fun status(): HostStatus {
        val raw = backend.call(handle, RutisOpsContract.OP_HOST_STATUS, "{}")
        return rutisJson.decodeFromString(HostStatus.serializer(), raw)
    }

    fun entries(id: String? = null): HostEntriesResponse {
        val params = buildJsonObject {
            if (id != null) put("id", id)
        }.toString()
        val raw = backend.call(handle, RutisOpsContract.OP_HOST_ENTRIES, params)
        return rutisJson.decodeFromString(HostEntriesResponse.serializer(), raw)
    }

    fun diagnostics(includeObservability: Boolean = false, includeSites: Boolean = false): HostDiagnostics {
        val params = buildJsonObject {
            if (includeObservability) put("includeObservability", true)
            if (includeSites) put("includeSites", true)
        }.toString()
        val raw = backend.call(handle, RutisOpsContract.OP_HOST_DIAGNOSTICS, params)
        return rutisJson.decodeFromString(HostDiagnostics.serializer(), raw)
    }

    fun check(rows: List<JsonElement>): CheckReport {
        val params = buildJsonObject { put("rows", JsonArray(rows)) }.toString()
        val raw = backend.call(handle, RutisOpsContract.OP_HOST_CHECK, params)
        return rutisJson.decodeFromString(CheckReport.serializer(), raw)
    }

    fun openChannel(transport: TransportKind = TransportKind.MEMORY, shmRingCapacity: Int? = null): NativeChannel {
        val params = buildJsonObject {
            put("transport", transport.name.lowercase())
            if (shmRingCapacity != null) put("shmRingCapacity", shmRingCapacity)
        }.toString()
        val raw = backend.call(handle, RutisOpsContract.OP_HOST_OPEN_CHANNEL, params)
        val chId = parseHandleId(rutisJson.parseToJsonElement(raw).jsonObject.getValue("channel").jsonPrimitive.content)
        return NativeChannel(backend, chId)
    }

    fun call(
        service: String,
        method: String,
        args: List<JsonElement> = emptyList(),
        abort: AbortHandle? = null,
    ): HostCallResult {
        val params = buildParams(abort) {
            put("service", service)
            put("method", method)
            if (args.isNotEmpty()) put("args", JsonArray(args))
        }
        val raw = backend.call(handle, RutisOpsContract.OP_HOST_CALL, params)
        return rutisJson.decodeFromString(HostCallResult.serializer(), raw)
    }

    fun watchIterator(
        options: HostWatchOptions = HostWatchOptions(),
        timeoutMs: Long = RutisFFI.TIMEOUT_INFINITE,
        abort: AbortHandle? = null,
    ): WatchStream {
        val ownedAbort = if (abort == null) backend.createAbort() else null
        val activeAbort = abort ?: ownedAbort
        val params = buildParams(activeAbort) {
            put("loader", options.loader)
            put("services", options.services)
            put("fibers", options.fibers)
            put("errors", options.errors)
        }
        val streamToken = try {
            backend.streamOpen(handle, RutisOpsContract.OP_HOST_WATCH, params)
        } catch (t: Throwable) {
            ownedAbort?.close()
            throw t
        }
        return WatchStream(backend, streamToken, timeoutMs, ownedAbort)
    }

    /** Stream live host watch events as a cancellable Kotlin [Flow]. */
    fun watch(
        options: HostWatchOptions = HostWatchOptions(),
        pollTimeoutMs: Long = 250L,
        abort: AbortHandle? = null,
    ): Flow<HostWatchEvent> = flow {
        val ownedAbort = if (abort == null) backend.createAbort() else null
        val activeAbort = abort ?: ownedAbort!!
        val cancelHook = currentCoroutineContext()[Job]?.invokeOnCompletion { activeAbort.cancel() }
        var stream: WatchStream? = null
        try {
            stream = watchIterator(options, pollTimeoutMs, activeAbort)
            while (true) {
                currentCoroutineContext().ensureActive()
                try {
                    if (!stream.hasNext()) break
                    emit(stream.next())
                } catch (e: RutisFFIException) {
                    if (e.code != RutisOpsContract.ERR_RECV_TIMEOUT) throw e
                }
            }
        } finally {
            cancelHook?.dispose()
            stream?.close()
            ownedAbort?.close()
        }
    }.flowOn(Dispatchers.IO)

    fun shutdown(
        deadlineMs: Long? = null,
        killProcesses: Boolean = false,
        abort: AbortHandle? = null,
    ): HostShutdownResult {
        val params = buildParams(abort) {
            if (deadlineMs != null) put("deadlineMs", deadlineMs)
            if (killProcesses) put("killProcesses", true)
        }
        val raw = backend.call(handle, RutisOpsContract.OP_HOST_SHUTDOWN, params)
        val result = rutisJson.decodeFromString(HostShutdownResult.serializer(), raw)
        if (result.clean || killProcesses) {
            shutDown.set(true)
        }
        return result
    }

    fun onSync(event: String, listener: (ByteArray) -> ByteArray?): Long =
        backend.fastOnSync(handle, event, listener)

    fun off(listenerId: Long) = backend.fastOff(handle, listenerId)

    fun bailInto(event: String, payload: ByteArray, outBuf: ByteArray): FastBailResult =
        backend.fastBailInto(handle, event, payload, outBuf)

    fun bail(event: String, payload: ByteArray, initialCapacity: Int = 4096): ByteArray? {
        val firstBuf = ByteArray(initialCapacity.coerceAtLeast(1))
        return when (val first = bailInto(event, payload, firstBuf)) {
            is FastBailResult.Value -> firstBuf.copyOf(first.length)
            FastBailResult.NoResult -> null
            is FastBailResult.TooSmall -> {
                val exact = ByteArray(first.needed)
                when (val second = bailInto(event, payload, exact)) {
                    is FastBailResult.Value -> exact.copyOf(second.length)
                    FastBailResult.NoResult -> null
                    is FastBailResult.TooSmall -> throw RutisFFIException(
                        RutisOpsContract.ERR_BUFFER_TOO_SMALL,
                        "buffer_too_small",
                        "bail response grew beyond allocated ${exact.size} bytes (needed ${second.needed})",
                        retryable = true,
                    )
                }
            }
        }
    }

    fun emit(event: String, payload: ByteArray) = backend.fastEmit(handle, event, payload)

    fun registerService(service: String, handler: (method: String, payload: ByteArray) -> ByteArray) =
        backend.fastServiceRegister(handle, service, handler)

    fun registerService(service: String, methods: List<String>, handler: (method: String, payload: ByteArray) -> ByteArray) =
        backend.fastServiceRegisterMethods(handle, service, methods, handler)

    fun unregisterService(service: String) = backend.fastServiceUnregister(handle, service)

    fun callServiceInto(
        service: String,
        method: String,
        payload: ByteArray,
        outBuf: ByteArray,
    ): FastCallIntoResult = backend.fastServiceCallInto(handle, service, method, payload, outBuf)

    fun callService(
        service: String,
        method: String,
        payload: ByteArray,
        initialCapacity: Int = 4096,
    ): ByteArray {
        val firstBuf = ByteArray(initialCapacity.coerceAtLeast(1))
        return when (val first = callServiceInto(service, method, payload, firstBuf)) {
            is FastCallIntoResult.Value -> firstBuf.copyOf(first.length)
            is FastCallIntoResult.TooSmall -> {
                val exact = ByteArray(first.needed)
                when (val second = callServiceInto(service, method, payload, exact)) {
                    is FastCallIntoResult.Value -> exact.copyOf(second.length)
                    is FastCallIntoResult.TooSmall -> throw RutisFFIException(
                        RutisOpsContract.ERR_BUFFER_TOO_SMALL,
                        "buffer_too_small",
                        "service response grew beyond allocated ${exact.size} bytes (needed ${second.needed})",
                        retryable = true,
                    )
                }
            }
        }
    }

    fun drop() = close()

    override fun close() {
        try {
            localChannel?.close()
        } finally {
            if (dropped.compareAndSet(false, true)) {
                if (shutDown.compareAndSet(false, true)) {
                    try {
                        backend.call(
                            handle,
                            RutisOpsContract.OP_HOST_SHUTDOWN,
                            """{"deadlineMs":5000,"killProcesses":true}""",
                        )
                    } catch (_: RutisFFIException) {
                    }
                }
                backend.drop(handle)
            }
        }
    }

    companion object {
        fun start(
            backend: RutisBackend,
            options: HostStartOptions = HostStartOptions(),
            abort: AbortHandle? = null,
        ): RutisHost {
            val params = buildParams(abort) {
                if (options.config != null) put("config", options.config)
                if (options.configPath != null) put("configPath", options.configPath)
                if (options.localRuntime != null) {
                    put("localRuntime", rutisJson.encodeToJsonElement(LocalRuntimeSpec.serializer(), options.localRuntime))
                }
                if (options.transport != TransportKind.MEMORY) {
                    put("transport", options.transport.name.lowercase())
                }
                if (options.shmRingCapacity != null) put("shmRingCapacity", options.shmRingCapacity)
                if (options.persistEdits) put("persistEdits", true)
            }
            val raw = backend.call(RutisOpsContract.GLOBAL_HANDLE, RutisOpsContract.OP_HOST_START, params)
            val obj = rutisJson.parseToJsonElement(raw).jsonObject
            val hostHandle = parseHandleId(obj.getValue("host").jsonPrimitive.content)
            val localCh = obj["localChannel"]?.takeIf { it !is JsonNull }?.jsonPrimitive?.content?.let {
                NativeChannel(backend, parseHandleId(it))
            }
            val listening = obj["listening"]?.jsonArray?.map {
                rutisJson.decodeFromJsonElement(BoundListener.serializer(), it)
            } ?: emptyList()
            val warnings = obj["warnings"]?.jsonArray?.map { it.jsonPrimitive.content } ?: emptyList()
            return RutisHost(backend, hostHandle, obj.getValue("id").jsonPrimitive.content, localCh, listening, warnings)
        }
    }
}

private inline fun buildParams(abort: AbortHandle?, block: JsonObjectBuilder.() -> Unit): String = buildJsonObject {
    block()
    if (abort != null) put("__abort", formatHandleId(abort.handle))
}.toString()

private fun withAbort(obj: JsonObject, abort: AbortHandle?): JsonObject {
    if (abort == null) return obj
    return buildJsonObject {
        for ((k, v) in obj) put(k, v)
        put("__abort", formatHandleId(abort.handle))
    }
}
