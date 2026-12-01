package arcships.rutis

import arcships.rutis.advanced.RemoteFunction
import arcships.rutis.internal.Report
import arcships.rutis.internal.peer.ENDPOINT_PROTOCOL
import arcships.rutis.internal.peer.Exported
import arcships.rutis.internal.peer.Endpoint
import arcships.rutis.internal.peer.Options
import arcships.rutis.internal.peer.Peer
import arcships.rutis.internal.remote.Heartbeat
import arcships.rutis.internal.remote.ListenAddress
import arcships.rutis.internal.remote.WebSocketServer
import kotlinx.coroutines.runBlocking
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.JsonPrimitive
import java.util.Collections
import java.util.concurrent.CopyOnWriteArrayList
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import kotlin.test.AfterTest
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertTrue

@RutisService
class AppGreeting(private val word: String) {
    fun say(): String = word
}

@Serializable
data class AppUnits(val units: String = "metric")

@Serializable
data class AppWords(val word: String)

@RutisClient
interface AppSayer {
    suspend fun say(): String
}

@RutisClient
interface AppClock {
    suspend fun now(): String
}

/**
 * An application's own plugins (docs/design-remote-session-2026-10-28.md
 * §2.6, decision 2): once rutis greeted, [RutisApp] offers `services`;
 * once rutis offers `events` (not before: until then `events.on` is refused,
 * as rutis does), it installs them in order, each with its configuration or its schema's
 * defaults, once the services it injects are there (its own plugins' or
 * rutis's). It announces each service they provide with the plugin's name
 * once rutis offers `services`, again to a new offer, never one rutis
 * announced; rutis's rows cannot run them. A service rutis withdraws unloads
 * the plugin injecting it, which loads again once it is back. Stopping
 * withdraws the services, then the plugins clean up, latest first; the
 * versions come from one sequence.
 */
class AppTest {
    private val closing = ArrayList<AutoCloseable>()

    @AfterTest
    fun closeAll() {
        closing.forEach { runCatching { it.close() } }
    }

    /** A field of a frame as text (data arrives as JSON). */
    private fun Map<*, *>.text(key: String): String? = (this[key] as? JsonPrimitive)?.content

    private fun server(): WebSocketServer {
        val server = WebSocketServer(ListenAddress.parse("ws://127.0.0.1:0/rutis"), "rutis.$ENDPOINT_PROTOCOL", "secret", null, Heartbeat())
        closing.add(AutoCloseable { server.close() })
        return server
    }

    /** rutis's end of the next connection: what it is told goes to `told`; `refuse` may refuse a call. */
    private fun host(
        server: WebSocketServer,
        id: String,
        told: MutableList<Pair<String, Map<*, *>>>,
        servicesOnly: Boolean? = null,
        refuse: (String, Map<*, *>) -> Unit = { _, _ -> },
    ): Peer {
        val connection = server.accepted.poll(10, TimeUnit.SECONDS)!!
        val host = Peer(
            connection,
            Options(
                dispatch = { _, method, args ->
                    val fields = args[0] as Map<*, *>
                    told.add(method to fields)
                    refuse(method, fields)
                    null
                },
                endpoint = Endpoint("test", id, listOf("runtime"), servicesOnly = servicesOnly),
            ),
        )
        host.start()
        host.readyFuture.get(10, TimeUnit.SECONDS)
        return host
    }

    /** rutis's offers, version `version`: `families`, each since `since` (what a host serving a runtime session offers by default). */
    private fun Peer.offer(version: Long, families: List<String> = listOf("services", "events"), since: Long = version) {
        call("", "link.offers", listOf(mapOf("families" to families, "version" to version, "since" to families.associateWith { since })), false)
    }

    /** What the host was told by `method`, in the order of the frames' versions (each call is served on a thread of its own). */
    private fun List<Pair<String, Map<*, *>>>.of(method: String) =
        toList().filter { it.first == method }.map { it.second }.sortedBy { it.text("version")?.toLong() ?: 0 }

