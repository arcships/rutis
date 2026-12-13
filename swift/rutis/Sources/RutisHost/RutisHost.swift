import Foundation

/// Single-owner box carrying an opaque `RutisStream *` onto the dedicated watch pull queue.
///
/// `@unchecked Sendable`: transferred once at stream creation and touched only
/// sequentially by the single watch pull closure before `rutis_stream_free`.
private final class OwnedStreamPointer: @unchecked Sendable {
    let raw: OpaquePointer
    private let library: RutisFFILibrary
    private let freed = LockedBox<Bool>(false)

    init(raw: OpaquePointer, library: RutisFFILibrary) {
        self.raw = raw
        self.library = library
    }

    func free() {
        let shouldFree = freed.withLock { flag -> Bool in
            if flag { return false }
            flag = true
            return true
        }
        if shouldFree {
            library.fnStreamFree(raw)
        }
    }

    deinit {
        free()
    }
}

/// Embedded in-process Rutis Host managed over the unified `rutis-ffi` C ABI.
public final class RutisHost: Sendable {
    private struct State {
        var dropped: Bool = false
        var shutDown: Bool = false
        var eventTokens: [UInt64: UInt] = [:]
        var serviceTokens: [String: UInt] = [:]
    }

    private struct WaitReadyWire: Encodable {
        let timeoutMs: UInt64?
    }

    private struct ReconcileWire: Encodable {
        let rows: [JSONValue]?
        let layers: [HostLayer]?
        let editableLayer: String?
    }

    private struct ReloadWire: Encodable {
        let config: JSONValue
    }

    private struct EntriesWire: Encodable {
        let id: String?
    }

    private struct DiagnosticsWire: Encodable {
        let includeObservability: Bool
        let includeSites: Bool
    }

    private struct CheckWire: Encodable {
        let rows: [JSONValue]
    }

    private struct OpenChannelWire: Encodable {
        let transport: TransportKind
        let shmRingCapacity: Int?
    }

    private struct CallWire: Encodable {
        let service: String
        let method: String
        let args: [JSONValue]
    }

    private struct WatchWithAbortWire: Encodable {
        let loader: Bool
        let services: Bool
        let fibers: Bool
        let errors: Bool
        let abort: HandleID

        private enum CodingKeys: String, CodingKey {
            case loader, services, fibers, errors
            case abort = "__abort"
        }
    }

    private struct ShutdownWire: Encodable {
        let deadlineMs: UInt64?
        let killProcesses: Bool
    }

    public let rawHandle: UInt64
    public let id: String
    internal let library: RutisFFILibrary
    private let state = LockedBox(State())

    internal init(handle: UInt64, id: String, library: RutisFFILibrary) {
        self.rawHandle = handle
        self.id = id
        self.library = library
    }

    public static func start(
        config: JSONValue? = nil,
        configPath: String? = nil,
        localRuntime: LocalRuntimeSpec? = nil,
        transport: TransportKind = .memory,
        shmRingCapacity: Int? = nil,
        persistEdits: Bool = false,
        using library: RutisFFILibrary? = nil
    ) throws -> HostStartResult {
        let lib = try library ?? RutisFFILibrary.default()
        let req = HostStartRequestWire(
            config: config,
            configPath: configPath,
            localRuntime: localRuntime,
            transport: transport,
            shmRingCapacity: shmRingCapacity,
            persistEdits: persistEdits
        )
        let wire: HostStartResponseWire = try lib.call(
            handle: RutisABI.globalHandle,
            op: RutisABI.Op.hostStart,
            params: req
        )
        let host = RutisHost(handle: wire.host.rawValue, id: wire.id, library: lib)
        let channel = wire.localChannel.map { NativeChannel(handle: $0.rawValue, library: lib) }
        return HostStartResult(
            host: host,
            localChannel: channel,
            id: wire.id,
            listening: wire.listening,
            warnings: wire.warnings
        )
    }

