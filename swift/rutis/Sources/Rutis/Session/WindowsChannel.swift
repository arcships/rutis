#if os(Windows)
import WinSDK

// Local runtimes use the host's authenticated loopback TCP channel. The
// session owns its socket until both the reader and writer have retired.
enum WindowsStream {
    private static let initialized: Int32 = {
        var data = WSADATA()
        return WSAStartup(0x0202, &data)
    }()

    private static func failure(_ action: String) -> ChannelError {
        ChannelError("\(action): Winsock \(WSAGetLastError())")
    }

    static func configure(_ fd: SOCKET) {
        func option(_ level: Int32, _ name: Int32, _ value: Int32) {
            withUnsafeBytes(of: value) {
                _ = setsockopt(fd, level, name, $0.baseAddress!.assumingMemoryBound(to: CChar.self), Int32($0.count))
            }
        }
        option(SOL_SOCKET, SO_SNDTIMEO, 60_000)
        option(Int32(IPPROTO_TCP.rawValue), TCP_NODELAY, 1)
    }

    static func dial(_ port: UInt16) throws -> SOCKET {
        guard initialized == 0 else { throw ChannelError("WSAStartup: \(initialized)") }
        // Use the same overlapped-capable handle as socket(). The reader
        // can block in recv while the writer sends a reply on this socket.
        let flags = DWORD(WSA_FLAG_NO_HANDLE_INHERIT | WSA_FLAG_OVERLAPPED)
        let fd = WSASocketW(AF_INET, SOCK_STREAM, 0, nil, 0, flags)
        guard fd != INVALID_SOCKET else { throw failure("socket") }
        var address = sockaddr_in()
        address.sin_family = ADDRESS_FAMILY(AF_INET)
        address.sin_port = port.bigEndian
        address.sin_addr.S_un.S_addr = UInt32(0x7F000001).bigEndian
        let result = withUnsafePointer(to: &address) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                connect(fd, $0, Int32(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard result == 0 else {
            let error = failure("connect")
            _ = closesocket(fd)
            throw error
        }
        return fd
    }

    static func send(_ fd: SOCKET, _ data: [UInt8], from offset: Int) throws -> Int {
        let count = data.withUnsafeBytes {
            WinSDK.send(fd, ($0.baseAddress! + offset).assumingMemoryBound(to: CChar.self), Int32($0.count - offset), 0)
        }
        guard count >= 0 else { throw failure("send") }
        return Int(count)
    }

    static func receive(_ fd: SOCKET, _ buffer: inout [UInt8]) throws -> Int {
        let count = buffer.withUnsafeMutableBytes {
            recv(fd, $0.baseAddress!.assumingMemoryBound(to: CChar.self), Int32($0.count), 0)
        }
        guard count >= 0 else { throw failure("recv") }
        return Int(count)
    }
}

extension Channels {
    static func dialTCP(_ address: String) throws -> SOCKET {
        let prefix = "127.0.0.1:"
        guard address.hasPrefix(prefix), let port = UInt16(address.dropFirst(prefix.count)), port > 0 else {
            throw ChannelError("invalid local channel address \(address)")
        }
        return try WindowsStream.dial(port)
    }
}
#endif
