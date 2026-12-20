import Foundation
import Darwin
import dnssd
import Capacitor
import CryptoKit
import Network
import Security

// PinnedTls (SRV-8, docs/tls.md): HTTPS requests and WebSockets that accept exactly one
// user-pinned certificate. JS side: app/src/core/tls/plugin.ts. `request` and `openSocket`
// are used only for servers the user pinned.
//
// `systemRequest` (iOS only): REST requests with the operating system's normal trust, on one
// long-lived URLSession per origin that never follows a redirect. CapacitorHttp with
// `disableRedirects` builds a new URLSession for every request, so every call paid a fresh
// TCP + TLS handshake; this keeps connections alive like URLSession.shared without
// replaying a token or password to a redirect target (docs/AUDIT.md §7).
//
// Only the plugin class may carry an Objective-C name annotation with a parenthesised name:
// `npx cap sync` registers the first such annotation of every Swift file in this package as
// a plugin class (Capacitor CLI util/iosplugin.js).

@objc(PinnedTlsPlugin)
public class PinnedTlsPlugin: CAPPlugin, CAPBridgedPlugin {
    public let identifier = "PinnedTlsPlugin"
    public let jsName = "PinnedTls"
    public let pluginMethods: [CAPPluginMethod] = [
        CAPPluginMethod(name: "inspect", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "request", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "systemRequest", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "openSocket", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "send", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "ack", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "closeSocket", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "openTcp", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "sendTcp", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "ackTcp", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "upgradeTcpTls", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "closeTcp", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "sendWol", returnType: CAPPluginReturnPromise),
        CAPPluginMethod(name: "discoverVncHosts", returnType: CAPPluginReturnPromise)
    ]

    /// All socket state lives on this serial queue (also every URLSession's delegate queue).
    let queue = DispatchQueue(label: "io.github.testyfishy.omg.pinnedtls")
    private var sockets: [String: PinnedSocket] = [:]
    private var tcpSockets: [String: DirectTcpTransport] = [:]
    private var pendingTcpOpens: Set<String> = []
    private var loopbackServer: LoopbackProxyServer?
    private var discoverySessions: [UUID: VncDiscoverySession] = [:]
    /// Long-lived REST sessions (keep-alive), keyed by trust mode, origin and pin set. Only
    /// touched on `queue`. A session validated under one pin set never serves another one,
    /// nor system trust.
    private var restSessions: [String: RestSession] = [:]

    deinit {
        let server = loopbackServer
        let tcp = tcpSockets
        let ws = sockets
        queue.async {
            for (_, sock) in tcp { sock.close() }
            for (_, socket) in ws { socket.close(code: 1001, reason: "") }
            server?.shutdown()
        }
    }

    // MARK: - inspect

    @objc func inspect(_ call: CAPPluginCall) {
        guard let url = call.getString("url").flatMap({ URL(string: $0) }),
              let endpoint = Endpoint(url: url),
              let probeUrl = URL(string: "https://\(endpoint.urlHost):\(endpoint.port)/") else {
            call.reject("An https URL is required", Failure.badRequest)
            return
        }
        let timeout = PinnedTlsPlugin.timeout(call, 10_000)
        let delegate = PinDelegate(endpoint: endpoint, pins: [], inspectOnly: true)
        let session = makeSession(delegate: delegate, timeout: timeout)
        var request = URLRequest(url: probeUrl, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: timeout)
        request.httpMethod = "HEAD"
        // The delegate cancels the challenge, so this request is never sent: only the TLS
        // handshake runs, far enough to read the leaf certificate.
        let task = session.dataTask(with: request) { _, _, error in
            session.finishTasksAndInvalidate()
            if let der = delegate.presentedDer {
                call.resolve(["der": der.base64EncodedString()])
            } else {
                let code = Failure.classify(error, delegate: delegate)
                call.reject(error?.localizedDescription ?? "No certificate", code == Failure.pinMismatch ? Failure.tls : code)
            }
        }
        task.resume()
    }

    // MARK: - request

    @objc func request(_ call: CAPPluginCall) {
        guard let urlString = call.getString("url"),
              let url = URL(string: urlString),
              url.scheme?.lowercased() == "https",
              let endpoint = Endpoint(url: url),
              let pins = PinnedTlsPlugin.pins(call) else {
            call.reject("An https URL and pins are required", Failure.badRequest)
            return
        }
        let request = PinnedTlsPlugin.restRequest(call, url: url)
        let key = "pin|\(endpoint.host)|\(endpoint.port)|\(pins.sorted().joined(separator: ","))"
        queue.async {
            // One session per endpoint + pin set, reused (keep-alive). Every new connection
            // still passes the pin check in `PinDelegate`.
            let rest = self.restSession(key) {
                let delegate = PinDelegate(endpoint: endpoint, pins: pins, inspectOnly: false)
                return RestSession(session: self.makeSession(delegate: delegate, timeout: PinnedTlsPlugin.sessionTimeout),
                                   metrics: delegate.metrics, pinDelegate: delegate)
            }
            self.run(rest, key: key, request: request, call: call, cookies: false)
        }
    }

    // MARK: - systemRequest (iOS: REST with system trust and connection reuse)

    @objc func systemRequest(_ call: CAPPluginCall) {
        guard let urlString = call.getString("url"),
              let url = URL(string: urlString),
              let scheme = url.scheme?.lowercased(), scheme == "https" || scheme == "http",
              let rawHost = url.host, !rawHost.isEmpty else {
            call.reject("An http or https URL is required", Failure.badRequest)
            return
        }
        let host = Endpoint.normalize(rawHost)
        let port = url.port ?? (scheme == "https" ? 443 : 80)
        let request = PinnedTlsPlugin.restRequest(call, url: url)
        let key = "sys|\(scheme)|\(host)|\(port)"
        queue.async {
            let rest = self.restSession(key) {
                let delegate = SystemDelegate()
                return RestSession(session: self.makeSystemSession(delegate: delegate),
                                   metrics: delegate.metrics, pinDelegate: nil)
            }
            self.run(rest, key: key, request: request, call: call, cookies: true)
        }
    }

    /// Called on `queue`.
    private func restSession(_ key: String, make: () -> RestSession) -> RestSession {
        if let existing = restSessions[key] { return existing }
        if restSessions.count >= 16 {
            for (_, old) in restSessions { old.session.finishTasksAndInvalidate() }
            restSessions.removeAll()
        }
        let created = make()
        restSessions[key] = created
        return created
    }

    /// Called on `queue`. A session that failed is dropped (its in-flight tasks finish), so a
    /// stale connection after a network change, or a pin mismatch, never sticks.
    private func evict(_ key: String, _ rest: RestSession) {
        guard let current = restSessions[key], current === rest else { return }
        restSessions.removeValue(forKey: key)
        rest.session.finishTasksAndInvalidate()
    }

    /// Called on `queue`.
    private func run(_ rest: RestSession, key: String, request: URLRequest, call: CAPPluginCall, cookies: Bool) {
        let ref = TaskRef()
        let task = rest.session.dataTask(with: request) { data, response, error in
            // On the session's delegate queue, whose underlying queue is `queue`.
            let metrics = rest.metrics.take(ref.id)
            guard error == nil, let http = response as? HTTPURLResponse else {
                self.evict(key, rest)
                if let delegate = rest.pinDelegate {
                    PinnedTlsPlugin.reject(call, error: error, delegate: delegate)
                } else {
                    let code = Failure.classifyUrlError(error)
                    let msg = Failure.sanitize(error?.localizedDescription, fallback: code)
                    call.reject(msg, code, nil, [:])
                }
                return
            }
            if cookies {
                // What CapacitorHttp does with a response's cookies (shared store, then the WebView).
                HttpRequestHandler.setCookiesFromResponse(http, self.bridge?.config)
            }
            var headers: [String: String] = [:]
            for (key, value) in http.allHeaderFields {
                if let k = key as? String { headers[k] = "\(value)" }
            }
            let text = data.map { String(decoding: $0, as: UTF8.self) } ?? ""
            var result: [String: Any] = ["status": http.statusCode, "headers": headers, "data": text]
            for (k, v) in metrics { result[k] = v }
            call.resolve(result)
        }
        ref.id = task.taskIdentifier
        task.resume()
    }

    /// The URLRequest for `request` / `systemRequest`: method, headers, body, timeout, no cache.
    static func restRequest(_ call: CAPPluginCall, url: URL) -> URLRequest {
        let timeout = PinnedTlsPlugin.timeout(call, 15_000)
        var request = URLRequest(url: url, cachePolicy: .reloadIgnoringLocalCacheData, timeoutInterval: timeout)
        request.httpMethod = (call.getString("method") ?? "GET").uppercased()
        if let headers = call.getObject("headers") {
            for (key, value) in headers {
                if let text = value as? String { request.setValue(text, forHTTPHeaderField: key) }
            }
        }
        if let data = call.getString("data"), request.httpMethod != "GET", request.httpMethod != "HEAD" {
            request.httpBody = Data(data.utf8)
        }
        return request
    }

    /// Idle timeout of a shared REST session; each request carries its own (shorter) one.
    static let sessionTimeout: TimeInterval = 120

    // MARK: - sockets

    @objc func openSocket(_ call: CAPPluginCall) {
        guard let id = call.getString("id"), !id.isEmpty,
              let url = call.getString("url").flatMap({ URL(string: $0) }),
              url.scheme?.lowercased() == "wss",
              let endpoint = Endpoint(url: url),
              let pins = PinnedTlsPlugin.pins(call) else {
            call.reject("An id, a wss URL and pins are required", Failure.badRequest)
            return
        }
        let protocols = call.getArray("protocols", String.self) ?? []
        let timeout = PinnedTlsPlugin.timeout(call, 15_000)
        queue.async {
            if self.sockets[id] != nil {
                call.reject("Duplicate socket id", Failure.badRequest)
                return
            }
            let delegate = PinDelegate(endpoint: endpoint, pins: pins, inspectOnly: false)
            let session = self.makeSession(delegate: delegate, timeout: timeout)
            let task = session.webSocketTask(with: url, protocols: protocols)
            task.maximumMessageSize = 16 * 1024 * 1024
            let socket = PinnedSocket(id: id, plugin: self, session: session, task: task, delegate: delegate)
            delegate.socket = socket
            self.sockets[id] = socket
            task.resume()
            socket.receiveNext()
            call.resolve()
        }
    }

    @objc func send(_ call: CAPPluginCall) {
        let id = call.getString("id") ?? ""
        let messages = call.getArray("messages", String.self) ?? []
        queue.async {
            guard let socket = self.sockets[id] else {
                call.reject("Socket is closed", Failure.unreachable)
                return
            }
            socket.send(messages) { ok in
                if ok { call.resolve() } else { call.reject("Send failed", Failure.unreachable) }
            }
        }
    }

    @objc func ack(_ call: CAPPluginCall) {
        let id = call.getString("id") ?? ""
        queue.async {
            self.sockets[id]?.ack()
            call.resolve()
        }
    }

    @objc func closeSocket(_ call: CAPPluginCall) {
        let id = call.getString("id") ?? ""
        let code = call.getInt("code") ?? 1000
        let reason = call.getString("reason") ?? ""
        queue.async {
            self.sockets[id]?.close(code: code, reason: reason)
            call.resolve()
        }
    }

    // Called on `queue` by PinnedSocket.
    func emit(_ event: [String: Any]) {
        notifyListeners("socket", data: event)
    }

    func forget(_ id: String) {
        sockets.removeValue(forKey: id)
    }

    // MARK: - direct LAN TCP sockets (v2.1 Direct VNC + Opt-9 Loopback WS Proxy)

