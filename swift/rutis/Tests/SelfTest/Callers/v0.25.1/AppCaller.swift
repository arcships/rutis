// Published caller signatures. Keep this source fixed when upgrading the SDK.
import Rutis

enum AppCaller0251 {
    static func hosted(_ plugins: [Rutis.Definition], configs: [String: any Encodable], address: String,
                       log: @escaping @Sendable (String) -> Void) -> RutisApp {
        RutisApp(plugins: plugins, configs: configs, connect: address, id: "pad", token: "secret", peer: "test", log: log)
    }

    static func listen(_ plugin: Rutis.Definition, log: @escaping @Sendable (String) -> Void) -> RutisApp {
        RutisApp(plugins: [plugin], listen: "ws://127.0.0.1:0/rutis", id: "pad", token: "secret", servicesOnly: true, log: log)
    }

    static func dial(_ plugin: Rutis.Definition, address: String) -> RutisApp {
        RutisApp(plugins: [plugin], connect: address, id: "phone", token: "secret", servicesOnly: true)
    }
}
