package arcships.rutis.host

import kotlinx.serialization.json.JsonNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import java.util.concurrent.atomic.AtomicBoolean

/** Pull-mode iterator over `host.watch` stream frames. */
class WatchStream internal constructor(
    private val backend: RutisBackend,
    private val streamToken: Long,
    private val timeoutMs: Long,
    private val ownedAbort: AbortHandle?,
) : Iterator<HostWatchEvent>, AutoCloseable {
    private val closed = AtomicBoolean(false)
    private var ended = false
    private var nextEvent: HostWatchEvent? = null

    override fun hasNext(): Boolean {
        if (nextEvent != null) return true
        if (ended || closed.get()) return false
        while (!ended && !closed.get()) {
            val raw = backend.streamNext(streamToken, timeoutMs)
            if (raw == null) {
                ended = true
                return false
            }
            val parsed = parseWatchFrame(raw)
            if (parsed == null) {
                ended = true
                return false
            }
            nextEvent = parsed
            return true
        }
        return false
    }

    override fun next(): HostWatchEvent {
        if (!hasNext()) throw NoSuchElementException("watch stream ended")
        val ev = nextEvent!!
        nextEvent = null
        return ev
    }

    override fun close() {
        if (closed.compareAndSet(false, true)) {
            ended = true
            ownedAbort?.cancel()
            try {
                backend.streamFree(streamToken)
            } finally {
                ownedAbort?.close()
            }
        }
    }
}

internal fun parseWatchFrame(raw: String): HostWatchEvent? {
    val frame = rutisJson.parseToJsonElement(raw).jsonObject
    val type = frame.getValue("type").jsonPrimitive.content
    val seq = frame.getValue("seq").jsonPrimitive.content.toLong()
    if (type == "end") {
        val outcome = frame.getValue("outcome").jsonPrimitive.content
        if (outcome == "errored") {
            val errObj = frame["error"]?.takeIf { it !is JsonNull }?.jsonObject
            val code = errObj?.get("code")?.jsonPrimitive?.content?.toInt() ?: RutisOpsContract.ERR_INTERNAL_ERROR
            val message = errObj?.get("message")?.jsonPrimitive?.content ?: "watch stream failed"
            throw RutisFFIException.fromEnvelopeJson(code, message, errObj?.toString() ?: "")
        }
        return null
    }
    val data = frame.getValue("data").jsonObject
    return when (val kind = data.getValue("kind").jsonPrimitive.content) {
        "loader_changed" -> HostWatchEvent.LoaderChanged(seq, data["detail"] ?: JsonNull)
        "service_changed" -> HostWatchEvent.ServiceChanged(
            seq = seq,
            key = data.getValue("key").jsonPrimitive.content,
            change = data.getValue("change").jsonPrimitive.content,
        )
        "fiber_status" -> HostWatchEvent.FiberStatus(
            seq = seq,
            pluginId = data.getValue("plugin_id").jsonPrimitive.content.toLong(),
            from = data.getValue("from").jsonPrimitive.content,
            to = data.getValue("to").jsonPrimitive.content,
        )
        "kernel_error" -> HostWatchEvent.KernelError(seq, data.getValue("message").jsonPrimitive.content)
        else -> HostWatchEvent.Unknown(seq, kind, data)
    }
}
