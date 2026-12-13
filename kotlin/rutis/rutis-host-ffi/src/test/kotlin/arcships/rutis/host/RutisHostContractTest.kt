package arcships.rutis.host

import kotlinx.coroutines.flow.toList
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import org.junit.jupiter.api.Assumptions.assumeTrue
import org.junit.jupiter.api.Test
import java.io.File
import java.util.ArrayDeque
import java.util.concurrent.atomic.AtomicLong
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue

class RutisHostContractTest {
    private val json = Json { ignoreUnknownKeys = true }

    @Test
    fun batchCodecRoundTripsWireLayoutAndRejectsTruncation() {
        assertEquals(0, BatchCodec.pack(emptyList()).size)
        assertEquals(emptyList(), BatchCodec.unpack(ByteArray(0)))

        val f1 = "f1".encodeToByteArray()
        val f2 = ByteArray(0)
        val f3 = byteArrayOf(0x00, 0x7f, -0x80, -0x01)
        val packed = BatchCodec.pack(listOf(f1, f2, f3))

        // Exact [u32_le len][bytes]... framing check for first frame ("f1").
        assertEquals(2, packed[0].toInt() and 0xff)
        assertEquals(0, packed[1].toInt() and 0xff)
        assertEquals(0, packed[2].toInt() and 0xff)
        assertEquals(0, packed[3].toInt() and 0xff)
        assertEquals('f'.code.toByte(), packed[4])
        assertEquals('1'.code.toByte(), packed[5])

        val unpacked = BatchCodec.unpack(packed)
        assertEquals(3, unpacked.size)
        assertContentEquals(f1, unpacked[0])
        assertContentEquals(f2, unpacked[1])
        assertContentEquals(f3, unpacked[2])

        val headerErr = assertFailsWith<RutisFFIException> {
            BatchCodec.unpack(byteArrayOf(1, 0, 0))
        }
        assertEquals(RutisOpsContract.ERR_INVALID_PARAMS, headerErr.code)

        val payloadErr = assertFailsWith<RutisFFIException> {
            BatchCodec.unpack(byteArrayOf(5, 0, 0, 0, 1, 2))
        }
        assertEquals(RutisOpsContract.ERR_INVALID_PARAMS, payloadErr.code)
    }

    @Test
    fun contractConstantsMatchManifestAndNativeLibrarySymbols() {
        assertEquals(1, RutisOpsContract.ABI_VERSION)
        assertEquals("1.0.0", RutisOpsContract.OPS_VERSION)
        assertEquals(64, RutisOpsContract.MANIFEST_DIGEST.length)
        assertTrue(RutisOpsContract.MANIFEST_DIGEST.all { it in '0'..'9' || it in 'a'..'f' })
        assertEquals(22, RutisOpsContract.ALL_OPS.size)
        assertEquals(25, RutisOpsContract.ERROR_CODE_NAMES.size)
        assertEquals(33, RutisOpsContract.C_ABI_SYMBOLS.size)

        val jnaMethods = RutisNativeLibrary::class.java.declaredMethods
            .filterNot { it.isSynthetic }
            .map { it.name }
            .toSet()
        assertEquals(RutisOpsContract.C_ABI_SYMBOLS.toSet(), jnaMethods)

        val repoRoot = System.getProperty("rutis.repo")
        if (!repoRoot.isNullOrBlank()) {
            val manifestFile = File(repoRoot, "crates/rutis-ops/manifest.json")
            if (manifestFile.isFile) {
                val manifestObj = json.parseToJsonElement(manifestFile.readText()).jsonObject
                assertEquals(RutisOpsContract.ABI_VERSION, manifestObj["abi_version"]!!.jsonPrimitive.content.toInt())
                assertEquals(RutisOpsContract.OPS_VERSION, manifestObj["ops_version"]!!.jsonPrimitive.content)
                assertEquals(RutisOpsContract.MANIFEST_DIGEST, manifestObj["digest"]!!.jsonPrimitive.content)
                val ops = manifestObj["ops"]!!.jsonArray.map { it.jsonObject["name"]!!.jsonPrimitive.content }
                assertEquals(ops, RutisOpsContract.ALL_OPS)
            }
        }
    }

