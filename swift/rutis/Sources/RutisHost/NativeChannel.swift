import CRutisFFI
import Foundation

/// Outcome of a zero-allocation `NativeChannel.recvInto` call.
public enum RecvIntoResult: Sendable, Equatable {
    case frame(Int)
    case eof
}

/// Owned cancellation handle for aborting unary calls or live `host.watch` streams.
public final class AbortHandle: Sendable {
    public let rawHandle: UInt64
    private let library: RutisFFILibrary
    private let dropped = LockedBox<Bool>(false)

    private struct AbortCreateWire: Decodable {
        let abort: HandleID
    }

    internal init(handle: UInt64, library: RutisFFILibrary) {
        self.rawHandle = handle
        self.library = library
    }

    public static func create(using library: RutisFFILibrary? = nil) throws -> AbortHandle {
        let lib = try library ?? RutisFFILibrary.default()
        let wire: AbortCreateWire = try lib.call(handle: RutisABI.globalHandle, op: RutisABI.Op.abortCreate)
        return AbortHandle(handle: wire.abort.rawValue, library: lib)
    }

    public func cancel() {
        let isDropped = dropped.read { $0 }
        guard !isDropped else { return }
        library.abort(rawHandle)
    }

    public func drop() {
        let shouldDrop = dropped.withLock { flag -> Bool in
            if flag { return false }
            flag = true
            return true
        }
        if shouldDrop {
            library.drop(rawHandle)
        }
    }

    deinit {
        drop()
    }
}

/// Owned native binary channel endpoint backed by `rutis-ffi` (`memory` or `shm`).
public final class NativeChannel: Sendable {
    public static let defaultMaxBatchFrames: Int = 64
    public static let defaultMaxBatchBytes: Int = 8 * 1024 * 1024

    public let rawHandle: UInt64
    private let library: RutisFFILibrary
    private let dropped = LockedBox<Bool>(false)

    private struct PairWire: Decodable {
        let left: HandleID
        let right: HandleID
    }

    private struct ShmChannelWire: Encodable {
        let ringCapacity: Int?
    }

    private struct ShmCreateWire: Decodable {
        let hostChannel: HandleID
        let shmFd: Int32
        let peerSendWakeFd: Int32
        let peerRecvWakeFd: Int32
    }

    private struct ShmAttachWire: Encodable {
        let shmFd: Int32
        let sendWakeFd: Int32
        let recvWakeFd: Int32
    }

    internal struct SingleChannelWire: Decodable {
        let channel: HandleID
    }

    private struct CloseRequestWire: Encodable {
        let kind: String
        let reason: String?
    }

    private struct CloseResponseWire: Decodable {
        let closed: Bool
    }

    internal init(handle: UInt64, library: RutisFFILibrary) {
        self.rawHandle = handle
        self.library = library
    }

    public static func memoryPair(using library: RutisFFILibrary? = nil) throws -> (NativeChannel, NativeChannel) {
        let lib = try library ?? RutisFFILibrary.default()
        let pair: PairWire = try lib.call(handle: RutisABI.globalHandle, op: RutisABI.Op.channelMemoryPair)
        return (
            NativeChannel(handle: pair.left.rawValue, library: lib),
            NativeChannel(handle: pair.right.rawValue, library: lib)
        )
    }

    public static func shmPair(
        ringCapacity: Int? = nil,
        using library: RutisFFILibrary? = nil
    ) throws -> (NativeChannel, NativeChannel) {
        let lib = try library ?? RutisFFILibrary.default()
        let pair: PairWire = try lib.call(
            handle: RutisABI.globalHandle,
            op: RutisABI.Op.channelShmPair,
            params: ShmChannelWire(ringCapacity: ringCapacity)
        )
        return (
            NativeChannel(handle: pair.left.rawValue, library: lib),
            NativeChannel(handle: pair.right.rawValue, library: lib)
        )
    }

    public static func shmCreate(
        ringCapacity: Int? = nil,
        using library: RutisFFILibrary? = nil
    ) throws -> ShmCreateResult {
        let lib = try library ?? RutisFFILibrary.default()
        let wire: ShmCreateWire = try lib.call(
            handle: RutisABI.globalHandle,
            op: RutisABI.Op.channelShmCreate,
            params: ShmChannelWire(ringCapacity: ringCapacity)
        )
        return ShmCreateResult(
            hostChannel: NativeChannel(handle: wire.hostChannel.rawValue, library: lib),
            shmFD: wire.shmFd,
            peerSendWakeFD: wire.peerSendWakeFd,
            peerRecvWakeFD: wire.peerRecvWakeFd
        )
    }

    public static func shmAttach(
        shmFD: Int32,
        sendWakeFD: Int32,
        recvWakeFD: Int32,
        using library: RutisFFILibrary? = nil
    ) throws -> NativeChannel {
        let lib = try library ?? RutisFFILibrary.default()
        let wire: SingleChannelWire = try lib.call(
            handle: RutisABI.globalHandle,
            op: RutisABI.Op.channelShmAttach,
            params: ShmAttachWire(shmFd: shmFD, sendWakeFd: sendWakeFD, recvWakeFd: recvWakeFD)
        )
        return NativeChannel(handle: wire.channel.rawValue, library: lib)
    }