    @objc func openTcp(_ call: CAPPluginCall) {
        guard let id = call.getString("id"), !id.isEmpty,
              let host = call.getString("host"), !host.isEmpty,
              let portInt = call.getInt("port"), portInt >= 1, portInt <= 65535,
              let port = NWEndpoint.Port(rawValue: UInt16(portInt)) else {
            call.reject("An id, host and valid port are required", Failure.badRequest)
            return
        }
        let timeoutSec = PinnedTlsPlugin.timeout(call, 12_000)
        let tlsCapable = call.getBool("tlsUpgradeCapable") ?? false
        let wantLoopback = call.getBool("loopback") ?? false
        queue.async {
            if self.tcpSockets[id] != nil || self.pendingTcpOpens.contains(id) {
                call.reject("Duplicate TCP socket id", Failure.badRequest)
                return
            }
            if !wantLoopback {
                self.startDirectTcp(
                    id: id,
                    host: host,
                    portInt: portInt,
                    port: port,
                    timeoutSec: timeoutSec,
                    tlsCapable: tlsCapable,
                    deferReads: false
                )
                call.resolve()
                return
            }

            self.pendingTcpOpens.insert(id)
            let server = self.getOrCreateLoopbackServer()
            server.ensureReady { [weak self] boundPort in
                guard let self = self else {
                    call.reject("Plugin deallocated", Failure.unreachable)
                    return
                }
                guard self.pendingTcpOpens.remove(id) != nil else {
                    call.reject("TCP socket closed during connect", Failure.unreachable)
                    return
                }
                if self.tcpSockets[id] != nil {
                    call.reject("Duplicate TCP socket id", Failure.badRequest)
                    return
                }
                if let wsPort = boundPort, let token = LoopbackProxyServer.generateToken() {
                    server.registerToken(token, forTcpId: id)
                    self.startDirectTcp(
                        id: id,
                        host: host,
                        portInt: portInt,
                        port: port,
                        timeoutSec: timeoutSec,
                        tlsCapable: tlsCapable,
                        deferReads: true
                    )
                    call.resolve([
                        "wsUrl": "ws://127.0.0.1:\(wsPort)/rfb",
                        "wsToken": token
                    ])
                } else {
                    // Seamless fallback to classic Capacitor bridge when loopback listener is unavailable.
                    self.startDirectTcp(
                        id: id,
                        host: host,
                        portInt: portInt,
                        port: port,
                        timeoutSec: timeoutSec,
                        tlsCapable: tlsCapable,
                        deferReads: false
                    )
                    call.resolve([:])
                }
            }
        }
    }

    /// Called strictly on `queue`.
    private func getOrCreateLoopbackServer() -> LoopbackProxyServer {
        if let existing = loopbackServer { return existing }
        let created = LoopbackProxyServer(plugin: self, queue: queue)
        loopbackServer = created
        return created
    }

    /// Called strictly on `queue`.
    private func startDirectTcp(
        id: String,
        host: String,
        portInt: Int,
        port: NWEndpoint.Port,
        timeoutSec: TimeInterval,
        tlsCapable: Bool,
        deferReads: Bool
    ) {
        if tlsCapable {
            let sock = DirectStreamTcpSocket(
                id: id,
                plugin: self,
                host: host,
                port: portInt,
                timeout: timeoutSec,
                deferReads: deferReads
            )
            tcpSockets[id] = sock
            sock.start()
        } else {
            let tcpOptions = NWProtocolTCP.Options()
            tcpOptions.noDelay = true
            let params = NWParameters(tls: nil, tcp: tcpOptions)
            let conn = NWConnection(host: NWEndpoint.Host(host), port: port, using: params)
            let sock = DirectTcpSocket(
                id: id,
                plugin: self,
                connection: conn,
                timeout: timeoutSec,
                deferReads: deferReads
            )
            tcpSockets[id] = sock
            sock.start()
        }
    }

    @objc func sendTcp(_ call: CAPPluginCall) {
        let id = call.getString("id") ?? ""
        guard let b64 = call.getString("data"), let data = Data(base64Encoded: b64) else {
            call.reject("Base64 data is required", Failure.badRequest)
            return
        }
        queue.async {
            guard let sock = self.tcpSockets[id] else {
                call.reject("TCP socket is closed", Failure.unreachable)
                return
            }
            sock.send(data) { ok in
                if ok { call.resolve() } else { call.reject("TCP send failed", Failure.unreachable) }
            }
        }
    }

    @objc func ackTcp(_ call: CAPPluginCall) {
        let id = call.getString("id") ?? ""
        queue.async {
            self.tcpSockets[id]?.ack()
            call.resolve()
        }
    }

    @objc func upgradeTcpTls(_ call: CAPPluginCall) {
        let id = call.getString("id") ?? ""
        let allowSelfSigned = call.getBool("allowSelfSigned") ?? true
        queue.async {
            guard let sock = self.tcpSockets[id] else {
                call.reject("TCP socket is closed", Failure.unreachable)
                return
            }
            if sock.upgradeToTls(allowSelfSigned: allowSelfSigned) {
                call.resolve()
            } else {
                call.reject("Socket requires TLS-upgradeable stream", "RECONNECT_TLS_CAPABLE")
            }
        }
    }

    @objc func closeTcp(_ call: CAPPluginCall) {
        let id = call.getString("id") ?? ""
        queue.async {
            self.pendingTcpOpens.remove(id)
            self.loopbackServer?.invalidateToken(forTcpId: id)
            self.tcpSockets[id]?.close()
            call.resolve()
        }
    }

    func emitTcp(_ event: [String: Any]) {
        notifyListeners("tcp", data: event)
    }

    func forgetTcp(_ id: String) {
        pendingTcpOpens.remove(id)
        loopbackServer?.invalidateToken(forTcpId: id)
        tcpSockets.removeValue(forKey: id)
    }

    /// Called strictly on `queue`.
    func tcpSocket(forId id: String) -> DirectTcpTransport? {
        tcpSockets[id]
    }

    /// Called strictly on `queue`.
    func invalidateLoopbackToken(forTcpId id: String) {
        loopbackServer?.invalidateToken(forTcpId: id)
    }

    // MARK: - Wake-on-LAN & LAN VNC Discovery (v2.3)

    @objc func sendWol(_ call: CAPPluginCall) {
        guard let rawMac = call.getString("mac"),
              let macBytes = PinnedTlsPlugin.parseMacAddress(rawMac) else {
            call.reject("Invalid MAC address", Failure.badRequest)
            return
        }
        let customBroadcast: String?
        if let trimmed = call.getString("broadcast")?.trimmingCharacters(in: .whitespacesAndNewlines),
           !trimmed.isEmpty {
            customBroadcast = trimmed
        } else {
            customBroadcast = nil
        }
        let portInt = call.getInt("port") ?? 9
        guard portInt >= 1, portInt <= 65535 else {
            call.reject("Invalid UDP port", Failure.badRequest)
            return
        }

        var packet = [UInt8](repeating: 0xff, count: 6)
        packet.reserveCapacity(102)
        for _ in 0..<16 {
            packet.append(contentsOf: macBytes)
        }

        queue.async {
            // Enumerate active IPv4 LAN broadcast addresses when no custom broadcast is specified
            // so Wake-on-LAN still reaches Wi-Fi/Ethernet interfaces while VPN/Tailscale is active.
            var targets: [in_addr] = []
            if let custom = customBroadcast {
                var a = in_addr()
                guard Darwin.inet_pton(AF_INET, custom, &a) == 1 else {
                    call.reject("Invalid broadcast IPv4 address", Failure.badRequest)
                    return
                }
                targets.append(a)
            } else {
                targets = PinnedTlsPlugin.lanBroadcastAddresses()
                var fallback = in_addr()
                if Darwin.inet_pton(AF_INET, "255.255.255.255", &fallback) == 1 {
                    targets.append(fallback)
                }
            }

            let fd = Darwin.socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
            guard fd >= 0 else {
                let err = errno
                call.reject("Failed to create UDP socket (errno \(err))", Failure.unreachable)
                return
            }
            defer { Darwin.close(fd) }

            var broadcastEnable: Int32 = 1
            let optStatus = Darwin.setsockopt(
                fd,
                SOL_SOCKET,
                SO_BROADCAST,
                &broadcastEnable,
                socklen_t(MemoryLayout<Int32>.size)
            )
            guard optStatus == 0 else {
                let err = errno
                call.reject("Failed to enable SO_BROADCAST (errno \(err))", Failure.unreachable)
                return
            }

            var sentAny = false
            var lastErr: Int32 = 0
            for targetAddr in targets {
                var addr = sockaddr_in()
                addr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
                addr.sin_family = sa_family_t(AF_INET)
                addr.sin_port = UInt16(portInt).bigEndian
                addr.sin_addr = targetAddr

                let sent = packet.withUnsafeBytes { buf -> ssize_t in
                    guard let base = buf.baseAddress else { return -1 }
                    return withUnsafePointer(to: &addr) { addrPtr in
                        addrPtr.withMemoryRebound(to: sockaddr.self, capacity: 1) { sockAddrPtr in
                            Darwin.sendto(
                                fd,
                                base,
                                buf.count,
                                0,
                                sockAddrPtr,
                                socklen_t(MemoryLayout<sockaddr_in>.size)
                            )
                        }
                    }
                }
                if sent == packet.count {
                    sentAny = true
                } else {
                    lastErr = errno
                }
            }

            if sentAny {
                call.resolve()
            } else {
                call.reject("Wake-on-LAN send failed (errno \(lastErr))", Failure.unreachable)
            }
        }
    }

    private static func lanBroadcastAddresses() -> [in_addr] {
        var result: [in_addr] = []
        var seen: Set<UInt32> = []
        var ifaddrPtr: UnsafeMutablePointer<ifaddrs>?
        guard Darwin.getifaddrs(&ifaddrPtr) == 0, let first = ifaddrPtr else { return result }
        defer { Darwin.freeifaddrs(first) }

        var ptr: UnsafeMutablePointer<ifaddrs>? = first
        while let current = ptr {
            let flags = Int32(current.pointee.ifa_flags)
            let isUp = (flags & IFF_UP) != 0
            let isBroadcast = (flags & IFF_BROADCAST) != 0
            let isLoopback = (flags & IFF_LOOPBACK) != 0
            if isUp && isBroadcast && !isLoopback,
               let dst = current.pointee.ifa_dstaddr,
               dst.pointee.sa_family == sa_family_t(AF_INET) {
                let sin = dst.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { $0.pointee }
                if sin.sin_addr.s_addr != 0 && seen.insert(sin.sin_addr.s_addr).inserted {
                    result.append(sin.sin_addr)
                }
            }
            ptr = current.pointee.ifa_next
        }
        return result
    }

    @objc func discoverVncHosts(_ call: CAPPluginCall) {
        let timeoutMs = min(max(call.getInt("timeoutMs") ?? 2_000, 500), 4_000)
        queue.async {
            let sid = UUID()
            let session = VncDiscoverySession(queue: self.queue, timeoutMs: timeoutMs, call: call) { [weak self] in
                self?.discoverySessions.removeValue(forKey: sid)
            }
            self.discoverySessions[sid] = session
            session.start()
        }
    }

    private static func parseMacAddress(_ raw: String) -> [UInt8]? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        let hex: String
        if trimmed.count == 12 {
            hex = trimmed
        } else if trimmed.count == 17 {
            let chars = Array(trimmed)
            let sep = chars[2]
            guard sep == ":" || sep == "-" else { return nil }
            var stripped = ""
            stripped.reserveCapacity(12)
            for idx in 0..<17 {
                if idx % 3 == 2 {
                    guard chars[idx] == sep else { return nil }
                } else {
                    stripped.append(chars[idx])
                }
            }
            hex = stripped
        } else {
            return nil
        }