    @Test
    fun errorEnvelopeMapsStructuredFieldsAndFallback() {
        val envelopeJson =
            """{"code":3006,"kind":"buffer_too_small","message":"capacity 4 < 20","retryable":true,"details":{"needed":20,"capacity":4}}"""
        val err = RutisFFIException.fromEnvelopeJson(3006, "fallback", envelopeJson)
        assertEquals(RutisOpsContract.ERR_BUFFER_TOO_SMALL, err.code)
        assertEquals("buffer_too_small", err.kind)
        assertEquals("BUFFER_TOO_SMALL", err.errorName)
        assertTrue(err.retryable)
        assertEquals(20, err.details?.jsonObject?.get("needed")?.jsonPrimitive?.content?.toInt())

        val fallback = RutisFFIException.fromEnvelopeJson(RutisOpsContract.ERR_HOST_CLOSED, "host closed", "not-json")
        assertEquals(RutisOpsContract.ERR_HOST_CLOSED, fallback.code)
        assertEquals("HOST_CLOSED", fallback.errorName)
        assertTrue(fallback.message.contains("host closed"))
    }

    @Test
    fun nativeChannelSupportsSendBatchRecvIntoAndClose() {
        val backend = FakeRutisBackend()
        val (left, right) = NativeChannel.memoryPair(backend)
        left.use { a ->
            right.use { b ->
                assertEquals(emptyList(), b.tryRecvBatch())

                val payload = "hello-kotlin-channel".encodeToByteArray()
                a.send(payload)

                val tiny = ByteArray(4)
                val tooSmall = b.recvInto(tiny, timeoutMs = 100)
                assertEquals(RecvIntoResult.TooSmall(payload.size), tooSmall)

                val exact = ByteArray(payload.size)
                val received = b.recvInto(exact, timeoutMs = 100)
                assertEquals(RecvIntoResult.Frame(payload.size), received)
                assertContentEquals(payload, exact)

                val sent = a.sendBatch(listOf("b1".encodeToByteArray(), "b2".encodeToByteArray()))
                assertEquals(2, sent)
                val batch = b.recvBatch(timeoutMs = 100)
                assertNotNull(batch)
                assertEquals(listOf("b1", "b2"), batch.map { it.decodeToString() })

                a.close(kind = "done")
                assertNull(b.recv(timeoutMs = 100))
                assertNull(b.tryRecvBatch())
            }
        }
        assertTrue(backend.droppedHandles.contains(left.handle))
        assertTrue(backend.droppedHandles.contains(right.handle))
    }

