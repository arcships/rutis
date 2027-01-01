package arcships.rutis.internal

import arcships.rutis.Ctx
import arcships.rutis.generated.DecodePaths
import arcships.rutis.Plugin
import arcships.rutis.Rutis
import arcships.rutis.RutisException
import arcships.rutis.advanced.RutisFormat
import arcships.rutis.advanced.Scope
import arcships.rutis.noMethod
import arcships.rutis.serve
import arcships.rutis.takenMessage
import arcships.rutis.generated.ServiceObject
import arcships.rutis.advanced.ServiceShape
import arcships.rutis.generated.ServiceTable
import arcships.rutis.generated.Tables
import arcships.rutis.internal.peer.CallChain
import arcships.rutis.internal.peer.Peer
import arcships.rutis.internal.peer.Undefined
import kotlinx.coroutines.CompletableJob
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.launch
import kotlinx.coroutines.future.await
import kotlinx.coroutines.runInterruptible
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import kotlinx.serialization.json.JsonObject
import java.util.concurrent.CompletableFuture
import arcships.rutis.advanced.PLUGIN_API

/**
 * What this runtime supports of the runtime contract. `rows.announce`:
 * services rows provide without declaring them are announced to the host
 * with their methods. `plugin-values`: a plugin definition
 * this runtime handed over comes back to be described (`plugins.read`) and
 * loaded as a row's entry (docs/design-plugin-values-2026-10-25.md §5).
 */
val FEATURES: List<String> = listOf("rows.v2", "hosts", "leaf", "scopes", "rows.announce", "plugin-values", "rows.default-scope")

/** How the service `name` is identified in the scope `label`: the name, or the name, NUL and the label. */
fun scopedId(name: String, label: String?, scoped: Boolean): String {
    if ('\u0000' in name || (label != null && '\u0000' in label)) throw IllegalArgumentException("service \"$name\" or its scope label contains NUL")
    if (!scoped) return name
    if (label.isNullOrEmpty()) throw IllegalArgumentException("service \"$name\" has an empty scope label")
    return name + "\u0000" + label
}

fun handleOf(id: String, generation: Int): String {
    if (generation == 1) return id
    val separator = if ('\u0000' in id) "\u0000" else "#"
    return id + separator + generation
}

fun printable(id: String): String = id.replace('\u0000', '@')

/** Counts running invocations; waits until none run. */
class Counter {
    private var count = 0
    private val lock = Object()

    fun add() = synchronized(lock) { count++ }

    fun done() = synchronized(lock) {
        count--
        if (count <= 0) lock.notifyAll()
    }

    /** Waits until none run, at most `millis`; whether none run. */
    fun await(millis: Long): Boolean = synchronized(lock) {
        val deadline = System.currentTimeMillis() + millis
        while (count > 0) {
            val left = deadline - System.currentTimeMillis()
            if (left <= 0) return false
            lock.wait(left)
        }
        true
    }
}

/** Where an application's own plugin stands. */
internal enum class OwnState { Waiting, Loaded, Failed }

/** A service an application's own plugin provides, as rutis is told of it. */
internal class Shared(val row: String, val plugin: String, val value: Any, val table: ServiceTable<Any>, val shape: Map<String, String>, val version: Long)

/** A service rutis announced to this side; withdrawn when `methods` is null. */
internal class FarService(val version: Long, val methods: Map<String, String>?, val functions: Map<String, arcships.rutis.advanced.RemoteFunction>)

internal class Provided(val row: String, val value: Any, val shape: ServiceShape?, val table: ServiceTable<Any>) {
    /**
     * Its row is unloading: no other row sees it any more, its own row still
     * does until the withdrawal on its unload stack runs. The instance is the
     * registration's identity: a withdrawal removes the entry only while it
     * is still this one.
     */
    var unloading = false
}

internal class Slot(val row: String, val name: String, var methods: Set<String>?, val announced: Boolean = false) {
    var obj: Any? = null
    var present = false
    var handle: String? = null
    var generation = 0
}

internal class HandleEntry(val id: String, val name: String, val obj: Any, val table: ServiceTable<Any>, val methods: Set<String>?,
    /** The row providing it: a method it lacks says whose the name is (#937). */
    val row: String = "") {
    var current = true
    var released = false
    /** Its row unloaded (see `gone`). */
    var gone = false
}

/**
 * An entry of the unload stack: a plugin's cleanup, or the withdrawal of a
 * service the row provides ([withdrawal]).
 *
 * A withdrawal only takes the lock and tells rutis, so it never suspends,
 * and the deadline does not apply to it: one skipped would leave the
 * service registered, and the next load of the row would find the name
 * taken (`dispose` gives up whole rows rather than leave one like that). So
 * a row whose cleanups ran out of time still withdraws what it provided
 * before its unload ends.
 */
internal class Step(val run: suspend () -> Unit, val withdrawal: Boolean = false)