        guard hex.count == 12, hex.allSatisfy({ $0.isASCII && $0.isHexDigit }) else { return nil }
        var bytes: [UInt8] = []
        bytes.reserveCapacity(6)
        var i = hex.startIndex
        for _ in 0..<6 {
            let next = hex.index(i, offsetBy: 2)
            guard let byte = UInt8(hex[i..<next], radix: 16) else { return nil }
            bytes.append(byte)
            i = next
        }
        return bytes
    }

    // MARK: - helpers

    private func makeSession(delegate: PinDelegate, timeout: TimeInterval) -> URLSession {
        let config = URLSessionConfiguration.ephemeral
        config.timeoutIntervalForRequest = timeout
        config.urlCache = nil
        config.requestCachePolicy = .reloadIgnoringLocalCacheData
        config.httpShouldSetCookies = false
        config.tlsMinimumSupportedProtocolVersion = .TLSv12
        let delegateQueue = OperationQueue()
        delegateQueue.underlyingQueue = queue
        delegateQueue.maxConcurrentOperationCount = 1
        return URLSession(configuration: config, delegate: delegate, delegateQueue: delegateQueue)
    }

    /// Like CapacitorHttp's session (default configuration, shared cookie store), minus the
    /// URL cache, and with a delegate that refuses every redirect.
    private func makeSystemSession(delegate: SystemDelegate) -> URLSession {
        let config = URLSessionConfiguration.default
        config.timeoutIntervalForRequest = PinnedTlsPlugin.sessionTimeout
        config.urlCache = nil
        config.requestCachePolicy = .reloadIgnoringLocalCacheData
        config.tlsMinimumSupportedProtocolVersion = .TLSv12
        let delegateQueue = OperationQueue()
        delegateQueue.underlyingQueue = queue
        delegateQueue.maxConcurrentOperationCount = 1
        return URLSession(configuration: config, delegate: delegate, delegateQueue: delegateQueue)
    }

    static func timeout(_ call: CAPPluginCall, _ defaultMs: Int) -> TimeInterval {
        let ms = min(max(call.getInt("timeoutMs") ?? defaultMs, 1_000), 120_000)
        return TimeInterval(ms) / 1000
    }

    static func pins(_ call: CAPPluginCall) -> Set<String>? {
        let list = call.getArray("pins", String.self) ?? []
        let pins = Set(list)
        guard !pins.isEmpty, pins.allSatisfy(Pins.isFingerprint) else { return nil }
        return pins
    }

    static func reject(_ call: CAPPluginCall, error: Error?, delegate: PinDelegate) {
        let code = Failure.classify(error, delegate: delegate)
        var data: [String: Any] = [:]
        if code == Failure.pinMismatch, let der = delegate.presentedDer {
            data["der"] = der.base64EncodedString()
        }
        let msg = Failure.sanitize(error?.localizedDescription, fallback: code)
        call.reject(msg, code, nil, data)
    }
}

// MARK: - pin logic

enum Pins {
    static func sha256Hex(_ data: Data) -> String {
        SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
    }

    static func isFingerprint(_ value: String) -> Bool {
        value.count == 64 && value.allSatisfy { $0.isASCII && $0.isHexDigit && !$0.isUppercase }
    }

    static func leafDer(_ trust: SecTrust) -> Data? {
        guard let chain = SecTrustCopyCertificateChain(trust) as? [SecCertificate],
              let leaf = chain.first else { return nil }
        return SecCertificateCopyData(leaf) as Data
    }
}

/// The one host and port a set of pins is for (https and wss only).
struct Endpoint {
    let host: String
    let port: Int

    init?(url: URL) {
        guard let scheme = url.scheme?.lowercased(), scheme == "https" || scheme == "wss",
              let rawHost = url.host, !rawHost.isEmpty else { return nil }
        host = Endpoint.normalize(rawHost)
        port = url.port ?? 443
    }

    /// Host as written in a URL (IPv6 in brackets).
    var urlHost: String { host.contains(":") ? "[\(host)]" : host }

    func matches(host other: String, port otherPort: Int) -> Bool {
        Endpoint.normalize(other) == host && (otherPort == port || (otherPort == 0 && port == 443))
    }

    static func normalize(_ host: String) -> String {
        host.trimmingCharacters(in: CharacterSet(charactersIn: "[]")).lowercased()
    }
}

enum Failure {
    static let pinMismatch = "PIN_MISMATCH"
    static let tls = "TLS"
    static let timeout = "TIMEOUT"
    static let unreachable = "UNREACHABLE"
    static let badRequest = "BAD_REQUEST"

    /// S6: strip URL query strings (`?token=...`) from native error descriptions before JS sees them.
    static func sanitize(_ message: String?, fallback: String) -> String {
        guard let raw = message, !raw.isEmpty else { return fallback }
        guard raw.contains("?") else { return raw }
        return raw.replacingOccurrences(
            of: "\\?[^\\s\"'<>)]*",
            with: "?[redacted]",
            options: .regularExpression
        )
    }

    static func classify(_ error: Error?, delegate: PinDelegate) -> String {
        if delegate.mismatch { return pinMismatch }
        return classifyUrlError(error)
    }

    /// The code for a URLError, without any pin state (system trust).
    static func classifyUrlError(_ error: Error?) -> String {
        guard let urlError = error as? URLError else { return unreachable }
        switch urlError.code {
        case .timedOut:
            return timeout
        case .secureConnectionFailed, .serverCertificateHasBadDate, .serverCertificateUntrusted,
             .serverCertificateHasUnknownRoot, .serverCertificateNotYetValid,
             .clientCertificateRejected, .clientCertificateRequired:
            return tls
        default:
            return unreachable
        }
    }
}

/// Session delegate: the pin check, no redirects, and the WebSocket lifecycle.
final class PinDelegate: NSObject, URLSessionDelegate, URLSessionTaskDelegate, URLSessionWebSocketDelegate {
    let endpoint: Endpoint
    let pins: Set<String>
    let inspectOnly: Bool
    /// The leaf certificate the server presented (last handshake).
    private(set) var presentedDer: Data?
    /// The server presented a certificate that is not pinned.
    private(set) var mismatch = false
    weak var socket: PinnedSocket?
    /// Connection metrics of REST tasks (diagnostics only).
    let metrics = TaskMetrics()

    init(endpoint: Endpoint, pins: Set<String>, inspectOnly: Bool) {
        self.endpoint = endpoint
        self.pins = pins
        self.inspectOnly = inspectOnly
    }

    func urlSession(_ session: URLSession, didReceive challenge: URLAuthenticationChallenge,
                    completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void) {
        let space = challenge.protectionSpace
        guard space.authenticationMethod == NSURLAuthenticationMethodServerTrust,
              let trust = space.serverTrust else {
            // No client certificates or HTTP auth on this path.
            completionHandler(.cancelAuthenticationChallenge, nil)
            return
        }
        // The pin only ever applies to its own host and port.
        guard endpoint.matches(host: space.host, port: space.port), let der = Pins.leafDer(trust) else {
            completionHandler(.cancelAuthenticationChallenge, nil)
            return
        }
        presentedDer = der
        if !inspectOnly && pins.contains(Pins.sha256Hex(der)) {
            completionHandler(.useCredential, URLCredential(trust: trust))
        } else {
            if !inspectOnly { mismatch = true }
            completionHandler(.cancelAuthenticationChallenge, nil)
        }
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse,
                    newRequest request: URLRequest, completionHandler: @escaping (URLRequest?) -> Void) {
        completionHandler(nil)
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didFinishCollecting metrics: URLSessionTaskMetrics) {
        self.metrics.record(task.taskIdentifier, metrics)
    }

    func urlSession(_ session: URLSession, webSocketTask: URLSessionWebSocketTask, didOpenWithProtocol protocol: String?) {
        socket?.opened(protocol: `protocol`)
    }

    func urlSession(_ session: URLSession, webSocketTask: URLSessionWebSocketTask,
                    didCloseWith closeCode: URLSessionWebSocketTask.CloseCode, reason: Data?) {
        let text = reason.map { String(decoding: $0, as: UTF8.self) } ?? ""
        socket?.finish(code: closeCode.rawValue, reason: text, error: nil)
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didCompleteWithError error: Error?) {
        guard let socket = socket else { return }
        if let error = error {
            socket.finish(code: 1006, reason: "", error: Failure.classify(error, delegate: self))
        } else if let ws = task as? URLSessionWebSocketTask, ws.closeCode != .invalid {
            // Normally `didCloseWith` came first and this is ignored; just in case it did not.
            let reason = ws.closeReason.map { String(decoding: $0, as: UTF8.self) } ?? ""
            socket.finish(code: ws.closeCode.rawValue, reason: reason, error: nil)
        } else {
            socket.finish(code: 1006, reason: "", error: Failure.unreachable)
        }
    }
}

/// Session delegate for `systemRequest`: the operating system's trust (no challenge
/// handler, so the default evaluation applies) and no redirects.
final class SystemDelegate: NSObject, URLSessionTaskDelegate {
    let metrics = TaskMetrics()

    func urlSession(_ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse,
                    newRequest request: URLRequest, completionHandler: @escaping (URLRequest?) -> Void) {
        completionHandler(nil)
    }

    func urlSession(_ session: URLSession, task: URLSessionTask, didFinishCollecting metrics: URLSessionTaskMetrics) {
        self.metrics.record(task.taskIdentifier, metrics)
    }
}

/// A long-lived REST session and what its delegate collects.
final class RestSession {
    let session: URLSession
    let metrics: TaskMetrics
    /// Set for pinned sessions (failure classification, presented certificate).
    let pinDelegate: PinDelegate?

    init(session: URLSession, metrics: TaskMetrics, pinDelegate: PinDelegate?) {
        self.session = session
        self.metrics = metrics
        self.pinDelegate = pinDelegate
    }
}

/// The identifier of a task, set right after it is created (read in its completion handler).
final class TaskRef {
    var id: Int = -1
}

/// Per-task connection facts for the diagnostics log: whether the connection was reused,
/// the protocol, and DNS / connect / TLS times. Best effort; only touched on the plugin queue.
final class TaskMetrics {
    private var byTask: [Int: [String: Any]] = [:]

    func record(_ id: Int, _ metrics: URLSessionTaskMetrics) {
        guard let t = metrics.transactionMetrics.last else { return }
        var out: [String: Any] = ["reused": t.isReusedConnection]
        if let proto = t.networkProtocolName { out["protocol"] = proto }
        if let ms = TaskMetrics.ms(t.domainLookupStartDate, t.domainLookupEndDate) { out["dnsMs"] = ms }
        if let ms = TaskMetrics.ms(t.connectStartDate, t.connectEndDate) { out["connectMs"] = ms }
        if let ms = TaskMetrics.ms(t.secureConnectionStartDate, t.secureConnectionEndDate) { out["tlsMs"] = ms }
        // Metrics that arrive after their task completed are never taken: keep this bounded.
        if byTask.count > 64 { byTask.removeAll() }
        byTask[id] = out
    }

    func take(_ id: Int) -> [String: Any] {
        return byTask.removeValue(forKey: id) ?? [:]
    }

    private static func ms(_ start: Date?, _ end: Date?) -> Int? {
        guard let s = start, let e = end else { return nil }
        return Int((e.timeIntervalSince(s) * 1000).rounded())
    }
}

/// One pinned WebSocket. Everything runs on the plugin's serial queue.
/// Received frames go to JS in batches; the next batch waits for `ack`. While too much is
/// waiting, `receive()` is not called again (backpressure). The close event is always last.
final class PinnedSocket {
    let id: String
    private weak var plugin: PinnedTlsPlugin?
    private let session: URLSession
    private let task: URLSessionWebSocketTask
    private let delegate: PinDelegate
    private var pending: [String] = []
    private var pendingBytes = 0
    private var coalesceWorkItem: DispatchWorkItem?
    private var inFlight = false
    private var readPaused = false
    private var finished = false
    private var discarded = false
    private var closeDelivered = false
    private var closeEvent: [String: Any]?
    private let highWaterBytes = 4 * 1024 * 1024
    /// Opt-6: coalesce tiny adjacent instructions for up to 1.5 ms (flushed immediately on `sync` or >= 64 KB).
    private let coalesceDelaySec: TimeInterval = 0.0015
    private let coalesceFlushBytes = 64 * 1024
    /// Opt-6: cap each bridge delivery to 256 KB so multi-MB bursts never stall WKWebView IPC.
    private let maxDeliverBytes = 256 * 1024