    public func waitReady(timeoutMs: UInt64? = nil) throws -> HostWaitReadyResponse {
        try library.call(
            handle: rawHandle,
            op: RutisABI.Op.hostWaitReady,
            params: WaitReadyWire(timeoutMs: timeoutMs)
        )
    }

    public func reconcile(
        rows: [JSONValue]? = nil,
        layers: [HostLayer]? = nil,
        editableLayer: String? = nil
    ) throws -> ReconcileReport {
        try library.call(
            handle: rawHandle,
            op: RutisABI.Op.hostReconcile,
            params: ReconcileWire(rows: rows, layers: layers, editableLayer: editableLayer)
        )
    }

    public func edit(_ action: HostEditAction) throws -> HostEditResponse {
        try library.call(handle: rawHandle, op: RutisABI.Op.hostEdit, params: action)
    }

    public func reload(config: JSONValue) throws -> HostReloadResponse {
        try library.call(handle: rawHandle, op: RutisABI.Op.hostReload, params: ReloadWire(config: config))
    }

    public func status() throws -> HostStatus {
        try library.call(handle: rawHandle, op: RutisABI.Op.hostStatus)
    }

    public func entries(id: String? = nil) throws -> HostEntriesResponse {
        try library.call(handle: rawHandle, op: RutisABI.Op.hostEntries, params: EntriesWire(id: id))
    }

    public func diagnostics(
        includeObservability: Bool = false,
        includeSites: Bool = false
    ) throws -> HostDiagnostics {
        try library.call(
            handle: rawHandle,
            op: RutisABI.Op.hostDiagnostics,
            params: DiagnosticsWire(includeObservability: includeObservability, includeSites: includeSites)
        )
    }

    public func check(rows: [JSONValue]) throws -> HostCheckReport {
        try library.call(handle: rawHandle, op: RutisABI.Op.hostCheck, params: CheckWire(rows: rows))
    }

    public func openChannel(
        transport: TransportKind = .memory,
        shmRingCapacity: Int? = nil
    ) throws -> NativeChannel {
        let wire: NativeChannel.SingleChannelWire = try library.call(
            handle: rawHandle,
            op: RutisABI.Op.hostOpenChannel,
            params: OpenChannelWire(transport: transport, shmRingCapacity: shmRingCapacity)
        )
        return NativeChannel(handle: wire.channel.rawValue, library: library)
    }

    public func call(service: String, method: String, args: [JSONValue] = []) throws -> HostCallResponse {
        try library.call(
            handle: rawHandle,
            op: RutisABI.Op.hostCall,
            params: CallWire(service: service, method: method, args: args)
        )
    }