    @Test
    fun embeddedHostLifecycleWatchAndFastPathsFollowContract() = runBlocking {
        val backend = FakeRutisBackend()
        val ping = backend.ping()
        assertEquals(RutisOpsContract.ABI_VERSION, ping.abiVersion)
        assertEquals(RutisOpsContract.MANIFEST_DIGEST, ping.manifestDigest)

        val host = RutisHost.start(
            backend,
            HostStartOptions(
                config = buildJsonObject { put("id", "kt-host") },
                localRuntime = LocalRuntimeSpec(name = "kotlin", anchor = "/tmp/app"),
            ),
        )
        host.use { h ->
            assertEquals("kt-host", h.id)
            assertNotNull(h.localChannel)
            assertTrue(h.waitReady(timeoutMs = 500))

            val reconcile = h.reconcile(rows = emptyList())
            assertEquals(emptyList(), reconcile.failures)

            val edited = h.editCreate(name = "demo/plugin", id = "demo")
            assertEquals("demo", edited.id)

            val reloaded = h.reload(buildJsonObject { put("id", "kt-host") })
            assertEquals(1, reloaded.rows)

            assertEquals("ok", h.status().text)
            assertEquals(1, h.entries().entries.size)
            assertEquals(false, h.diagnostics(includeObservability = true).shuttingDown)
            assertTrue(h.check(rows = emptyList()).ok)

            h.openChannel().use { ch -> assertTrue(ch.handle > 0L) }

            val listenerId = h.onSync("auth/check") { input -> ("ok:" + input.decodeToString()).encodeToByteArray() }
            assertEquals("ok:tok", h.bail("auth/check", "tok".encodeToByteArray(), initialCapacity = 2)?.decodeToString())
            h.emit("audit/log", "ev".encodeToByteArray())
            assertEquals(1, backend.emittedEvents.size)
            h.off(listenerId)
            assertNull(h.bail("auth/check", "tok".encodeToByteArray()))

            h.registerService("kv") { method, input -> "$method:${input.decodeToString()}".encodeToByteArray() }
            assertEquals("echo:hi", h.callService("kv", "echo", "hi".encodeToByteArray(), initialCapacity = 2).decodeToString())
            val rpc = h.call("kv", "echo", listOf(JsonPrimitive("hi")))
            assertEquals("\"echo:hi\"", rpc.result.toString())
            h.unregisterService("kv")

            val events = h.watch(HostWatchOptions(loader = true, services = true)).toList()
            assertEquals(2, events.size)
            assertTrue(events[0] is HostWatchEvent.LoaderChanged)
            assertTrue(events[1] is HostWatchEvent.ServiceChanged)

            backend.createAbort().use { abort ->
                h.watchIterator(HostWatchOptions(loader = true), timeoutMs = 100, abort = abort).use { iter ->
                    assertTrue(iter.hasNext())
                    assertEquals(0L, iter.next().seq)
                    abort.cancel()
                }
            }
            assertTrue(backend.abortedHandles.isNotEmpty())

            val shutdown = h.shutdown(deadlineMs = 1000)
            assertTrue(shutdown.clean)
        }
        assertTrue(backend.droppedHandles.contains(host.handle))
        assertEquals(1, backend.shutdownCalls.size)
    }

    @Test
    fun closeWithoutShutdownCallsHostShutdownBeforeDrop() {
        val backend = FakeRutisBackend()
        val host = RutisHost.start(
            backend,
            HostStartOptions(config = buildJsonObject { put("id", "kt-close-no-shutdown") }),
        )
        // Close without invoking host.shutdown(): close() must shut down with killProcesses=true first.
        host.close()
        assertEquals(1, backend.shutdownCalls.size)
        assertEquals(host.handle, backend.shutdownCalls[0].first)
        assertTrue(backend.shutdownCalls[0].second.contains(""""killProcesses":true"""))
        assertTrue(backend.droppedHandles.contains(host.handle))

        // Idempotent second close/drop does not repeat shutdown.
        host.drop()
        assertEquals(1, backend.shutdownCalls.size)
    }