internal class Row(
    val key: String,
    /** The row's id in the configuration (rows.load's `id`; the key when not given). */
    val name: String,
    val entry: String,
    val plugin: Plugin,
    val config: Any?,
    val exports: Map<String, Map<String, String>>,
    val isolate: Map<String, String>,
    /** The row's own `inject` (rows.load): names its plugin may use too. */
    val inject: List<String> = emptyList(),
    /** Its scope chain, outermost first. */
    val scope: List<Scope>,
    /** The chain of the call that loaded it, which its own code keeps. */
    val chain: List<String>,
    /** An application's own plugin, installed by it ([RuntimeState.install]), not by a row of rutis's: its services are announced with `services.announce`. */
    val own: Boolean = false,
) {
    val job: CompletableJob = SupervisorJob()
    /**
     * The unload stack: cleanups and the withdrawals of the services the row
     * provides, in the order they were registered, run in reverse when the
     * row unloads (as Rust's effects: a withdrawal is an effect too).
     */
    val steps = ArrayList<Step>()
    val provided = ArrayList<String>()
    val announced = ArrayList<String>()
    val listening = Counter()
    var order = 0L

    /** Announcements and registrations the host has yet to answer while the row loads; each completes with a refusal or null. */
    var pending: MutableList<CompletableFuture<Throwable?>>? = ArrayList()
    var loading = true

    /**
     * Its unload stack is running: it registers no listener, cleanup or
     * service any more, while the emissions its cleanups make still reach the
     * other rows (§7.1). It leaves `RuntimeState.rows` when the stack ends.
     *
     * Not [`Provided.unloading`], which says a service of this row is already
     * invisible to other rows (that starts with the same unload, but the
     * withdrawal on the stack runs later).
     */
    @Volatile
    var unloading = false

    fun id(name: String): String {
        val label = isolate[name] ?: isolate[""]
        return try {
            scopedId(name, label, label != null)
        } catch (_: IllegalArgumentException) {
            name
        }
    }
}

/** The rows one controller loads into this process. */
class RuntimeState internal constructor(plugins: List<Plugin>, private val open: Boolean, internal val servicesOnly: Boolean) {
    constructor(plugins: List<Plugin>, open: Boolean = false) : this(plugins, open, false)

    internal val plugins: MutableMap<String, Plugin> = java.util.concurrent.ConcurrentHashMap(plugins.associateBy { it.name })

    /**
     * The plugins `mount` lists, or null when more may come ([register]):
     * then rutis asks for each one's declarations (`rows.schema`).
     */
    internal fun listed(): Map<String, Plugin>? = if (open) null else plugins

    /** Adds `plugin`, or replaces the one of its name, for the rows rutis loads from now on (an open runtime only). */
    fun register(plugin: Plugin) {
        check(open) { "plugins are registered only in a runtime served in this process" }
        plugins[plugin.name] = supported(plugin)
    }

    /**
     * How long a row's listeners and cleanups may take when it goes, and
     * the whole unloading when the session ends (`RUTIS_SHUTDOWN_TIMEOUT`,
     * or what an application gives `RutisApp`).
     */
    @Volatile
    var shutdownMillis: Long = Shutdown.millis()

    @Volatile
    var session: Peer? = null

    internal val lock = Object()
    internal val rows = HashMap<String, Row>()
    internal val services = HashMap<String, Provided>()
    internal val hosts = HashMap<String, Map<String, String>>()
    internal val slots = HashMap<String, Slot>()
    internal val handles = HashMap<String, HandleEntry>()

    /**
     * The last generation each id's handles reached, kept as its slots go and come again (a row
     * restarting): a handle is never given to two objects, so one held for a retired object stays retired.
     */
    private val generations = HashMap<String, Int>()
    private var version = 0L
    private var loaded = 0L

    @Volatile
    internal var closing = false

    // The listeners of this process, by id, which the host invokes.
    internal val byId = HashMap<String, LocalListener>()
    internal var listenerSeq = 0L

    /**
     * Ids of listeners this runtime withdrew and told the host about
     * (`events.off`), newest last, at most 4096: a dispatch the host picked
     * one for before the off reached it still calls it, and the call answers
     * as one that returns nothing (#1138).
     */
    internal val gone = LinkedHashMap<String, Unit>()

    /** An application's own plugins, in order, with their configurations, and where each stands. */
    private var own: List<Pair<Plugin, Any?>> = emptyList()
    private val ownStates = HashMap<String, OwnState>()

    /** Whether a coroutine is installing or unloading the application's own plugins. */
    private var settling = false

    /** The services an application's own plugins provide, by id: announced once rutis offers `services`, again to every new offer of it. */
    private val shared = HashMap<String, Shared>()

    /** The session's announcement sequence (`services.announce`, `services.withdraw`). */
    private var announcements = 0L

    /** Which offer of `services` rutis made last (`link.offers`), null while it offers none; and the version of its offers. */
    private var servicesOffer: Long? = null
    private var farOffers = 0L

    /** App plugins can install after a matched services-only greeting or the host's first events offer. */
    private var canInstall = servicesOnly
    private var waitingForEventsFrom: String? = null
    private val missingServices = HashMap<String, List<String>>()

    /** The services rutis announced, by name: the newest version it said of each, null methods once withdrawn. */
    internal val far = HashMap<String, FarService>()

