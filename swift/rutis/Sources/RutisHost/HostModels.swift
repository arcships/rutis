import Foundation

public struct PingResponse: Sendable, Equatable, Codable {
    public let abiVersion: UInt32
    public let opsVersion: String
    public let manifestDigest: String
}

public enum TransportKind: String, Sendable, Equatable, Codable {
    case memory
    case shm
}

public struct LocalRuntimeSpec: Sendable, Equatable, Codable {
    public let name: String
    public let anchor: String?
    public let npmDefault: Bool

    public init(name: String, anchor: String? = nil, npmDefault: Bool = false) {
        self.name = name
        self.anchor = anchor
        self.npmDefault = npmDefault
    }
}

public struct BoundListener: Sendable, Equatable, Codable {
    public let name: String
    public let address: String
}

internal struct HostStartRequestWire: Encodable {
    let config: JSONValue?
    let configPath: String?
    let localRuntime: LocalRuntimeSpec?
    let transport: TransportKind
    let shmRingCapacity: Int?
    let persistEdits: Bool
}

internal struct HostStartResponseWire: Decodable {
    let host: HandleID
    let localChannel: HandleID?
    let id: String
    let listening: [BoundListener]
    let warnings: [String]
}

public struct HostStartResult: Sendable {
    public let host: RutisHost
    public let localChannel: NativeChannel?
    public let id: String
    public let listening: [BoundListener]
    public let warnings: [String]
}

public struct HostWaitReadyResponse: Sendable, Equatable, Codable {
    public let ready: Bool
}

public struct HostLayer: Sendable, Equatable, Codable {
    public let name: String
    public let patches: [JSONValue]

    public init(name: String, patches: [JSONValue]) {
        self.name = name
        self.patches = patches
    }
}

public struct ReconcileFailure: Sendable, Equatable, Codable {
    public let id: String
    public let error: String
}

public struct ReconcileReport: Sendable, Equatable, Codable {
    public let warnings: [String]
    public let issues: [String]
    public let newFailures: [ReconcileFailure]
    public let failures: [ReconcileFailure]
}

/// Imperative row edit actions matching `HostEditRequest` (`#[serde(tag = "action", rename_all = "snake_case")]`).
public enum HostEditAction: Sendable, Equatable, Encodable {
    case create(
        id: String? = nil,
        name: String,
        config: JSONValue = .null,
        group: Bool = false,
        instanced: Bool = false,
        disabled: Bool = false,
        inject: [String] = [],
        isolate: [String: JSONValue] = [:],
        parent: String? = nil,
        position: Int? = nil
    )
    case update(id: String, config: JSONValue)
    case setDisabled(id: String, disabled: Bool)
    case setInject(id: String, inject: [String])
    case setIsolate(id: String, isolate: [String: JSONValue])
    case renameModule(id: String, name: String)
    case moveTo(id: String, parent: String? = nil, position: Int? = nil)
    case remove(id: String, timeoutMs: UInt64? = nil)
    case reloadRow(id: String, timeoutMs: UInt64? = nil)

    private enum CodingKeys: String, CodingKey {
        case action, id, name, config, group, instanced, disabled, inject, isolate, parent, position
        case timeoutMs = "timeout_ms"
    }

    public func encode(to encoder: Encoder) throws {
        var container = encoder.container(keyedBy: CodingKeys.self)
        switch self {
        case let .create(id, name, config, group, instanced, disabled, inject, isolate, parent, position):
            try container.encode("create", forKey: .action)
            try container.encodeIfPresent(id, forKey: .id)
            try container.encode(name, forKey: .name)
            try container.encode(config, forKey: .config)
            try container.encode(group, forKey: .group)
            try container.encode(instanced, forKey: .instanced)
            try container.encode(disabled, forKey: .disabled)
            try container.encode(inject, forKey: .inject)
            try container.encode(isolate, forKey: .isolate)
            try container.encodeIfPresent(parent, forKey: .parent)
            try container.encodeIfPresent(position, forKey: .position)
        case let .update(id, config):
            try container.encode("update", forKey: .action)
            try container.encode(id, forKey: .id)
            try container.encode(config, forKey: .config)
        case let .setDisabled(id, disabled):
            try container.encode("set_disabled", forKey: .action)
            try container.encode(id, forKey: .id)
            try container.encode(disabled, forKey: .disabled)
        case let .setInject(id, inject):
            try container.encode("set_inject", forKey: .action)
            try container.encode(id, forKey: .id)
            try container.encode(inject, forKey: .inject)
        case let .setIsolate(id, isolate):
            try container.encode("set_isolate", forKey: .action)
            try container.encode(id, forKey: .id)
            try container.encode(isolate, forKey: .isolate)
        case let .renameModule(id, name):
            try container.encode("rename_module", forKey: .action)
            try container.encode(id, forKey: .id)
            try container.encode(name, forKey: .name)
        case let .moveTo(id, parent, position):
            try container.encode("move_to", forKey: .action)
            try container.encode(id, forKey: .id)
            try container.encodeIfPresent(parent, forKey: .parent)
            try container.encodeIfPresent(position, forKey: .position)
        case let .remove(id, timeoutMs):
            try container.encode("remove", forKey: .action)
            try container.encode(id, forKey: .id)
            try container.encodeIfPresent(timeoutMs, forKey: .timeoutMs)
        case let .reloadRow(id, timeoutMs):
            try container.encode("reload_row", forKey: .action)
            try container.encode(id, forKey: .id)
            try container.encodeIfPresent(timeoutMs, forKey: .timeoutMs)
        }
    }
}

public struct HostEditResponse: Sendable, Equatable, Codable {
    public let id: String?
    public let report: ReconcileReport?
}

