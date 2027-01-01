import CRutisFFI
import Foundation
#if canImport(Darwin)
import Darwin
#elseif os(Windows)
import WinSDK
#elseif canImport(Glibc)
import Glibc
#endif

/// Dynamically loaded C ABI function table for `librutis_ffi`.
///
/// `@unchecked Sendable`: `dlHandle` and all resolved C function pointers are
/// `let` after `init`, never mutated, and never `dlclose`d while the instance
/// is alive; every exported `librutis_ffi` symbol is thread-safe.
public final class RutisFFILibrary: @unchecked Sendable {
    internal typealias AbiVersionFn = @convention(c) () -> UInt32
    internal typealias ManifestJsonFn = @convention(c) () -> UnsafeMutablePointer<CChar>?
    internal typealias CallFn = @convention(c) (
        UInt64, UnsafePointer<CChar>?, UnsafePointer<CChar>?, UnsafeMutablePointer<OpaquePointer?>?
    ) -> UnsafeMutablePointer<CChar>?
    internal typealias StreamOpenFn = @convention(c) (
        UInt64, UnsafePointer<CChar>?, UnsafePointer<CChar>?, UnsafeMutablePointer<OpaquePointer?>?
    ) -> OpaquePointer?
    internal typealias StreamNextFn = @convention(c) (
        OpaquePointer?, UInt64, UnsafeMutablePointer<OpaquePointer?>?
    ) -> UnsafeMutablePointer<CChar>?
    internal typealias StreamFreeFn = @convention(c) (OpaquePointer?) -> Void
    internal typealias StreamPushFn = @convention(c) (
        UInt64,
        UnsafePointer<CChar>?,
        UnsafePointer<CChar>?,
        @convention(c) (UnsafePointer<CChar>?, UnsafeMutableRawPointer?) -> Void,
        UnsafeMutableRawPointer?,
        UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias ChannelSendFn = @convention(c) (
        UInt64, UnsafePointer<UInt8>?, Int, UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias ChannelSendBatchFn = @convention(c) (
        UInt64, UnsafePointer<UInt8>?, Int, UnsafeMutablePointer<Int>?, UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias ChannelRecvFn = @convention(c) (
        UInt64, UInt64, UnsafeMutablePointer<RutisBytes>?, UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias ChannelRecvIntoFn = @convention(c) (
        UInt64, UInt64, UnsafeMutablePointer<UInt8>?, Int, UnsafeMutablePointer<Int>?, UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias ChannelRecvBatchFn = @convention(c) (
        UInt64, UInt64, Int, Int, UnsafeMutablePointer<RutisBytes>?, UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias ChannelTryRecvBatchFn = @convention(c) (
        UInt64, Int, Int, UnsafeMutablePointer<RutisBytes>?, UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias FastOnSyncFn = @convention(c) (
        UInt64, UnsafePointer<CChar>?, RutisFastEventCb?, UnsafeMutableRawPointer?, UnsafeMutablePointer<OpaquePointer?>?
    ) -> UInt64
    internal typealias FastOffFn = @convention(c) (
        UInt64, UInt64, UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias FastBailIntoFn = @convention(c) (
        UInt64,
        UnsafePointer<CChar>?,
        UnsafePointer<UInt8>?,
        Int,
        UnsafeMutablePointer<UInt8>?,
        Int,
        UnsafeMutablePointer<Int>?,
        UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias FastEmitFn = @convention(c) (
        UInt64, UnsafePointer<CChar>?, UnsafePointer<UInt8>?, Int, UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias FastServiceRegisterFn = @convention(c) (
        UInt64, UnsafePointer<CChar>?, RutisFastServiceCb?, UnsafeMutableRawPointer?, UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias FastServiceRegisterMethodsFn = @convention(c) (
        UInt64, UnsafePointer<CChar>?, UnsafePointer<CChar>?, RutisFastServiceCb?, UnsafeMutableRawPointer?,
        UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias FastServiceUnregisterFn = @convention(c) (
        UInt64, UnsafePointer<CChar>?, UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias FastServiceCallIntoFn = @convention(c) (
        UInt64,
        UnsafePointer<CChar>?,
        UnsafePointer<CChar>?,
        UnsafePointer<UInt8>?,
        Int,
        UnsafeMutablePointer<UInt8>?,
        Int,
        UnsafeMutablePointer<Int>?,
        UnsafeMutablePointer<OpaquePointer?>?
    ) -> Int32
    internal typealias AbortFn = @convention(c) (UInt64) -> Void
    internal typealias DropFn = @convention(c) (UInt64) -> Void
    internal typealias HandleFinalizerFn = @convention(c) () -> (@convention(c) (UnsafeMutableRawPointer?) -> Void)
    internal typealias BytesAllocFn = @convention(c) (Int) -> RutisBytes
    internal typealias BytesFreeFn = @convention(c) (RutisBytes) -> Void
    internal typealias FreeStringFn = @convention(c) (UnsafeMutablePointer<CChar>?) -> Void
    internal typealias ErrorCodeFn = @convention(c) (OpaquePointer?) -> UInt32
    internal typealias ErrorStrFn = @convention(c) (OpaquePointer?) -> UnsafePointer<CChar>?
    internal typealias ErrorFreeFn = @convention(c) (OpaquePointer?) -> Void

    private static let sharedCache = LockedBox<RutisFFILibrary?>(nil)

    public let libraryPath: String
    private let dlHandle: UnsafeMutableRawPointer

    internal let fnAbiVersion: AbiVersionFn
    internal let fnManifestJson: ManifestJsonFn
    internal let fnCall: CallFn
    internal let fnStreamOpen: StreamOpenFn
    internal let fnStreamNext: StreamNextFn
    internal let fnStreamFree: StreamFreeFn
    internal let fnStreamPush: StreamPushFn
    internal let fnChannelSend: ChannelSendFn
    internal let fnChannelSendBatch: ChannelSendBatchFn
    internal let fnChannelRecv: ChannelRecvFn
    internal let fnChannelRecvInto: ChannelRecvIntoFn
    internal let fnChannelRecvBatch: ChannelRecvBatchFn
    internal let fnChannelTryRecvBatch: ChannelTryRecvBatchFn
    internal let fnFastOnSync: FastOnSyncFn
    internal let fnFastOff: FastOffFn
    internal let fnFastBailInto: FastBailIntoFn
    internal let fnFastEmit: FastEmitFn
    internal let fnFastServiceRegister: FastServiceRegisterFn
    internal let fnFastServiceRegisterMethods: FastServiceRegisterMethodsFn
    internal let fnFastServiceUnregister: FastServiceUnregisterFn
    internal let fnFastServiceCallInto: FastServiceCallIntoFn
    internal let fnAbort: AbortFn
    internal let fnDrop: DropFn
    internal let fnHandleFinalizer: HandleFinalizerFn
    internal let fnBytesAlloc: BytesAllocFn
    internal let fnBytesFree: BytesFreeFn
    internal let fnFreeString: FreeStringFn
    internal let fnErrorCode: ErrorCodeFn
    internal let fnErrorMessage: ErrorStrFn
    internal let fnErrorJson: ErrorStrFn
    internal let fnErrorFree: ErrorFreeFn

    public static func `default`() throws -> RutisFFILibrary {
        if let existing = sharedCache.read({ $0 }) {
            return existing
        }
        let loaded = try load()
        return sharedCache.withLock { cached in
            if let existing = cached { return existing }
            cached = loaded
            return loaded
        }
    }

    public static func load(path: String? = nil) throws -> RutisFFILibrary {
        let candidates = resolveCandidates(explicitPath: path)
        var lastReason = "no candidate library path found"
        for candidate in candidates {
            #if os(Windows)
            if let module = candidate.withCString(encodedAs: UTF16.self, { LoadLibraryW($0) }) {
                do {
                    return try RutisFFILibrary(path: candidate, handle: UnsafeMutableRawPointer(module))
                } catch {
                    FreeLibrary(module)
                    throw error
                }
            }
            lastReason = "\(candidate): LoadLibraryW error \(GetLastError())"
            #else
            if let handle = dlopen(candidate, RTLD_NOW | RTLD_LOCAL) {
                do { return try RutisFFILibrary(path: candidate, handle: handle) }
                catch { dlclose(handle); throw error }
            }
            if let errPtr = dlerror() {
                lastReason = "\(candidate): \(String(cString: errPtr))"
            } else {
                lastReason = "\(candidate): dlopen failed"
            }
            #endif
        }
        throw FFIError.local(
            code: .internalError,
            kind: "ffi_load_failed",
            message: "failed to load librutis_ffi (tried \(candidates.joined(separator: ", "))): \(lastReason)"
        )
    }

    private init(path: String, handle: UnsafeMutableRawPointer) throws {
        self.libraryPath = path
        self.dlHandle = handle
        self.fnAbiVersion = try Self.sym(handle, "rutis_abi_version", AbiVersionFn.self)
        self.fnManifestJson = try Self.sym(handle, "rutis_manifest_json", ManifestJsonFn.self)
        self.fnCall = try Self.sym(handle, "rutis_call", CallFn.self)
        self.fnStreamOpen = try Self.sym(handle, "rutis_stream_open", StreamOpenFn.self)
        self.fnStreamNext = try Self.sym(handle, "rutis_stream_next", StreamNextFn.self)
        self.fnStreamFree = try Self.sym(handle, "rutis_stream_free", StreamFreeFn.self)
        self.fnStreamPush = try Self.sym(handle, "rutis_stream", StreamPushFn.self)
        self.fnChannelSend = try Self.sym(handle, "rutis_channel_send", ChannelSendFn.self)
        self.fnChannelSendBatch = try Self.sym(handle, "rutis_channel_send_batch", ChannelSendBatchFn.self)
        self.fnChannelRecv = try Self.sym(handle, "rutis_channel_recv", ChannelRecvFn.self)
        self.fnChannelRecvInto = try Self.sym(handle, "rutis_channel_recv_into", ChannelRecvIntoFn.self)
        self.fnChannelRecvBatch = try Self.sym(handle, "rutis_channel_recv_batch", ChannelRecvBatchFn.self)
        self.fnChannelTryRecvBatch = try Self.sym(handle, "rutis_channel_try_recv_batch", ChannelTryRecvBatchFn.self)
        self.fnFastOnSync = try Self.sym(handle, "rutis_fast_on_sync", FastOnSyncFn.self)
        self.fnFastOff = try Self.sym(handle, "rutis_fast_off", FastOffFn.self)
        self.fnFastBailInto = try Self.sym(handle, "rutis_fast_bail_into", FastBailIntoFn.self)
        self.fnFastEmit = try Self.sym(handle, "rutis_fast_emit", FastEmitFn.self)
        self.fnFastServiceRegisterMethods = try Self.sym(handle, "rutis_fast_service_register_methods", FastServiceRegisterMethodsFn.self)
        self.fnFastServiceRegister = try Self.sym(handle, "rutis_fast_service_register", FastServiceRegisterFn.self)
        self.fnFastServiceUnregister = try Self.sym(handle, "rutis_fast_service_unregister", FastServiceUnregisterFn.self)
        self.fnFastServiceCallInto = try Self.sym(handle, "rutis_fast_service_call_into", FastServiceCallIntoFn.self)
        self.fnAbort = try Self.sym(handle, "rutis_abort", AbortFn.self)
        self.fnDrop = try Self.sym(handle, "rutis_drop", DropFn.self)
        self.fnHandleFinalizer = try Self.sym(handle, "rutis_handle_finalizer", HandleFinalizerFn.self)
        self.fnBytesAlloc = try Self.sym(handle, "rutis_bytes_alloc", BytesAllocFn.self)
        self.fnBytesFree = try Self.sym(handle, "rutis_bytes_free", BytesFreeFn.self)
        self.fnFreeString = try Self.sym(handle, "rutis_free_string", FreeStringFn.self)
        self.fnErrorCode = try Self.sym(handle, "rutis_error_code", ErrorCodeFn.self)
        self.fnErrorMessage = try Self.sym(handle, "rutis_error_message", ErrorStrFn.self)
        self.fnErrorJson = try Self.sym(handle, "rutis_error_json", ErrorStrFn.self)
        self.fnErrorFree = try Self.sym(handle, "rutis_error_free", ErrorFreeFn.self)

        let actualABI = fnAbiVersion()
        guard actualABI == RutisABI.version else {
            throw FFIError.local(
                code: .internalError,
                kind: "abi_mismatch",
                message: "librutis_ffi ABI version \(actualABI) does not match expected \(RutisABI.version)"
            )
        }
    }

    private static func sym<T>(_ handle: UnsafeMutableRawPointer, _ name: String, _ type: T.Type) throws -> T {
        #if os(Windows)
        let symbol = name.withCString { GetProcAddress(handle.assumingMemoryBound(to: HINSTANCE__.self), $0) }
        #else
        let symbol = dlsym(handle, name)
        #endif
        guard let raw = symbol else {
            throw FFIError.local(
                code: .internalError,
                kind: "missing_symbol",
                message: "librutis_ffi missing required C symbol '\(name)'"
            )
        }
        return unsafeBitCast(raw, to: type)
    }

    private static func resolveCandidates(explicitPath: String?) -> [String] {
        var out: [String] = []
        var seen = Set<String>()
        func add(_ candidate: String) {
            guard !candidate.isEmpty, !seen.contains(candidate) else { return }
            seen.insert(candidate)
            out.append(candidate)
        }

        if let explicitPath, !explicitPath.isEmpty {
            add(explicitPath)
            return out
        }
        if let envPath = ProcessInfo.processInfo.environment["RUTIS_FFI_LIB"], !envPath.isEmpty {
            add(envPath)
            return out
        }

        #if os(Windows)
        let libName = "rutis_ffi.dll"
        #elseif os(Linux)
        let libName = "librutis_ffi.so"
        #else
        let libName = "librutis_ffi.dylib"
        #endif

        let fm = FileManager.default
        if let cargoTarget = ProcessInfo.processInfo.environment["CARGO_TARGET_DIR"], !cargoTarget.isEmpty {
            let targetURL = URL(fileURLWithPath: cargoTarget)
            for profile in ["release", "debug"] {
                let candidate = targetURL.appendingPathComponent("\(profile)/\(libName)").path
                if fm.fileExists(atPath: candidate) {
                    add(candidate)
                }
            }
        }
        let anchors: [URL] = [
            URL(fileURLWithPath: #filePath).deletingLastPathComponent(),
            URL(fileURLWithPath: fm.currentDirectoryPath),
            URL(fileURLWithPath: CommandLine.arguments.first ?? fm.currentDirectoryPath).deletingLastPathComponent(),
        ]
        for anchor in anchors {
            var dir = anchor.standardizedFileURL
            for _ in 0..<8 {
                for profile in ["release", "debug"] {
                    let candidate = dir.appendingPathComponent("target/\(profile)/\(libName)").path
                    if fm.fileExists(atPath: candidate) {
                        add(candidate)
                    }
                }
                let parent = dir.deletingLastPathComponent()
                if parent.path == dir.path { break }
                dir = parent
            }
        }
        add(libName)
        return out
    }

    public func abiVersion() -> UInt32 {
        fnAbiVersion()
    }

    public func manifestJSON() -> String {
        guard let ptr = fnManifestJson() else { return "{}" }
        defer { fnFreeString(ptr) }
        return String(cString: ptr)
    }

    public func ping() throws -> PingResponse {
        try call(handle: RutisABI.globalHandle, op: RutisABI.Op.systemPing, paramsJSON: "{}")
    }

    public func callRaw(handle: UInt64, op: String, paramsJSON: String = "{}") throws -> String {
        var errPtr: OpaquePointer? = nil
        let resultPtr: UnsafeMutablePointer<CChar>? = op.withCString { cOp in
            paramsJSON.withCString { cParams in
                fnCall(handle, cOp, cParams, &errPtr)
            }
        }
        if let err = errPtr {
            if let resultPtr { fnFreeString(resultPtr) }
            throw takeError(err)
        }
        guard let resultPtr else {
            throw FFIError.local(code: .internalError, message: "rutis_call(\(op)) returned null without error")
        }
        defer { fnFreeString(resultPtr) }
        return String(cString: resultPtr)
    }

    internal func call<Res: Decodable>(handle: UInt64, op: String, paramsJSON: String = "{}") throws -> Res {
        let text = try callRaw(handle: handle, op: op, paramsJSON: paramsJSON)
        return try JSONDecoder().decode(Res.self, from: Data(text.utf8))
    }

    internal func call<Req: Encodable, Res: Decodable>(handle: UInt64, op: String, params: Req) throws -> Res {
        let data = try JSONEncoder().encode(params)
        let json = String(decoding: data, as: UTF8.self)
        return try call(handle: handle, op: op, paramsJSON: json)
    }

    internal func abort(_ abortHandle: UInt64) {
        fnAbort(abortHandle)
    }

    internal func drop(_ handle: UInt64) {
        fnDrop(handle)
    }

    internal func takeOwnedBytes(_ raw: RutisBytes) -> [UInt8] {
        defer { fnBytesFree(raw) }
        guard let ptr = raw.ptr, raw.len > 0 else { return [] }
        return Array(UnsafeBufferPointer(start: ptr, count: raw.len))
    }

    internal func takeError(_ err: OpaquePointer, neededOverride: Int? = nil) -> FFIError {
        defer { fnErrorFree(err) }
        let code = fnErrorCode(err)
        let msg = fnErrorMessage(err).map { String(cString: $0) } ?? "unknown FFI error"
        let rawJSON = fnErrorJson(err).map { String(cString: $0) } ?? "{}"
        if let env = try? JSONDecoder().decode(ErrorEnvelope.self, from: Data(rawJSON.utf8)) {
            return FFIError.fromEnvelope(env, rawJSON: rawJSON, neededBytes: neededOverride)
        }
        return FFIError(
            code: code,
            kind: "ffi_error",
            message: msg,
            retryable: false,
            rawJSON: rawJSON,
            details: nil,
            neededBytes: neededOverride
        )
    }
}
