import CRutisFFI
import Foundation

public typealias FastEventHandler = @Sendable ([UInt8]) throws -> [UInt8]?
public typealias FastServiceHandler = @Sendable (_ method: String, _ payload: [UInt8]) throws -> [UInt8]

public struct FastEventToken: Sendable, Equatable, Hashable {
    public let id: UInt64
    public let event: String
}

public struct FastServiceToken: Sendable, Equatable, Hashable {
    public let name: String
}

private final class EventCallbackBox: Sendable {
    let allocBytes: RutisFFILibrary.BytesAllocFn
    let handler: FastEventHandler

    init(allocBytes: RutisFFILibrary.BytesAllocFn, handler: @escaping FastEventHandler) {
        self.allocBytes = allocBytes
        self.handler = handler
    }
}

private final class ServiceCallbackBox: Sendable {
    let allocBytes: RutisFFILibrary.BytesAllocFn
    let handler: FastServiceHandler

    init(allocBytes: RutisFFILibrary.BytesAllocFn, handler: @escaping FastServiceHandler) {
        self.allocBytes = allocBytes
        self.handler = handler
    }
}

/// Process-wide integer token table mapping C `userdata` tokens to ARC-managed
/// Swift callback boxes without raw-pointer use-after-free on concurrent `off`.
internal final class FastCallbackTable: Sendable {
    private struct Storage {
        var nextToken: UInt = 1
        var events: [UInt: EventCallbackBox] = [:]
        var services: [UInt: ServiceCallbackBox] = [:]
    }

    internal static let shared = FastCallbackTable()
    private let storage = LockedBox(Storage())

    fileprivate func insertEvent(_ box: EventCallbackBox) -> UInt {
        storage.withLock { st in
            let token = st.nextToken
            st.nextToken &+= 1
            if st.nextToken == 0 { st.nextToken = 1 }
            st.events[token] = box
            return token
        }
    }

    fileprivate func eventBox(for token: UInt) -> EventCallbackBox? {
        storage.read { $0.events[token] }
    }

    internal func removeEvent(token: UInt) {
        storage.withLock { _ = $0.events.removeValue(forKey: token) }
    }

    fileprivate func insertService(_ box: ServiceCallbackBox) -> UInt {
        storage.withLock { st in
            let token = st.nextToken
            st.nextToken &+= 1
            if st.nextToken == 0 { st.nextToken = 1 }
            st.services[token] = box
            return token
        }
    }

    fileprivate func serviceBox(for token: UInt) -> ServiceCallbackBox? {
        storage.read { $0.services[token] }
    }

    internal func removeService(token: UInt) {
        storage.withLock { _ = $0.services.removeValue(forKey: token) }
    }
}

private func writeBytesResult(
    _ bytes: [UInt8],
    alloc: RutisFFILibrary.BytesAllocFn,
    into outResult: UnsafeMutablePointer<RutisBytes>?
) {
    guard let outResult else { return }
    if bytes.isEmpty {
        outResult.pointee = RutisBytes(ptr: nil, len: 0, cap: 0)
        return
    }
    let allocated = alloc(bytes.count)
    if let dst = allocated.ptr {
        bytes.withUnsafeBufferPointer { src in
            if let base = src.baseAddress {
                dst.update(from: base, count: bytes.count)
            }
        }
    }
    outResult.pointee = allocated
}

private let swiftFastEventTrampoline: @convention(c) (
    UnsafePointer<UInt8>?,
    Int,
    UnsafeMutableRawPointer?,
    UnsafeMutablePointer<RutisBytes>?
) -> Int32 = { payloadPtr, payloadLen, userdata, outResult in
    let token = UInt(bitPattern: userdata)
    guard let box = FastCallbackTable.shared.eventBox(for: token) else {
        outResult?.pointee = RutisBytes(ptr: nil, len: 0, cap: 0)
        return RutisABI.fastNoResult
    }
    let input: [UInt8]
    if let payloadPtr, payloadLen > 0 {
        input = Array(UnsafeBufferPointer(start: payloadPtr, count: payloadLen))
    } else {
        input = []
    }
    do {
        guard let output = try box.handler(input) else {
            outResult?.pointee = RutisBytes(ptr: nil, len: 0, cap: 0)
            return RutisABI.fastNoResult
        }
        writeBytesResult(output, alloc: box.allocBytes, into: outResult)
        return RutisABI.fastOk
    } catch {
        outResult?.pointee = RutisBytes(ptr: nil, len: 0, cap: 0)
        return -1
    }
}