    @Test
    fun liveNativeLibrarySmokeWhenPresent() {
        val libPath = RutisFFI.findLibraryPath()
        assumeTrue(libPath != null, "librutis_ffi not present; skipping live native smoke test")
        val ffi = RutisFFI.load(libPath)
        assertEquals(RutisOpsContract.ABI_VERSION, ffi.abiVersion())
        val ping = ffi.ping()
        assertEquals(RutisOpsContract.MANIFEST_DIGEST, ping.manifestDigest)

        val (left, right) = NativeChannel.memoryPair(ffi)
        left.use { a ->
            right.use { b ->
                a.send("live-frame".encodeToByteArray())
                val got = b.recv(timeoutMs = 500)
                assertNotNull(got)
                assertEquals("live-frame", got.decodeToString())
            }
        }

        RutisHost.start(ffi, HostStartOptions(config = buildJsonObject { put("id", "kt-live") })).use { host ->
            host.registerService("kv") { method, input -> "$method:${input.decodeToString()}".encodeToByteArray() }
            assertEquals("echo:ping", host.callService("kv", "echo", "ping".encodeToByteArray()).decodeToString())
            assertTrue(host.status().services.any { it.name == "kv" })
            host.unregisterService("kv")
            assertTrue(host.shutdown(deadlineMs = 2000).clean)
        }

        // Release a live host without calling shutdown().
        val repoRoot = System.getProperty("rutis.repo")
        val pyBin = findPython312Executable()
        if (!repoRoot.isNullOrBlank() && pyBin != null) {
            val tmpDir = java.nio.file.Files.createTempDirectory("rutis-kt-drop-").toFile()
            try {
                val cfg = buildJsonObject {
                    put("id", "kt-live-close-no-shutdown")
                    put(
                        "runtimes",
                        buildJsonObject {
                            put(
                                "py",
                                buildJsonObject {
                                    put("project", tmpDir.canonicalPath)
                                    put("python", pyBin)
                                },
                            )
                        },
                    )
                }
                val host = RutisHost.start(ffi, HostStartOptions(config = cfg))
                assertTrue(host.waitReady(timeoutMs = 15_000))
                val pid = host.status().runtimes.firstOrNull { it.name == "py" }?.pid?.toLong()
                assertNotNull(pid, "expected live python runtime pid")
                assertTrue(ProcessHandle.of(pid).map { it.isAlive }.orElse(false), "py pid $pid should be alive")

                host.close()
                assertTrue(
                    !ProcessHandle.of(pid).map { it.isAlive }.orElse(false),
                    "py pid $pid leaked after RutisHost.close() without shutdown()",
                )
            } finally {
                tmpDir.deleteRecursively()
            }
        } else {
            val host = RutisHost.start(ffi, HostStartOptions(config = buildJsonObject { put("id", "kt-close-no-rt") }))
            host.close()
        }
    }

    private fun findPython312Executable(): String? {
        for (candidate in listOf("python3.12", "python3", "/opt/homebrew/bin/python3.12")) {
            try {
                val p = ProcessBuilder(
                    candidate,
                    "-c",
                    "import sys; sys.exit(1) if sys.version_info < (3, 12) else print(sys.executable)",
                ).start()
                val out = p.inputStream.bufferedReader().readText().trim()
                if (p.waitFor() == 0 && out.isNotEmpty()) return out
            } catch (_: Exception) {
            }
        }
        return null
    }
}

private class FakeRutisBackend : RutisBackend {
    private val nextId = AtomicLong(10L)
    private val pairs = HashMap<Long, Long>()
    private val queues = HashMap<Long, ArrayDeque<ByteArray>>()
    private val closedChannels = HashSet<Long>()
    private val listeners = LinkedHashMap<Long, Pair<String, (ByteArray) -> ByteArray?>>()
    private val services = HashMap<String, (String, ByteArray) -> ByteArray>()
    private val streams = HashMap<Long, ArrayDeque<String>>()
    val droppedHandles = HashSet<Long>()
    val abortedHandles = HashSet<Long>()
    val emittedEvents = ArrayList<Pair<String, ByteArray>>()
    val shutdownCalls = ArrayList<Pair<Long, String>>()

    override fun abiVersion(): Int = RutisOpsContract.ABI_VERSION

    override fun manifestJson(): String =
        """{"abi_version":${RutisOpsContract.ABI_VERSION},"ops_version":"${RutisOpsContract.OPS_VERSION}","digest":"${RutisOpsContract.MANIFEST_DIGEST}","ops":[],"schemas":{}}"""

