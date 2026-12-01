// Published caller signatures. Keep this source fixed when upgrading the SDK.
package compatibility.v0251

import arcships.rutis.Plugin
import arcships.rutis.RutisApp

object AppCaller0251 {
    fun hosted(plugins: List<Plugin>, configs: Map<String, Any?>, address: String): RutisApp =
        RutisApp(plugins = plugins, configs = configs, connect = address, id = "pad", token = "secret", peer = "test", log = {})

    fun listen(plugin: Plugin, log: (String) -> Unit): RutisApp =
        RutisApp(plugins = listOf(plugin), listen = "ws://127.0.0.1:0/rutis", id = "pad", token = "secret", servicesOnly = true, log = log)

    fun dial(plugin: Plugin, address: String): RutisApp =
        RutisApp(plugins = listOf(plugin), connect = address, id = "phone", token = "secret", servicesOnly = true)
}