    @Test
    fun servicesOnlyListenerAcceptsANewSessionAfterAMismatch() {
        val lines = CopyOnWriteArrayList<String>()
        val calls = CopyOnWriteArrayList<AppSayer>()
        val echo = Rutis.define<Rutis.NoConfig>(name = "echo") { ctx, _ -> ctx.provide("hello", AppGreeting("hi")) }
        val probe = Rutis.define<Rutis.NoConfig>(name = "probe", inject = listOf("hello")) { ctx, _ ->
            calls.add(ctx.use<AppSayer>("hello"))
        }
        val listener = RutisApp(plugins = listOf(echo), listen = "ws://127.0.0.1:0/rutis",
            id = "pad", token = "secret", servicesOnly = true, log = { lines.add(it) })
        listener.start()
        closing.add(AutoCloseable { listener.stop() })
        until("listening address") { lines.any { it.startsWith("listening on ") } }
        val address = lines.first { it.startsWith("listening on ") }.substringAfter("listening on ")
        val ordinary = RutisApp(plugins = listOf(probe), connect = address, id = "phone", token = "secret", log = { lines.add(it) })
        ordinary.start()
        closing.add(AutoCloseable { ordinary.stop() })
        val mismatch = "refused: incompatible (servicesOnly settings differ with "
        val remedy = ": enable it on both apps with updated SDKs, or use the default for a host)"
        until("both refusal messages") { "${mismatch}phone${remedy}; listening" in lines && "${mismatch}pad${remedy}; stopping" in lines }
        assertTrue(calls.isEmpty())
        val dial = RutisApp(plugins = listOf(probe), connect = address, id = "phone", token = "secret", servicesOnly = true)
        closing.add(AutoCloseable { dial.stop() })
        for (run in 1..2) {
            dial.start()
            until("a consumer for connection $run") { calls.size == run }
            assertEquals("hi", runBlocking { calls.last().say() })
            if (run == 2) kotlin.test.assertFails { runBlocking { calls.first().say() } }
            dial.stop()
        }
    }

    @Test
    fun servicesOnlyInstallsBeforeTheOfferAndBuffersTheExport() {
        val server = server()
        val reported = CopyOnWriteArrayList<String>()
        val previous = Report.replace { reported.add(it) }
        closing.add(AutoCloseable { Report.replace(previous) })
        val lines = CopyOnWriteArrayList<String>()
        val watch = Rutis.define<Rutis.NoConfig>(name = "watch") { ctx, _ ->
            ctx.effect { lines.add("watch cleaned up") }
            ctx.on("tick") { _ -> null }
        }
        val echo = Rutis.define<Rutis.NoConfig>(name = "echo") { ctx, _ ->
            ctx.provide("hello", AppGreeting("hi"))
            lines.add("echo installed")
        }
        val local = Rutis.define<Rutis.NoConfig>(name = "local", inject = listOf("hello")) { ctx, _ ->
            lines.add(ctx.use<AppSayer>("hello").say())
            val error = assertFailsWith<RutisException> { ctx.emit("tick") }
            lines.add(Report.failure(error))
        }
        val probe = Rutis.define<Rutis.NoConfig>(name = "probe", inject = listOf("z", "a")) { _, _ -> lines.add("probe installed") }
        val app = RutisApp(plugins = listOf(watch, local, echo, probe), connect = server.address,
            id = "pad", token = "secret", servicesOnly = true, log = {})
        app.start()
        closing.add(AutoCloseable { app.stop() })
        val told = CopyOnWriteArrayList<Pair<String, Map<*, *>>>()
        val peer = host(server, "pad", told, servicesOnly = true)
        val waiting = "rutis: plugin probe: waiting for a, z"
        until("the local consumer and the missing dependencies") { waiting in reported }
        assertEquals(listOf("watch cleaned up", "echo installed", "hi", "BindingError: event tick needs a host that provides events"), lines.toList())
        assertTrue("rutis: plugin watch: BindingError: event tick needs a host that provides events" in reported)
        assertTrue(told.of("events.on").isEmpty())
        assertTrue(told.of("services.announce").isEmpty())
        peer.offer(1, listOf("services"))
        until("the buffered export") { told.of("services.announce").size == 1 }
        val announcement = told.of("services.announce").single()
        assertEquals("hello", announcement.text("name"))
        val say = (announcement["service"] as Map<*, *>)["say"] as RemoteFunction
        assertEquals(JsonPrimitive("hi"), runBlocking { peer.callFunctionSuspend(say, emptyList(), sync = false) })
        assertEquals(1, reported.count { it == waiting })
    }