public struct HostReloadResponse: Sendable, Equatable, Codable {
    public let rows: Int
    public let stopped: [String]
    public let warnings: [String]
}

public struct StatusRow: Sendable, Equatable, Codable {
    public let id: String
    public let instance: String?
    public let state: String
    public let reason: String?
}

public struct StatusService: Sendable, Equatable, Codable {
    public let name: String
    public let provider: String?
}

public struct StatusRuntime: Sendable, Equatable, Codable {
    public let name: String
    public let state: String
    public let reason: String?
    public let pid: UInt32?
}

public struct StatusCall: Sendable, Equatable, Codable {
    public let from: String?
    public let to: String?
    public let service: String
    public let method: String
    public let elapsedMs: UInt64
}

public struct HostStatus: Sendable, Equatable, Codable {
    public let text: String
    public let rows: [StatusRow]
    public let services: [StatusService]
    public let runtimes: [StatusRuntime]
    public let calls: [StatusCall]
}

public struct HostEntry: Sendable, Equatable, Codable {
    public let id: String
    public let parent: String?
    public let status: String
    public let error: String?
    public let rejected: String?
    public let options: JSONValue
    public let schema: JSONValue?
    public let meta: JSONValue
}

public struct HostEntriesResponse: Sendable, Equatable, Codable {
    public let entries: [HostEntry]
}

public struct ObservabilitySummary: Sendable, Equatable, Codable {
    public let mode: String
    public let metricsCount: Int
    public let samplesCount: Int
    public let sitesCount: Int
}

public struct HostDiagnostics: Sendable, Equatable, Codable {
    public let shuttingDown: Bool
    public let text: String
    public let pluginCount: Int
    public let bindingCount: Int
    public let backlogCount: Int
    public let rowDependencies: [String: [String]]
    public let observability: ObservabilitySummary?
}

public struct RowCheck: Sendable, Equatable, Codable {
    public let id: String
    public let name: String
    public let status: String
    public let error: String?
    public let warnings: [String]
}

public struct HostCheckReport: Sendable, Equatable, Codable {
    public let ok: Bool
    public let rows: [RowCheck]
    public let issues: [String]
}

public struct HostCallResponse: Sendable, Equatable, Codable {
    public let result: JSONValue
}

public struct HostWatchOptions: Sendable, Equatable, Codable {
    public let loader: Bool
    public let services: Bool
    public let fibers: Bool
    public let errors: Bool

    public init(loader: Bool = true, services: Bool = false, fibers: Bool = false, errors: Bool = true) {
        self.loader = loader
        self.services = services
        self.fibers = fibers
        self.errors = errors
    }
}

public enum HostWatchEvent: Sendable, Equatable, Decodable {
    case loaderChanged(detail: JSONValue)
    case serviceChanged(key: String, change: String)
    case fiberStatus(pluginId: UInt64, from: String, to: String)
    case kernelError(message: String)

    private enum CodingKeys: String, CodingKey {
        case kind, detail, key, change, from, to, message
        case pluginId = "plugin_id"
    }

    public init(from decoder: Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        let kind = try container.decode(String.self, forKey: .kind)
        switch kind {
        case "loader_changed":
            self = .loaderChanged(detail: try container.decode(JSONValue.self, forKey: .detail))
        case "service_changed":
            self = .serviceChanged(
                key: try container.decode(String.self, forKey: .key),
                change: try container.decode(String.self, forKey: .change)
            )
        case "fiber_status":
            self = .fiberStatus(
                pluginId: try container.decode(UInt64.self, forKey: .pluginId),
                from: try container.decode(String.self, forKey: .from),
                to: try container.decode(String.self, forKey: .to)
            )
        case "kernel_error":
            self = .kernelError(message: try container.decode(String.self, forKey: .message))
        default:
            throw DecodingError.dataCorruptedError(forKey: .kind, in: container, debugDescription: "unknown watch event kind: \(kind)")
        }
    }
}

public enum StreamOutcome: String, Sendable, Equatable, Codable {
    case completed
    case cancelled
    case errored
}

public enum StreamFrame: Sendable, Equatable, Decodable {
    case event(seq: UInt64, data: JSONValue)
    case end(seq: UInt64, outcome: StreamOutcome, error: ErrorEnvelope?)

    private enum CodingKeys: String, CodingKey {
        case type, seq, data, outcome, error
    }

    public init(from decoder: Decoder) throws {
        let container = try decoder.container(keyedBy: CodingKeys.self)
        let type = try container.decode(String.self, forKey: .type)
        let seq = try container.decode(UInt64.self, forKey: .seq)
        switch type {
        case "event":
            self = .event(seq: seq, data: try container.decode(JSONValue.self, forKey: .data))
        case "end":
            self = .end(
                seq: seq,
                outcome: try container.decode(StreamOutcome.self, forKey: .outcome),
                error: try container.decodeIfPresent(ErrorEnvelope.self, forKey: .error)
            )
        default:
            throw DecodingError.dataCorruptedError(forKey: .type, in: container, debugDescription: "unknown stream frame type: \(type)")
        }
    }
}

public struct HostShutdownResponse: Sendable, Equatable, Codable {
    public let clean: Bool
    public let unfinished: String?
    public let stillRunning: [String]
    public let waiting: Int
}

public enum ChannelCloseKind: Sendable, Equatable {
    case done
    case replaced
    case rejected(String)
}

public struct ShmCreateResult: Sendable {
    public let hostChannel: NativeChannel
    public let shmFD: Int32
    public let peerSendWakeFD: Int32
    public let peerRecvWakeFD: Int32
}