    private fun names(): String = plugins.keys.sorted().joinToString(", ")

    internal fun definition(entry: String): Plugin =
        supported(plugins[entry] ?: throw RutisException("NotFound", "plugin $entry is not in this runtime; it has: ${names()}"))

    /** `plugin`, unless it needs a newer plugin API than this runtime's. */
    internal fun supported(plugin: Plugin): Plugin {
        if (plugin.api > arcships.rutis.advanced.PLUGIN_API) throw IllegalStateException("plugin ${plugin.name} needs plugin API ${plugin.api}; this runtime supports ${arcships.rutis.advanced.PLUGIN_API}")
        return plugin
    }

    // ── Services ─────────────────────────────────────────────────

    /** Reports the object now in an exported slot under a new handle; `lock` is held. */
    internal fun refresh(id: String) {
        val gone = shared[id]
        // Gone for rutis once its row starts unloading, as for every other
        // reader: the withdrawal goes now, not when its place on the stack
        // comes.
        if (gone != null && services[id]?.takeUnless { it.unloading }?.row != gone.row) {
            shared.remove(id)
            announcements++
            // Also while closing: rutis hears it before the plugin cleans up.
            if (servicesOffer != null) withdrawing += told("services.withdraw", servicesWithdraw(id, announcements)) {}
            reconcile()
        }
        val slot = slots[id] ?: return
        val provided = services[id]?.takeIf { it.row == slot.row && !it.unloading }
        val present = provided != null
        val current = provided?.value
        if (present == slot.present && current === slot.obj) return
        slot.handle?.let(::retire)
        slot.obj = current
        slot.present = present
        slot.handle = null
        if (provided != null) {
            slot.generation = (generations[id] ?: 0) + 1
            generations[id] = slot.generation
            val handle = handleOf(id, slot.generation)
            slot.handle = handle
            if (slot.announced) slot.methods = provided.table.methods.toSet()
            handles[handle] = HandleEntry(id, slot.name, provided.value, provided.table, slot.methods, slot.row)
        }
        version++
        val session = session ?: return
        if (closing) return
        val handle = slot.handle
        if (!slot.announced) {
            session.notify("", "service", listOf(id, handle, version))
            return
        }
        // An announced service says whose it is and what it offers, and a row
        // loading answers once rutis has heard it (a refusal fails the row there).
        val methods = LinkedHashMap<String, Any?>()
        for (method in slot.methods ?: emptySet()) methods[method] = "async"
        val answered = session.announce("", "service", listOf(id, handle, version, linkedMapOf("row" to slot.row, "methods" to methods)))
        val row = rows[slot.row]
        if (row != null && row.loading) row.pending?.add(answered.thenApply { null })
    }

    private fun retire(handle: String) {
        val entry = handles[handle] ?: return
        entry.current = false
        if (entry.released) handles.remove(handle)
    }

    /**
     * The row of slot [id] unloaded: every handle on its objects, the current one and those it
     * replaced, says the service is gone (to a row holding it, an optional service leased at
     * start); the released ones are forgotten. A handle its row replaced while running keeps its
     * object until then, as a snapshot of a service does in Rust. `lock` is held.
     */
    internal fun gone(id: String) {
        val each = handles.entries.iterator()
        while (each.hasNext()) {
            val entry = each.next().value
            if (entry.id != id) continue
            entry.current = false
            entry.gone = true
            if (entry.released) each.remove()
        }
    }

    internal fun provide(row: Row, name: String, value: Any): () -> Unit {
        val table = Tables.serviceTable(value.javaClass)
            ?: throw IllegalArgumentException("rutis: provide $name: ${value.javaClass.name} is not a @RutisService class (no generated method table: apply the rutis-ksp processor)")
        val shape = row.plugin.provides[name]
        val type = shape?.type
        if (type != null && !type.isInstance(value)) {
            throw IllegalArgumentException("rutis: provide $name: ${value.javaClass.name} is not the ${type.name} provides declares")
        }
        val id = row.id(name)
        // The registration and its place on the unload stack are taken under
        // one lock, so an unload cannot come between them: either it starts
        // after both (its stack has the withdrawal, which runs at its place)
        // or it started before them (this row is no longer the loaded one, so
        // nothing is registered at all). Under two locks, an unload in
        // between takes a stack without this withdrawal: the registration
        // stays for good, hidden from every reader but still holding the name
        // against the next load of the row.
        var registered: Provided? = null
        // Whichever comes first, the returned function or the registration's
        // own entry on the unload stack, withdraws it; the other finds it gone
        // (or the name provided again, which it leaves alone).
        val withdraw: () -> Unit = {
            synchronized(lock) {
                if (registered != null && services[id] === registered) {
                    services.remove(id)
                    row.provided.remove(id)
                    refresh(id)
                }
            }
        }
        synchronized(lock) {
            if (rows[row.key] !== row || row.unloading) {
                // A task of an unloaded row providing: refused, or the
                // service would outlive its row and the next load find it
                // taken.
            } else {
                // The sentence every provider gives (#937): whose the name
                // is, and what to do.
                services[id]?.let { throw IllegalStateException(takenMessage(name, rows[it.row]?.name ?: it.row)) }
                if (row.own && far[id]?.methods != null) throw IllegalStateException(takenMessage(name, "the host"))
                val entry = Provided(row.key, value, shape, table)
                registered = entry
                services[id] = entry
                row.provided.add(id)
                if (row.own) {
                    share(row, id, value, table, shape)
                } else if (slots[id] == null && '#' !in name) {
                    // Not declared: announced, with its methods.
                    slots[id] = Slot(row.key, name, null, announced = true)
                    row.announced.add(id)
                }
                // The withdrawal is an entry of the unload stack, as an effect is:
                // a cleanup registered after this one runs before it and still
                // reads the service; one registered before runs after it and
                // does not. Never skipped by the deadline ([Step]).
                row.steps.add(Step({ withdraw() }, withdrawal = true))
                refresh(id)
            }
        }
        if (registered == null) {
            Report.line("rutis: row ${row.name} is not active: service $name is not provided")
            return {}
        }
        return withdraw
    }