    @Test
    fun servicesOnlyStopCleansUpWhenThePeerCannotAnswerTheWithdrawal() {
        val server = server()
        val cleaned = CountDownLatch(1)
        val reply = CountDownLatch(1)
        val plugin = Rutis.define<Rutis.NoConfig>(name = "echo") { ctx, _ ->
            ctx.provide("hello", AppGreeting("hi"))
            ctx.effect { cleaned.countDown() }
        }
        val app = RutisApp(plugins = listOf(plugin), connect = server.address, id = "pad", token = "secret", servicesOnly = true)
        app.start()
        closing.add(AutoCloseable { reply.countDown(); app.stop() })
        val told = CopyOnWriteArrayList<Pair<String, Map<*, *>>>()
        val peer = host(server, "pad", told, servicesOnly = true) { method, _ ->
            if (method == "services.withdraw") reply.await(10, TimeUnit.SECONDS)
        }
        peer.offer(1, listOf("services"))
        until("the export") { told.of("services.announce").size == 1 }
        app.stop()
        assertTrue(cleaned.await(2, TimeUnit.SECONDS), "local cleanup waited for a reply from the departing peer")
        until("the withdrawal") { told.of("services.withdraw").size == 1 }
    }

    @Test
    fun servicesOnlyRefusesAnOrdinaryGreetingBeforeInstalling() {
        val server = server()
        val lines = CopyOnWriteArrayList<String>()
        val plugin = Rutis.define<Rutis.NoConfig>(name = "probe") { _, _ -> lines.add("installed") }
        val app = RutisApp(plugins = listOf(plugin), connect = server.address, id = "pad", token = "secret",
            servicesOnly = true, log = { lines.add(it) })
        app.start()
        closing.add(AutoCloseable { app.stop() })
        val channel = server.accepted.poll(10, TimeUnit.SECONDS)!!
        Peer(channel, Options(endpoint = Endpoint("test", "pad"))).start()
        until("a terminal configuration error") { lines.any { it.endsWith("); stopping") } }
        assertTrue("refused: incompatible (servicesOnly settings differ with test: enable it on both apps with updated SDKs, or use the default for a host); stopping" in lines)
        assertTrue("installed" !in lines)
    }

    @Test
    fun aConfigurationOfAnotherTypeOrOfNoPluginIsRefused() {
        val words = Rutis.define<AppWords>(name = "words") { _, _ -> }
        val wrong = assertFailsWith<IllegalArgumentException> {
            RutisApp(plugins = listOf(words), configs = mapOf("words" to AppUnits()), connect = "ws://127.0.0.1:1/rutis", id = "pad", token = "")
        }
        assertTrue(wrong.message!!.startsWith("rutis: plugin words: AppUnits(units=metric) is not its configuration"), wrong.message)
        val stray = assertFailsWith<IllegalArgumentException> {
            RutisApp(plugins = listOf(words), configs = mapOf("nope" to AppWords("x")), connect = "ws://127.0.0.1:1/rutis", id = "pad", token = "")
        }
        assertEquals("rutis: configs names nope, which is not one of the plugins: words", stray.message)
    }