    public func send(_ frame: [UInt8]) throws {
        var errPtr: OpaquePointer? = nil
        let rc: Int32 = frame.withUnsafeBufferPointer { buf in
            library.fnChannelSend(rawHandle, buf.baseAddress, buf.count, &errPtr)
        }
        if let err = errPtr { throw library.takeError(err) }
        if rc != 0 {
            throw FFIError.local(code: .internalError, message: "rutis_channel_send failed with status \(rc)")
        }
    }

    public func sendBatch(_ frames: [[UInt8]]) throws -> Int {
        let packed = BatchCodec.packBatch(frames)
        var sentCount = 0
        var errPtr: OpaquePointer? = nil
        let rc: Int32 = packed.withUnsafeBufferPointer { buf in
            library.fnChannelSendBatch(rawHandle, buf.baseAddress, buf.count, &sentCount, &errPtr)
        }
        if let err = errPtr { throw library.takeError(err) }
        if rc != 0 {
            throw FFIError.local(code: .internalError, message: "rutis_channel_send_batch failed with status \(rc)")
        }
        return sentCount
    }

    public func recv(timeoutMs: UInt64? = nil) throws -> [UInt8]? {
        var outFrame = RutisBytes(ptr: nil, len: 0, cap: 0)
        var errPtr: OpaquePointer? = nil
        let rc = library.fnChannelRecv(rawHandle, timeoutMs ?? UInt64.max, &outFrame, &errPtr)
        if let err = errPtr {
            library.fnBytesFree(outFrame)
            throw library.takeError(err)
        }
        if rc == 1 {
            library.fnBytesFree(outFrame)
            return nil
        }
        if rc != 0 {
            library.fnBytesFree(outFrame)
            throw FFIError.local(code: .internalError, message: "rutis_channel_recv failed with status \(rc)")
        }
        return library.takeOwnedBytes(outFrame)
    }

    public func recvInto(_ buffer: inout [UInt8], timeoutMs: UInt64? = nil) throws -> RecvIntoResult {
        var outLen = 0
        var errPtr: OpaquePointer? = nil
        let rc: Int32 = buffer.withUnsafeMutableBufferPointer { buf in
            library.fnChannelRecvInto(
                rawHandle,
                timeoutMs ?? UInt64.max,
                buf.baseAddress,
                buf.count,
                &outLen,
                &errPtr
            )
        }
        if let err = errPtr {
            throw library.takeError(err, neededOverride: outLen > 0 ? outLen : nil)
        }
        if rc == 1 { return .eof }
        if rc != 0 {
            throw FFIError.local(code: .internalError, message: "rutis_channel_recv_into failed with status \(rc)")
        }
        return .frame(outLen)
    }

    public func recvBatch(
        timeoutMs: UInt64? = nil,
        maxFrames: Int = defaultMaxBatchFrames,
        maxBytes: Int = defaultMaxBatchBytes
    ) throws -> [[UInt8]]? {
        var outPacked = RutisBytes(ptr: nil, len: 0, cap: 0)
        var errPtr: OpaquePointer? = nil
        let rc = library.fnChannelRecvBatch(
            rawHandle,
            timeoutMs ?? UInt64.max,
            maxFrames,
            maxBytes,
            &outPacked,
            &errPtr
        )
        if let err = errPtr {
            library.fnBytesFree(outPacked)
            throw library.takeError(err)
        }
        if rc == 1 {
            library.fnBytesFree(outPacked)
            return nil
        }
        if rc != 0 {
            library.fnBytesFree(outPacked)
            throw FFIError.local(code: .internalError, message: "rutis_channel_recv_batch failed with status \(rc)")
        }
        let rawBytes = library.takeOwnedBytes(outPacked)
        return try BatchCodec.unpackBatch(rawBytes)
    }

    public func tryRecvBatch(
        maxFrames: Int = defaultMaxBatchFrames,
        maxBytes: Int = defaultMaxBatchBytes
    ) throws -> [[UInt8]]? {
        var outPacked = RutisBytes(ptr: nil, len: 0, cap: 0)
        var errPtr: OpaquePointer? = nil
        let rc = library.fnChannelTryRecvBatch(rawHandle, maxFrames, maxBytes, &outPacked, &errPtr)
        if let err = errPtr {
            library.fnBytesFree(outPacked)
            throw library.takeError(err)
        }
        if rc == 1 {
            library.fnBytesFree(outPacked)
            return nil
        }
        if rc != 0 {
            library.fnBytesFree(outPacked)
            throw FFIError.local(code: .internalError, message: "rutis_channel_try_recv_batch failed with status \(rc)")
        }
        let rawBytes = library.takeOwnedBytes(outPacked)
        if rawBytes.isEmpty { return [] }
        return try BatchCodec.unpackBatch(rawBytes)
    }

    public func close(_ kind: ChannelCloseKind = .done) throws {
        let req: CloseRequestWire
        switch kind {
        case .done:
            req = CloseRequestWire(kind: "done", reason: nil)
        case .replaced:
            req = CloseRequestWire(kind: "replaced", reason: nil)
        case let .rejected(reason):
            req = CloseRequestWire(kind: "rejected", reason: reason)
        }
        let _: CloseResponseWire = try library.call(handle: rawHandle, op: RutisABI.Op.channelClose, params: req)
    }

    public func drop() {
        let shouldDrop = dropped.withLock { flag -> Bool in
            if flag { return false }
            flag = true
            return true
        }
        if shouldDrop {
            library.drop(rawHandle)
        }
    }

    deinit {
        drop()
    }
}
