package arcships.rutis

import arcships.rutis.internal.RuntimeState
import arcships.rutis.internal.Schema
import arcships.rutis.testing.RutisTest
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.delay
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import java.util.Collections
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertTrue

@Serializable
data class Settings(
    val city: String,
    val days: Int = 3,
    val units: Units = Units.Metric,
    val alerts: List<String> = emptyList(),
    val home: Place? = null,
)

@Serializable
enum class Units { Metric, Imperial }

@Serializable
data class Place(val lat: Double, val lon: Double)

@RutisClient
interface Greeter {
    fun greet(name: String): String

    suspend fun greetLater(name: String): String
}

@RutisService
class Hello(private val prefix: String) : Greeter {
    override fun greet(name: String): String = "$prefix $name"

    override suspend fun greetLater(name: String): String = "$prefix $name, later"
}

/** A provider's own interface, in this process: no `@RutisClient`. */
interface Wording {
    fun say(who: String): String
}

/** A service of the test's own, provided in this process as `words`. */
@RutisService
class Words(private val prefix: String) : Wording {
    override fun say(who: String): String = "$prefix $who"
}

/** A test service the plugin injects. */
@RutisService
class Journal {
    val lines: MutableList<String> = Collections.synchronizedList(ArrayList())

    fun record(line: String) {
        lines.add(line)
    }
}

@RutisClient
interface JournalClient {
    fun record(line: String)
}

/** The plugin API (design §3) through the testing tool: a real session, the test as host. */
class RuntimeTest {
    @Test
    fun theSchemaIsDerivedFromTheConfigType() {
        val schema = Json.parseToJsonElement(Schema.of(Settings.serializer().descriptor).toString())
        val expected = Json.parseToJsonElement(
            """{"type":"object","properties":{"city":{"type":"string"},"days":{"type":"integer"},
            "units":{"type":"string","enum":["Metric","Imperial"]},"alerts":{"type":"array","items":{"type":"string"}},
            "home":{"type":["object","null"],"properties":{"lat":{"type":"number"},"lon":{"type":"number"}},"required":["lat","lon"]}},
            "required":["city"]}""",
        )
        assertEquals(expected, schema)
    }

    @Test
    fun aPluginProvidesUsesAndCleansUp() = runBlocking<Unit> {
        val journal = Journal()
        val plugin = Rutis.define<Settings>(
            name = "hello",
            inject = listOf("journal"),
            provides = mapOf("hello" to service<Hello>(sync = setOf("greet"))),
        ) { ctx, config ->
            val log = ctx.use<JournalClient>("journal")
            val hello = Hello("hi from ${config.city}")
            ctx.provide("hello", hello)
            ctx.provide("extra", Hello("extra"))
            assertFailsWith<IllegalArgumentException> { ctx.use<Greeter>("undeclared") }
            ctx.effect { log.record("first cleanup") }
            ctx.effect { log.record("second cleanup") }
            log.record("applied ${config.days}")
        }
        RutisTest.load(plugin, Settings("Oslo"), services = mapOf("journal" to journal)).use { loaded ->
            val hello = loaded.service("hello")
            assertEquals(mapOf("greet" to "sync", "greetLater" to "async"), hello.methods)
            assertEquals("hi from Oslo Kim", hello.call("greet", "Kim"))
            assertEquals("hi from Oslo Kim, later", hello.bind<Greeter>().greetLater("Kim"))
            // Not declared: announced, every method async.
            assertEquals(mapOf("greet" to "async", "greetLater" to "async"), loaded.service("extra").methods)
        }
        assertEquals(listOf("applied 3", "second cleanup", "first cleanup"), journal.lines)
    }