    override fun call(handle: Long, op: String, paramsJson: String): String = when (op) {
        RutisOpsContract.OP_SYSTEM_PING ->
            """{"abiVersion":${RutisOpsContract.ABI_VERSION},"opsVersion":"${RutisOpsContract.OPS_VERSION}","manifestDigest":"${RutisOpsContract.MANIFEST_DIGEST}"}"""
        RutisOpsContract.OP_ABORT_CREATE -> """{"abort":"${nextId.incrementAndGet()}"}"""
        RutisOpsContract.OP_ABORT_CANCEL -> """{"cancelled":true}"""
        RutisOpsContract.OP_CHANNEL_MEMORY_PAIR, RutisOpsContract.OP_CHANNEL_SHM_PAIR -> {
            val l = nextId.incrementAndGet()
            val r = nextId.incrementAndGet()
            pairs[l] = r
            pairs[r] = l
            queues[l] = ArrayDeque()
            queues[r] = ArrayDeque()
            """{"left":"$l","right":"$r"}"""
        }
        RutisOpsContract.OP_CHANNEL_CLOSE -> {
            closedChannels.add(handle)
            pairs[handle]?.let { closedChannels.add(it) }
            """{"closed":true}"""
        }
        RutisOpsContract.OP_HOST_START -> {
            val hostId = nextId.incrementAndGet()
            val chId = nextId.incrementAndGet()
            """{"host":"$hostId","localChannel":"$chId","id":"kt-host","listening":[],"warnings":[]}"""
        }
        RutisOpsContract.OP_HOST_WAIT_READY -> """{"ready":true}"""
        RutisOpsContract.OP_HOST_RECONCILE -> """{"warnings":[],"issues":[],"newFailures":[],"failures":[]}"""
        RutisOpsContract.OP_HOST_EDIT -> """{"id":"demo","report":{"warnings":[],"issues":[],"newFailures":[],"failures":[]}}"""
        RutisOpsContract.OP_HOST_RELOAD -> """{"rows":1,"stopped":[],"warnings":[]}"""
        RutisOpsContract.OP_HOST_STATUS -> """{"text":"ok","rows":[],"services":[],"runtimes":[],"calls":[]}"""
        RutisOpsContract.OP_HOST_ENTRIES -> """{"entries":[{"id":"demo","status":"active","options":{},"meta":{}}]}"""
        RutisOpsContract.OP_HOST_DIAGNOSTICS -> """{"shuttingDown":false,"text":"diag","pluginCount":1,"bindingCount":0,"backlogCount":0,"rowDependencies":{}}"""
        RutisOpsContract.OP_HOST_CHECK -> """{"ok":true,"rows":[],"issues":[]}"""
        RutisOpsContract.OP_HOST_OPEN_CHANNEL -> """{"channel":"${nextId.incrementAndGet()}"}"""
        RutisOpsContract.OP_HOST_CALL -> """{"result":"echo:hi"}"""
        RutisOpsContract.OP_HOST_SHUTDOWN -> {
            shutdownCalls.add(handle to paramsJson)
            """{"clean":true,"stillRunning":[],"waiting":0}"""
        }
        else -> throw RutisFFIException(RutisOpsContract.ERR_INVALID_OP, "invalid_op", "unknown $op")
    }

    override fun streamOpen(handle: Long, op: String, paramsJson: String): Long {
        val id = nextId.incrementAndGet()
        streams[id] = ArrayDeque(
            listOf(
                """{"type":"event","seq":0,"data":{"kind":"loader_changed","detail":{"rows":1}}}""",
                """{"type":"event","seq":1,"data":{"kind":"service_changed","key":"kv","change":"added"}}""",
                """{"type":"end","seq":2,"outcome":"completed"}""",
            ),
        )
        return id
    }

    override fun streamNext(stream: Long, timeoutMs: Long): String? = streams[stream]?.pollFirst()

    override fun streamFree(stream: Long) {
        streams.remove(stream)
    }

    override fun stream(handle: Long, op: String, paramsJson: String, onFrame: (String) -> Unit) {
        val id = streamOpen(handle, op, paramsJson)
        try {
            while (true) {
                val frame = streamNext(id) ?: break
                onFrame(frame)
            }
        } finally {
            streamFree(id)
        }
    }