    /** Shares the service `id` an application's own plugin provides: announced once rutis offers `services`; `lock` is held. */
    private fun share(row: Row, id: String, value: Any, table: ServiceTable<Any>, declared: ServiceShape?) {
        val shape = LinkedHashMap<String, String>()
        for (method in table.methods) shape[method] = "async"
        declared?.kinds?.let(shape::putAll)
        announcements++
        val service = Shared(row.key, row.plugin.name, value, table, shape, announcements)
        shared[id] = service
        if (servicesOffer != null) announce(id, service)
        reconcile()
    }

    /** Sends `services.announce` for `service`; `lock` is held. */
    private fun announce(id: String, service: Shared) {
        val session = session ?: return
        if (closing) return
        val frame = servicesAnnounce(service.plugin, id, service.value, service.table, service.shape, service.version)
        told("services.announce", frame) { error -> Report.line("rutis: cannot announce $id: ${Report.failure(error)}") }
    }

    /**
     * Sends `method` with `frame` now, in order, and awaits rutis's answer:
     * it answers with a result to await, and takes the frame (or refuses
     * it, which `refused` hears) once it is awaited.
     */
    /**
     * Sends `method` with `frame` to rutis; `refused` is told when rutis
     * refuses it. Returns a future completed once rutis answered (or the
     * call could not be sent, or the session ended).
     */
    private fun told(method: String, frame: Map<String, Any?>, refused: (Throwable) -> Unit): CompletableFuture<Unit> {
        val answered = CompletableFuture<Unit>()
        val session = session ?: return answered.also { it.complete(Unit) }
        val answer = try {
            session.send("", method, listOf(frame), false)
        } catch (_: Exception) {
            return answered.also { it.complete(Unit) }
        }
        installing.launch {
            try {
                answer()
            } catch (e: kotlinx.coroutines.CancellationException) {
                throw e
            } catch (e: Throwable) {
                if (!closing) refused(e)
            } finally {
                answered.complete(Unit)
            }
        }
        return answered
    }

    /** The withdrawals sent and not answered yet; `lock` is held to change it. */
    private val withdrawing = ArrayList<CompletableFuture<Unit>>()

    /**
     * rutis's offers (`link.offers`): every service shared is announced to
     * each new offer of `services`, as rutis nodes do; the first offer of
     * `events` lets an application's own plugins install.
     */
    internal fun offered(offers: Map<*, *>) = synchronized(lock) {
        val version = (offers["version"] as? Number)?.toLong() ?: 0
        if (version <= farOffers) return@synchronized
        farOffers = version
        val families = (offers["families"] as? List<*>).orEmpty()
        val offer = if ("services" in families) ((offers["since"] as? Map<*, *>)?.get("services") as? Number)?.toLong() ?: 0 else null
        if ("events" in families && !canInstall) {
            canInstall = true
            reconcile()
        }
        if (offer == servicesOffer) return@synchronized
        servicesOffer = offer
        if (offer != null && !canInstall) reconcile()
        if (offer != null) for ((id, service) in shared.entries.sortedBy { it.value.version }) announce(id, service)
    }

    /**
     * A service rutis announces or withdraws (`services.announce`,
     * `services.withdraw`): the newest version wins; the application's
     * plugins that inject it install or unload as it comes and goes.
     */
    internal fun heard(method: String, fields: Map<*, *>) = synchronized(lock) {
        val name = fields["name"] as? String ?: throw IllegalArgumentException("$method: no service name")
        val version = (fields["version"] as? Number)?.toLong() ?: 0
        val known = far[name]
        if (known != null && known.version >= version) return@synchronized
        if (method == "services.withdraw") {
            far[name] = FarService(version, null, emptyMap())
            reconcile()
            return@synchronized
        }
        services[name]?.let { throw IllegalStateException(takenMessage(name, rows[it.row]?.name ?: it.row)) }
        val methods = (fields["shape"] as? Map<*, *>).orEmpty().entries.associate { (k, v) -> k.toString() to (v as? String ?: "async") }
        val functions = (fields["service"] as? Map<*, *>).orEmpty().entries
            .mapNotNull { (k, v) -> (v as? arcships.rutis.advanced.RemoteFunction)?.let { k.toString() to it } }.toMap()
        far[name] = FarService(version, methods, functions)
        reconcile()
    }

