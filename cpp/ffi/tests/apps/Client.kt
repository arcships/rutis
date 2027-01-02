import arcships.rutis.host.*
import kotlinx.serialization.json.*

private fun rows(n: Int) = listOf(buildJsonObject {
    put("id", "foreign")
    put("name", "py:plugin")
    putJsonObject("config") { put("n", n) }
})

fun main() {
    val ffi = RutisFFI.load(System.getenv("RUTIS_FFI_LIB"))
    repeat(2) {
        RutisHost.start(ffi, HostStartOptions(configPath = "rutis.json")).use { host ->
            check(host.waitReady(10000))
            val caller = Thread.currentThread()
            val inputs = mutableListOf<String>()
            host.watchIterator(HostWatchOptions(errors = false), 3000).use { watch ->
                host.registerService("feedback", listOf("echo")) { method, payload ->
                    check(Thread.currentThread() === caller && method == "echo")
                    inputs.add(payload.decodeToString())
                    "host:".encodeToByteArray() + payload
                }
                for (n in listOf(41, 42)) {
                    host.reconcile(rows(n))
                    check(watch.next() is HostWatchEvent.LoaderChanged)
                    check(host.call("foreign", "read").result == JsonPrimitive("host:$n"))
                }
                val rejected = runCatching { host.reconcile(rows(13)) }.exceptionOrNull()
                check(rejected is RutisFFIException && rejected.message.orEmpty().contains("candidate refused"))
                check(host.call("foreign", "read").result == JsonPrimitive("host:42"))
                check(inputs == listOf("41", "42", "42"))
                host.reconcile(emptyList())
                check(watch.next() is HostWatchEvent.LoaderChanged)
                host.unregisterService("feedback")
                check(host.shutdown(5000).clean)
                check(!watch.hasNext())
            }
        }
    }
    println("ok " + ProcessHandle.current().pid())
}