    /**
     * A service this process provides is the object itself even through an
     * interface of its own without a proxy: only a proxy needs
     * `@RutisClient`.
     */
    @Test
    fun aServiceThisProcessProvidesIsTheObjectItselfWithoutAProxy() = runBlocking<Unit> {
        val words = Words("hi")
        val same = java.util.concurrent.atomic.AtomicReference("not applied")
        val plugin = Rutis.define<Rutis.NoConfig>(name = "picks-the-object", inject = listOf("words")) { ctx, _ ->
            val read: Wording = ctx.use("words", Wording::class.java)
            same.set(if (read === words) "the object itself" else "a proxy")
            assertEquals("hi there", read.say("there"))
        }
        RutisTest.load(plugin, null, services = mapOf("words" to words)).use { }
        assertEquals("the object itself", same.get())
    }

    @Test
    fun aTaskOfAnUnloadedRowCannotProvideOrRegisterACleanup() = runBlocking<Unit> {
        var late: Ctx? = null
        var lateCleanupRan = false
        val plugin = Rutis.define<Rutis.NoConfig>(
            name = "late",
            provides = mapOf("hello" to service<Hello>(sync = setOf("greet"))),
        ) { ctx, _ ->
            late = ctx
            ctx.provide("hello", Hello("row"))
        }
        RutisTest.load(plugin).use { first ->
            first.unload()
            val stale = late!!
            stale.provide("hello", Hello("late"))
            stale.effect { lateCleanupRan = true }
            assertTrue(stale.row.steps.isEmpty(), "the unloaded row registered a cleanup")
            val again = first.load()
            assertEquals("row Kim", again.service("hello").call("greet", "Kim"))
        }
        assertFalse(lateCleanupRan, "the cleanup of an unloaded row ran")
    }

    /** A runtime with `rows` rows of `plugin`, loaded straight into its state. */
    private suspend fun loadRows(plugin: Plugin, rows: Int, shutdownMillis: Long = 5_000): RuntimeState {
        val rt = RuntimeState(listOf(plugin))
        rt.shutdownMillis = shutdownMillis
        for (n in 1..rows) rt.load("row-$n", "row-$n", plugin.name, null, emptyMap(), emptyMap(), emptyList())
        return rt
    }

    /**
     * An application's own plugin's config is not checked by rutis: a key
     * left out takes its constructor default, and what the type cannot take
     * names the key as rutis's check words it.
     */
    @Test
    fun anOwnPluginsConfigTakesItsDefaultsAndNamesTheKey() = runBlocking<Unit> {
        val seen = Collections.synchronizedList(ArrayList<Settings>())
        val plugin = Rutis.define<Settings>(name = "own-settings") { _, config -> seen.add(config) }
        val rt = RuntimeState(listOf(plugin))
        fun config(json: String) = Json.parseToJsonElement(json)
        rt.load("own", "own", plugin.name, config("""{"city":"Oslo"}"""), emptyMap(), emptyMap(), emptyList(), own = true)
        assertEquals(listOf(Settings("Oslo")), seen)
        rt.unload("own")
        val missing = assertFailsWith<RutisException> {
            rt.load("own", "own", plugin.name, config("""{"days":2}"""), emptyMap(), emptyMap(), emptyList(), own = true)
        }
        assertEquals("config: city is required", missing.message)
        assertEquals("bad-config", missing.code)
        val wrong = assertFailsWith<RutisException> {
            rt.load("own", "own", plugin.name, config("""{"city":"Oslo","days":"x"}"""), emptyMap(), emptyMap(), emptyList(), own = true)
        }
        assertEquals("config: days should be an integer, got \"x\"", wrong.message)
        val nested = assertFailsWith<RutisException> {
            rt.load("own", "own", plugin.name, config("""{"city":"Oslo","home":{"lat":"north","lon":1}}"""), emptyMap(), emptyMap(), emptyList(), own = true)
        }
        assertEquals("config: home.lat should be a number, got \"north\"", nested.message)
    }