    override fun channelSend(channel: Long, frame: ByteArray) {
        val peer = pairs[channel] ?: throw RutisFFIException(RutisOpsContract.ERR_INVALID_HANDLE, "invalid_handle", "no peer")
        queues.getValue(peer).addLast(frame.copyOf())
    }

    override fun channelSendBatch(channel: Long, packed: ByteArray): Int {
        val frames = BatchCodec.unpack(packed)
        frames.forEach { channelSend(channel, it) }
        return frames.size
    }

    override fun channelRecv(channel: Long, timeoutMs: Long): ByteArray? {
        val q = queues[channel] ?: return null
        if (q.isNotEmpty()) return q.removeFirst()
        if (channel in closedChannels) return null
        throw RutisFFIException(RutisOpsContract.ERR_RECV_TIMEOUT, "recv_timeout", "timed out", retryable = true)
    }

    override fun channelRecvInto(channel: Long, buffer: ByteArray, timeoutMs: Long): RecvIntoResult {
        val q = queues[channel] ?: return RecvIntoResult.Closed
        val head = q.peekFirst() ?: return if (channel in closedChannels) RecvIntoResult.Closed else throw RutisFFIException(
            RutisOpsContract.ERR_RECV_TIMEOUT,
            "recv_timeout",
            "timed out",
            retryable = true,
        )
        if (head.size > buffer.size) return RecvIntoResult.TooSmall(head.size)
        q.removeFirst().copyInto(buffer)
        return RecvIntoResult.Frame(head.size)
    }

    override fun channelRecvBatch(channel: Long, timeoutMs: Long, maxFrames: Int, maxBytes: Int): ByteArray? =
        channelTryRecvBatch(channel, maxFrames, maxBytes)

    override fun channelTryRecvBatch(channel: Long, maxFrames: Int, maxBytes: Int): ByteArray? {
        val q = queues[channel] ?: return null
        if (q.isEmpty()) return if (channel in closedChannels) null else ByteArray(0)
        val out = ArrayList<ByteArray>()
        while (q.isNotEmpty() && out.size < maxFrames) out.add(q.removeFirst())
        return BatchCodec.pack(out)
    }

    override fun fastOnSync(host: Long, event: String, listener: (ByteArray) -> ByteArray?): Long {
        val id = nextId.incrementAndGet()
        listeners[id] = event to listener
        return id
    }

    override fun fastOff(host: Long, listenerId: Long) {
        listeners.remove(listenerId)
    }

    override fun fastBailInto(host: Long, event: String, payload: ByteArray, outBuf: ByteArray): FastBailResult {
        for ((ev, fn) in listeners.values) {
            if (ev == event) {
                val res = fn(payload) ?: continue
                if (res.size > outBuf.size) return FastBailResult.TooSmall(res.size)
                res.copyInto(outBuf)
                return FastBailResult.Value(res.size)
            }
        }
        return FastBailResult.NoResult
    }

    override fun fastEmit(host: Long, event: String, payload: ByteArray) {
        emittedEvents.add(event to payload.copyOf())
    }

    override fun fastServiceRegister(host: Long, service: String, handler: (String, ByteArray) -> ByteArray) {
        services[service] = handler
    }

    override fun fastServiceUnregister(host: Long, service: String) {
        services.remove(service)
    }

    override fun fastServiceCallInto(host: Long, service: String, method: String, payload: ByteArray, outBuf: ByteArray): FastCallIntoResult {
        val handler = services[service] ?: throw RutisFFIException(RutisOpsContract.ERR_SERVICE_NOT_FOUND, "service_not_found", service)
        val res = handler(method, payload)
        if (res.size > outBuf.size) return FastCallIntoResult.TooSmall(res.size)
        res.copyInto(outBuf)
        return FastCallIntoResult.Value(res.size)
    }

    override fun abort(abortHandle: Long) {
        abortedHandles.add(abortHandle)
    }

    override fun drop(handle: Long) {
        droppedHandles.add(handle)
    }
}