    public func watch(_ options: HostWatchOptions = HostWatchOptions()) throws -> AsyncThrowingStream<HostWatchEvent, Error> {
        let abort = try AbortHandle.create(using: library)
        let req = WatchWithAbortWire(
            loader: options.loader,
            services: options.services,
            fibers: options.fibers,
            errors: options.errors,
            abort: HandleID(abort.rawHandle)
        )
        let paramsData = try JSONEncoder().encode(req)
        let paramsJSON = String(decoding: paramsData, as: UTF8.self)

        var errPtr: OpaquePointer? = nil
        let rawStream: OpaquePointer? = RutisABI.Op.hostWatch.withCString { cOp in
            paramsJSON.withCString { cParams in
                library.fnStreamOpen(rawHandle, cOp, cParams, &errPtr)
            }
        }
        if let err = errPtr {
            abort.drop()
            throw library.takeError(err)
        }
        guard let rawStream else {
            abort.drop()
            throw FFIError.local(code: .internalError, message: "rutis_stream_open returned null without error")
        }

        let ownedStream = OwnedStreamPointer(raw: rawStream, library: library)
        let lib = library
        return AsyncThrowingStream { continuation in
            continuation.onTermination = { @Sendable _ in
                abort.cancel()
            }
            let queue = DispatchQueue(label: "rutis.host.watch.\(self.rawHandle)", qos: .userInitiated)
            queue.async { [self] in
                defer {
                    ownedStream.free()
                    abort.drop()
                    _ = self.rawHandle
                }
                let decoder = JSONDecoder()
                let encoder = JSONEncoder()
                while true {
                    var nextErr: OpaquePointer? = nil
                    let framePtr = lib.fnStreamNext(ownedStream.raw, UInt64.max, &nextErr)
                    if let err = nextErr {
                        if let framePtr { lib.fnFreeString(framePtr) }
                        continuation.finish(throwing: lib.takeError(err))
                        return
                    }
                    guard let framePtr else {
                        continuation.finish()
                        return
                    }
                    let frameText = String(cString: framePtr)
                    lib.fnFreeString(framePtr)

                    do {
                        let frame = try decoder.decode(StreamFrame.self, from: Data(frameText.utf8))
                        switch frame {
                        case let .event(_, data):
                            let payload = try encoder.encode(data)
                            let event = try decoder.decode(HostWatchEvent.self, from: payload)
                            if case .terminated = continuation.yield(event) {
                                abort.cancel()
                                return
                            }
                        case let .end(_, outcome, error):
                            switch outcome {
                            case .completed, .cancelled:
                                continuation.finish()
                            case .errored:
                                if let error {
                                    continuation.finish(throwing: FFIError.fromEnvelope(error))
                                } else {
                                    continuation.finish(
                                        throwing: FFIError.local(code: .internalError, message: "watch stream ended with error")
                                    )
                                }
                            }
                            return
                        }
                    } catch {
                        continuation.finish(throwing: error)
                        return
                    }
                }
            }
        }
    }

    public func shutdown(deadlineMs: UInt64? = nil, killProcesses: Bool = false) throws -> HostShutdownResponse {
        let resp: HostShutdownResponse = try library.call(
            handle: rawHandle,
            op: RutisABI.Op.hostShutdown,
            params: ShutdownWire(deadlineMs: deadlineMs, killProcesses: killProcesses)
        )
        if resp.clean || killProcesses {
            state.withLock { $0.shutDown = true }
        }
        return resp
    }

    public func close() {
        drop()
    }

    public func drop() {
        let (shouldDrop, needShutdown, eventTokens, serviceTokens) = state.withLock { st -> (Bool, Bool, [UInt], [UInt]) in
            if st.dropped { return (false, false, [], []) }
            st.dropped = true
            let needShutdown = !st.shutDown
            st.shutDown = true
            let ev = Array(st.eventTokens.values)
            let svc = Array(st.serviceTokens.values)
            st.eventTokens.removeAll()
            st.serviceTokens.removeAll()
            return (true, needShutdown, ev, svc)
        }
        guard shouldDrop else { return }
        if needShutdown {
            _ = try? library.callRaw(
                handle: rawHandle,
                op: RutisABI.Op.hostShutdown,
                paramsJSON: #"{"deadlineMs":5000,"killProcesses":true}"#
            )
        }
        library.drop(rawHandle)
        for token in eventTokens { FastCallbackTable.shared.removeEvent(token: token) }
        for token in serviceTokens { FastCallbackTable.shared.removeService(token: token) }
    }

    internal func trackEventListener(listenerID: UInt64, token: UInt) {
        state.withLock { $0.eventTokens[listenerID] = token }
    }

    internal func untrackEventListener(listenerID: UInt64) -> UInt? {
        state.withLock { $0.eventTokens.removeValue(forKey: listenerID) }
    }

    internal func trackService(name: String, token: UInt) -> UInt? {
        state.withLock { $0.serviceTokens.updateValue(token, forKey: name) }
    }

    internal func untrackService(name: String) -> UInt? {
        state.withLock { $0.serviceTokens.removeValue(forKey: name) }
    }

    deinit {
        drop()
    }
}
