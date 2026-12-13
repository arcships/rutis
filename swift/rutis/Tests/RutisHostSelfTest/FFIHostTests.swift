import Foundation
import RutisHost
#if canImport(Darwin)
import Darwin
#elseif canImport(Glibc)
import Glibc
#endif

private struct TestFailure: Error, CustomStringConvertible {
    let message: String
    let file: StaticString
    let line: UInt
    var description: String { "\(file):\(line): \(message)" }
}

private func expect(
    _ condition: Bool,
    _ message: @autoclosure () -> String = "expectation failed",
    file: StaticString = #fileID,
    line: UInt = #line
) throws {
    if !condition {
        throw TestFailure(message: message(), file: file, line: line)
    }
}

private func expectEqual<T: Equatable>(
    _ lhs: T,
    _ rhs: T,
    _ message: @autoclosure () -> String = "",
    file: StaticString = #fileID,
    line: UInt = #line
) throws {
    if lhs != rhs {
        let extra = message()
        let suffix = extra.isEmpty ? "" : " (\(extra))"
        throw TestFailure(message: "\(lhs) != \(rhs)\(suffix)", file: file, line: line)
    }
}

private final class AtomicCounter: @unchecked Sendable {
    // `@unchecked Sendable`: `lock` serializes all reads and writes to `value`.
    private let lock = NSLock()
    private var value: Int = 0

    func increment() -> Int {
        lock.lock()
        defer { lock.unlock() }
        value += 1
        return value
    }

    var current: Int {
        lock.lock()
        defer { lock.unlock() }
        return value
    }
}

private final class LockedListenerSlot: @unchecked Sendable {
    // `@unchecked Sendable`: `lock` guards `listenerID` across registration and reentrant callback.
    private let lock = NSLock()
    private var listenerID: UInt64 = 0

    func set(_ id: UInt64) {
        lock.lock()
        listenerID = id
        lock.unlock()
    }

    func get() -> UInt64 {
        lock.lock()
        defer { lock.unlock() }
        return listenerID
    }
}

public enum FFIHostTestSuite {
    public static func testABIVersionManifestAndPing() throws {
        let lib = try RutisFFILibrary.default()
        try expectEqual(lib.abiVersion(), 1, "ABI version must be 1")
        try expectEqual(lib.abiVersion(), RutisABI.version)

        let manifestText = lib.manifestJSON()
        let manifestData = Data(manifestText.utf8)
        let manifest = try JSONDecoder().decode(JSONValue.self, from: manifestData)
        try expectEqual(manifest["abi_version"]?.intValue, 1)
        let digest = try expectUnwrap(manifest["digest"]?.stringValue, "manifest digest")
        try expectEqual(digest.count, 64, "SHA-256 hex digest length")
        let ops = try expectUnwrap(manifest["ops"]?.arrayValue, "manifest ops")
        try expectEqual(ops.count, 22, "expected 22 canonical ops")

        let pong = try lib.ping()
        try expectEqual(pong.abiVersion, 1)
        try expectEqual(pong.opsVersion, RutisABI.opsVersion)
        try expectEqual(pong.manifestDigest, digest)
    }