    init(id: String, plugin: PinnedTlsPlugin, session: URLSession, task: URLSessionWebSocketTask, delegate: PinDelegate) {
        self.id = id
        self.plugin = plugin
        self.session = session
        self.task = task
        self.delegate = delegate
    }

    func receiveNext() {
        task.receive { [weak self] result in
            guard let self = self, let queue = self.plugin?.queue else { return }
            queue.async {
                switch result {
                case .success(.string(let text)):
                    self.enqueue(text)
                case .success(.data(let data)):
                    self.enqueue(String(decoding: data, as: UTF8.self))
                case .success:
                    self.continueReading()
                case .failure:
                    // The delegate reports how the connection ended.
                    break
                }
            }
        }
    }

    private func continueReading() {
        if finished || discarded { return }
        if pendingBytes > highWaterBytes { readPaused = true } else { receiveNext() }
    }

    private func enqueue(_ text: String) {
        if finished || discarded { return }
        pending.append(text)
        // Opt-6: O(1) UTF-8 byte count instead of O(N) `text.utf16.count` linear scan.
        pendingBytes += text.utf8.count
        if !inFlight {
            if pendingBytes >= coalesceFlushBytes || text.contains("4.sync,") {
                coalesceWorkItem?.cancel()
                coalesceWorkItem = nil
                deliver()
            } else if coalesceWorkItem == nil, let queue = plugin?.queue {
                let item = DispatchWorkItem { [weak self] in
                    guard let self = self else { return }
                    self.coalesceWorkItem = nil
                    if !self.inFlight && !self.pending.isEmpty && !self.discarded {
                        self.deliver()
                    }
                }
                coalesceWorkItem = item
                queue.asyncAfter(deadline: .now() + coalesceDelaySec, execute: item)
            }
        }
        continueReading()
    }

    private func deliver() {
        coalesceWorkItem?.cancel()
        coalesceWorkItem = nil
        guard !pending.isEmpty else { return }

        var takeCount = 0
        var takenBytes = 0
        while takeCount < pending.count {
            let nextBytes = pending[takeCount].utf8.count
            if takeCount > 0 && takenBytes + nextBytes > maxDeliverBytes {
                break
            }
            takenBytes += nextBytes
            takeCount += 1
        }

        let batch: [String]
        if takeCount == pending.count {
            batch = pending
            pending = []
            pendingBytes = 0
        } else {
            batch = Array(pending[0..<takeCount])
            pending.removeFirst(takeCount)
            pendingBytes = max(0, pendingBytes - takenBytes)
        }

        inFlight = true
        let payload = batch.count == 1 ? batch[0] : batch.joined()
        plugin?.emit(["id": id, "type": "messages", "payload": payload])
        if readPaused && pendingBytes <= highWaterBytes && !finished && !discarded {
            readPaused = false
            receiveNext()
        }
    }

    func opened(protocol proto: String?) {
        var event: [String: Any] = ["id": id, "type": "open"]
        if let proto = proto, !proto.isEmpty { event["protocol"] = proto }
        plugin?.emit(event)
    }

    func ack() {
        inFlight = false
        if !pending.isEmpty { deliver() } else { deliverCloseIfReady() }
    }

    func send(_ messages: [String], completion: @escaping (Bool) -> Void) {
        guard let queue = plugin?.queue, !finished else {
            completion(false)
            return
        }
        if messages.isEmpty {
            completion(true)
            return
        }
        var remaining = messages.count
        var ok = true
        // Resolves after the last frame was handed to the network, so JS (one send call in
        // flight) waits instead of piling frames up: outbound backpressure.
        for message in messages {
            task.send(.string(message)) { error in
                queue.async {
                    if error != nil { ok = false }
                    remaining -= 1
                    if remaining == 0 { completion(ok) }
                }
            }
        }
    }

    func close(code: Int, reason: String) {
        discarded = true
        coalesceWorkItem?.cancel()
        coalesceWorkItem = nil
        pending = []
        pendingBytes = 0
        inFlight = false
        let closeCode = URLSessionWebSocketTask.CloseCode(rawValue: code) ?? .normalClosure
        task.cancel(with: closeCode, reason: reason.isEmpty ? nil : Data(reason.utf8))
        deliverCloseIfReady()
    }

    func finish(code: Int, reason: String, error: String?) {
        if finished { return }
        finished = true
        coalesceWorkItem?.cancel()
        coalesceWorkItem = nil
        // A failure is never reported as a clean 1000 close.
        let safeCode = (error != nil && code == 1000) ? 1006 : code
        var event: [String: Any] = ["id": id, "type": "close", "code": safeCode, "reason": reason]
        if let error = error {
            event["error"] = error
            if error == Failure.pinMismatch, let der = delegate.presentedDer {
                event["der"] = der.base64EncodedString()
            }
        }
        closeEvent = event
        if !inFlight && !pending.isEmpty { deliver() } else { deliverCloseIfReady() }
    }

    private func deliverCloseIfReady() {
        guard finished, !closeDelivered, !inFlight, pending.isEmpty, let event = closeEvent else { return }
        closeDelivered = true
        plugin?.emit(event)
        plugin?.forget(id)
        session.invalidateAndCancel()
    }
}

/// Common contract for iOS Direct VNC TCP sockets (NWConnection fast path + URLSessionStreamTask VeNCrypt path).
protocol DirectTcpTransport: AnyObject {
    func start()
    func ack()
    func send(_ data: Data, completion: @escaping (Bool) -> Void)
    func sendRaw(_ data: Data, completion: @escaping (Bool) -> Void)
    func reserveLoopback() -> Bool
    @discardableResult
    func commitLoopback(
        onData: @escaping (Data, @escaping () -> Void) -> Void,
        onClose: @escaping (String?) -> Void
    ) -> Bool
    func detachLoopbackOrClose()
    func startBridgeReading()
    func upgradeToTls(allowSelfSigned: Bool) -> Bool
    func close()
}

private enum DirectTcpReadMode {
    case pending
    case attaching
    case bridge
    case loopback
}

/// Raw TCP socket with `TCP_NODELAY`, explicit connect timeout, and 4-chunk pipelined reads (v2.2.1 + Opt-9 loopback).
final class DirectTcpSocket: DirectTcpTransport {
    let id: String
    private weak var plugin: PinnedTlsPlugin?
    private let connection: NWConnection
    private let timeout: TimeInterval
    private var connectTimer: DispatchWorkItem?
    private var closed = false
    private var isReady = false
    private var readMode: DirectTcpReadMode
    private var deliveredAnyLoopbackBytes = false
    private var bridgeFallbackRequested = false
    private var bufferedPendingChunks: [Data] = []
    private var loopbackOnData: ((Data, @escaping () -> Void) -> Void)?
    private var loopbackOnClose: ((String?) -> Void)?
    private var inFlightReads = 0
    private var readPending = false
    private static let maxInFlightReads = 4

    init(
        id: String,
        plugin: PinnedTlsPlugin,
        connection: NWConnection,
        timeout: TimeInterval,
        deferReads: Bool = false
    ) {
        self.id = id
        self.plugin = plugin
        self.connection = connection
        self.timeout = timeout
        self.readMode = deferReads ? .pending : .bridge
    }

    func start() {
        guard let queue = plugin?.queue else { return }
        let timer = DispatchWorkItem { [weak self] in
            guard let self = self, !self.closed, !self.isReady else { return }
            self.finish(error: "TCP connect timed out")
        }
        connectTimer = timer
        queue.asyncAfter(deadline: .now() + timeout, execute: timer)

        connection.stateUpdateHandler = { [weak self] state in
            guard let self = self, !self.closed else { return }
            switch state {
            case .ready:
                self.isReady = true
                self.connectTimer?.cancel()
                self.connectTimer = nil
                self.plugin?.emitTcp(["id": self.id, "type": "open"])
                if self.readMode == .bridge || self.readMode == .loopback {
                    self.readNext()
                }
            case .failed(let err):
                self.finish(error: err.localizedDescription)
            case .cancelled:
                self.finish(error: nil)
            default:
                break
            }
        }
        connection.start(queue: queue)
    }

    func reserveLoopback() -> Bool {
        guard !closed, readMode == .pending else { return false }
        readMode = .attaching
        return true
    }

    @discardableResult
    func commitLoopback(
        onData: @escaping (Data, @escaping () -> Void) -> Void,
        onClose: @escaping (String?) -> Void
    ) -> Bool {
        guard !closed, readMode == .attaching else { return false }
        readMode = .loopback
        loopbackOnData = onData
        loopbackOnClose = onClose
        if !bufferedPendingChunks.isEmpty {
            let buffered = bufferedPendingChunks
            bufferedPendingChunks.removeAll()
            for chunk in buffered {
                deliveredAnyLoopbackBytes = true
                inFlightReads += 1
                loopbackOnData?(chunk) { [weak self] in
                    guard let self = self, !self.closed else { return }
                    if self.inFlightReads > 0 { self.inFlightReads -= 1 }
                    self.readNext()
                }
            }
        }
        if isReady {
            readNext()
        }
        return true
    }

    func detachLoopbackOrClose() {
        guard !closed else { return }
        if readMode == .attaching || (readMode == .loopback && !deliveredAnyLoopbackBytes) {
            loopbackOnData = nil
            loopbackOnClose = nil
            if bridgeFallbackRequested {
                readMode = .bridge
                flushBufferedToBridge()
                if isReady {
                    readNext()
                }
            } else {
                readMode = .pending
            }
            return
        }
        close()
    }

    func startBridgeReading() {
        guard !closed else { return }
        bridgeFallbackRequested = true
        if readMode == .loopback && !deliveredAnyLoopbackBytes {
            loopbackOnData = nil
            let onClose = loopbackOnClose
            loopbackOnClose = nil
            readMode = .bridge
            onClose?(nil)
            flushBufferedToBridge()
            if isReady {
                readNext()
            }
            return
        }
        guard readMode == .pending else { return }
        plugin?.invalidateLoopbackToken(forTcpId: id)
        readMode = .bridge
        flushBufferedToBridge()
        if isReady {
            readNext()
        }
    }

    private func flushBufferedToBridge() {
        guard !bufferedPendingChunks.isEmpty else { return }
        let buffered = bufferedPendingChunks
        bufferedPendingChunks.removeAll()
        for chunk in buffered {
            inFlightReads += 1
            plugin?.emitTcp([
                "id": id,
                "type": "data",
                "data": chunk.base64EncodedString()
            ])
        }
    }

    private func readNext() {
        if closed || (readMode != .bridge && readMode != .loopback) || readPending || inFlightReads >= DirectTcpSocket.maxInFlightReads {
            return
        }
        readPending = true
        connection.receive(minimumIncompleteLength: 1, maximumLength: 65_536) { [weak self] data, _, isComplete, error in
            guard let self = self, !self.closed else { return }
            self.readPending = false
            if let data = data, !data.isEmpty {
                switch self.readMode {
                case .loopback:
                    self.deliveredAnyLoopbackBytes = true
                    self.inFlightReads += 1
                    self.loopbackOnData?(data) { [weak self] in
                        guard let self = self, !self.closed else { return }
                        if self.inFlightReads > 0 { self.inFlightReads -= 1 }
                        self.readNext()
                    }
                case .bridge:
                    self.inFlightReads += 1
                    self.plugin?.emitTcp([
                        "id": self.id,
                        "type": "data",
                        "data": data.base64EncodedString()
                    ])
                case .pending, .attaching:
                    self.bufferedPendingChunks.append(data)
                }
            }
            if let error = error {
                self.finish(error: error.localizedDescription)
            } else if isComplete {
                self.finish(error: nil)
            } else {
                self.readNext()
            }
        }
    }

