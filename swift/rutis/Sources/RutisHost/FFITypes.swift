import Foundation

/// Mutex-protected box used to make owning types compiler-verified `Sendable`.
///
/// `@unchecked Sendable`: `value` is private and only accessed while `lock`
/// is held; `lock` is immutable after `init` and serializes all callers.
internal final class LockedBox<Value>: @unchecked Sendable {
    private let lock = NSLock()
    private var value: Value

    internal init(_ value: Value) {
        self.value = value
    }

    internal func withLock<R>(_ body: (inout Value) throws -> R) rethrows -> R {
        lock.lock()
        defer { lock.unlock() }
        return try body(&value)
    }

    internal func read<R>(_ body: (Value) throws -> R) rethrows -> R {
        lock.lock()
        defer { lock.unlock() }
        return try body(value)
    }
}

/// Canonical `rutis-ops` and `rutis-ffi` ABI constants (`RUTIS_ABI_VERSION = 1`).
public enum RutisABI {
    public static let version: UInt32 = 1
    public static let opsVersion: String = "1.0.0"
    public static let manifestDigest: String = "c9c0a86b67f108a1e05fe5c8219ec83f4de6f4e024e0116a2927e0f7fb56862c"
    public static let globalHandle: UInt64 = 0
    public static let fastOk: Int32 = 0
    public static let fastNoResult: Int32 = 1

    public enum Op {
        public static let abortCancel = "abort.cancel"
        public static let abortCreate = "abort.create"
        public static let channelClose = "channel.close"
        public static let channelMemoryPair = "channel.memoryPair"
        public static let channelShmAttach = "channel.shmAttach"
        public static let channelShmCreate = "channel.shmCreate"
        public static let channelShmPair = "channel.shmPair"
        public static let handleDrop = "handle.drop"
        public static let hostCall = "host.call"
        public static let hostCheck = "host.check"
        public static let hostDiagnostics = "host.diagnostics"
        public static let hostEdit = "host.edit"
        public static let hostEntries = "host.entries"
        public static let hostOpenChannel = "host.openChannel"
        public static let hostReconcile = "host.reconcile"
        public static let hostReload = "host.reload"
        public static let hostShutdown = "host.shutdown"
        public static let hostStart = "host.start"
        public static let hostStatus = "host.status"
        public static let hostWaitReady = "host.waitReady"
        public static let hostWatch = "host.watch"
        public static let systemPing = "system.ping"
    }
}

/// Stable numeric error codes returned by `rutis-ops` / `rutis-ffi`.
public enum FFIErrorCode: UInt32, Sendable, Equatable, Hashable {
    case invalidOp = 1001
    case invalidParams = 1002
    case invalidHandle = 1003
    case modeMismatch = 1004
    case aborted = 1005
    case configInvalid = 2001
    case hostStartFailed = 2002
    case reconcileFailed = 2003
    case editFailed = 2004
    case reloadRefused = 2005
    case shutdownTimeout = 2006
    case hostClosed = 2007
    case serviceNotFound = 3001
    case noMethod = 3002
    case badArgument = 3003
    case remoteThrown = 3004
    case reentrantCall = 3005
    case bufferTooSmall = 3006
    case channelClosed = 4001
    case channelRejected = 4002
    case handshakeFailed = 4003
    case shmFailed = 4004
    case recvTimeout = 4005
    case internalPanic = 5001
    case internalError = 5002
}

/// Wire error envelope embedded inside `RutisError` and stream terminal frames.
public struct ErrorEnvelope: Sendable, Equatable, Codable {
    public let code: UInt32
    public let kind: String
    public let message: String
    public let retryable: Bool
    public let details: JSONValue?

    public init(code: UInt32, kind: String, message: String, retryable: Bool, details: JSONValue? = nil) {
        self.code = code
        self.kind = kind
        self.message = message
        self.retryable = retryable
        self.details = details
    }
}

/// Structured error surfaced from `librutis_ffi` or Swift FFI framing checks.
public struct FFIError: Error, Sendable, Equatable, CustomStringConvertible {
    public let code: UInt32
    public let kind: String
    public let message: String
    public let retryable: Bool
    public let rawJSON: String
    public let details: JSONValue?
    public let neededBytes: Int?

    public var errorCode: FFIErrorCode? { FFIErrorCode(rawValue: code) }

    public var description: String { "[\(code) \(kind)] \(message)" }

    public init(
        code: UInt32,
        kind: String,
        message: String,
        retryable: Bool,
        rawJSON: String,
        details: JSONValue? = nil,
        neededBytes: Int? = nil
    ) {
        self.code = code
        self.kind = kind
        self.message = message
        self.retryable = retryable
        self.rawJSON = rawJSON
        self.details = details
        if let neededBytes {
            self.neededBytes = neededBytes
        } else if let n = details?["needed"]?.intValue {
            self.neededBytes = Int(n)
        } else {
            self.neededBytes = nil
        }
    }

    public static func fromEnvelope(_ env: ErrorEnvelope, rawJSON: String? = nil, neededBytes: Int? = nil) -> FFIError {
        let jsonText: String
        if let rawJSON {
            jsonText = rawJSON
        } else if let data = try? JSONEncoder().encode(env), let text = String(data: data, encoding: .utf8) {
            jsonText = text
        } else {
            jsonText = "{}"
        }
        return FFIError(
            code: env.code,
            kind: env.kind,
            message: env.message,
            retryable: env.retryable,
            rawJSON: jsonText,
            details: env.details,
            neededBytes: neededBytes
        )
    }

