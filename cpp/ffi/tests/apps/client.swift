import Foundation
import RutisHost

func rows(_ n: Int64) -> [JSONValue] {
    [.object(["id": .string("foreign"), "name": .string("py:plugin"),
              "config": .object(["n": .int(n)])])]
}

@main struct Client {
    static func main() async throws {
        for _ in 0..<2 {
            let host = try RutisHost.start(configPath: "rutis.json").host
            defer { host.close() }
            let ready = try host.waitReady(timeoutMs: 10000)
            precondition(ready.ready)
            let stream = try host.watch(HostWatchOptions(errors: false))
            var watch = stream.makeAsyncIterator()
            try host.registerService(name: "feedback", methods: ["echo"]) { method, payload in
                precondition(method == "echo")
                return Array("host:".utf8) + payload
            }
            for n in [Int64(41), 42] {
                _ = try host.reconcile(rows: rows(n))
                guard case .loaderChanged? = try await watch.next() else { fatalError("missing reload") }
                let reply = try host.call(service: "foreign", method: "read")
                precondition(reply.result == .string("host:\(n)"))
            }
            do {
                _ = try host.reconcile(rows: rows(13))
                fatalError("invalid candidate accepted")
            } catch let error as FFIError {
                precondition(error.message.contains("candidate refused"))
            }
            let retained = try host.call(service: "foreign", method: "read")
            precondition(retained.result == .string("host:42"))
            _ = try host.reconcile(rows: [])
            guard case .loaderChanged? = try await watch.next() else { fatalError("missing removal") }
            try host.unregisterService("feedback")
            let stopped = try host.shutdown(deadlineMs: 5000)
            precondition(stopped.clean)
            let end = try await watch.next()
            precondition(end == nil)
        }
        print("ok", ProcessInfo.processInfo.processIdentifier)
    }
}