    /** Whether the service `name` is there for an application's own plugin; `lock` is held. */
    private fun available(name: String): Boolean =
        services[name]?.takeUnless { it.unloading } != null || far[name]?.methods != null || hosts.containsKey(name)

    /** Offers services after greeting and installs eligible plugins as their dependencies become available. */
    fun install(plugins: List<Pair<Plugin, Any?>>) {
        val session = session ?: return
        val peer = session.greeting()
        synchronized(lock) {
            own = plugins
            waitingForEventsFrom = peer?.takeIf { "runtime" in it.capabilities && "node" !in it.capabilities }?.endpoint
        }
        session.notify("", "link.offers", listOf(linkOffers()))
        reconcile()
    }

    private val installing = kotlinx.coroutines.CoroutineScope(SupervisorJob() + Dispatchers.Default)

    /**
     * Brings the application's own plugins in line with the services there,
     * in order: one waiting whose injected services are all there loads, one
     * loaded that lacks one unloads (it loads again once they are back). A
     * plugin that fails is reported and waits until a service it injects
     * goes and comes back; the others go on. One coroutine at a time; called
     * with `lock` held or not.
     */
    private fun reconcile() {
        if (own.isEmpty()) return
        installing.launch { reconciling() }
    }

    private suspend fun reconciling() {
        synchronized(lock) {
            if (settling) return
            settling = true
        }
        while (true) {
            var messages = emptyList<String>()
            val next = synchronized(lock) {
                var found: Triple<Plugin, Any?, Boolean>? = null
                if (!closing) {
                    for ((plugin, config) in own) {
                        val ready = canInstall && plugin.inject.all(::available)
                        when (ownStates[plugin.name] ?: OwnState.Waiting) {
                            OwnState.Waiting -> if (ready) found = Triple(plugin, config, true)
                            OwnState.Loaded -> if (!ready) found = Triple(plugin, config, false)
                            OwnState.Failed -> if (!ready) ownStates[plugin.name] = OwnState.Waiting
                        }
                        if (found != null) break
                    }
                }
                if (found == null) {
                    if (!closing) messages = waitDiagnostics()
                    settling = false
                }
                found
            }
            messages.forEach(Report::line)
            if (next == null) return
            val (plugin, config, loading) = next
            val name = plugin.name
            if (loading) {
                try {
                    load(name, name, name, config, emptyMap(), emptyMap(), emptyList(), plugin = supported(plugin), own = true)
                    synchronized(lock) { ownStates[name] = OwnState.Loaded }
                } catch (e: Throwable) {
                    synchronized(lock) { ownStates[name] = OwnState.Failed }
                    if (e is kotlinx.coroutines.CancellationException) throw e
                    if (!closing) Report.line("rutis: plugin $name: ${Report.failure(e)}")
                }
            } else {
                runCatching { unload(name) }
                synchronized(lock) { ownStates[name] = OwnState.Waiting }
            }
        }
    }

    // ── Rows ─────────────────────────────────────────────────────

    /** Called under lock after the ready plugins have settled. */
    private fun waitDiagnostics(): List<String> {
        if (!servicesOnly) {
            val peer = waitingForEventsFrom ?: return emptyList()
            if (canInstall || servicesOffer == null) return emptyList()
            waitingForEventsFrom = null
            return listOf("rutis: waiting for $peer to provide events (for two apps, enable servicesOnly on both)")
        }
        return buildList {
            for ((plugin, _) in own) {
                val missing = plugin.inject.filterNot(::available).distinct().sorted()
                if (missing.isEmpty()) {
                    missingServices.remove(plugin.name)
                } else if (missingServices.put(plugin.name, missing) != missing) {
                    add("rutis: plugin ${plugin.name}: waiting for ${missing.joinToString(", ")}")
                }
            }
        }
    }