    public static func local(code: FFIErrorCode, kind: String? = nil, message: String, retryable: Bool = false) -> FFIError {
        let resolvedKind = kind ?? String(describing: code)
        let env = ErrorEnvelope(code: code.rawValue, kind: resolvedKind, message: message, retryable: retryable, details: nil)
        return FFIError.fromEnvelope(env)
    }
}

/// Opaque 64-bit kernel handle encoded as a decimal string on JSON wire.
public struct HandleID: Sendable, Equatable, Hashable, Codable {
    public let rawValue: UInt64

    public init(_ rawValue: UInt64) {
        self.rawValue = rawValue
    }

    public init(from decoder: Decoder) throws {
        let container = try decoder.singleValueContainer()
        if let text = try? container.decode(String.self) {
            guard let parsed = UInt64(text) else {
                throw DecodingError.dataCorruptedError(in: container, debugDescription: "invalid decimal handle id: \(text)")
            }
            self.rawValue = parsed
            return
        }
        self.rawValue = try container.decode(UInt64.self)
    }

    public func encode(to encoder: Encoder) throws {
        var container = encoder.singleValueContainer()
        try container.encode(String(rawValue))
    }
}

/// `Sendable` dynamic JSON value for arbitrary configuration, row patches, and RPC results.
public enum JSONValue: Sendable, Equatable, Codable {
    case null
    case bool(Bool)
    case int(Int64)
    case double(Double)
    case string(String)
    case array([JSONValue])
    case object([String: JSONValue])

    public init(from decoder: Decoder) throws {
        let container = try decoder.singleValueContainer()
        if container.decodeNil() {
            self = .null
        } else if let b = try? container.decode(Bool.self) {
            self = .bool(b)
        } else if let i = try? container.decode(Int64.self) {
            self = .int(i)
        } else if let d = try? container.decode(Double.self) {
            self = .double(d)
        } else if let s = try? container.decode(String.self) {
            self = .string(s)
        } else if let a = try? container.decode([JSONValue].self) {
            self = .array(a)
        } else if let o = try? container.decode([String: JSONValue].self) {
            self = .object(o)
        } else {
            throw DecodingError.dataCorruptedError(in: container, debugDescription: "unsupported JSON value")
        }
    }

    public func encode(to encoder: Encoder) throws {
        var container = encoder.singleValueContainer()
        switch self {
        case .null: try container.encodeNil()
        case let .bool(v): try container.encode(v)
        case let .int(v): try container.encode(v)
        case let .double(v): try container.encode(v)
        case let .string(v): try container.encode(v)
        case let .array(v): try container.encode(v)
        case let .object(v): try container.encode(v)
        }
    }

    public subscript(_ key: String) -> JSONValue? {
        guard case let .object(dict) = self else { return nil }
        return dict[key]
    }

    public var boolValue: Bool? {
        guard case let .bool(v) = self else { return nil }
        return v
    }

    public var intValue: Int64? {
        switch self {
        case let .int(v): return v
        case let .double(d): return Int64(exactly: d)
        default: return nil
        }
    }

    public var stringValue: String? {
        guard case let .string(v) = self else { return nil }
        return v
    }

    public var arrayValue: [JSONValue]? {
        guard case let .array(v) = self else { return nil }
        return v
    }

    public var objectValue: [String: JSONValue]? {
        guard case let .object(v) = self else { return nil }
        return v
    }
}

/// Contiguous `[u32_le len][bytes]...` frame batch codec matching `rutis-ops`.
public enum BatchCodec {
    public static func packBatch(_ frames: [[UInt8]]) -> [UInt8] {
        var total = 0
        for frame in frames {
            total += 4 + frame.count
        }
        var out: [UInt8] = []
        out.reserveCapacity(total)
        for frame in frames {
            let len = UInt32(frame.count)
            out.append(UInt8(truncatingIfNeeded: len))
            out.append(UInt8(truncatingIfNeeded: len >> 8))
            out.append(UInt8(truncatingIfNeeded: len >> 16))
            out.append(UInt8(truncatingIfNeeded: len >> 24))
            out.append(contentsOf: frame)
        }
        return out
    }

    public static func unpackBatch(_ packed: [UInt8]) throws -> [[UInt8]] {
        var out: [[UInt8]] = []
        var offset = 0
        let count = packed.count
        while offset < count {
            guard count - offset >= 4 else {
                throw FFIError.local(code: .invalidParams, message: "truncated u32 frame header in packed batch")
            }
            let b0 = UInt32(packed[offset])
            let b1 = UInt32(packed[offset + 1]) << 8
            let b2 = UInt32(packed[offset + 2]) << 16
            let b3 = UInt32(packed[offset + 3]) << 24
            let frameLen = Int(b0 | b1 | b2 | b3)
            offset += 4
            guard count - offset >= frameLen else {
                throw FFIError.local(
                    code: .invalidParams,
                    message: "truncated frame payload in packed batch: expected \(frameLen), remaining \(count - offset)"
                )
            }
            out.append(Array(packed[offset..<(offset + frameLen)]))
            offset += frameLen
        }
        return out
    }
}