private let swiftFastServiceTrampoline: @convention(c) (
    UnsafePointer<CChar>?,
    Int,
    UnsafePointer<UInt8>?,
    Int,
    UnsafeMutableRawPointer?,
    UnsafeMutablePointer<RutisBytes>?
) -> Int32 = { methodPtr, methodLen, payloadPtr, payloadLen, userdata, outResult in
    let token = UInt(bitPattern: userdata)
    guard let box = FastCallbackTable.shared.serviceBox(for: token) else {
        outResult?.pointee = RutisBytes(ptr: nil, len: 0, cap: 0)
        return -1
    }
    let method: String
    if let methodPtr, methodLen > 0 {
        let bytes = UnsafeBufferPointer(
            start: UnsafeRawPointer(methodPtr).assumingMemoryBound(to: UInt8.self),
            count: methodLen
        )
        method = String(decoding: bytes, as: UTF8.self)
    } else {
        method = ""
    }
    let input: [UInt8]
    if let payloadPtr, payloadLen > 0 {
        input = Array(UnsafeBufferPointer(start: payloadPtr, count: payloadLen))
    } else {
        input = []
    }
    do {
        let output = try box.handler(method, input)
        writeBytesResult(output, alloc: box.allocBytes, into: outResult)
        return RutisABI.fastOk
    } catch {
        outResult?.pointee = RutisBytes(ptr: nil, len: 0, cap: 0)
        return -1
    }
}

extension RutisHost {
    public func onSync(event: String, handler: @escaping FastEventHandler) throws -> FastEventToken {
        let box = EventCallbackBox(allocBytes: library.fnBytesAlloc, handler: handler)
        let token = FastCallbackTable.shared.insertEvent(box)
        var errPtr: OpaquePointer? = nil
        let listenerID: UInt64 = event.withCString { cEvent in
            library.fnFastOnSync(
                rawHandle,
                cEvent,
                swiftFastEventTrampoline,
                UnsafeMutableRawPointer(bitPattern: token),
                &errPtr
            )
        }
        if let err = errPtr {
            FastCallbackTable.shared.removeEvent(token: token)
            throw library.takeError(err)
        }
        if listenerID == 0 {
            FastCallbackTable.shared.removeEvent(token: token)
            throw FFIError.local(code: .internalError, message: "rutis_fast_on_sync returned 0 without error")
        }
        trackEventListener(listenerID: listenerID, token: token)
        return FastEventToken(id: listenerID, event: event)
    }

    public func off(_ listenerID: UInt64) throws {
        var errPtr: OpaquePointer? = nil
        let rc = library.fnFastOff(rawHandle, listenerID, &errPtr)
        if let err = errPtr { throw library.takeError(err) }
        if rc != 0 {
            throw FFIError.local(code: .internalError, message: "rutis_fast_off failed with status \(rc)")
        }
        if let token = untrackEventListener(listenerID: listenerID) {
            FastCallbackTable.shared.removeEvent(token: token)
        }
    }

    public func bailInto(event: String, payload: [UInt8], into buffer: inout [UInt8]) throws -> Int? {
        var outLen = 0
        var errPtr: OpaquePointer? = nil
        let rc: Int32 = event.withCString { cEvent in
            payload.withUnsafeBufferPointer { inBuf in
                buffer.withUnsafeMutableBufferPointer { outBuf in
                    library.fnFastBailInto(
                        rawHandle,
                        cEvent,
                        inBuf.baseAddress,
                        inBuf.count,
                        outBuf.baseAddress,
                        outBuf.count,
                        &outLen,
                        &errPtr
                    )
                }
            }
        }
        if let err = errPtr {
            throw library.takeError(err, neededOverride: outLen > 0 ? outLen : nil)
        }
        if rc == 1 { return nil }
        if rc != 0 {
            throw FFIError.local(code: .internalError, message: "rutis_fast_bail_into failed with status \(rc)")
        }
        return outLen
    }