    func ack() {
        if closed { return }
        if readMode == .pending || readMode == .attaching || (readMode == .loopback && !deliveredAnyLoopbackBytes) {
            startBridgeReading()
            return
        }
        guard readMode == .bridge else { return }
        if inFlightReads > 0 { inFlightReads -= 1 }
        readNext()
    }

    func send(_ data: Data, completion: @escaping (Bool) -> Void) {
        if closed {
            completion(false)
            return
        }
        if readMode == .pending || readMode == .attaching || (readMode == .loopback && !deliveredAnyLoopbackBytes) {
            startBridgeReading()
        }
        sendRaw(data, completion: completion)
    }

    func sendRaw(_ data: Data, completion: @escaping (Bool) -> Void) {
        if closed {
            completion(false)
            return
        }
        connection.send(content: data, completion: .contentProcessed { error in
            completion(error == nil)
        })
    }

    func upgradeToTls(allowSelfSigned: Bool) -> Bool {
        // NWConnection cannot insert TLS mid-stream; caller reconnects with `tlsUpgradeCapable: true`.
        return false
    }

    func close() {
        finish(error: nil)
    }

    private func finish(error: String?) {
        if closed { return }
        closed = true
        connectTimer?.cancel()
        connectTimer = nil
        bufferedPendingChunks.removeAll()
        connection.stateUpdateHandler = nil
        connection.cancel()
        loopbackOnData = nil
        let onClose = loopbackOnClose
        loopbackOnClose = nil
        onClose?(error)
        var event: [String: Any] = ["id": id, "type": "close"]
        if let err = error { event["error"] = err }
        plugin?.emitTcp(event)
        plugin?.forgetTcp(id)
    }
}

/// STARTTLS-capable TCP socket (`URLSessionStreamTask`) used transparently when a VNC server requires VeNCrypt (19).
/// Pre-TLS reads are strictly ACK-gated in bridge mode (1 chunk at a time, re-armed only after `ack()` or `upgradeToTls`)
/// and use a finite 250 ms pre-TLS timeout + deferred `pendingTlsUpgrade` flag in loopback mode so
/// `task.startSecureConnection()` NEVER deadlocks behind an infinite `readData`.
final class DirectStreamTcpSocket: NSObject, DirectTcpTransport, URLSessionDelegate, URLSessionStreamDelegate {
    let id: String
    private weak var plugin: PinnedTlsPlugin?
    private let host: String
    private let port: Int
    private let timeout: TimeInterval
    private var session: URLSession?
    private var task: URLSessionStreamTask?
    private var connectTimer: DispatchWorkItem?
    private var preTlsReadTimer: DispatchWorkItem?
    private var allowSelfSigned = true
    private var tlsUpgraded = false
    private var pendingTlsUpgrade = false
    private var firstByteSeen = false
    private var closed = false
    private var readMode: DirectTcpReadMode
    private var deliveredAnyLoopbackBytes = false
    private var bridgeFallbackRequested = false
    private var bufferedPendingChunks: [Data] = []
    private var loopbackOnData: ((Data, @escaping () -> Void) -> Void)?
    private var loopbackOnClose: ((String?) -> Void)?
    private var inFlightReads = 0
    private var readPending = false
    private static let maxInFlightReads = 4
    private static let preTlsReadTimeoutSec: TimeInterval = 0.25
    private static let preTlsLoopbackRearmDelaySec: TimeInterval = 0.10

    init(
        id: String,
        plugin: PinnedTlsPlugin,
        host: String,
        port: Int,
        timeout: TimeInterval,
        deferReads: Bool = false
    ) {
        self.id = id
        self.plugin = plugin
        self.host = host
        self.port = port
        self.timeout = timeout
        self.readMode = deferReads ? .pending : .bridge
        super.init()
    }

    private static func isTimeoutError(_ error: Error) -> Bool {
        let ns = error as NSError
        return ns.domain == NSURLErrorDomain && ns.code == NSURLErrorTimedOut
    }

    func start() {
        guard let queue = plugin?.queue else { return }
        let config = URLSessionConfiguration.ephemeral
        config.timeoutIntervalForRequest = timeout
        config.urlCache = nil
        let opQueue = OperationQueue()
        opQueue.underlyingQueue = queue
        opQueue.maxConcurrentOperationCount = 1
        let sess = URLSession(configuration: config, delegate: self, delegateQueue: opQueue)
        let streamTask = sess.streamTask(withHostName: host, port: port)
        self.session = sess
        self.task = streamTask

        let timer = DispatchWorkItem { [weak self] in
            guard let self = self, !self.closed, !self.firstByteSeen else { return }
            self.finish(error: "TCP connect timed out")
        }
        connectTimer = timer
        queue.asyncAfter(deadline: .now() + timeout, execute: timer)

        streamTask.resume()
        if readMode == .bridge || readMode == .loopback {
            readNext()
        }
    }

    func reserveLoopback() -> Bool {
        guard !closed, readMode == .pending else { return false }
        readMode = .attaching
        return true
    }

    @discardableResult
    func commitLoopback(
        onData: @escaping (Data, @escaping () -> Void) -> Void,
        onClose: @escaping (String?) -> Void
    ) -> Bool {
        guard !closed, readMode == .attaching else { return false }
        readMode = .loopback
        loopbackOnData = onData
        loopbackOnClose = onClose
        if !bufferedPendingChunks.isEmpty {
            let buffered = bufferedPendingChunks
            bufferedPendingChunks.removeAll()
            for chunk in buffered {
                deliveredAnyLoopbackBytes = true
                inFlightReads += 1
                loopbackOnData?(chunk) { [weak self] in
                    guard let self = self, !self.closed else { return }
                    if self.inFlightReads > 0 { self.inFlightReads -= 1 }
                    if self.tlsUpgraded {
                        self.readNext()
                    } else if self.readMode == .loopback {
                        self.schedulePreTlsLoopbackRead()
                    }
                }
            }
        }
        readNext()
        return true
    }

    func detachLoopbackOrClose() {
        guard !closed else { return }
        if readMode == .attaching || (readMode == .loopback && !deliveredAnyLoopbackBytes) {
            preTlsReadTimer?.cancel()
            preTlsReadTimer = nil
            loopbackOnData = nil
            loopbackOnClose = nil
            if bridgeFallbackRequested {
                readMode = .bridge
                flushBufferedToBridge()
                readNext()
            } else {
                readMode = .pending
            }
            return
        }
        close()
    }

    func startBridgeReading() {
        guard !closed else { return }
        bridgeFallbackRequested = true
        if readMode == .loopback && !deliveredAnyLoopbackBytes {
            preTlsReadTimer?.cancel()
            preTlsReadTimer = nil
            loopbackOnData = nil
            let onClose = loopbackOnClose
            loopbackOnClose = nil
            readMode = .bridge
            onClose?(nil)
            flushBufferedToBridge()
            readNext()
            return
        }
        guard readMode == .pending else { return }
        plugin?.invalidateLoopbackToken(forTcpId: id)
        readMode = .bridge
        flushBufferedToBridge()
        readNext()
    }

    private func flushBufferedToBridge() {
        guard !bufferedPendingChunks.isEmpty else { return }
        let buffered = bufferedPendingChunks
        bufferedPendingChunks.removeAll()
        for chunk in buffered {
            inFlightReads += 1
            plugin?.emitTcp([
                "id": id,
                "type": "data",
                "data": chunk.base64EncodedString()
            ])
        }
    }

    private func schedulePreTlsLoopbackRead() {
        guard !closed, !tlsUpgraded, !pendingTlsUpgrade, readMode == .loopback, let queue = plugin?.queue else { return }
        preTlsReadTimer?.cancel()
        let item = DispatchWorkItem { [weak self] in
            guard let self = self, !self.closed, !self.tlsUpgraded, !self.pendingTlsUpgrade, self.readMode == .loopback else { return }
            self.preTlsReadTimer = nil
            self.inFlightReads = 0
            self.readNext()
        }
        preTlsReadTimer = item
        queue.asyncAfter(deadline: .now() + DirectStreamTcpSocket.preTlsLoopbackRearmDelaySec, execute: item)
    }

    private func performPendingTlsUpgrade() {
        guard !closed, !tlsUpgraded, let task = task else { return }
        preTlsReadTimer?.cancel()
        preTlsReadTimer = nil
        pendingTlsUpgrade = false
        tlsUpgraded = true
        task.startSecureConnection()
        // Arm the post-TLS read loop now that STARTTLS has been enqueued cleanly.
        inFlightReads = 0
        readNext()
    }

    private func readNext() {
        let limit = tlsUpgraded ? DirectStreamTcpSocket.maxInFlightReads : 1
        guard !closed,
              (readMode == .bridge || readMode == .loopback),
              !readPending,
              !pendingTlsUpgrade,
              inFlightReads < limit,
              let task = task else { return }
        preTlsReadTimer?.cancel()
        preTlsReadTimer = nil
        readPending = true
        let readTimeout: TimeInterval = tlsUpgraded ? 0 : (firstByteSeen ? DirectStreamTcpSocket.preTlsReadTimeoutSec : timeout)
        task.readData(ofMinLength: 1, maxLength: 65_536, timeout: readTimeout) { [weak self] data, eof, error in
            guard let self = self, let queue = self.plugin?.queue else { return }
            queue.async {
                guard !self.closed else { return }
                self.readPending = false
                if let data = data, !data.isEmpty {
                    if !self.firstByteSeen {
                        self.firstByteSeen = true
                        self.connectTimer?.cancel()
                        self.connectTimer = nil
                        self.plugin?.emitTcp(["id": self.id, "type": "open"])
                    }
                    switch self.readMode {
                    case .loopback:
                        self.deliveredAnyLoopbackBytes = true
                        self.inFlightReads += 1
                        self.loopbackOnData?(data) { [weak self] in
                            guard let self = self, !self.closed else { return }
                            if self.inFlightReads > 0 { self.inFlightReads -= 1 }
                            if self.tlsUpgraded {
                                self.readNext()
                            }
                        }
                    case .bridge:
                        self.inFlightReads += 1
                        self.plugin?.emitTcp([
                            "id": self.id,
                            "type": "data",
                            "data": data.base64EncodedString()
                        ])
                    case .pending, .attaching:
                        self.bufferedPendingChunks.append(data)
                    }
                }
                if let error = error {
                    // Finite pre-TLS read timeout is non-fatal: check for pending TLS upgrade before re-arming.
                    if !self.tlsUpgraded && self.firstByteSeen && DirectStreamTcpSocket.isTimeoutError(error) {
                        if self.pendingTlsUpgrade {
                            self.performPendingTlsUpgrade()
                        } else if self.readMode == .loopback {
                            self.schedulePreTlsLoopbackRead()
                        } else if self.readMode == .bridge && self.inFlightReads == 0 {
                            self.readNext()
                        }
                        return
                    }
                    self.finish(error: error.localizedDescription)
                } else if eof {
                    self.finish(error: nil)
                } else if self.pendingTlsUpgrade {
                    self.performPendingTlsUpgrade()
                } else if self.tlsUpgraded {
                    // Only pipeline reads automatically AFTER TLS upgrade; pre-TLS waits for JS `ack()` or `upgradeToTls()`
                    // so `startSecureConnection()` is never blocked by a pending plaintext `readData`.
                    self.readNext()
                } else if self.readMode == .loopback {
                    // Leave a brief pre-TLS window before re-arming finite 250 ms reads so `upgradeToTls()`
                    // executes immediately in the common case and never deadlocks even if delayed.
                    self.schedulePreTlsLoopbackRead()
                }
            }
        }
    }

    func ack() {
        if closed { return }
        if readMode == .pending || readMode == .attaching || (readMode == .loopback && !deliveredAnyLoopbackBytes) {
            startBridgeReading()
            return
        }
        guard readMode == .bridge else { return }
        if inFlightReads > 0 { inFlightReads -= 1 }
        readNext()
    }