    @Test
    fun sessionCleanupsShareOneBudget() = runBlocking<Unit> {
        for (slow in listOf(false, true)) {
            val finished = Collections.synchronizedList(mutableListOf<Int>())
            var loaded = 0
            val plugin = Rutis.define<Rutis.NoConfig>(name = "cleanup") { ctx, _ ->
                val number = ++loaded
                ctx.effect {
                    if (slow) delay(650)
                    finished.add(number)
                }
            }
            val rt = loadRows(plugin, rows = 2)
            assertEquals(!slow, rt.dispose(1_000))
            assertEquals(if (slow) listOf(2) else listOf(2, 1), finished.toList())
        }
    }

    @Test
    fun disposeBoundsListenersStuckInSeveralRowsByOneBudget() = runBlocking<Unit> {
        // Every row has a listener invocation that never finishes: unload
        // blocks in Counter.await. Without one deadline for all of them, each
        // row waits its own shutdown deadline (3 x 3s here).
        val plugin = Rutis.define<Rutis.NoConfig>(name = "stuck-listeners") { ctx, _ ->
            ctx.row.listening.add()
        }
        val rt = loadRows(plugin, rows = 3, shutdownMillis = 3_000)
        val started = System.nanoTime()
        val finished = rt.dispose(300)
        val elapsed = (System.nanoTime() - started) / 1_000_000
        assertFalse(finished)
        assertTrue(elapsed < 1_500, "dispose(300) took ${elapsed}ms for three rows")
    }

    @Test
    fun aFailingCleanupDoesNotStopTheOtherRowsCleanups() = runBlocking<Unit> {
        val ran = Collections.synchronizedList(mutableListOf<String>())
        var loads = 0
        val plugin = Rutis.define<Rutis.NoConfig>(name = "failing-cleanup") { ctx, _ ->
            val n = ++loads
            ctx.effect { ran.add("row $n") }
            if (n == 2) ctx.effect { throw IllegalStateException("row 2 cleanup fails") }
        }
        val rt = loadRows(plugin, rows = 2)
        assertTrue(rt.dispose(5_000))
        assertEquals(listOf("row 2", "row 1"), ran)
    }

    @Test
    fun everyRowGetsItsDeclaredServiceSlots() = runBlocking<Unit> {
        val plugin = Rutis.define<Rutis.NoConfig>(
            name = "rows",
            provides = mapOf("hello" to service<Hello>(sync = setOf("greet"))),
        ) { ctx, _ ->
            ctx.provide("hello", Hello("row"))
        }
        RutisTest.load(plugin).use { first ->
            val second = first.load(isolate = mapOf("hello" to "second"))
            val hello = second.service("hello")
            assertEquals(mapOf("greet" to "sync", "greetLater" to "async"), hello.methods)
            assertEquals("row Kim", hello.call("greet", "Kim"))
        }
    }

    @Test
    fun aSecondRowWithoutItsOwnLabelCannotProvideTheSameService() = runBlocking<Unit> {
        val plugin = Rutis.define<Rutis.NoConfig>(
            name = "rows-unisolated",
            provides = mapOf("hello" to service<Hello>(sync = setOf("greet"))),
        ) { ctx, _ ->
            ctx.provide("hello", Hello("row"))
        }
        RutisTest.load(plugin).use { first ->
            assertFailsWith<RutisException> { first.load() }
        }
    }