    /**
     * Loads row `key`, whose id in the configuration is `name`, running
     * `plugin`: the one `entry` names in this runtime, or a plugin definition
     * this runtime handed over (a copy, `entry` its name).
     */
    internal suspend fun load(
        key: String,
        name: String,
        entry: String,
        config: Any?,
        exports: Map<String, Map<String, String>>,
        isolate: Map<String, String>,
        scope: List<Scope>,
        inject: List<String> = emptyList(),
        plugin: Plugin = definition(entry),
        own: Boolean = false,
    ) {
        val row = Row(key, name.ifEmpty { key }, entry, plugin, config, exports, isolate, inject, scope, CallChain.current(), own)
        synchronized(lock) {
            if (closing) throw IllegalStateException("runtime is closing")
            if (rows.containsKey(key)) throw IllegalStateException("row $key is already loaded")
            for ((service, label) in isolate) scopedId(service, label, true)
            for (service in exports.keys) {
                if ('#' in service) throw IllegalArgumentException("service name $service cannot be projected")
                slots[row.id(service)]?.let { throw IllegalStateException(takenMessage(service, rows[it.row]?.name ?: it.row)) }
            }
            loaded++
            row.order = loaded
            rows[key] = row
            for ((service, methods) in exports) slots[row.id(service)] = Slot(key, service, methods.keys.toSet())
        }
        val failure = try {
            val decoded = decodeConfig(plugin, config, own)
            withContext(row.job + CallChain.element(row.chain)) {
                plugin.apply(Ctx(this@RuntimeState, row), decoded)
            }
            null
        } catch (e: Throwable) {
            e
        }
        if (failure != null) {
            try {
                unload(key)
            } catch (e: Throwable) {
                failure.addSuppressed(e)
            }
            throw failure
        }
        val pending = synchronized(lock) {
            for (service in exports.keys) refresh(row.id(service))
            val pending = row.pending ?: emptyList()
            row.pending = null
            row.loading = false
            pending
        }
        // rutis has published the announced services (or refused one, which
        // fails the row there) and registered the row's listeners before it
        // hears that the row loaded. A refused listener fails the load (§4.4).
        var refused: Throwable? = null
        for (wait in pending) {
            val error = wait.await()
            if (error != null && refused == null) refused = error
        }
        if (refused != null) {
            try {
                unload(key)
            } catch (e: Throwable) {
                refused.addSuppressed(e)
            }
            throw refused
        }
    }

    /**
     * The row's config decoded into the plugin's config type. A row of
     * rutis's: rutis checked it against the plugin's schema and filled its
     * defaults (docs/design-platform-cleanup-2026-10-28.md §7.5), so a
     * decoder error is the schema and the type disagreeing (config schema
     * design §3.3). An application's own plugin ([own]): nothing checked it;
     * a missing key takes its constructor default, and a decoder error names
     * the key as rutis's check words it.
     */
    private fun decodeConfig(plugin: Plugin, raw: Any?, own: Boolean): Any? {
        // No config: `{}` for a class (a nullable value gets null).
        val kind = plugin.config.descriptor.kind
        val structured = kind == kotlinx.serialization.descriptors.StructureKind.CLASS || kind == kotlinx.serialization.descriptors.StructureKind.OBJECT
        val absent = raw == null || raw === Undefined || raw == kotlinx.serialization.json.JsonNull
        val value = if (absent && structured) JsonObject(emptyMap()) else raw
        return try {
            RutisFormat.decode(plugin.config, value)
        } catch (e: Exception) {
            // Any failure of decoding (the decoder's, or an `init` check of
            // the type's): one sentence, as in Swift.
            if (e is kotlinx.coroutines.CancellationException) throw e
            val path = DecodePaths.of(e)
            val problem = (if (own) ConfigText.problem(plugin.config.descriptor, value, path, e) else null)
                ?: "is not a value the plugin accepts"
            val message = "${DecodePaths.text(path)} $problem"
            throw arcships.rutis.RutisException(
                "BindingError",
                "config: $message",
                code = "bad-config",
                data = mapOf("issues" to listOf(mapOf("path" to path, "message" to message))),
            )
        }
    }

    /**
     * Unloads row `key`. Returns false when it gave up (listeners or
     * cleanups still running at the deadline); a failing cleanup does not
     * stop the others, and the first failure is thrown once they ran.
     */
    internal suspend fun unload(key: String, deadlineNanos: Long? = null): Boolean {
        val (done, failure) = unloadRow(key, deadlineNanos)
        failure?.let { throw it }
        return done
    }

    /** How a row unloaded: whether it finished in time, and its cleanups' failure. */
    private data class Unloaded(val done: Boolean, val failure: Throwable?)