    func send(_ data: Data, completion: @escaping (Bool) -> Void) {
        if closed {
            completion(false)
            return
        }
        if readMode == .pending || readMode == .attaching || (readMode == .loopback && !deliveredAnyLoopbackBytes) {
            startBridgeReading()
        }
        sendRaw(data, completion: completion)
    }

    func sendRaw(_ data: Data, completion: @escaping (Bool) -> Void) {
        guard !closed, let task = task, let queue = plugin?.queue else {
            completion(false)
            return
        }
        task.write(data, timeout: timeout) { error in
            queue.async {
                completion(error == nil)
            }
        }
        // In pre-TLS loopback mode, each client handshake write expects a server reply:
        // arm the next single finite read immediately so normal VeNCrypt turns have zero delay.
        if !tlsUpgraded && !pendingTlsUpgrade && readMode == .loopback {
            preTlsReadTimer?.cancel()
            preTlsReadTimer = nil
            inFlightReads = 0
            readNext()
        }
    }

    func upgradeToTls(allowSelfSigned: Bool) -> Bool {
        guard !closed, task != nil else { return false }
        self.allowSelfSigned = allowSelfSigned
        if tlsUpgraded { return true }
        preTlsReadTimer?.cancel()
        preTlsReadTimer = nil
        if readPending {
            pendingTlsUpgrade = true
            return true
        }
        performPendingTlsUpgrade()
        return true
    }

    func close() {
        finish(error: nil)
    }

    func urlSession(
        _ session: URLSession,
        didReceive challenge: URLAuthenticationChallenge,
        completionHandler: @escaping (URLSession.AuthChallengeDisposition, URLCredential?) -> Void
    ) {
        if allowSelfSigned,
           challenge.protectionSpace.authenticationMethod == NSURLAuthenticationMethodServerTrust,
           let trust = challenge.protectionSpace.serverTrust {
            completionHandler(.useCredential, URLCredential(trust: trust))
            return
        }
        completionHandler(.performDefaultHandling, nil)
    }

    private func finish(error: String?) {
        if closed { return }
        closed = true
        connectTimer?.cancel()
        connectTimer = nil
        preTlsReadTimer?.cancel()
        preTlsReadTimer = nil
        pendingTlsUpgrade = false
        bufferedPendingChunks.removeAll()
        task?.closeWrite()
        task?.closeRead()
        task = nil
        session?.invalidateAndCancel()
        session = nil
        loopbackOnData = nil
        let onClose = loopbackOnClose
        loopbackOnClose = nil
        onClose?(error)
        var event: [String: Any] = ["id": id, "type": "close"]
        if let err = error { event["error"] = err }
        plugin?.emitTcp(event)
        plugin?.forgetTcp(id)
    }
}

// MARK: - Opt-9 Native Loopback Binary WebSocket Proxy (127.0.0.1 ephemeral port)

/// Strictly loopback-only (`127.0.0.1:0`) raw TCP `NWListener` + per-connection RFC 6455 binary
/// WebSocket server bridging `rfbWorker.ts` straight to a native `DirectTcpTransport` without
/// Base64 encoding or Capacitor bridge crossings. Binding tokens per `NWConnection` during HTTP/1.1
/// Upgrade eliminates cross-session subprotocol swaps and pre-ready orphan leaks.
/// All state lives strictly on `PinnedTlsPlugin.queue`.
private final class LoopbackProxyServer: @unchecked Sendable {
    static let maxHandshakeBytes = 16 * 1024
    static let maxFrameBytes = 16 * 1024 * 1024
    static let handshakeTimeoutSec: TimeInterval = 5.0
    static let wsGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
    private static let subprotocolPrefix = "omg."
    private static let tokenHexLength = 64
    private static let listenerStartTimeoutSec: TimeInterval = 2.0

    private enum ListenerState {
        case idle
        case starting
        case ready
        case failed
    }

    private weak var plugin: PinnedTlsPlugin?
    private let queue: DispatchQueue
    private var listener: NWListener?
    private var state: ListenerState = .idle
    private var boundPort: UInt16?
    private var startTimer: DispatchWorkItem?
    private var readyWaiters: [(UInt16?) -> Void] = []
    /// Pending single-use tokens mapped by `tcpId` (checked with constant-time compare, never logged).
    private var pendingTokens: [(tcpId: String, token: String)] = []
    private var activeClients: [ObjectIdentifier: LoopbackWsClient] = [:]
    private var isShutDown = false

    init(plugin: PinnedTlsPlugin, queue: DispatchQueue) {
        self.plugin = plugin
        self.queue = queue
    }

    static func generateToken() -> String? {
        var bytes = [UInt8](repeating: 0, count: 32)
        let status = SecRandomCopyBytes(kSecRandomDefault, bytes.count, &bytes)
        guard status == errSecSuccess else { return nil }
        let hexDigits: [Character] = Array("0123456789abcdef")
        var chars: [Character] = []
        chars.reserveCapacity(64)
        for b in bytes {
            chars.append(hexDigits[Int(b >> 4)])
            chars.append(hexDigits[Int(b & 0x0F)])
        }
        return String(chars)
    }

    static func truncateUtf8(_ text: String, maxBytes: Int) -> Data {
        let utf8 = Array(text.utf8)
        guard utf8.count > maxBytes else { return Data(utf8) }
        var end = maxBytes
        while end > 0 && (utf8[end] & 0xC0) == 0x80 {
            end -= 1
        }
        return Data(utf8[0..<end])
    }

    private static func constantTimeEquals(_ a: String, _ b: String) -> Bool {
        let lhs = Array(a.utf8)
        let rhs = Array(b.utf8)
        guard lhs.count == rhs.count, !lhs.isEmpty else { return false }
        var diff: UInt8 = 0
        for idx in 0..<lhs.count {
            diff |= lhs[idx] ^ rhs[idx]
        }
        return diff == 0
    }

    private static func isLoopbackEndpoint(_ endpoint: NWEndpoint) -> Bool {
        if case .hostPort(let host, _) = endpoint {
            switch host {
            case .ipv4(let ipv4):
                return ipv4 == .loopback || ipv4.rawValue.first == 127
            case .name(let name, _):
                return name == "127.0.0.1"
            default:
                return false
            }
        }
        return false
    }

    func ensureReady(completion: @escaping (UInt16?) -> Void) {
        if isShutDown {
            completion(nil)
            return
        }
        if state == .ready, let port = boundPort {
            completion(port)
            return
        }
        readyWaiters.append(completion)
        if state == .starting {
            return
        }
        startListener()
    }

    private func startListener() {
        state = .starting
        boundPort = nil

        let tcpOptions = NWProtocolTCP.Options()
        tcpOptions.noDelay = true
        let params = NWParameters(tls: nil, tcp: tcpOptions)
        params.requiredLocalEndpoint = NWEndpoint.hostPort(host: .ipv4(.loopback), port: .any)

        let newListener: NWListener
        do {
            newListener = try NWListener(using: params)
        } catch {
            failStartup()
            return
        }
        listener = newListener

        let timer = DispatchWorkItem { [weak self] in
            guard let self = self, self.state == .starting else { return }
            self.failStartup()
        }
        startTimer = timer
        queue.asyncAfter(deadline: .now() + LoopbackProxyServer.listenerStartTimeoutSec, execute: timer)

        newListener.stateUpdateHandler = { [weak self, weak newListener] newState in
            guard let self = self, let current = newListener, self.listener === current else { return }
            switch newState {
            case .ready:
                self.startTimer?.cancel()
                self.startTimer = nil
                if let rawPort = current.port?.rawValue, rawPort > 0 {
                    self.boundPort = rawPort
                    self.state = .ready
                    self.flushReadyWaiters(with: rawPort)
                } else {
                    self.failStartup()
                }
            case .waiting:
                // Reset after iOS backgrounding/suspension so next `openTcp(loopback: true)` binds a fresh port.
                self.startTimer?.cancel()
                self.startTimer = nil
                current.stateUpdateHandler = nil
                current.newConnectionHandler = nil
                current.cancel()
                self.listener = nil
                self.boundPort = nil
                self.state = .idle
                self.flushReadyWaiters(with: nil)
            case .failed:
                self.startTimer?.cancel()
                self.startTimer = nil
                current.stateUpdateHandler = nil
                current.newConnectionHandler = nil
                current.cancel()
                self.listener = nil
                self.boundPort = nil
                self.state = .failed
                self.flushReadyWaiters(with: nil)
            case .cancelled:
                self.startTimer?.cancel()
                self.startTimer = nil
                self.listener = nil
                self.boundPort = nil
                self.state = .idle
                self.flushReadyWaiters(with: nil)
            default:
                break
            }
        }

        newListener.newConnectionHandler = { [weak self] connection in
            guard let self = self, !self.isShutDown else {
                connection.cancel()
                return
            }
            guard LoopbackProxyServer.isLoopbackEndpoint(connection.endpoint) else {
                connection.cancel()
                return
            }
            let client = LoopbackWsClient(connection: connection, server: self, queue: self.queue)
            self.activeClients[ObjectIdentifier(client)] = client
            client.start()
        }

        newListener.start(queue: queue)
    }

    private func failStartup() {
        startTimer?.cancel()
        startTimer = nil
        listener?.stateUpdateHandler = nil
        listener?.newConnectionHandler = nil
        listener?.cancel()
        listener = nil
        boundPort = nil
        state = .failed
        flushReadyWaiters(with: nil)
    }

    private func flushReadyWaiters(with port: UInt16?) {
        let waiters = readyWaiters
        readyWaiters.removeAll()
        for waiter in waiters {
            waiter(port)
        }
    }

    func registerToken(_ token: String, forTcpId tcpId: String) {
        pendingTokens.removeAll { $0.tcpId == tcpId }
        pendingTokens.append((tcpId: tcpId, token: token))
    }

    func invalidateToken(forTcpId tcpId: String) {
        pendingTokens.removeAll { $0.tcpId == tcpId }
    }

    func consumeMatchingToken(_ subprotocols: [String]) -> (tcpId: String, selectedProtocol: String)? {
        guard !pendingTokens.isEmpty else { return nil }
        var matchedIndex: Int?
        var matchedSubprotocol: String?

        for raw in subprotocols {
            let trimmed = raw.trimmingCharacters(in: .whitespaces)
            guard trimmed.hasPrefix(LoopbackProxyServer.subprotocolPrefix) else { continue }
            let candidate = String(trimmed.dropFirst(LoopbackProxyServer.subprotocolPrefix.count))
            guard candidate.count == LoopbackProxyServer.tokenHexLength else { continue }
            for idx in 0..<pendingTokens.count {
                if LoopbackProxyServer.constantTimeEquals(candidate, pendingTokens[idx].token) && matchedIndex == nil {
                    matchedIndex = idx
                    matchedSubprotocol = LoopbackProxyServer.subprotocolPrefix + pendingTokens[idx].token
                }
            }
        }

        guard let idx = matchedIndex, let proto = matchedSubprotocol else { return nil }
        // Single-use: consume token immediately upon first valid WebSocket upgrade.
        let entry = pendingTokens.remove(at: idx)
        return (tcpId: entry.tcpId, selectedProtocol: proto)
    }

    func tcpSocket(forId tcpId: String) -> DirectTcpTransport? {
        plugin?.tcpSocket(forId: tcpId)
    }

    func removeClient(_ client: LoopbackWsClient) {
        activeClients.removeValue(forKey: ObjectIdentifier(client))
    }

    func shutdown() {
        isShutDown = true
        startTimer?.cancel()
        startTimer = nil
        pendingTokens.removeAll()
        flushReadyWaiters(with: nil)
        listener?.stateUpdateHandler = nil
        listener?.newConnectionHandler = nil
        listener?.cancel()
        listener = nil
        boundPort = nil
        state = .idle
        let clients = Array(activeClients.values)
        activeClients.removeAll()
        for client in clients {
            client.closeFromUpstream(error: nil)
        }
    }
}