    public func emit(event: String, payload: [UInt8]) throws {
        var errPtr: OpaquePointer? = nil
        let rc: Int32 = event.withCString { cEvent in
            payload.withUnsafeBufferPointer { inBuf in
                library.fnFastEmit(rawHandle, cEvent, inBuf.baseAddress, inBuf.count, &errPtr)
            }
        }
        if let err = errPtr { throw library.takeError(err) }
        if rc != 0 {
            throw FFIError.local(code: .internalError, message: "rutis_fast_emit failed with status \(rc)")
        }
    }

    public func registerService(name: String, handler: @escaping FastServiceHandler) throws -> FastServiceToken {
        try registerService(name: name, methods: [], handler: handler)
    }

    @discardableResult
    public func registerService(name: String, methods: [String], handler: @escaping FastServiceHandler) throws -> FastServiceToken {
        let names = String(decoding: try JSONEncoder().encode(methods), as: UTF8.self)
        let box = ServiceCallbackBox(allocBytes: library.fnBytesAlloc, handler: handler)
        let token = FastCallbackTable.shared.insertService(box)
        var errPtr: OpaquePointer? = nil
        let rc: Int32 = name.withCString { cName in
            if !methods.isEmpty {
                return names.withCString { methodsJSON in
                    library.fnFastServiceRegisterMethods(
                        rawHandle, cName, methodsJSON, swiftFastServiceTrampoline,
                        UnsafeMutableRawPointer(bitPattern: token), &errPtr
                    )
                }
            }
            return library.fnFastServiceRegister(
                rawHandle,
                cName,
                swiftFastServiceTrampoline,
                UnsafeMutableRawPointer(bitPattern: token),
                &errPtr
            )
        }
        if let err = errPtr {
            FastCallbackTable.shared.removeService(token: token)
            throw library.takeError(err)
        }
        if rc != 0 {
            FastCallbackTable.shared.removeService(token: token)
            throw FFIError.local(code: .internalError, message: "rutis_fast_service_register failed with status \(rc)")
        }
        if let replacedToken = trackService(name: name, token: token) {
            FastCallbackTable.shared.removeService(token: replacedToken)
        }
        return FastServiceToken(name: name)
    }

    public func unregisterService(_ name: String) throws {
        var errPtr: OpaquePointer? = nil
        let rc: Int32 = name.withCString { cName in
            library.fnFastServiceUnregister(rawHandle, cName, &errPtr)
        }
        if let err = errPtr { throw library.takeError(err) }
        if rc != 0 {
            throw FFIError.local(code: .internalError, message: "rutis_fast_service_unregister failed with status \(rc)")
        }
        if let token = untrackService(name: name) {
            FastCallbackTable.shared.removeService(token: token)
        }
    }

    public func callServiceInto(
        service: String,
        method: String,
        payload: [UInt8],
        into buffer: inout [UInt8]
    ) throws -> Int {
        var outLen = 0
        var errPtr: OpaquePointer? = nil
        let rc: Int32 = service.withCString { cService in
            method.withCString { cMethod in
                payload.withUnsafeBufferPointer { inBuf in
                    buffer.withUnsafeMutableBufferPointer { outBuf in
                        library.fnFastServiceCallInto(
                            rawHandle,
                            cService,
                            cMethod,
                            inBuf.baseAddress,
                            inBuf.count,
                            outBuf.baseAddress,
                            outBuf.count,
                            &outLen,
                            &errPtr
                        )
                    }
                }
            }
        }
        if let err = errPtr {
            throw library.takeError(err, neededOverride: outLen > 0 ? outLen : nil)
        }
        if rc != 0 {
            throw FFIError.local(code: .internalError, message: "rutis_fast_service_call_into failed with status \(rc)")
        }
        return outLen
    }
}