    private suspend fun unloadRow(key: String, deadlineNanos: Long?): Unloaded {
        val row = synchronized(lock) {
            val row = rows[key] ?: return Unloaded(true, null)
            if (row.unloading) return Unloaded(true, null)
            // Its listeners are off the table at once. The row itself stays
            // loaded until its unload stack ends, so the emissions its
            // cleanups make still reach the other rows (§7.1).
            row.unloading = true
            EventsRuntime.forgetListeners(this, row)
            // From here on no other row sees what this one provides; it still
            // does, until each withdrawal's place on the unload stack comes
            // (as Rust's read_binding_as). rutis hears the withdrawals now,
            // before the row is gone from it.
            for (id in row.provided.toList()) {
                val existing = services[id]
                if (existing != null && existing.row == key) {
                    existing.unloading = true
                    refresh(id)
                }
            }
            val ids = row.announced.toMutableList()
            for (service in row.exports.keys) ids.add(row.id(service))
            for (id in ids) {
                val slot = slots[id]
                if (slot != null && slot.row == key) {
                    slots.remove(id)
                    gone(id)
                }
            }
            row.announced.clear()
            row
        }
        fun leftMillis(): Long? = deadlineNanos?.let { ((it - System.nanoTime()) / 1_000_000).coerceAtLeast(0) }
        // What a wait before the stack may take has its own cap, the shutdown
        // budget (§7.1) — not the caller's deadline: a caller with a large
        // budget cannot make one wait run for it, and a caller with a small
        // one cancels the row from outside (`dispose`'s `withTimeoutOrNull`),
        // which the `finally` below turns into the same withdrawals having
        // run.
        val waitBudget = shutdownMillis
        var failure: Throwable? = null
        var gaveUp = false
        var gaveUpCleanups = false
        fun noteGaveUp() {
            if (!gaveUpCleanups) {
                Report.line("rutis: gave up the cleanups of row ${row.name}")
                gaveUpCleanups = true
            }
            gaveUp = true
        }
        fun failing(e: Throwable) {
            val had = failure
            if (had == null) failure = e else had.addSuppressed(e)
        }
        // Taken before the waits: once the row left `rows`, nothing can join
        // its stack any more (a task providing or registering a cleanup finds
        // it gone), so the waits cannot add to it.
        val steps = synchronized(lock) { ArrayList(row.steps).also { row.steps.clear() } }.asReversed()
        var next = 0
        // Everything that suspends is inside the protection, the waits before
        // the stack included: this coroutine ends either at the deadline or
        // cancelled from outside (`dispose` bounds a whole row with its own
        // timeout, which can land on any suspension point — a listener still
        // running, a row's task still joining), and the withdrawals must run
        // in every case: one skipped keeps the service registered and the
        // name taken for the row's next load.
        try {
            // rutis answers the withdrawals of its services before it cleans
            // up (an application's own plugin), within the deadline.
            val withdrawals = synchronized(lock) {
                withdrawing.removeAll { it.isDone }
                // A services-only peer may already have stopped behind a relay. Its
                // acknowledgement cannot own this app's cleanup deadline. shutdown()
                // still flushes the queued withdrawals before closing the channel.
                if (servicesOnly && closing) emptyList() else ArrayList(withdrawing)
            }
            if (withdrawals.isNotEmpty()) {
                withTimeoutOrNull(waitBudget) { withdrawals.forEach { it.await() } }
            }
            // The row's coroutines are cancelled; its running listeners waited
            // for, at most the shutdown deadline (§7.1); then its cleanups run,
            // latest first.
            row.job.cancel()
            val budget = waitBudget
            val listened = if (deadlineNanos == null) {
                row.listening.await(budget)
            } else {
                withTimeoutOrNull(budget) {
                    runInterruptible(Dispatchers.IO) { row.listening.await(budget) }
                } ?: false
            }
            gaveUp = !listened
            if (!listened) {
                Report.line("rutis: listeners of row ${row.name} still running after ${Shutdown.shown(budget)}s; unloading anyway")
            }
            val joinBudget = waitBudget
            if (joinBudget > 0) withTimeoutOrNull(joinBudget) { row.job.cancelAndJoin() }
            while (next < steps.size) {
                val step = steps[next]
                if (step.withdrawal) {
                    // No deadline applies: a withdrawal does not suspend, and
                    // skipping it would leave the service registered and its
                    // name taken (see Step). Run even when the cleanups ran
                    // out of time, at its place in the stack.
                    try {
                        step.run()
                    } catch (e: Throwable) {
                        failing(e)
                    }
                    next++
                    continue
                }
                val left = leftMillis()
                if (deadlineNanos != null && left == 0L) {
                    noteGaveUp()
                    next++
                    continue
                }
                try {
                    val done = if (deadlineNanos == null) {
                        withContext(CallChain.element(row.chain)) { step.run() }
                        true
                    } else {
                        withTimeoutOrNull(left!!) {
                            withContext(CallChain.element(row.chain)) { step.run() }
                        } != null
                    }
                    if (!done) noteGaveUp()
                } catch (e: kotlinx.coroutines.CancellationException) {
                    // The caller is going away: the withdrawals below still
                    // run (in the `finally`), so the row leaves nothing
                    // registered behind.
                    throw e
                } catch (e: Throwable) {
                    failing(e)
                }
                next++
            }
        } finally {
            withContext(NonCancellable) {
                for (i in next until steps.size) {
                    val step = steps[i]
                    if (!step.withdrawal) continue
                    try {
                        step.run()
                    } catch (e: Throwable) {
                        failing(e)
                    }
                }
                // Its cleanups may emit, or register listeners: both stop here
                // (§7.1). The remove goes with it: a row that ran out of time
                // is gone all the same.
                synchronized(lock) {
                    if (rows[key] === row) rows.remove(key)
                    EventsRuntime.forgetListeners(this@RuntimeState, row)
                }
            }
        }
        return Unloaded(!gaveUp, failure)
    }

    internal suspend fun update(key: String, config: Any?) {
        // A row on its unload stack is on its way out: as for one already
        // gone, `rows.update` says it is not loaded.
        val row = synchronized(lock) {
            val row = rows[key]?.takeUnless { it.unloading } ?: throw IllegalStateException("row $key is not loaded")
            // The host keeps the row (`rows.update`), so its table still has
            // the old listeners until the unload's `events.off`: a call it
            // picked for one answers nothing (#1138).
            EventsRuntime.announcedGone(this, byId.values.filter { it.row === row }.map { it.id })
            row
        }
        // Leaf plugins have no volatile fields: a new config restarts the row.
        unload(key)
        load(key, row.name, row.entry, config, row.exports, row.isolate, row.scope, row.inject, row.plugin)
    }