/// One raw TCP `NWConnection` handling RFC 6455 HTTP/1.1 Upgrade and binary WebSocket framing
/// directly on `PinnedTlsPlugin.queue`.
private final class LoopbackWsClient: @unchecked Sendable {
    private enum Phase {
        case handshake
        case sending101
        case open
        case closed
    }

    private let connection: NWConnection
    private weak var server: LoopbackProxyServer?
    private let queue: DispatchQueue
    private weak var upstream: DirectTcpTransport?
    private var phase: Phase = .handshake
    private var handshakeTimer: DispatchWorkItem?
    private var rxBuffer = Data()
    private var rxOffset = 0
    private var fragBuffer = Data()
    private var inFragmented = false
    private var draining = false

    init(connection: NWConnection, server: LoopbackProxyServer, queue: DispatchQueue) {
        self.connection = connection
        self.server = server
        self.queue = queue
    }

    func start() {
        let timer = DispatchWorkItem { [weak self] in
            guard let self = self, self.phase == .handshake || self.phase == .sending101 else { return }
            self.closeFromClient(closeCode: nil, reason: nil)
        }
        handshakeTimer = timer
        queue.asyncAfter(deadline: .now() + LoopbackProxyServer.handshakeTimeoutSec, execute: timer)

        connection.stateUpdateHandler = { [weak self] state in
            guard let self = self, self.phase != .closed else { return }
            switch state {
            case .ready:
                if self.phase == .handshake {
                    self.receiveHandshakeChunk()
                }
            case .failed, .cancelled:
                self.closeFromClient(closeCode: nil, reason: nil)
            default:
                break
            }
        }
        connection.start(queue: queue)
    }

    private func receiveHandshakeChunk() {
        guard phase == .handshake else { return }
        let remaining = LoopbackProxyServer.maxHandshakeBytes - rxBuffer.count
        guard remaining > 0 else {
            sendHttpErrorAndClose(status: 400, reason: "Bad Request")
            return
        }
        connection.receive(minimumIncompleteLength: 1, maximumLength: min(remaining, 16_384)) { [weak self] data, _, isComplete, error in
            guard let self = self, self.phase == .handshake else { return }
            if error != nil {
                self.closeFromClient(closeCode: nil, reason: nil)
                return
            }
            if let data = data, !data.isEmpty {
                self.rxBuffer.append(data)
            }
            if let headerEnd = LoopbackWsClient.findHeaderTerminator(in: self.rxBuffer) {
                let headerData = Data(self.rxBuffer.prefix(headerEnd))
                self.rxBuffer = Data(self.rxBuffer.dropFirst(headerEnd))
                self.rxOffset = 0
                self.handleHandshakeHeader(headerData)
                return
            }
            if self.rxBuffer.count >= LoopbackProxyServer.maxHandshakeBytes {
                self.sendHttpErrorAndClose(status: 400, reason: "Bad Request")
                return
            }
            if isComplete {
                self.closeFromClient(closeCode: nil, reason: nil)
                return
            }
            self.receiveHandshakeChunk()
        }
    }

    private static func findHeaderTerminator(in data: Data) -> Int? {
        let count = data.count
        guard count >= 4 else { return nil }
        return data.withUnsafeBytes { rawBuf -> Int? in
            guard let ptr = rawBuf.bindMemory(to: UInt8.self).baseAddress else { return nil }
            for i in 0...(count - 4) {
                if ptr[i] == 0x0D && ptr[i + 1] == 0x0A && ptr[i + 2] == 0x0D && ptr[i + 3] == 0x0A {
                    return i + 4
                }
            }
            return nil
        }
    }

    private func handleHandshakeHeader(_ headerData: Data) {
        guard let headerText = String(data: headerData, encoding: .isoLatin1) else {
            sendHttpErrorAndClose(status: 400, reason: "Bad Request")
            return
        }
        let lines = headerText.components(separatedBy: "\r\n")
        guard let requestLine = lines.first, !requestLine.isEmpty else {
            sendHttpErrorAndClose(status: 400, reason: "Bad Request")
            return
        }
        let parts = requestLine.split(separator: " ", omittingEmptySubsequences: false)
        guard parts.count >= 3, parts[0] == "GET", parts[1] == "/rfb" else {
            sendHttpErrorAndClose(status: 404, reason: "Not Found")
            return
        }

        var upgradeHeader = ""
        var connectionHeader = ""
        var wsVersion = ""
        var wsKey = ""
        var protocols: [String] = []

        for idx in 1..<lines.count {
            let line = lines[idx]
            if line.isEmpty { break }
            guard let colon = line.firstIndex(of: ":") else { continue }
            let name = line[..<colon].trimmingCharacters(in: .whitespaces).lowercased()
            let value = line[line.index(after: colon)...].trimmingCharacters(in: .whitespaces)
            switch name {
            case "upgrade":
                upgradeHeader = value
            case "connection":
                connectionHeader = connectionHeader.isEmpty ? value : "\(connectionHeader), \(value)"
            case "sec-websocket-version":
                wsVersion = value
            case "sec-websocket-key":
                wsKey = value
            case "sec-websocket-protocol":
                for part in value.split(separator: ",") {
                    let proto = part.trimmingCharacters(in: .whitespaces)
                    if !proto.isEmpty { protocols.append(proto) }
                }
            default:
                break
            }
        }

        let hasUpgrade = upgradeHeader.lowercased() == "websocket"
        let hasConnectionUpgrade = connectionHeader
            .lowercased()
            .split(separator: ",")
            .contains { $0.trimmingCharacters(in: .whitespaces) == "upgrade" }
        let validKey: Bool = {
            guard wsKey.count == 24, let decoded = Data(base64Encoded: wsKey) else { return false }
            return decoded.count == 16
        }()
        guard hasUpgrade, hasConnectionUpgrade, wsVersion == "13", validKey else {
            sendHttpErrorAndClose(status: 400, reason: "Bad Request")
            return
        }

        guard let server = server,
              let matched = server.consumeMatchingToken(protocols) else {
            sendHttpErrorAndClose(status: 403, reason: "Forbidden")
            return
        }

        guard let upstreamSock = server.tcpSocket(forId: matched.tcpId),
              upstreamSock.reserveLoopback() else {
            sendHttpErrorAndClose(status: 410, reason: "Gone")
            return
        }
        self.upstream = upstreamSock
        self.phase = .sending101

        let digest = Insecure.SHA1.hash(data: Data((wsKey + LoopbackProxyServer.wsGuid).utf8))
        let acceptKey = Data(digest).base64EncodedString()
        let responseText =
            "HTTP/1.1 101 Switching Protocols\r\n" +
            "Upgrade: websocket\r\n" +
            "Connection: Upgrade\r\n" +
            "Sec-WebSocket-Accept: \(acceptKey)\r\n" +
            "Sec-WebSocket-Protocol: \(matched.selectedProtocol)\r\n\r\n"

        connection.send(content: Data(responseText.utf8), completion: .contentProcessed { [weak self] error in
            guard let self = self, self.phase == .sending101 else { return }
            if error != nil {
                self.closeFromClient(closeCode: nil, reason: nil)
                return
            }
            self.handshakeTimer?.cancel()
            self.handshakeTimer = nil
            guard let sock = self.upstream else {
                self.closeFromClient(closeCode: 1001, reason: "Upstream closed")
                return
            }
            self.phase = .open
            let committed = sock.commitLoopback(
                onData: { [weak self] data, done in
                    guard let self = self else {
                        done()
                        return
                    }
                    self.sendBinary(data, completion: done)
                },
                onClose: { [weak self] err in
                    self?.closeFromUpstream(error: err)
                }
            )
            guard committed else {
                self.closeFromClient(closeCode: 1001, reason: "Upstream closed")
                return
            }
            self.drainFrames()
        })
    }

    private func sendHttpErrorAndClose(status: Int, reason: String) {
        guard phase != .closed else { return }
        phase = .closed
        handshakeTimer?.cancel()
        handshakeTimer = nil
        upstream = nil
        server?.removeClient(self)
        connection.stateUpdateHandler = nil
        let resp = "HTTP/1.1 \(status) \(reason)\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"
        let conn = connection
        conn.send(content: Data(resp.utf8), completion: .contentProcessed { _ in
            conn.cancel()
        })
        queue.asyncAfter(deadline: .now() + 0.25) {
            conn.cancel()
        }
    }

    func sendBinary(_ data: Data, completion: @escaping () -> Void) {
        guard phase == .open, !data.isEmpty else {
            completion()
            return
        }
        let length = data.count
        var frame = Data()
        frame.reserveCapacity(10 + length)
        frame.append(0x82) // FIN=1, opcode=0x2 (binary)
        if length <= 125 {
            frame.append(UInt8(length))
        } else if length <= 65_535 {
            frame.append(126)
            frame.append(UInt8((length >> 8) & 0xFF))
            frame.append(UInt8(length & 0xFF))
        } else {
            frame.append(127)
            let len64 = UInt64(length)
            for shift in stride(from: 56, through: 0, by: -8) {
                frame.append(UInt8((len64 >> shift) & 0xFF))
            }
        }
        frame.append(data)
        connection.send(content: frame, completion: .contentProcessed { [weak self] error in
            guard let self = self else {
                completion()
                return
            }
            if error != nil {
                self.closeFromClient(closeCode: nil, reason: nil)
            }
            completion()
        })
    }

    private func sendControlFrame(opcode: UInt8, payload: Data) {
        guard phase == .open, payload.count <= 125 else { return }
        var frame = Data()
        frame.reserveCapacity(2 + payload.count)
        frame.append(0x80 | (opcode & 0x0F))
        frame.append(UInt8(payload.count))
        if !payload.isEmpty {
            frame.append(payload)
        }
        connection.send(content: frame, completion: .contentProcessed { _ in })
    }

    private static func makeCloseFrame(code: UInt16, reason: String?) -> Data {
        let reasonBytes: Data
        if let text = reason, !text.isEmpty {
            let sanitized = Failure.sanitize(text, fallback: "Upstream TCP closed")
            reasonBytes = LoopbackProxyServer.truncateUtf8(sanitized, maxBytes: 123)
        } else {
            reasonBytes = Data()
        }
        var frame = Data()
        frame.reserveCapacity(4 + reasonBytes.count)
        frame.append(0x88) // FIN=1, opcode=0x8 (close)
        frame.append(UInt8(2 + reasonBytes.count))
        frame.append(UInt8((code >> 8) & 0xFF))
        frame.append(UInt8(code & 0xFF))
        if !reasonBytes.isEmpty {
            frame.append(reasonBytes)
        }
        return frame
    }

    private func receiveMoreFrameBytes() {
        guard phase == .open else { return }
        connection.receive(minimumIncompleteLength: 1, maximumLength: 65_536) { [weak self] data, _, isComplete, error in
            guard let self = self, self.phase == .open else { return }
            if error != nil {
                self.closeFromClient(closeCode: nil, reason: nil)
                return
            }
            if let data = data, !data.isEmpty {
                self.rxBuffer.append(data)
                self.drainFrames()
                return
            }
            if isComplete {
                self.closeFromClient(closeCode: nil, reason: nil)
                return
            }
            self.receiveMoreFrameBytes()
        }
    }

    private func compactRxBufferIfNeeded() {
        if rxOffset == rxBuffer.count {
            rxBuffer.removeAll(keepingCapacity: true)
            rxOffset = 0
        } else if rxOffset >= 4096 {
            rxBuffer = Data(rxBuffer.dropFirst(rxOffset))
            rxOffset = 0
        }
    }