    @Test
    fun aConnectedAppInstallsItsPluginsAndAnnouncesTheirServices() {
        val server = server()
        val lines = Collections.synchronizedList(ArrayList<String>())
        val first = Rutis.define<AppUnits>(name = "first") { ctx, config ->
            // A listener registered while it loads: rutis must take it.
            ctx.on("first/ping") { _ -> null }
            lines.add("first ${config.units}")
            ctx.provide("units", AppGreeting(config.units))
            ctx.effect { lines.add("first cleans up") }
        }
        // A plugin that fails: reported, and the next one installed.
        val failing = Rutis.define<Rutis.NoConfig>(name = "failing") { _, _ -> throw IllegalStateException("no contacts") }
        // It uses the service of a plugin installed before it in the app.
        val second = Rutis.define<AppWords>(name = "second", inject = listOf("units")) { ctx, config ->
            lines.add("second ${config.word} ${ctx.use<AppSayer>("units").say()}")
            ctx.provide("greeting", AppGreeting(config.word))
            ctx.effect { lines.add("second cleans up") }
        }
        // It uses a service rutis announces.
        val third = Rutis.define<Rutis.NoConfig>(name = "third", inject = listOf("clock")) { ctx, _ ->
            lines.add("third ${ctx.use<AppClock>("clock").now()}")
            ctx.effect { lines.add("third cleans up") }
        }
        val reported = Collections.synchronizedList(ArrayList<String>())
        val previous = Report.replace { reported.add(it) }
        closing.add(AutoCloseable { Report.replace(previous) })
        val app = RutisApp(
            plugins = listOf(first, failing, second, third), configs = mapOf("second" to AppWords("hello")),
            connect = server.address, id = "pad", token = "secret", peer = "test", log = {},
        )
        closing.add(AutoCloseable { app.stop() })
        app.start()

        val told = Collections.synchronizedList(ArrayList<Pair<String, Map<*, *>>>())
        // rutis refuses `events.on` until it offers `events`, as it does.
        val events = java.util.concurrent.atomic.AtomicBoolean(false)
        val host = host(server, "pad", told) { method, _ ->
            if (method == "events.on" && !events.get()) throw RutisException("BindingError", "events.on is not offered here")
        }
        until("the app's offer: $told") { told.of("link.offers").isNotEmpty() }
        assertEquals(listOf("services"), (told.of("link.offers")[0]["families"] as List<*>).map { (it as JsonPrimitive).content })
        // `services` alone: nothing installs before rutis offers `events`.
        host.offer(1, listOf("services"))
        // clock: weak-negative — nothing is installed before events are provided
        Thread.sleep(100)
        assertEquals(emptyList(), lines.toList(), "nothing installed before rutis offers events")
        assertEquals(listOf("rutis: waiting for test to provide events (for two apps, enable servicesOnly on both)"), reported.toList())
        assertEquals(0, told.of("events.on").size)

        events.set(true)
        host.offer(2, since = 1)
        until("first and second: $lines") { lines.any { it.startsWith("second") } }
        assertEquals(listOf("first metric", "second hello metric"), lines.toList(), "third waits for clock")
        assertEquals(listOf("first/ping"), told.of("events.on").map { it.text("name") })
        assertEquals(listOf("rutis: plugin failing: IllegalStateException: no contacts"), reported.filter { it.startsWith("rutis: plugin") })
        until("two announcements: $told") { told.of("services.announce").size == 2 }
        val announced = told.of("services.announce")
        assertEquals(listOf("units", "greeting"), announced.map { it.text("name") })
        assertEquals(listOf("first", "second"), announced.map { it.text("plugin") })
        assertEquals(listOf("1", "2"), announced.map { it.text("version") })
        assertEquals("async", (announced[1]["shape"] as Map<*, *>).text("say"))
        val say = (announced[1]["service"] as Map<*, *>)["say"] as RemoteFunction
        assertEquals(JsonPrimitive("hello"), runBlocking { host.callFunctionSuspend(say, emptyList(), sync = false) })
        // A new offer of services: announced again, at the same versions.
        host.offer(3)
        until("announced again: $told") { told.of("services.announce").size == 4 }
        assertEquals(listOf("1", "1", "2", "2"), told.of("services.announce").map { it.text("version") })

        // rutis's clock: third installs; withdrawn, it unloads; back, it loads again.
        fun clock(method: String, version: Long, time: String = "") {
            val fields = linkedMapOf<String, Any?>("name" to "clock", "version" to version)
            if (method == "services.announce") {
                fields["service"] = mapOf("now" to Exported(Any()) { _ -> time })
                fields["shape"] = mapOf("now" to "async")
            }
            host.call("", method, listOf(fields), false)
        }
        fun third() = lines.filter { it.startsWith("third") }
        clock("services.announce", 1, "noon")
        until("third installed: $lines") { third().size == 1 }
        assertEquals(listOf("third noon"), third())
        clock("services.withdraw", 2)
        until("third unloaded: $lines") { third().size == 2 }
        // Older than the withdrawal: ignored.
        clock("services.announce", 1, "late")
        clock("services.announce", 3, "dusk")
        until("third back: $lines") { third().size == 3 }
        assertEquals(listOf("third noon", "third cleans up", "third dusk"), third())
        assertTrue(told.of("services.announce").none { it.text("name") == "clock" }, "rutis's service is not sent back")

        // rutis's rows cannot run an application's plugins.
        val mounted = host.call("", "mount", listOf(emptyMap<String, Any?>()), false) as Map<*, *>
        assertEquals(emptyMap<String, Any?>(), mounted["plugins"])
        assertFailsWith<RutisException> { host.call("", "rows.load", listOf("again", "first"), false) }

        app.stop()
        until("two withdrawals: $told") { told.of("services.withdraw").size == 2 }
        val withdrawn = told.of("services.withdraw")
        assertEquals(listOf("greeting", "units"), withdrawn.map { it.text("name") })
        assertEquals(listOf("3", "4"), withdrawn.map { it.text("version") })
        until("the cleanups: $lines") { lines.count { it.endsWith("cleans up") } == 4 }
        assertEquals(
            listOf("third cleans up", "third cleans up", "second cleans up", "first cleans up"),
            lines.filter { it.endsWith("cleans up") },
        )
    }