    public static func testStructuredErrorsAndConcurrentIsolation() async throws {
        let lib = try RutisFFILibrary.default()

        try await withThrowingTaskGroup(of: Void.self) { group in
            for worker in 0..<8 {
                group.addTask {
                    for round in 0..<20 {
                        let expectedCode: FFIErrorCode
                        do {
                            switch (worker + round) % 4 {
                            case 0:
                                expectedCode = .invalidOp
                                _ = try lib.callRaw(handle: 0, op: "unknown.op", paramsJSON: "{}")
                            case 1:
                                expectedCode = .invalidParams
                                _ = try lib.callRaw(handle: 0, op: RutisABI.Op.systemPing, paramsJSON: #"{"bad":1}"#)
                            case 2:
                                expectedCode = .invalidHandle
                                _ = try lib.callRaw(handle: 999_999, op: RutisABI.Op.hostStatus, paramsJSON: "{}")
                            default:
                                expectedCode = .modeMismatch
                                _ = try lib.callRaw(handle: 0, op: RutisABI.Op.hostWatch, paramsJSON: "{}")
                            }
                            throw TestFailure(message: "expected FFIError", file: #fileID, line: #line)
                        } catch let err as FFIError {
                            try expectEqual(err.errorCode, expectedCode, "worker \(worker) round \(round)")
                            try expect(!err.message.isEmpty, "error message non-empty")
                            let parsed = try JSONDecoder().decode(JSONValue.self, from: Data(err.rawJSON.utf8))
                            try expectEqual(parsed["code"]?.intValue, Int64(expectedCode.rawValue))
                        }
                    }
                }
            }
            for try await _ in group {}
        }
    }

    public static func testBatchCodecFraming() throws {
        let frames: [[UInt8]] = [
            Array("alpha".utf8),
            [],
            [0x00, 0x01, 0xFE, 0xFF],
            Array("frame-four".utf8),
        ]
        let packed = BatchCodec.packBatch(frames)
        let unpacked = try BatchCodec.unpackBatch(packed)
        try expectEqual(unpacked, frames)

        do {
            _ = try BatchCodec.unpackBatch([0x01, 0x02])
            throw TestFailure(message: "expected truncated header failure", file: #fileID, line: #line)
        } catch let err as FFIError {
            try expectEqual(err.errorCode, .invalidParams)
        }

        do {
            _ = try BatchCodec.unpackBatch([0x05, 0x00, 0x00, 0x00, 0xAA, 0xBB])
            throw TestFailure(message: "expected truncated payload failure", file: #fileID, line: #line)
        } catch let err as FFIError {
            try expectEqual(err.errorCode, .invalidParams)
        }
    }

    public static func testMemoryChannelDataPlane() throws {
        let (left, right) = try NativeChannel.memoryPair()
        try verifyChannelRoundtrip(left: left, right: right)

        // Rejected close surfaces CHANNEL_REJECTED (4002) on peer recv.
        let (rejLeft, rejRight) = try NativeChannel.memoryPair()
        try rejLeft.close(.rejected("unauthorized"))
        do {
            _ = try rejRight.recv(timeoutMs: 500)
            throw TestFailure(message: "expected CHANNEL_REJECTED", file: #fileID, line: #line)
        } catch let err as FFIError {
            try expectEqual(err.errorCode, .channelRejected)
        }
    }

    public static func testSHMChannelDataPlane() throws {
        let (left, right) = try NativeChannel.shmPair(ringCapacity: 65_536)
        try verifyChannelRoundtrip(left: left, right: right)
    }

    private static func verifyChannelRoundtrip(left: NativeChannel, right: NativeChannel) throws {
        // Non-blocking drain on empty open channel returns empty list.
        let emptyDrain = try right.tryRecvBatch(maxFrames: 16, maxBytes: 65_536)
        try expectEqual(emptyDrain, [])

        // Single send + recv.
        let first = Array("hello-rutis-swift".utf8)
        try left.send(first)
        let received = try right.recv(timeoutMs: 500)
        try expectEqual(received, first)

        // recvInto with undersized buffer must throw BUFFER_TOO_SMALL and preserve frame unread.
        let payload = Array("zero-loss-caller-buffer-frame".utf8)
        try left.send(payload)
        var small = [UInt8](repeating: 0, count: 4)
        var needed = 0
        do {
            _ = try right.recvInto(&small, timeoutMs: 500)
            throw TestFailure(message: "expected BUFFER_TOO_SMALL", file: #fileID, line: #line)
        } catch let err as FFIError {
            try expectEqual(err.errorCode, .bufferTooSmall)
            needed = try expectUnwrap(err.neededBytes, "neededBytes must be set")
            try expectEqual(needed, payload.count)
        }

        var exact = [UInt8](repeating: 0, count: needed)
        let outcome = try right.recvInto(&exact, timeoutMs: 500)
        try expectEqual(outcome, .frame(payload.count))
        try expectEqual(Array(exact.prefix(payload.count)), payload)

        // sendBatch + recvBatch + tryRecvBatch.
        let batch: [[UInt8]] = [
            Array("b1".utf8),
            Array("batch-two".utf8),
            Array("b3".utf8),
        ]
        let sentCount = try left.sendBatch(batch)
        try expectEqual(sentCount, 3)

        let drained = try right.recvBatch(timeoutMs: 500, maxFrames: 64, maxBytes: 65_536)
        try expectEqual(drained, batch)

        let extra: [[UInt8]] = [Array("nb1".utf8), Array("nb2".utf8)]
        _ = try left.sendBatch(extra)
        var collected: [[UInt8]] = []
        for _ in 0..<20 {
            if let chunk = try right.tryRecvBatch(maxFrames: 64, maxBytes: 65_536) {
                collected.append(contentsOf: chunk)
            }
            if collected.count == extra.count { break }
            Thread.sleep(forTimeInterval: 0.005)
        }
        try expectEqual(collected, extra)

        // Clean close yields EOF (nil from recv / .eof from recvInto / nil from tryRecvBatch).
        try left.close(.done)
        try expectEqual(try right.recv(timeoutMs: 500), nil)
        try expectEqual(try right.recvInto(&exact, timeoutMs: 500), .eof)
        try expectEqual(try right.tryRecvBatch(maxFrames: 8, maxBytes: 4096), nil)
    }

    public static func testEmbeddedHostLifecycleAndWatch() async throws {
        let started = try RutisHost.start(
            config: .object(["id": .string("swift-host")]),
            localRuntime: LocalRuntimeSpec(name: "swift"),
            transport: .memory
        )
        let host = started.host
        try expectEqual(started.id, "swift-host")
        let localChannel = try expectUnwrap(started.localChannel, "localRuntime channel expected")
        try localChannel.close(.done)

        // Open additional SHM session channel directly into host.
        let extraChannel = try host.openChannel(transport: .shm, shmRingCapacity: 65_536)
        try extraChannel.close(.done)

        // Reconcile empty row list.
        let reconcileReport = try host.reconcile(rows: [])
        try expect(reconcileReport.failures.isEmpty, "reconcile failures empty")

        // Imperative edit: create disabled row -> inspect entries -> update -> remove.
        let created = try host.edit(.create(
            id: "swift-probe",
            name: "swift-probe-plugin",
            config: .object(["level": .int(1)]),
            disabled: true
        ))
        try expectEqual(created.id, "swift-probe")

        let entries = try host.entries(id: "swift-probe")
        try expectEqual(entries.entries.count, 1)
        try expectEqual(entries.entries[0].id, "swift-probe")
        try expectEqual(entries.entries[0].status, "disabled")

        _ = try host.edit(.update(id: "swift-probe", config: .object(["level": .int(2)])))
        let updated = try host.entries(id: "swift-probe")
        try expectEqual(updated.entries[0].options["config"]?["level"]?.intValue, 2)

        _ = try host.edit(.remove(id: "swift-probe", timeoutMs: 1000))
        let afterRemove = try host.entries(id: "swift-probe")
        try expect(afterRemove.entries.isEmpty, "entry removed")

        // Status, diagnostics, check.
        let status = try host.status()
        try expect(!status.text.isEmpty, "status text non-empty")

        let diag = try host.diagnostics(includeObservability: true, includeSites: true)
        try expectEqual(diag.shuttingDown, false)
        try expect(diag.observability != nil, "observability summary requested")

        let check = try host.check(rows: [])
        try expectEqual(check.ok, true)

        // Watch AsyncThrowingStream + Task cancellation triggering rutis_abort.
        let stream = try host.watch(HostWatchOptions(loader: true, services: false, fibers: false, errors: true))
        let receivedFirst = AtomicCounter()
        let watchTask = Task { () throws -> Int in
            var count = 0
            for try await event in stream {
                if case .loaderChanged = event {
                    count += 1
                    _ = receivedFirst.increment()
                }
            }
            return count
        }

        // Give the watch stream a brief moment to register its listener, then reconcile.
        try await Task.sleep(nanoseconds: 25_000_000)
        _ = try host.reconcile(rows: [])

        for _ in 0..<80 {
            if receivedFirst.current >= 1 { break }
            try await Task.sleep(nanoseconds: 10_000_000)
        }
        try expect(receivedFirst.current >= 1, "expected at least one loaderChanged watch event")

        watchTask.cancel()
        let eventCount = try await watchTask.value
        try expect(eventCount >= 1, "watch task exited cleanly after cancellation")

        let shutdown = try host.shutdown(deadlineMs: 2000)
        try expectEqual(shutdown.clean, true)
    }

    public static func testFastEventBusAndServiceBridge() throws {
        let started = try RutisHost.start(config: .object(["id": .string("swift-fast-host")]))
        let host = started.host

        let emitHits = AtomicCounter()
        let bailSlot = LockedListenerSlot()

        let auditToken = try host.onSync(event: "audit/log") { _ in
            _ = emitHits.increment()
            return nil
        }

        let bailToken = try host.onSync(event: "auth/check") { payload in
            try host.emit(event: "audit/log", payload: payload)
            try host.off(bailSlot.get())
            return Array("ok:".utf8) + payload
        }
        bailSlot.set(bailToken.id)

        // Verify BUFFER_TOO_SMALL on bailInto with a deterministic listener.
        let echoToken = try host.onSync(event: "echo/fast") { payload in
            Array("re:".utf8) + payload
        }
        var tinyBail = [UInt8](repeating: 0, count: 2)
        do {
            _ = try host.bailInto(event: "echo/fast", payload: Array("abc".utf8), into: &tinyBail)
            throw TestFailure(message: "expected BUFFER_TOO_SMALL on bailInto", file: #fileID, line: #line)
        } catch let err as FFIError {
            try expectEqual(err.errorCode, .bufferTooSmall)
            try expectEqual(err.neededBytes, 6)
        }
        try host.off(echoToken.id)

        // Check reentrant emit + self-off via bailInto.
        var out = [UInt8](repeating: 0, count: 64)
        let tokenBytes = Array("token".utf8)
        let n = try expectUnwrap(try host.bailInto(event: "auth/check", payload: tokenBytes, into: &out), "bail result")
        try expectEqual(Array(out.prefix(n)), Array("ok:token".utf8))

        for _ in 0..<60 {
            if emitHits.current == 1 { break }
            Thread.sleep(forTimeInterval: 0.005)
        }
        try expectEqual(emitHits.current, 1, "reentrant emit delivered to audit/log")

        // Second bail after self-off returns nil.
        let second = try host.bailInto(event: "auth/check", payload: tokenBytes, into: &out)
        try expectEqual(second, nil)
        try host.off(auditToken.id)

        // Register fast native service -> visible in host.status(), callable via callServiceInto & host.call.
        let svcToken = try host.registerService(name: "kv") { method, payload in
            guard method == "echo" else {
                throw FFIError.local(code: .noMethod, message: "unknown method \(method)")
            }
            return Array("kv:".utf8) + payload
        }

        let status = try host.status()
        try expect(status.services.contains(where: { $0.name == "kv" }), "fast service must appear in host.status()")

        var tiny = [UInt8](repeating: 0, count: 2)
        var needed = 0
        do {
            _ = try host.callServiceInto(service: "kv", method: "echo", payload: Array("ping".utf8), into: &tiny)
            throw TestFailure(message: "expected BUFFER_TOO_SMALL", file: #fileID, line: #line)
        } catch let err as FFIError {
            try expectEqual(err.errorCode, .bufferTooSmall)
            needed = try expectUnwrap(err.neededBytes, "neededBytes expected")
            try expectEqual(needed, 7)
        }

        var exact = [UInt8](repeating: 0, count: needed)
        let got = try host.callServiceInto(service: "kv", method: "echo", payload: Array("ping".utf8), into: &exact)
        try expectEqual(got, 7)
        try expectEqual(Array(exact.prefix(got)), Array("kv:ping".utf8))

        let rpc = try host.call(service: "kv", method: "echo", args: [.string("json-arg")])
        try expectEqual(rpc.result, .string(#"kv:"json-arg""#))

        try host.unregisterService(svcToken.name)
        do {
            _ = try host.callServiceInto(service: "kv", method: "echo", payload: Array("ping".utf8), into: &exact)
            throw TestFailure(message: "expected SERVICE_NOT_FOUND", file: #fileID, line: #line)
        } catch let err as FFIError {
            try expectEqual(err.errorCode, .serviceNotFound)
        }

        let shutdown = try host.shutdown(deadlineMs: 2000)
        try expectEqual(shutdown.clean, true)
    }

    public static func testDropAndDeinitWithoutShutdownTerminateRuntimeProcesses() throws {
        let repo = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
            .deletingLastPathComponent()
        let fm = FileManager.default
        let tmp = fm.temporaryDirectory.appendingPathComponent("rutis-swift-drop-\(UUID().uuidString)")
        try fm.createDirectory(at: tmp, withIntermediateDirectories: true)
        // The Node runtime refuses to start without a package.json in the project dir (2002).
        try Data("{\"name\":\"rutis-drop-reap\",\"private\":true}\n".utf8)
            .write(to: tmp.appendingPathComponent("package.json"))
        defer { try? fm.removeItem(at: tmp) }

        guard let (rtName, runtimesConfig) = detectRuntimeConfig(repo: repo, projectDir: tmp.path) else {
            // Fallback when no external runtime is on PATH: verify drop() releases the handle without shutdown().
            let started = try RutisHost.start(config: .object(["id": .string("swift-drop-no-rt")]))
            started.host.drop()
            do {
                _ = try started.host.status()
                throw TestFailure(message: "expected INVALID_HANDLE after drop()", file: #fileID, line: #line)
            } catch let err as FFIError {
                try expectEqual(err.errorCode, .invalidHandle)
            }
            return
        }

        // 1) Explicit drop() without shutdown().
        let host1 = try RutisHost.start(
            config: .object([
                "id": .string("swift-drop-reap"),
                "runtimes": runtimesConfig,
            ])
        ).host
        _ = try host1.waitReady(timeoutMs: 15_000)
        let pid1 = try expectUnwrap(
            host1.status().runtimes.first(where: { $0.name == rtName })?.pid,
            "live \(rtName) runtime pid before drop()"
        )
        try expect(pidIsAlive(pid1), "\(rtName) pid \(pid1) must be alive before drop()")
        host1.drop()
        try expect(!pidIsAlive(pid1), "\(rtName) pid \(pid1) leaked after drop() without shutdown()")

        // 2) ARC deinit without calling shutdown() or drop().
        var pid2: UInt32 = 0
        try {
            let host2 = try RutisHost.start(
                config: .object([
                    "id": .string("swift-deinit-reap"),
                    "runtimes": runtimesConfig,
                ])
            ).host
            _ = try host2.waitReady(timeoutMs: 15_000)
            pid2 = try expectUnwrap(
                host2.status().runtimes.first(where: { $0.name == rtName })?.pid,
                "live \(rtName) runtime pid before deinit"
            )
            try expect(pidIsAlive(pid2), "\(rtName) pid \(pid2) must be alive before deinit")
        }()
        try expect(!pidIsAlive(pid2), "\(rtName) pid \(pid2) leaked after deinit without shutdown()")
    }

    public static let allTests: [(String, @Sendable () async throws -> Void)] = [
        ("FFIHostTests.testABIVersionManifestAndPing", { try testABIVersionManifestAndPing() }),
        ("FFIHostTests.testStructuredErrorsAndConcurrentIsolation", { try await testStructuredErrorsAndConcurrentIsolation() }),
        ("FFIHostTests.testBatchCodecFraming", { try testBatchCodecFraming() }),
        ("FFIHostTests.testMemoryChannelDataPlane", { try testMemoryChannelDataPlane() }),
        ("FFIHostTests.testSHMChannelDataPlane", { try testSHMChannelDataPlane() }),
        ("FFIHostTests.testEmbeddedHostLifecycleAndWatch", { try await testEmbeddedHostLifecycleAndWatch() }),
        ("FFIHostTests.testFastEventBusAndServiceBridge", { try testFastEventBusAndServiceBridge() }),
        ("FFIHostTests.testDropAndDeinitWithoutShutdownTerminateRuntimeProcesses", { try testDropAndDeinitWithoutShutdownTerminateRuntimeProcesses() }),
    ]
}

private func pidIsAlive(_ pid: UInt32) -> Bool {
    let rc = kill(pid_t(pid), 0)
    return rc == 0 || errno == EPERM
}

private func detectRuntimeConfig(repo: URL, projectDir: String) -> (String, JSONValue)? {
    let fm = FileManager.default
    let nodeRuntime = repo.appendingPathComponent("node/rutis-runtime")
    if fm.fileExists(atPath: nodeRuntime.appendingPathComponent("node_modules").path) {
        return (
            "node",
            .object([
                "node": .object([
                    "project": .string(projectDir),
                    "runtime": .string(nodeRuntime.path),
                ]),
            ])
        )
    }
    let bunRuntime = repo.appendingPathComponent("bun/rutis-bun").path
    if let bunPath = findExecutable(["bun"], extraPaths: ["/opt/homebrew/bin/bun", "/usr/local/bin/bun"]) {
        return (
            "bun",
            .object([
                "bun": .object([
                    "project": .string(projectDir),
                    "runtime": .string(bunRuntime),
                    "program": .string(bunPath),
                ]),
            ])
        )
    }
    for pyPath in findPython312Candidates() {
        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: pyPath)
        proc.arguments = ["-c", "import sys; raise SystemExit(0 if sys.version_info >= (3, 12) else 1)"]
        if (try? proc.run()) != nil {
            proc.waitUntilExit()
            if proc.terminationStatus == 0 {
                setenv("PYTHONPATH", repo.appendingPathComponent("python/rutis").path, 1)
                return (
                    "py",
                    .object([
                        "py": .object([
                            "project": .string(projectDir),
                            "python": .string(pyPath),
                        ]),
                    ])
                )
            }
        }
    }
    return nil
}

private func findExecutable(_ names: [String], extraPaths: [String]) -> String? {
    let fm = FileManager.default
    let pathDirs = (ProcessInfo.processInfo.environment["PATH"] ?? "").split(separator: ":").map(String.init)
    for name in names {
        for dir in pathDirs {
            let candidate = "\(dir)/\(name)"
            if fm.isExecutableFile(atPath: candidate) { return candidate }
        }
    }
    for candidate in extraPaths where fm.isExecutableFile(atPath: candidate) {
        return candidate
    }
    return nil
}

private func findPython312Candidates() -> [String] {
    var out: [String] = []
    if let p = findExecutable(["python3.12", "python3"], extraPaths: ["/opt/homebrew/bin/python3.12"]) {
        out.append(p)
    }
    if FileManager.default.isExecutableFile(atPath: "/opt/homebrew/bin/python3.12"),
       !out.contains("/opt/homebrew/bin/python3.12") {
        out.append("/opt/homebrew/bin/python3.12")
    }
    return out
}

private func expectUnwrap<T>(
    _ value: T?,
    _ message: @autoclosure () -> String,
    file: StaticString = #fileID,
    line: UInt = #line
) throws -> T {
    guard let unwrapped = value else {
        throw TestFailure(message: "nil value: \(message())", file: file, line: line)
    }
    return unwrapped
}

@main
enum FFIHostTestRunner {
    static func main() async {
        let filter = CommandLine.arguments.dropFirst().first
        var ran = 0
        var failed = 0
        for (name, body) in FFIHostTestSuite.allTests {
            if let filter, !name.contains(filter) { continue }
            let start = Date()
            ran += 1
            do {
                try await body()
                let elapsed = String(format: "%.3f", Date().timeIntervalSince(start))
                print("PASS \(name) (\(elapsed)s)")
            } catch {
                failed += 1
                let elapsed = String(format: "%.3f", Date().timeIntervalSince(start))
                print("FAIL \(name) (\(elapsed)s): \(error)")
            }
        }
        print(failed == 0 ? "OK \(ran) tests passed" : "FAILED \(failed) of \(ran) tests")
        exit(failed == 0 ? 0 : 1)
    }
}