    private func drainFrames() {
        guard phase == .open, !draining else { return }
        draining = true

        while phase == .open {
            let available = rxBuffer.count - rxOffset
            guard available >= 2 else {
                draining = false
                compactRxBufferIfNeeded()
                receiveMoreFrameBytes()
                return
            }

            let base = rxBuffer.startIndex
            let b0 = rxBuffer[base + rxOffset]
            let b1 = rxBuffer[base + rxOffset + 1]
            let fin = (b0 & 0x80) != 0
            let rsv = b0 & 0x70
            let opcode = b0 & 0x0F
            let masked = (b1 & 0x80) != 0
            let len7 = Int(b1 & 0x7F)

            if rsv != 0 || !masked {
                draining = false
                closeFromClient(closeCode: 1002, reason: "Protocol error")
                return
            }

            var headerLen = 2
            let payloadLen: UInt64
            if len7 < 126 {
                payloadLen = UInt64(len7)
            } else if len7 == 126 {
                guard available >= 4 else {
                    draining = false
                    compactRxBufferIfNeeded()
                    receiveMoreFrameBytes()
                    return
                }
                payloadLen = (UInt64(rxBuffer[base + rxOffset + 2]) << 8) | UInt64(rxBuffer[base + rxOffset + 3])
                headerLen = 4
            } else {
                guard available >= 10 else {
                    draining = false
                    compactRxBufferIfNeeded()
                    receiveMoreFrameBytes()
                    return
                }
                var v: UInt64 = 0
                for i in 0..<8 {
                    v = (v << 8) | UInt64(rxBuffer[base + rxOffset + 2 + i])
                }
                if (v & 0x8000_0000_0000_0000) != 0 {
                    draining = false
                    closeFromClient(closeCode: 1002, reason: "Protocol error")
                    return
                }
                payloadLen = v
                headerLen = 10
            }

            if opcode >= 0x8 {
                if !fin || payloadLen > 125 {
                    draining = false
                    closeFromClient(closeCode: 1002, reason: "Protocol error")
                    return
                }
            } else {
                switch opcode {
                case 0x0:
                    if !inFragmented {
                        draining = false
                        closeFromClient(closeCode: 1002, reason: "Unexpected continuation")
                        return
                    }
                case 0x1, 0x2:
                    if inFragmented {
                        draining = false
                        closeFromClient(closeCode: 1002, reason: "Expected continuation")
                        return
                    }
                default:
                    draining = false
                    closeFromClient(closeCode: 1002, reason: "Unsupported opcode")
                    return
                }
                if payloadLen > UInt64(LoopbackProxyServer.maxFrameBytes) ||
                    UInt64(fragBuffer.count) + payloadLen > UInt64(LoopbackProxyServer.maxFrameBytes) {
                    draining = false
                    closeFromClient(closeCode: 1009, reason: "Message too big")
                    return
                }
            }

            let frameLen = headerLen + 4 + Int(payloadLen)
            guard available >= frameLen else {
                draining = false
                compactRxBufferIfNeeded()
                receiveMoreFrameBytes()
                return
            }

            let maskOffset = rxOffset + headerLen
            let mask0 = rxBuffer[base + maskOffset]
            let mask1 = rxBuffer[base + maskOffset + 1]
            let mask2 = rxBuffer[base + maskOffset + 2]
            let mask3 = rxBuffer[base + maskOffset + 3]
            let payloadStart = maskOffset + 4
            let len = Int(payloadLen)

            var payload = Data(count: len)
            if len > 0 {
                payload.withUnsafeMutableBytes { dstRaw in
                    rxBuffer.withUnsafeBytes { srcRaw in
                        guard let dst = dstRaw.bindMemory(to: UInt8.self).baseAddress,
                              let src = srcRaw.bindMemory(to: UInt8.self).baseAddress else { return }
                        let masks: (UInt8, UInt8, UInt8, UInt8) = (mask0, mask1, mask2, mask3)
                        for i in 0..<len {
                            let m: UInt8
                            switch i & 3 {
                            case 0: m = masks.0
                            case 1: m = masks.1
                            case 2: m = masks.2
                            default: m = masks.3
                            }
                            dst[i] = src[payloadStart + i] ^ m
                        }
                    }
                }
            }

            rxOffset += frameLen
            compactRxBufferIfNeeded()

            if opcode >= 0x8 {
                switch opcode {
                case 0x8:
                    draining = false
                    closeFromClient(closeCode: 1000, reason: nil)
                    return
                case 0x9:
                    sendControlFrame(opcode: 0xA, payload: payload)
                case 0xA:
                    break
                default:
                    draining = false
                    closeFromClient(closeCode: 1002, reason: "Unsupported control opcode")
                    return
                }
                continue
            }

            let outbound: Data?
            if fin && !inFragmented {
                outbound = payload.isEmpty ? nil : payload
            } else {
                if !payload.isEmpty {
                    fragBuffer.append(payload)
                }
                if fin {
                    let assembled = fragBuffer
                    fragBuffer = Data()
                    inFragmented = false
                    outbound = assembled.isEmpty ? nil : assembled
                } else {
                    inFragmented = true
                    outbound = nil
                }
            }

            if let dataToSend = outbound {
                guard let upstreamSock = upstream else {
                    draining = false
                    closeFromClient(closeCode: 1001, reason: "Upstream closed")
                    return
                }
                // Release draining flag before handing off async send so completion can re-enter cleanly.
                draining = false
                upstreamSock.sendRaw(dataToSend) { [weak self] ok in
                    guard let self = self, self.phase == .open else { return }
                    if ok {
                        self.drainFrames()
                    } else {
                        self.closeFromClient(closeCode: 1011, reason: "Upstream send failed")
                    }
                }
                return
            }
        }
        draining = false
    }

    /// Upstream TCP closed or errored: send WebSocket close frame and cancel without recursively closing upstream.
    func closeFromUpstream(error: String?) {
        guard phase != .closed else { return }
        let wasOpen = (phase == .open)
        phase = .closed
        handshakeTimer?.cancel()
        handshakeTimer = nil
        upstream = nil
        rxBuffer.removeAll(keepingCapacity: false)
        fragBuffer.removeAll(keepingCapacity: false)
        server?.removeClient(self)
        connection.stateUpdateHandler = nil

        if wasOpen {
            let code: UInt16 = error == nil ? 1000 : 1011
            let frame = LoopbackWsClient.makeCloseFrame(code: code, reason: error)
            let conn = connection
            conn.send(content: frame, completion: .contentProcessed { _ in
                conn.cancel()
            })
            queue.asyncAfter(deadline: .now() + 0.5) {
                conn.cancel()
            }
        } else {
            connection.cancel()
        }
    }

    /// Local WS closed, errored, or violated framing: detach or tear down upstream TCP cleanly.
    func closeFromClient(closeCode: UInt16?, reason: String?) {
        guard phase != .closed else { return }
        let wasOpen = (phase == .open)
        phase = .closed
        handshakeTimer?.cancel()
        handshakeTimer = nil
        rxBuffer.removeAll(keepingCapacity: false)
        fragBuffer.removeAll(keepingCapacity: false)
        server?.removeClient(self)
        connection.stateUpdateHandler = nil
        let targetUpstream = upstream
        upstream = nil

        if wasOpen, let code = closeCode {
            let frame = LoopbackWsClient.makeCloseFrame(code: code, reason: reason)
            let conn = connection
            conn.send(content: frame, completion: .contentProcessed { _ in
                conn.cancel()
            })
            queue.asyncAfter(deadline: .now() + 0.25) {
                conn.cancel()
            }
        } else {
            connection.cancel()
        }

        targetUpstream?.detachLoopbackOrClose()
    }
}

/// Callback box for `DNSServiceResolve` (runs strictly on `PinnedTlsPlugin.queue`).
private final class DnsResolveBox {
    let displayName: String
    weak var session: VncDiscoverySession?
    var sdRef: DNSServiceRef?

    init(displayName: String, session: VncDiscoverySession) {
        self.displayName = displayName
        self.session = session
    }

    func deallocate() {
        if let ref = sdRef {
            sdRef = nil
            DNSServiceRefDeallocate(ref)
        }
    }
}

private let vncDnsResolveCallback: DNSServiceResolveReply = {
    _, _, _, errorCode, _, hosttarget, portBigEndian, _, _, context in
    guard let context = context else { return }
    let box = Unmanaged<DnsResolveBox>.fromOpaque(context).takeUnretainedValue()
    defer { box.deallocate() }
    guard errorCode == kDNSServiceErr_NoError, let hosttarget = hosttarget else { return }
    var host = String(cString: hosttarget).trimmingCharacters(in: .whitespacesAndNewlines)
    if host.hasSuffix(".") { host.removeLast() }
    let port = Int(UInt16(bigEndian: portBigEndian))
    guard !host.isEmpty, port >= 1, port <= 65535 else { return }
    box.session?.recordResolved(name: box.displayName, host: host, port: port)
}

/// Single-shot Bonjour (`_rfb._tcp`) browser + `DNSServiceResolve` target/port resolver running
/// strictly on `PinnedTlsPlugin.queue` (v2.3). Resolves actual mDNS hostnames and SRV ports
/// (e.g. `my-mac.local:5901`) without any deprecated `NetService` APIs.
private final class VncDiscoverySession: @unchecked Sendable {
    private let browser: NWBrowser
    private let queue: DispatchQueue
    private let timeoutMs: Int
    private let call: CAPPluginCall
    private let onComplete: () -> Void
    private var seenNames: Set<String> = []
    private var resolveBoxes: [DnsResolveBox] = []
    private var discovered: [String: (name: String, host: String, port: Int)] = [:]
    private var timeoutWorkItem: DispatchWorkItem?
    private var finished = false

    init(queue: DispatchQueue, timeoutMs: Int, call: CAPPluginCall, onComplete: @escaping () -> Void) {
        self.queue = queue
        self.timeoutMs = timeoutMs
        self.call = call
        self.onComplete = onComplete
        self.browser = NWBrowser(
            for: .bonjour(type: "_rfb._tcp", domain: nil),
            using: .tcp
        )
    }

    func start() {
        let timer = DispatchWorkItem { [weak self] in
            self?.finish()
        }
        timeoutWorkItem = timer

        browser.browseResultsChangedHandler = { [weak self] results, _ in
            guard let self = self, !self.finished else { return }
            for result in results {
                if case let .service(name: name, type: type, domain: domain, interface: _) = result.endpoint {
                    let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
                    guard !trimmed.isEmpty, self.seenNames.insert(trimmed).inserted else { continue }
                    self.startResolve(name: trimmed, type: type, domain: domain)
                }
            }
        }

        browser.stateUpdateHandler = { [weak self] state in
            if case .failed(_) = state {
                self?.finish()
            }
        }

        browser.start(queue: queue)
        queue.asyncAfter(deadline: .now() + .milliseconds(timeoutMs), execute: timer)
    }

    private func startResolve(name: String, type: String, domain: String) {
        let box = DnsResolveBox(displayName: name, session: self)
        let ctx = Unmanaged.passUnretained(box).toOpaque()
        var ref: DNSServiceRef?
        let err = DNSServiceResolve(
            &ref,
            0,
            0,
            name,
            type,
            domain,
            vncDnsResolveCallback,
            ctx
        )
        guard err == kDNSServiceErr_NoError, let serviceRef = ref else { return }
        box.sdRef = serviceRef
        DNSServiceSetDispatchQueue(serviceRef, queue)
        resolveBoxes.append(box)
    }

    func recordResolved(name: String, host: String, port: Int) {
        guard !finished else { return }
        discovered[name] = (name: name, host: host, port: port)
    }

    private func finish() {
        guard !finished else { return }
        finished = true
        timeoutWorkItem?.cancel()
        timeoutWorkItem = nil
        browser.browseResultsChangedHandler = nil
        browser.stateUpdateHandler = nil
        browser.cancel()
        for box in resolveBoxes {
            box.deallocate()
        }
        resolveBoxes.removeAll()

        let hosts: [[String: Any]] = discovered.keys.sorted().compactMap { key in
            guard let entry = discovered[key] else { return nil }
            return [
                "name": entry.name,
                "host": entry.host,
                "port": entry.port
            ]
        }
        call.resolve(["hosts": hosts])
        onComplete()
    }
}