    @Test
    fun listenersHearEmissionsInEveryMode() = runBlocking<Unit> {
        val plugin = Rutis.define<Rutis.NoConfig>(name = "events") { ctx, _ ->
            ctx.on("t/greet") { args -> "${args[0]}!" }
            ctx.on("t/format") { args -> "<" + (args.next!!() ?: args[0]) + ">" }
            ctx.on("t/check", prepend = true) { args -> if (args[0] == 42L) "yes" else null }
            ctx.on("t/check") { _ -> "fallback" }
            ctx.on("t/ask") { _ -> ctx.serial("t/greet", "inner") }
            assertFailsWith<RutisException> { ctx.emit("rutis/row", 1) }.also { assertEquals(RutisException.RESERVED_EVENT, it.name) }
        }
        RutisTest.load(plugin).use { loaded ->
            assertEquals("hi!", loaded.serial("t/greet", "hi"))
            assertEquals("<HI>", loaded.waterfall("t/format", "hi", terminal = { args -> (args[0] as String).uppercase() }))
            // No terminal: `next` has no result.
            assertEquals("<hi>", loaded.waterfall("t/format", "hi"))
            assertEquals("yes", loaded.bail("t/check", 42))
            assertEquals("fallback", loaded.bail("t/check", 1))
            assertEquals("inner!", loaded.serial("t/ask"))
            val seen = Collections.synchronizedList(ArrayList<String>())
            val off = loaded.on("t/greet") { args -> seen.add(args[0] as String); null }
            loaded.parallel("t/greet", "all")
            assertEquals(listOf("all"), seen)
            off()
            // A filter that keeps none: no listener runs.
            assertEquals(null, loaded.filter { false }.serial("t/greet", "x"))
            assertTrue(loaded.reported().isEmpty(), "${loaded.reported()}")
        }
    }

    @Test
    fun failuresOfParallelAggregateInRegistrationOrder() = runBlocking<Unit> {
        val plugin = Rutis.define<Rutis.NoConfig>(name = "failing") { ctx, _ ->
            ctx.on("t/fail") { _ -> throw IllegalStateException("one") }
            ctx.on("t/fail") { _ -> throw RutisException("Custom", "two", code = "E2") }
        }
        RutisTest.load(plugin).use { loaded ->
            val error = assertFailsWith<RutisException> { loaded.parallel("t/fail") }
            assertEquals(RutisException.AGGREGATE_ERROR, error.name)
            assertEquals("2 listeners of t/fail failed", error.message)
            assertEquals(listOf("IllegalStateException", "Custom"), error.errors.map { (it as RutisException).name })
            assertEquals("E2", (error.errors[1] as RutisException).code)
        }
    }

    /**
     * A row's unload stack still emits (events protocol §7.1): another row
     * hears it, while its own listeners are gone; once rutis answered
     * `rows.unload`, a context kept past the row emits nothing (§3).
     *
     * Repeated: the host's answer to `rows.unload` races the emission the
     * stack sent before it (#1088), and one round alone races once.
     */
    @Test
    fun aRowsCleanupStillEmits() = runBlocking<Unit> {
        for (round in 1..20) aCleanupEmits(round)
    }

    /** One round of [aRowsCleanupStillEmits]. */
    private suspend fun aCleanupEmits(round: Int) {
        val heard = Collections.synchronizedList(ArrayList<String>())
        val announcing = CompletableDeferred<String>()
        var late: Ctx? = null
        // Two rows of one plugin: one listens, the other emits on its way out
        // (its own listener of the name is gone by then, so it logs nothing).
        val plugin = Rutis.define<String>(name = "closing") { ctx, role ->
            ctx.on("t/bye") { args ->
                heard.add("$role:${args[0]}")
                if (role == "listening") announcing.complete("$role:${args[0]}")
                null
            }
            if (role == "closing") {
                late = ctx
                ctx.effect { ctx.emit("t/bye", "bye") }
            }
        }
        RutisTest.load(plugin, "listening").use { listening ->
            listening.load(config = "closing").use { closing ->
                // Its emission does not fail the unload, and reaches the other row.
                closing.unload()
                assertEquals("listening:bye", withTimeout(5_000) { announcing.await() }, "round $round")
            }
            assertEquals(listOf("listening:bye"), heard, "round $round")
            val error = assertFailsWith<RutisException>("round $round") { late!!.emit("t/bye", "late") }
            assertEquals("BindingError", error.name, "round $round")
            assertEquals("row ${late!!.row.name} is not loaded in this runtime", error.message, "round $round")
        }
    }
}