    /**
     * An application's own plugin's service leaves rutis's view when its row
     * starts unloading, not when its place on the unload stack comes: the
     * withdrawal reaches the host before the row's cleanups run. A cleanup
     * registered before the withdrawal still reads the object itself.
     *
     * guarantee: sdk/unload-order
     */
    @Test
    fun aSharedServiceIsWithdrawnBeforeItsRowCleansUp() {
        val server = server()
        val app = RutisApp(
            plugins = listOf(
                Rutis.define<Rutis.NoConfig>(name = "giver") { ctx, _ ->
                    ctx.provide("gift", AppGreeting("ribbon"))
                    ctx.effect { order.add("its cleanup") }
                },
            ),
            connect = server.address, id = "pad", token = "secret", peer = "test", log = {},
        )
        closing.add(AutoCloseable { app.stop() })
        app.start()
        val told = Collections.synchronizedList(ArrayList<Pair<String, Map<*, *>>>())
        val host = host(server, "pad", told) { method, fields ->
            if (method == "services.withdraw" && fields.text("name") == "gift") order.add("withdrawn")
        }
        until("the app's offer: $told") { told.of("link.offers").isNotEmpty() }
        host.offer(1)
        until("gift announced: $told") { told.of("services.announce").any { it.text("name") == "gift" } }
        app.stop()
        // Both arrive on threads of their own: wait for the two before
        // comparing, or the cleanup may simply not have run yet.
        until("the withdrawal and the cleanup: $order") { order.size == 2 }
        assertEquals(listOf("withdrawn", "its cleanup"), order.toList(), "the withdrawal comes after the cleanup")
    }

    private val order = Collections.synchronizedList(ArrayList<String>())

    /**
     * Two applications provide `health`: rutis refuses the later one's
     * announcement (the host's kernel rule; here the host refuses as rutis
     * does), and that application says why. The first one's stays.
     */
    @Test
    fun theLaterOfTwoAppsProvidingOneNameIsRefusedWithTheReason() {
        val server = server()
        val health = Rutis.define<Rutis.NoConfig>(name = "health") { ctx, _ -> ctx.provide("health", AppGreeting("ok")) }
        val reported = Collections.synchronizedList(ArrayList<String>())
        val previous = Report.replace { reported.add(it) }
        closing.add(AutoCloseable { Report.replace(previous) })
        val provided = Collections.synchronizedMap(HashMap<String, String>())
        val told = Collections.synchronizedList(ArrayList<Pair<String, Map<*, *>>>())
        for (id in listOf("pad-1", "pad-2")) {
            val app = RutisApp(plugins = listOf(health), connect = server.address, id = id, token = "secret", peer = "test", log = {})
            closing.add(AutoCloseable { app.stop() })
            app.start()
            val host = host(server, id, told) { method, fields ->
                if (method != "services.announce") return@host
                val name = fields.text("name")!!
                val owner = provided.putIfAbsent(name, "$id:${fields.text("plugin")}")
                if (owner != null) throw RutisException("Error", "$id:${fields.text("plugin")}: $name is provided here by row $owner: not registered from $id")
            }
            host.offer(1)
            until("$id announced: $told") { told.of("services.announce").size == if (id == "pad-1") 1 else 2 }
        }
        val refused = "rutis: cannot announce health: Error: pad-2:health: health is provided here by row pad-1:health: not registered from pad-2"
        until("the refusal: $reported") { refused in reported }
        assertEquals("pad-1:health", provided["health"])
    }