    /** Registers a cleanup if `row` is still the loaded row with `key`. */
    internal fun addCleanup(row: Row, cleanup: suspend () -> Unit): Boolean = synchronized(lock) {
        if (rows[row.key] !== row || row.unloading) return false
        row.steps.add(Step(cleanup))
        true
    }

    /**
     * Unloads every row, latest first. Returns false when it gave up
     * cleanups at the deadline. The deadline bounds waiting for listeners
     * and suspending cleanups; a cleanup that blocks its thread without
     * suspending cannot be interrupted, so plugins should not do that.
     * Only the deadline gives up: a failing cleanup is reported and the
     * other rows still unload.
     */
    suspend fun dispose(budgetMillis: Long? = null): Boolean {
        val ordered = synchronized(lock) { rows.values.sortedBy { it.order } }
        val deadline = budgetMillis?.let { System.nanoTime() + it * 1_000_000 }
        var all = true
        for (row in ordered.asReversed()) {
            val left = deadline?.let { ((it - System.nanoTime()) / 1_000_000).coerceAtLeast(0) }
            if (deadline != null && left == 0L) {
                System.err.println("rutis: gave up the cleanups of row ${row.name} and those after it")
                return false
            }
            val outcome = if (deadline == null) {
                unloadRow(row.key, null)
            } else {
                withTimeoutOrNull(left!!) { unloadRow(row.key, deadline) } ?: Unloaded(false, null)
            }
            outcome.failure?.let {
                System.err.println("rutis: a cleanup of row ${row.name} failed: ${Report.failure(it)}")
            }
            if (!outcome.done) {
                all = false
                // Without a deadline every row has its own budget: go on.
                if (deadline != null) {
                    System.err.println("rutis: gave up the cleanups of row ${row.name} and those after it")
                    return false
                }
            }
        }
        return all
    }

    // ── Dispatch ─────────────────────────────────────────────────

    /** Serves `invoke`: a control operation (target "") or a method of an exported service object. */
    suspend fun dispatch(target: String, method: String, args: List<Any?>): Any? {
        if (closing) throw IllegalStateException("runtime is closing")
        if (target.isEmpty()) return Control.control(this, method, args)
        val entry = synchronized(lock) { handles[target]?.also(::current) } ?: throw IllegalArgumentException("unknown or released service object ${printable(target)}")
        val methods = entry.methods
        if ((methods != null && method !in methods) || method !in entry.table.methods) {
            throw noMethod(entry.name, method, methods ?: entry.table.methods,
                provider = rows[entry.row]?.name ?: entry.row.ifEmpty { null })
        }
        return entry.table.serve(entry.obj, method, args, entry.name)
    }

    /**
     * Refuses a handle whose row unloaded ([gone]), kept until rutis releases
     * it: a caller still holding it (an optional service, leased at start) is
     * told the service is gone. One its row replaced while running keeps its
     * object. `lock` is held.
     */
    private fun current(entry: HandleEntry) {
        if (entry.gone) {
            throw RutisException(RutisException.BINDING_ERROR, "service ${entry.name} is not available", "unavailable", mapOf("service" to entry.name))
        }
    }

    internal fun released(handle: String) = synchronized(lock) {
        val entry = handles[handle] ?: return@synchronized
        entry.released = true
        if (!entry.current) handles.remove(handle)
    }

    internal fun property(handle: String, property: String): Any? {
        val entry = synchronized(lock) { handles[handle]?.also(::current) } ?: throw IllegalArgumentException("unknown or released service object ${printable(handle)}")
        throw IllegalArgumentException("no property $property of ${printable(entry.id)}: a service's methods cross, not its fields")
    }

    /** What a plugin definition this runtime handed over declares (`plugins.read`), with its name. */
    internal fun describeDefinition(value: Any?): Map<String, Any?> {
        val plugin = value as? Plugin ?: throw IllegalArgumentException("not a plugin definition: expected a Rutis.define result, got ${arcships.rutis.internal.peer.describe(value)}")
        return linkedMapOf<String, Any?>("name" to plugin.name) + describe(supported(plugin))
    }

    /** The plugin's declarations, as `rows.schema` answers them. */
    internal fun describe(plugin: Plugin): Map<String, Any?> = linkedMapOf(
        "config" to (plugin.schema ?: kotlinx.serialization.json.JsonNull),
        "inject" to plugin.inject,
        "optional" to plugin.optional,
        "provides" to LinkedHashMap<String, Any?>().apply { for ((name, shape) in plugin.provides) put(name, LinkedHashMap<String, Any?>(shape.kinds)) },
        "version" to null,
        // Every plugin of this SDK may provide services `provides` does not
        // list: they reach rutis by themselves.
        "announces" to true,
    )

}