    /**
     * start, stop, start, stop, start: each thread serves the run it was
     * started for. The first run's thread is held in its "listening on"
     * line, so the two later starts wait for it (the first one still runs);
     * once it goes, they see that neither of them is the one to listen: the
     * listener is the first's only, nothing is bound after the last stop.
     *
     * Listening (not dialing) on purpose: binding and its line are the run
     * thread's own, before anything can stop it, so a start that should not
     * listen shows itself here every time; a dial that a stop tears down
     * again may not reach the access point at all.
     */
    @Test
    fun aStartThatWaitedForTheOneBeforeItListensForItselfOnly() {
        val lines = Collections.synchronizedList(ArrayList<String>())
        val entered = CountDownLatch(1)
        val held = CountDownLatch(1)
        val app = RutisApp(
            plugins = listOf(Rutis.define<Rutis.NoConfig>(name = "nothing") { _, _ -> }),
            listen = "ws://127.0.0.1:0/rutis",
            id = "queue-1", token = "secret", peer = "test",
            log = { line ->
                lines.add(line)
                if (line.startsWith("listening on")) {
                    entered.countDown()
                    held.await()
                }
            },
        )
        closing.add(AutoCloseable { held.countDown() })
        closing.add(AutoCloseable { app.stop() })

        app.start()
        assertTrue(entered.await(10, TimeUnit.SECONDS), "the first run listens")
        // The first stops while its thread is in that line, and is still there.
        app.stop()
        // Two starts more while it is still stopping: each waits for the one before it.
        app.start()
        app.stop()
        app.start()
        held.countDown()

        // The last start listens now that the ones before it are done; one of them must not have listened for it.
        fun listeners() = lines.count { it.startsWith("listening on") }
        until("the last run listens: ${lines.toList()}") { listeners() == 2 }
        // The last stop: it ends the last run's listener, and binds no more.
        app.stop()
        until("the runs end: ${app.state.value}") { app.state.value is RutisState.Stopped }
        assertEquals(2, listeners(), "the first and the last run's listeners only: ${lines.toList()}")
    }

    /**
     * A start whose thread still waited for the one before it when its own
     * stop came binds nothing either: a stop is not followed by a listener.
     */
    @Test
    fun aStartStoppedWhileItWaitedBindsNothing() {
        val lines = Collections.synchronizedList(ArrayList<String>())
        val entered = CountDownLatch(1)
        val held = CountDownLatch(1)
        val app = RutisApp(
            plugins = listOf(Rutis.define<Rutis.NoConfig>(name = "nothing") { _, _ -> }),
            listen = "ws://127.0.0.1:0/rutis",
            id = "queue-2", token = "secret", peer = "test",
            log = { line ->
                lines.add(line)
                if (line.startsWith("listening on")) {
                    entered.countDown()
                    held.await()
                }
            },
        )
        closing.add(AutoCloseable { held.countDown() })
        closing.add(AutoCloseable { app.stop() })

        app.start()
        assertTrue(entered.await(10, TimeUnit.SECONDS), "the first run listens")
        // Stopped while its thread is still in that line: it is still running.
        app.stop()
        // Started and stopped while the first run's thread is still there: this start waits, and is stopped while it waits.
        app.start()
        app.stop()
        held.countDown()

        // It ends as stopped without binding: the first run's listener is the only one.
        until("the stopped start ends: ${app.state.value}") { app.state.value is RutisState.Stopped }
        assertEquals(1, lines.count { it.startsWith("listening on") }, "the first run's listener only: ${lines.toList()}")
    }
}
