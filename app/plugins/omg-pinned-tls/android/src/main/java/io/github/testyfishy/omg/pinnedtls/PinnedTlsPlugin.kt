package io.github.testyfishy.omg.pinnedtls

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.util.Base64
import com.getcapacitor.JSArray
import com.getcapacitor.JSObject
import com.getcapacitor.Plugin
import com.getcapacitor.PluginCall
import com.getcapacitor.PluginMethod
import com.getcapacitor.annotation.CapacitorPlugin
import java.io.BufferedInputStream
import java.io.BufferedOutputStream
import java.io.ByteArrayOutputStream
import java.io.EOFException
import java.io.IOException
import java.io.InputStream
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.ServerSocket
import java.net.Socket
import java.net.SocketTimeoutException
import java.security.MessageDigest
import java.security.SecureRandom
import java.security.cert.X509Certificate
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.CountDownLatch
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.Semaphore
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.locks.Condition
import java.util.concurrent.locks.ReentrantLock
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLSocket
import javax.net.ssl.SSLSocketFactory
import javax.net.ssl.TrustManager
import javax.net.ssl.X509TrustManager
import okhttp3.Call
import okhttp3.Callback
import okhttp3.MediaType.Companion.toMediaTypeOrNull
import okhttp3.Request
import okhttp3.RequestBody.Companion.toRequestBody
import okhttp3.Response

/**
 * `PinnedTls` (SRV-8, docs/tls.md): HTTPS requests and WebSockets that accept exactly one
 * user-pinned certificate. JS side: `app/src/core/tls/plugin.ts`. Used only for servers the
 * user pinned; every other connection stays on the WebView / CapacitorHttp.
 */
@CapacitorPlugin(name = "PinnedTls")
class PinnedTlsPlugin : Plugin(), SocketEvents {
    private val io: ExecutorService = Executors.newCachedThreadPool()
    private val sockets = ConcurrentHashMap<String, PinnedSocket>()
    private val tcpSockets = ConcurrentHashMap<String, DirectTcpConn>()
    private val loopbackServerLock = Any()
    @Volatile private var loopbackServer: LoopbackWsServer? = null
    private val tokenRandom = SecureRandom()

    private enum class TcpReadMode { PENDING, ATTACHING, BRIDGE, LOOPBACK }

    private class TlsUpgradeRequest(
        val host: String,
        val allowSelfSigned: Boolean,
        val latch: CountDownLatch = CountDownLatch(1),
        @Volatile var error: String? = null,
    )

    private class DirectTcpConn(
        @Volatile var socket: Socket,
        val port: Int,
        initialMode: TcpReadMode,
        val tlsUpgradeCapable: Boolean,
    ) {
        val writeLock = Any()
        val modeLock = ReentrantLock()
        val modeChanged: Condition = modeLock.newCondition()
        // Dedicated single-threaded FIFO writer guarantees strict RFB wire frame ordering.
        val writer: ExecutorService = Executors.newSingleThreadExecutor()
        // 4-chunk pipelined read window (256 KB) eliminates serial stop-and-wait bridge stalls.
        val readWindow = Semaphore(4)
        @Volatile var readMode: TcpReadMode = initialMode
        @Volatile var deliveredAnyLoopbackBytes = false
        @Volatile var bridgeFallbackRequested = false
        @Volatile var loopbackSession: LoopbackWsSession? = null
        @Volatile var pendingTls: TlsUpgradeRequest? = null
        @Volatile var connected = false
        @Volatile var closed = false
    }

    private fun pinsOf(call: PluginCall): Set<String>? {
        val list = try {
            call.getArray("pins")?.toList<Any>()?.map { it.toString() }
        } catch (_: Exception) {
            null
        } ?: return null
        val pins = list.toSet()
        return if (pins.isNotEmpty() && pins.all { Pins.isFingerprint(it) }) pins else null
    }

    private fun timeoutOf(call: PluginCall, default: Int): Long =
        (call.getInt("timeoutMs") ?: default).coerceIn(1000, 120_000).toLong()

    private fun reject(call: PluginCall, t: Throwable) {
        val (code, der) = Failure.classify(t)
        val data = JSObject()
        if (der != null) data.put("der", Base64.encodeToString(der, Base64.NO_WRAP))
        call.reject(Failure.sanitize(t.message, code), code, null, data)
    }

    @PluginMethod
    fun inspect(call: PluginCall) {
        val endpoint = Endpoint.of(call.getString("url"))
        if (endpoint == null) {
            call.reject("An https URL is required", Failure.BAD_REQUEST)
            return
        }
        val timeout = timeoutOf(call, 10_000).toInt()
        io.execute {
            try {
                val der = Inspector.leafCertificate(endpoint, timeout)
                call.resolve(JSObject().put("der", Base64.encodeToString(der, Base64.NO_WRAP)))
            } catch (t: Throwable) {
                // Inspection never reports PIN_MISMATCH; a failed connect is unreachable/timeout.
                val (code, _) = Failure.classify(t)
                call.reject(t.message ?: code, if (code == Failure.PIN_MISMATCH) Failure.TLS else code)
            }
        }
    }

    @PluginMethod
    fun request(call: PluginCall) {
        val url = call.getString("url")
        val endpoint = Endpoint.of(url)
        val pins = pinsOf(call)
        if (url == null || endpoint == null || pins == null || url.startsWith("wss:", true)) {
            call.reject("An https URL and pins are required", Failure.BAD_REQUEST)
            return
        }
        val method = (call.getString("method") ?: "GET").uppercase()
        val timeout = timeoutOf(call, 15_000)
        val headers = call.getObject("headers") ?: JSObject()
        val contentType = headers.keys().asSequence()
            .firstOrNull { it.equals("Content-Type", ignoreCase = true) }
            ?.let { headers.getString(it) }
        val data = call.getString("data")
        val request = try {
            val builder = Request.Builder().url(url)
            for (key in headers.keys()) headers.getString(key)?.let { builder.header(key, it) }
            val body = when {
                method == "GET" || method == "HEAD" -> null
                data != null -> data.toByteArray(Charsets.UTF_8).toRequestBody(contentType?.toMediaTypeOrNull())
                method == "DELETE" -> null
                else -> ByteArray(0).toRequestBody(null)
            }
            builder.method(method, body).build()
        } catch (e: IllegalArgumentException) {
            call.reject(e.message ?: "Invalid request", Failure.BAD_REQUEST)
            return
        }
        val client = PinnedClients.forEndpoint(endpoint, pins).newBuilder()
            .connectTimeout(timeout, TimeUnit.MILLISECONDS)
            .readTimeout(timeout, TimeUnit.MILLISECONDS)
            .writeTimeout(timeout, TimeUnit.MILLISECONDS)
            .callTimeout(timeout, TimeUnit.MILLISECONDS)
            .build()
        client.newCall(request).enqueue(object : Callback {
            override fun onFailure(c: Call, e: IOException) = reject(call, e)

            override fun onResponse(c: Call, response: Response) {
                response.use {
                    try {
                        val out = JSObject()
                        for ((name, values) in it.headers.toMultimap()) {
                            out.put(name, values.joinToString(", "))
                        }
                        val text = it.body?.string() ?: ""
                        call.resolve(JSObject().put("status", it.code).put("headers", out).put("data", text))
                    } catch (e: IOException) {
                        reject(call, e)
                    }
                }
            }
        })
    }

    @PluginMethod
    fun openSocket(call: PluginCall) {
        val id = call.getString("id")
        val url = call.getString("url")
        val endpoint = Endpoint.of(url)
        val pins = pinsOf(call)
        if (id.isNullOrEmpty() || url == null || endpoint == null || pins == null || sockets.containsKey(id)) {
            call.reject("An id, a wss URL and pins are required", Failure.BAD_REQUEST)
            return
        }
        val protocols = try {
            call.getArray("protocols")?.toList<Any>()?.map { it.toString() } ?: emptyList()
        } catch (_: Exception) {
            emptyList()
        }
        val timeout = timeoutOf(call, 15_000)
        val socket = PinnedSocket(id, this)
        try {
            val builder = Request.Builder().url(url)
            if (protocols.isNotEmpty()) builder.header("Sec-WebSocket-Protocol", protocols.joinToString(", "))
            val client = PinnedClients.forEndpoint(endpoint, pins).newBuilder()
                .connectTimeout(timeout, TimeUnit.MILLISECONDS)
                .readTimeout(timeout, TimeUnit.MILLISECONDS) // handshake only; OkHttp clears it after
                .build()
            sockets[id] = socket
            socket.webSocket = client.newWebSocket(builder.build(), socket)
            call.resolve()
        } catch (e: IllegalArgumentException) {
            sockets.remove(id)
            call.reject(Failure.sanitize(e.message, "Invalid URL"), Failure.BAD_REQUEST)
        }
    }

    @PluginMethod
    fun send(call: PluginCall) {
        val id = call.getString("id") ?: ""
        val ws = sockets[id]?.webSocket
        if (ws == null) {
            call.reject("Socket is closed", Failure.UNREACHABLE)
            return
        }
        val messages = try {
            call.getArray("messages")?.toList<Any>()?.map { it.toString() } ?: emptyList()
        } catch (_: Exception) {
            emptyList()
        }
        for (m in messages) {
            if (!ws.send(m)) {
                call.reject("Socket is closing or its send queue is full", Failure.UNREACHABLE)
                return
            }
        }
        // Outbound backpressure: resolve once OkHttp's queue is short again, so JS (which has
        // one send in flight) waits instead of piling frames up.
        if (ws.queueSize() <= SEND_LOW_WATER) {
            call.resolve()
            return
        }
        io.execute {
            while (ws.queueSize() > SEND_LOW_WATER && sockets.containsKey(id)) Thread.sleep(10)
            call.resolve()
        }
    }

    @PluginMethod
    fun ack(call: PluginCall) {
        sockets[call.getString("id") ?: ""]?.ack()
        call.resolve()
    }

    @PluginMethod
    fun closeSocket(call: PluginCall) {
        val socket = sockets[call.getString("id") ?: ""]
        if (socket != null) {
            socket.discard()
            val ws = socket.webSocket
            val code = call.getInt("code") ?: 1000
            val reason = call.getString("reason")?.takeIf { it.isNotEmpty() }
            val closing = try {
                ws?.close(if (code == 1000 || code in 3000..4999) code else 1000, reason) ?: false
            } catch (_: IllegalArgumentException) {
                false
            }
            if (!closing) ws?.cancel()
        }
        call.resolve()
    }

    private fun ensureLoopbackServer(): LoopbackWsServer? {
        loopbackServer?.let { if (!it.isClosed) return it }
        synchronized(loopbackServerLock) {
            loopbackServer?.let { if (!it.isClosed) return it }
            return try {
                val created = LoopbackWsServer(this)
                loopbackServer = created
                created
            } catch (_: Exception) {
                null
            }
        }
    }

    private fun generateLoopbackToken(): String {
        val bytes = ByteArray(32)
        tokenRandom.nextBytes(bytes)
        val hex = CharArray(64)
        for (i in bytes.indices) {
            val v = bytes[i].toInt() and 0xFF
            hex[i * 2] = HEX_DIGITS[v ushr 4]
            hex[i * 2 + 1] = HEX_DIGITS[v and 0x0F]
        }
        return String(hex)
    }

    private fun activateBridgeFallback(id: String, conn: DirectTcpConn) {
        var switchedFromPending = false
        var unusedSession: LoopbackWsSession? = null
        conn.modeLock.lock()
        try {
            if (!conn.closed) {
                conn.bridgeFallbackRequested = true
                if (conn.readMode == TcpReadMode.PENDING) {
                    conn.readMode = TcpReadMode.BRIDGE
                    conn.modeChanged.signalAll()
                    switchedFromPending = true
                } else if (conn.readMode == TcpReadMode.LOOPBACK && !conn.deliveredAnyLoopbackBytes) {
                    unusedSession = conn.loopbackSession
                    conn.loopbackSession = null
                    conn.readMode = TcpReadMode.BRIDGE
                    conn.modeChanged.signalAll()
                }
            }
        } finally {
            conn.modeLock.unlock()
        }
        if (switchedFromPending) {
            loopbackServer?.invalidateToken(id)
        }
        unusedSession?.closeFromUpstream(null)
    }

    private fun reserveLoopbackSession(id: String, session: LoopbackWsSession): DirectTcpConn? {
        val conn = tcpSockets[id] ?: return null
        conn.modeLock.lock()
        try {
            if (conn.closed || conn.readMode != TcpReadMode.PENDING) {
                return null
            }
            conn.loopbackSession = session
            conn.readMode = TcpReadMode.ATTACHING
        } finally {
            conn.modeLock.unlock()
        }
        return conn
    }

    private fun commitLoopbackSession(conn: DirectTcpConn): Boolean {
        conn.modeLock.lock()
        try {
            if (conn.closed || conn.readMode != TcpReadMode.ATTACHING) {
                return false
            }
            conn.readMode = TcpReadMode.LOOPBACK
            conn.modeChanged.signalAll()
            return true
        } finally {
            conn.modeLock.unlock()
        }
    }

    private fun detachLoopbackOrClose(id: String, session: LoopbackWsSession, upstreamError: String?) {
        val conn = tcpSockets[id] ?: return
        var shouldCloseUpstream = false
        conn.modeLock.lock()
        try {
            if (conn.closed || conn.loopbackSession !== session) return
            if (conn.readMode == TcpReadMode.ATTACHING ||
                (conn.readMode == TcpReadMode.LOOPBACK && !conn.deliveredAnyLoopbackBytes)
            ) {
                conn.loopbackSession = null
                conn.readMode = if (conn.bridgeFallbackRequested) TcpReadMode.BRIDGE else TcpReadMode.PENDING
                conn.modeChanged.signalAll()
            } else {
                shouldCloseUpstream = true
            }
        } finally {
            conn.modeLock.unlock()
        }
        if (shouldCloseUpstream) {
            closeTcpInternal(id, upstreamError)
        }
    }

    private fun sendRawUpstream(conn: DirectTcpConn, bytes: ByteArray) {
        if (conn.closed) throw IOException("TCP socket is closed")
        synchronized(conn.writeLock) {
            if (conn.closed) throw IOException("TCP socket is closed")
            val out = conn.socket.getOutputStream()
            out.write(bytes)
            out.flush()
        }
    }

    @PluginMethod
    fun openTcp(call: PluginCall) {
        val id = call.getString("id")
        val host = call.getString("host")
        val port = call.getInt("port") ?: -1
        if (id.isNullOrEmpty() || host.isNullOrEmpty() || port !in 1..65535 || tcpSockets.containsKey(id)) {
            call.reject("An id, host and valid port are required", Failure.BAD_REQUEST)
            return
        }
        val timeout = timeoutOf(call, 12_000).toInt()
        val tlsCapable = call.getBoolean("tlsUpgradeCapable") ?: false
        val wantLoopback = call.getBoolean("loopback") ?: false
        val server = if (wantLoopback) ensureLoopbackServer() else null
        val wsToken = if (server != null) generateLoopbackToken() else null
        val initialMode = if (server != null && wsToken != null) TcpReadMode.PENDING else TcpReadMode.BRIDGE

        val sock = Socket()
        val conn = DirectTcpConn(sock, port, initialMode, tlsCapable)
        // Register BEFORE connect() so closeTcp() during connect immediately aborts without leaking.
        if (tcpSockets.putIfAbsent(id, conn) != null) {
            try { sock.close() } catch (_: Exception) {}
            call.reject("Duplicate TCP socket id", Failure.BAD_REQUEST)
            return
        }
        try {
            io.execute {
                try {
                    sock.tcpNoDelay = true
                    sock.connect(InetSocketAddress(host, port), timeout)
                    // Use 200 ms pre-TLS poll timeout only when VeNCrypt STARTTLS is requested;
                    // plain VNC and post-TLS use blocking soTimeout = 0 (zero idle 5 Hz wakeups).
                    sock.soTimeout = if (tlsCapable) 200 else 0

                    var closedDuringConnect = false
                    conn.modeLock.lock()
                    try {
                        if (conn.closed) {
                            closedDuringConnect = true
                        } else {
                            conn.connected = true
                            if (server != null && wsToken != null) {
                                server.registerToken(id, wsToken)
                            }
                        }
                    } finally {
                        conn.modeLock.unlock()
                    }
                    if (closedDuringConnect) {
                        server?.invalidateToken(id)
                        try { sock.close() } catch (_: Exception) {}
                        call.reject("TCP socket closed during connect", Failure.UNREACHABLE)
                        return@execute
                    }

                    if (server != null && wsToken != null) {
                        call.resolve(
                            JSObject()
                                .put("wsUrl", "ws://127.0.0.1:${server.port}/rfb")
                                .put("wsToken", wsToken),
                        )
                    } else {
                        call.resolve()
                    }
                    notifyListeners("tcp", JSObject().put("id", id).put("type", "open"))

                    var input = sock.getInputStream()
                    val buf = ByteArray(65_536)
                    while (!conn.closed) {
                        // Wait until either loopback WS finishes 101 handshake or JS falls back to bridge mode.
                        if (conn.readMode == TcpReadMode.PENDING || conn.readMode == TcpReadMode.ATTACHING) {
                            conn.modeLock.lock()
                            try {
                                while (!conn.closed && (conn.readMode == TcpReadMode.PENDING || conn.readMode == TcpReadMode.ATTACHING)) {
                                    conn.modeChanged.await(200, TimeUnit.MILLISECONDS)
                                }
                            } finally {
                                conn.modeLock.unlock()
                            }
                            if (conn.closed) break
                        }

                        val req = conn.pendingTls
                        if (req != null) {
                            conn.pendingTls = null
                            try {
                                val factory = if (req.allowSelfSigned) {
                                    val trustAll = arrayOf<TrustManager>(
                                        object : X509TrustManager {
                                            override fun checkClientTrusted(c: Array<X509Certificate>, a: String) {}
                                            override fun checkServerTrusted(c: Array<X509Certificate>, a: String) {}
                                            override fun getAcceptedIssuers(): Array<X509Certificate> = emptyArray()
                                        },
                                    )
                                    val ctx = SSLContext.getInstance("TLS")
                                    ctx.init(null, trustAll, SecureRandom())
                                    ctx.socketFactory
                                } else {
                                    SSLSocketFactory.getDefault() as SSLSocketFactory
                                }
                                // Hold writeLock across startHandshake() so no plaintext writes race TLS records.
                                val ssl = synchronized(conn.writeLock) {
                                    val upgraded = factory.createSocket(conn.socket, req.host, conn.port, true) as SSLSocket
                                    upgraded.tcpNoDelay = true
                                    upgraded.soTimeout = 12_000
                                    upgraded.startHandshake()
                                    upgraded.soTimeout = 0
                                    conn.socket = upgraded
                                    upgraded
                                }
                                input = ssl.inputStream
                            } catch (e: Exception) {
                                req.error = Failure.sanitize(e.message, "TLS upgrade failed")
                                req.latch.countDown()
                                throw e
                            }
                            req.latch.countDown()
                            continue
                        }

                        if (conn.readMode == TcpReadMode.LOOPBACK) {
                            val n = try {
                                input.read(buf)
                            } catch (_: SocketTimeoutException) {
                                continue
                            }
                            if (n <= 0) break
                            val delivered = deliverLoopbackOrFallback(id, conn, buf, n)
                            if (!delivered) break
                        } else {
                            if (!conn.readWindow.tryAcquire(200, TimeUnit.MILLISECONDS)) {
                                continue
                            }
                            val n = try {
                                input.read(buf)
                            } catch (_: SocketTimeoutException) {
                                conn.readWindow.release()
                                continue
                            }
                            if (n <= 0) {
                                conn.readWindow.release()
                                break
                            }
                            val b64 = Base64.encodeToString(buf, 0, n, Base64.NO_WRAP)
                            notifyListeners("tcp", JSObject().put("id", id).put("type", "data").put("data", b64))
                        }
                    }
                    closeTcpInternal(id, null)
                } catch (e: Exception) {
                    try { sock.close() } catch (_: Exception) {}
                    if (!conn.connected) {
                        tcpSockets.remove(id, conn)
                        conn.modeLock.lock()
                        try {
                            conn.closed = true
                            conn.modeChanged.signalAll()
                        } finally {
                            conn.modeLock.unlock()
                        }
                        server?.invalidateToken(id)
                        conn.writer.shutdownNow()
                        call.reject(Failure.sanitize(e.message, "TCP connect failed"), Failure.UNREACHABLE)
                    } else {
                        closeTcpInternal(id, Failure.sanitize(e.message, "TCP read failed"))
                    }
                }
            }
        } catch (e: RejectedExecutionException) {
            tcpSockets.remove(id, conn)
            conn.modeLock.lock()
            try {
                conn.closed = true
                conn.modeChanged.signalAll()
            } finally {
                conn.modeLock.unlock()
            }
            conn.writer.shutdownNow()
            try { sock.close() } catch (_: Exception) {}
            call.reject(Failure.sanitize(e.message, "TCP executor unavailable"), Failure.UNREACHABLE)
        }
    }

    /**
     * Delivers `buf[0..<n]` to the active loopback session, or seamlessly preserves and delivers
     * it to the bridge if the loopback WS timed out / detached before receiving any upstream bytes.
     */
    private fun deliverLoopbackOrFallback(id: String, conn: DirectTcpConn, buf: ByteArray, n: Int): Boolean {
        while (!conn.closed) {
            var session: LoopbackWsSession? = null
            var useBridge = false
            conn.modeLock.lock()
            try {
                while (!conn.closed && (conn.readMode == TcpReadMode.PENDING || conn.readMode == TcpReadMode.ATTACHING)) {
                    conn.modeChanged.await(200, TimeUnit.MILLISECONDS)
                }
                if (conn.closed) return false
                when (conn.readMode) {
                    TcpReadMode.LOOPBACK -> session = conn.loopbackSession
                    TcpReadMode.BRIDGE -> useBridge = true
                    else -> Unit
                }
            } finally {
                conn.modeLock.unlock()
            }

            if (useBridge) {
                while (!conn.closed) {
                    if (conn.readWindow.tryAcquire(200, TimeUnit.MILLISECONDS)) {
                        val b64 = Base64.encodeToString(buf, 0, n, Base64.NO_WRAP)
                        notifyListeners("tcp", JSObject().put("id", id).put("type", "data").put("data", b64))
                        return true
                    }
                }
                return false
            }

            val active = session ?: return false
            try {
                active.sendBinary(buf, n)
                conn.deliveredAnyLoopbackBytes = true
                return true
            } catch (e: IOException) {
                if (!conn.deliveredAnyLoopbackBytes) {
                    detachLoopbackOrClose(id, active, null)
                    continue
                }
                throw e
            }
        }
        return false
    }

    @PluginMethod
    fun sendTcp(call: PluginCall) {
        val id = call.getString("id") ?: ""
        val b64 = call.getString("data")
        val conn = tcpSockets[id]
        if (conn == null || conn.closed) {
            call.reject("TCP socket is closed", Failure.UNREACHABLE)
            return
        }
        if (b64 == null) {
            call.reject("Base64 data is required", Failure.BAD_REQUEST)
            return
        }
        val bytes = try {
            Base64.decode(b64, Base64.DEFAULT)
        } catch (_: IllegalArgumentException) {
            call.reject("Invalid Base64", Failure.BAD_REQUEST)
            return
        }
        if (conn.readMode == TcpReadMode.PENDING ||
            conn.readMode == TcpReadMode.ATTACHING ||
            (conn.readMode == TcpReadMode.LOOPBACK && !conn.deliveredAnyLoopbackBytes)
        ) {
            activateBridgeFallback(id, conn)
        }
        try {
            conn.writer.execute {
                if (conn.closed) {
                    call.reject("TCP socket is closed", Failure.UNREACHABLE)
                    return@execute
                }
                try {
                    synchronized(conn.writeLock) {
                        val out = conn.socket.getOutputStream()
                        out.write(bytes)
                        out.flush()
                    }
                    call.resolve()
                } catch (e: IOException) {
                    call.reject(Failure.sanitize(e.message, "TCP send failed"), Failure.UNREACHABLE)
                }
            }
        } catch (_: Exception) {
            call.reject("TCP socket is closed", Failure.UNREACHABLE)
        }
    }

    @PluginMethod
    fun ackTcp(call: PluginCall) {
        val id = call.getString("id") ?: ""
        val conn = tcpSockets[id]
        if (conn != null) {
            if (conn.readMode == TcpReadMode.PENDING ||
                conn.readMode == TcpReadMode.ATTACHING ||
                (conn.readMode == TcpReadMode.LOOPBACK && !conn.deliveredAnyLoopbackBytes)
            ) {
                activateBridgeFallback(id, conn)
            } else if (conn.readMode == TcpReadMode.BRIDGE && conn.readWindow.availablePermits() < 4) {
                conn.readWindow.release()
            }
        }
        call.resolve()
    }

    @PluginMethod
    fun upgradeTcpTls(call: PluginCall) {
        val id = call.getString("id") ?: ""
        val host = call.getString("host") ?: ""
        val allowSelfSigned = call.getBoolean("allowSelfSigned") ?: true
        val conn = tcpSockets[id]
        if (conn == null || conn.closed || host.isEmpty()) {
            call.reject("TCP socket is closed", Failure.UNREACHABLE)
            return
        }
        if (!conn.tlsUpgradeCapable) {
            call.reject("Socket requires TLS-upgradeable stream", "RECONNECT_TLS_CAPABLE")
            return
        }
        val req = TlsUpgradeRequest(host, allowSelfSigned)
        conn.pendingTls = req
        try {
            io.execute {
                val done = req.latch.await(15, TimeUnit.SECONDS)
                if (!done) {
                    call.reject("TLS upgrade timed out", Failure.TIMEOUT)
                } else if (req.error != null) {
                    call.reject(req.error, Failure.TLS)
                } else {
                    call.resolve()
                }
            }
        } catch (e: RejectedExecutionException) {
            call.reject(Failure.sanitize(e.message, "TLS upgrade unavailable"), Failure.UNREACHABLE)
        }
    }

    @PluginMethod
    fun closeTcp(call: PluginCall) {
        closeTcpInternal(call.getString("id") ?: "", null)
        call.resolve()
    }

    private fun closeTcpInternal(id: String, error: String?) {
        val conn = tcpSockets.remove(id) ?: return
        conn.modeLock.lock()
        try {
            conn.closed = true
            conn.modeChanged.signalAll()
        } finally {
            conn.modeLock.unlock()
        }
        loopbackServer?.invalidateToken(id)
        conn.readWindow.release(4)
        conn.writer.shutdownNow()
        conn.pendingTls?.let {
            it.error = error ?: "Socket closed"
            it.latch.countDown()
        }
        val session = conn.loopbackSession
        conn.loopbackSession = null
        session?.closeFromUpstream(error)
        try { conn.socket.close() } catch (_: Exception) {}
        val ev = JSObject().put("id", id).put("type", "close")
        if (error != null) ev.put("error", error)
        notifyListeners("tcp", ev)
    }

    // ---- Opt-9 Native Loopback Binary WebSocket Proxy (127.0.0.1:0) ---------------------

    private class LoopbackWsServer(private val plugin: PinnedTlsPlugin) {
        private val serverSocket: ServerSocket =
            ServerSocket(0, 16, InetAddress.getByAddress(byteArrayOf(127, 0, 0, 1)))
        val port: Int = serverSocket.localPort
        private val closed = AtomicBoolean(false)
        private val tokenLock = Any()
        private val pendingTokens = LinkedHashMap<String, String>()
        private val activeSessions = ConcurrentHashMap.newKeySet<LoopbackWsSession>()

        val isClosed: Boolean
            get() = closed.get() || serverSocket.isClosed

        init {
            val acceptThread = Thread({ acceptLoop() }, "omg-loopback-ws-accept")
            acceptThread.isDaemon = true
            acceptThread.start()
        }

        fun registerToken(tcpId: String, token: String) {
            synchronized(tokenLock) {
                pendingTokens[tcpId] = token
            }
        }

        fun invalidateToken(tcpId: String) {
            synchronized(tokenLock) {
                pendingTokens.remove(tcpId)
            }
        }

        private fun consumeMatchingToken(protocols: List<String>): Pair<String, String>? {
            synchronized(tokenLock) {
                if (pendingTokens.isEmpty()) return null
                var matchedTcpId: String? = null
                var matchedProto: String? = null

                for (raw in protocols) {
                    val trimmed = raw.trim()
                    if (!trimmed.startsWith(LOOPBACK_SUBPROTOCOL_PREFIX)) continue
                    val candidate = trimmed.substring(LOOPBACK_SUBPROTOCOL_PREFIX.length)
                    if (candidate.length != LOOPBACK_TOKEN_HEX_LEN) continue
                    val candidateBytes = candidate.toByteArray(Charsets.US_ASCII)
                    for ((tcpId, expectedToken) in pendingTokens) {
                        val expectedBytes = expectedToken.toByteArray(Charsets.US_ASCII)
                        if (constantTimeEquals(candidateBytes, expectedBytes) && matchedTcpId == null) {
                            matchedTcpId = tcpId
                            matchedProto = LOOPBACK_SUBPROTOCOL_PREFIX + expectedToken
                        }
                    }
                }

                val id = matchedTcpId ?: return null
                val proto = matchedProto ?: return null
                // Single-use token: remove immediately so no second client can attach.
                pendingTokens.remove(id)
                return Pair(id, proto)
            }
        }

        private fun acceptLoop() {
            while (!closed.get()) {
                val client = try {
                    serverSocket.accept()
                } catch (_: Exception) {
                    if (closed.get() || serverSocket.isClosed) break
                    continue
                }
                val remote = client.inetAddress
                val addrBytes = remote?.address
                val isIpv4Loopback = remote != null &&
                    remote.isLoopbackAddress &&
                    addrBytes != null &&
                    addrBytes.size == 4 &&
                    addrBytes[0] == 127.toByte()
                if (!isIpv4Loopback) {
                    try { client.close() } catch (_: Exception) {}
                    continue
                }
                try {
                    plugin.io.execute { handleClient(client) }
                } catch (_: Exception) {
                    try { client.close() } catch (_: Exception) {}
                }
            }
        }

        private fun handleClient(client: Socket) {
            var sessionRegistered: LoopbackWsSession? = null
            var reservedTcpId: String? = null
            var reservedSession: LoopbackWsSession? = null
            try {
                client.tcpNoDelay = true
                client.soTimeout = LOOPBACK_HANDSHAKE_TIMEOUT_MS
                val bufferedIn = BufferedInputStream(client.getInputStream(), 65_536)
                val bufferedOut = BufferedOutputStream(client.getOutputStream(), 65_536)

                val headerBytes = readHttpHeader(bufferedIn)
                if (headerBytes == null) {
                    writeHttpError(bufferedOut, 400, "Bad Request")
                    return
                }
                val headerText = String(headerBytes, Charsets.ISO_8859_1)
                val lines = headerText.split("\r\n")
                if (lines.isEmpty()) {
                    writeHttpError(bufferedOut, 400, "Bad Request")
                    return
                }
                val requestParts = lines[0].split(' ')
                if (requestParts.size < 3 || requestParts[0] != "GET" || requestParts[1] != "/rfb") {
                    writeHttpError(bufferedOut, 404, "Not Found")
                    return
                }

                var upgradeHeader = ""
                var connectionHeader = ""
                var wsVersion = ""
                var wsKey = ""
                val protocols = ArrayList<String>(2)
                for (i in 1 until lines.size) {
                    val line = lines[i]
                    if (line.isEmpty()) break
                    val colon = line.indexOf(':')
                    if (colon <= 0) continue
                    val name = line.substring(0, colon).trim().lowercase()
                    val value = line.substring(colon + 1).trim()
                    when (name) {
                        "upgrade" -> upgradeHeader = value
                        "connection" -> connectionHeader = if (connectionHeader.isEmpty()) value else "$connectionHeader, $value"
                        "sec-websocket-version" -> wsVersion = value
                        "sec-websocket-key" -> wsKey = value
                        "sec-websocket-protocol" -> {
                            for (part in value.split(',')) {
                                val p = part.trim()
                                if (p.isNotEmpty()) protocols.add(p)
                            }
                        }
                    }
                }

                val hasUpgrade = upgradeHeader.equals("websocket", ignoreCase = true)
                val hasConnectionUpgrade = connectionHeader.lowercase().split(',').any { it.trim() == "upgrade" }
                val validWsKey = wsKey.length == 24 && try {
                    Base64.decode(wsKey, Base64.DEFAULT).size == 16
                } catch (_: IllegalArgumentException) {
                    false
                }
                if (!hasUpgrade || !hasConnectionUpgrade || wsVersion != "13" || !validWsKey) {
                    writeHttpError(bufferedOut, 400, "Bad Request")
                    return
                }

                val matched = consumeMatchingToken(protocols)
                if (matched == null) {
                    writeHttpError(bufferedOut, 403, "Forbidden")
                    return
                }
                val (tcpId, selectedProtocol) = matched

                val session = LoopbackWsSession(client, bufferedIn, bufferedOut, tcpId, plugin, this)
                val conn = plugin.reserveLoopbackSession(tcpId, session)
                if (conn == null) {
                    writeHttpError(bufferedOut, 410, "Gone")
                    return
                }
                reservedTcpId = tcpId
                reservedSession = session
                session.bindUpstream(conn)

                val sha1 = MessageDigest.getInstance("SHA-1")
                val acceptBytes = sha1.digest((wsKey + WS_GUID).toByteArray(Charsets.US_ASCII))
                val acceptKey = Base64.encodeToString(acceptBytes, Base64.NO_WRAP)

                val response = "HTTP/1.1 101 Switching Protocols\r\n" +
                    "Upgrade: websocket\r\n" +
                    "Connection: Upgrade\r\n" +
                    "Sec-WebSocket-Accept: $acceptKey\r\n" +
                    "Sec-WebSocket-Protocol: $selectedProtocol\r\n\r\n"
                bufferedOut.write(response.toByteArray(Charsets.US_ASCII))
                bufferedOut.flush()

                client.soTimeout = 0
                activeSessions.add(session)
                sessionRegistered = session
                if (!plugin.commitLoopbackSession(conn)) {
                    session.closeFromUpstream(null)
                    return
                }
                session.readLoop()
            } catch (_: Exception) {
                // Handshake or I/O failure handled by cleanup below.
            } finally {
                if (sessionRegistered != null) {
                    activeSessions.remove(sessionRegistered)
                } else {
                    try { client.close() } catch (_: Exception) {}
                    val tid = reservedTcpId
                    val sess = reservedSession
                    if (tid != null && sess != null) {
                        plugin.detachLoopbackOrClose(tid, sess, null)
                    }
                }
            }
        }

        private fun readHttpHeader(input: InputStream): ByteArray? {
            val out = ByteArrayOutputStream(512)
            var state = 0
            while (out.size() < MAX_HANDSHAKE_BYTES) {
                val b = input.read()
                if (b < 0) return null
                out.write(b)
                state = when (state) {
                    0 -> if (b == '\r'.code) 1 else 0
                    1 -> if (b == '\n'.code) 2 else if (b == '\r'.code) 1 else 0
                    2 -> if (b == '\r'.code) 3 else 0
                    3 -> if (b == '\n'.code) 4 else if (b == '\r'.code) 1 else 0
                    else -> 0
                }
                if (state == 4) {
                    return out.toByteArray()
                }
            }
            return null
        }

        private fun writeHttpError(out: BufferedOutputStream, status: Int, reason: String) {
            try {
                val resp = "HTTP/1.1 $status $reason\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"
                out.write(resp.toByteArray(Charsets.US_ASCII))
                out.flush()
            } catch (_: Exception) {}
        }

        fun removeSession(session: LoopbackWsSession) {
            activeSessions.remove(session)
        }

        fun shutdown() {
            if (!closed.compareAndSet(false, true)) return
            synchronized(tokenLock) {
                pendingTokens.clear()
            }
            try { serverSocket.close() } catch (_: Exception) {}
            for (session in activeSessions.toList()) {
                session.closeFromUpstream(null)
            }
            activeSessions.clear()
        }
    }

    private class LoopbackWsSession(
        private val socket: Socket,
        private val input: BufferedInputStream,
        private val output: BufferedOutputStream,
        private val tcpId: String,
        private val plugin: PinnedTlsPlugin,
        private val server: LoopbackWsServer,
    ) {
        private val wsWriteLock = ReentrantLock()
        private val closed = AtomicBoolean(false)
        @Volatile private var upstream: DirectTcpConn? = null

        fun bindUpstream(conn: DirectTcpConn) {
            upstream = conn
        }

        fun sendBinary(data: ByteArray, length: Int) {
            if (length <= 0) return
            if (closed.get()) throw IOException("Loopback WebSocket closed")
            wsWriteLock.lock()
            try {
                if (closed.get()) throw IOException("Loopback WebSocket closed")
                val header = ByteArray(10)
                header[0] = 0x82.toByte() // FIN=1, opcode=0x2 (binary)
                val headerLen: Int
                when {
                    length <= 125 -> {
                        header[1] = length.toByte()
                        headerLen = 2
                    }
                    length <= 65_535 -> {
                        header[1] = 126.toByte()
                        header[2] = (length ushr 8).toByte()
                        header[3] = (length and 0xFF).toByte()
                        headerLen = 4
                    }
                    else -> {
                        header[1] = 127.toByte()
                        val len64 = length.toLong()
                        for (i in 0 until 8) {
                            header[2 + i] = ((len64 ushr ((7 - i) * 8)) and 0xFF).toByte()
                        }
                        headerLen = 10
                    }
                }
                output.write(header, 0, headerLen)
                output.write(data, 0, length)
                output.flush()
            } finally {
                wsWriteLock.unlock()
            }
        }

        private fun sendControlFrame(opcode: Int, payload: ByteArray) {
            if (payload.size > 125 || closed.get()) return
            wsWriteLock.lock()
            try {
                if (closed.get()) return
                output.write(0x80 or (opcode and 0x0F))
                output.write(payload.size)
                if (payload.isNotEmpty()) {
                    output.write(payload)
                }
                output.flush()
            } catch (_: Exception) {
                // Best-effort control frame write.
            } finally {
                wsWriteLock.unlock()
            }
        }

        private fun writeCloseFrameBestEffort(code: Int, reason: String?) {
            val reasonBytes = if (!reason.isNullOrEmpty()) {
                val sanitized = Failure.sanitize(reason, "Upstream TCP closed")
                truncateUtf8(sanitized, 123)
            } else {
                ByteArray(0)
            }
            val body = ByteArray(2 + reasonBytes.size)
            body[0] = ((code ushr 8) and 0xFF).toByte()
            body[1] = (code and 0xFF).toByte()
            if (reasonBytes.isNotEmpty()) {
                System.arraycopy(reasonBytes, 0, body, 2, reasonBytes.size)
            }
            var locked = false
            try {
                locked = wsWriteLock.tryLock(100, TimeUnit.MILLISECONDS)
                if (locked) {
                    output.write(0x88) // FIN=1, opcode=0x8 (close)
                    output.write(body.size)
                    output.write(body)
                    output.flush()
                }
            } catch (_: Exception) {
                // Peer may already be closed.
            } finally {
                if (locked) wsWriteLock.unlock()
            }
        }

        fun closeFromUpstream(error: String?) {
            if (!closed.compareAndSet(false, true)) return
            upstream = null
            server.removeSession(this)
            val closeCode = if (error == null) 1000 else 1011
            writeCloseFrameBestEffort(closeCode, error)
            try { socket.close() } catch (_: Exception) {}
        }

        private fun closeFromClient(closeCode: Int?, reason: String?, upstreamError: String?) {
            if (!closed.compareAndSet(false, true)) return
            upstream = null
            server.removeSession(this)
            if (closeCode != null) {
                writeCloseFrameBestEffort(closeCode, reason)
            }
            try { socket.close() } catch (_: Exception) {}
            plugin.detachLoopbackOrClose(tcpId, this, upstreamError)
        }

        fun readLoop() {
            val header = ByteArray(2)
            val extLen = ByteArray(8)
            val mask = ByteArray(4)
            var fragBuffer: ByteArrayOutputStream? = null
            var inFragmented = false

            try {
                while (!closed.get()) {
                    if (!readExactOrEof(header, 2)) {
                        closeFromClient(null, null, null)
                        return
                    }
                    val b0 = header[0].toInt() and 0xFF
                    val b1 = header[1].toInt() and 0xFF
                    val fin = (b0 and 0x80) != 0
                    val rsv = b0 and 0x70
                    val opcode = b0 and 0x0F
                    val masked = (b1 and 0x80) != 0
                    val len7 = b1 and 0x7F

                    if (rsv != 0 || !masked) {
                        closeFromClient(1002, "Protocol error", null)
                        return
                    }

                    val payloadLen: Long = when {
                        len7 < 126 -> len7.toLong()
                        len7 == 126 -> {
                            readExact(extLen, 2)
                            (((extLen[0].toInt() and 0xFF) shl 8) or (extLen[1].toInt() and 0xFF)).toLong()
                        }
                        else -> {
                            readExact(extLen, 8)
                            var v = 0L
                            for (i in 0 until 8) {
                                v = (v shl 8) or (extLen[i].toInt() and 0xFF).toLong()
                            }
                            if (v < 0L) {
                                closeFromClient(1002, "Protocol error", null)
                                return
                            }
                            v
                        }
                    }

                    if (opcode >= 0x8) {
                        if (!fin || payloadLen > 125L) {
                            closeFromClient(1002, "Protocol error", null)
                            return
                        }
                        readExact(mask, 4)
                        val ctrlLen = payloadLen.toInt()
                        val ctrlPayload = ByteArray(ctrlLen)
                        if (ctrlLen > 0) {
                            readExact(ctrlPayload, ctrlLen)
                            for (i in 0 until ctrlLen) {
                                ctrlPayload[i] = (ctrlPayload[i].toInt() xor mask[i and 3].toInt()).toByte()
                            }
                        }
                        when (opcode) {
                            0x8 -> {
                                closeFromClient(1000, null, null)
                                return
                            }
                            0x9 -> sendControlFrame(0xA, ctrlPayload)
                            0xA -> { /* ignore pong */ }
                            else -> {
                                closeFromClient(1002, "Unsupported control opcode", null)
                                return
                            }
                        }
                        continue
                    }

                    // Data frames: continuation (0x0), text (0x1), binary (0x2).
                    when (opcode) {
                        0x0 -> {
                            if (!inFragmented) {
                                closeFromClient(1002, "Unexpected continuation", null)
                                return
                            }
                        }
                        0x1, 0x2 -> {
                            if (inFragmented) {
                                closeFromClient(1002, "Expected continuation", null)
                                return
                            }
                        }
                        else -> {
                            closeFromClient(1002, "Unsupported opcode", null)
                            return
                        }
                    }

                    val existingFragBytes = fragBuffer?.size()?.toLong() ?: 0L
                    if (payloadLen > MAX_WS_FRAME_BYTES.toLong() ||
                        existingFragBytes + payloadLen > MAX_WS_FRAME_BYTES.toLong()
                    ) {
                        closeFromClient(1009, "Message too big", null)
                        return
                    }

                    readExact(mask, 4)
                    val len = payloadLen.toInt()
                    val payload = ByteArray(len)
                    if (len > 0) {
                        readExact(payload, len)
                        for (i in 0 until len) {
                            payload[i] = (payload[i].toInt() xor mask[i and 3].toInt()).toByte()
                        }
                    }

                    val conn = upstream
                    if (conn == null || conn.closed) {
                        closeFromClient(1001, "Upstream closed", null)
                        return
                    }

                    if (fin && !inFragmented) {
                        if (payload.isNotEmpty()) {
                            plugin.sendRawUpstream(conn, payload)
                        }
                    } else {
                        val buf = fragBuffer ?: ByteArrayOutputStream(len.coerceAtLeast(256)).also {
                            fragBuffer = it
                        }
                        if (payload.isNotEmpty()) {
                            buf.write(payload)
                        }
                        if (fin) {
                            val assembled = buf.toByteArray()
                            fragBuffer = null
                            inFragmented = false
                            if (assembled.isNotEmpty()) {
                                plugin.sendRawUpstream(conn, assembled)
                            }
                        } else {
                            inFragmented = true
                        }
                    }
                }
            } catch (_: Exception) {
                closeFromClient(null, null, null)
            }
        }

        private fun readExactOrEof(buf: ByteArray, length: Int): Boolean {
            var offset = 0
            while (offset < length) {
                val n = input.read(buf, offset, length - offset)
                if (n < 0) {
                    if (offset == 0) return false
                    throw EOFException("Unexpected EOF in WebSocket frame")
                }
                offset += n
            }
            return true
        }

        private fun readExact(buf: ByteArray, length: Int) {
            var offset = 0
            while (offset < length) {
                val n = input.read(buf, offset, length - offset)
                if (n < 0) throw EOFException("Unexpected EOF in WebSocket frame")
                offset += n
            }
        }
    }

    // ---- Wake-on-LAN & LAN VNC Discovery (v2.3) -----------------------------------------

    @PluginMethod
    fun sendWol(call: PluginCall) {
        val rawMac = call.getString("mac") ?: ""
        val macBytes = parseMacAddress(rawMac)
        if (macBytes == null) {
            call.reject("Invalid MAC address", Failure.BAD_REQUEST)
            return
        }
        val broadcast = call.getString("broadcast")?.trim()?.takeIf { it.isNotEmpty() }
            ?: "255.255.255.255"
        val port = call.getInt("port") ?: 9
        if (port !in 1..65535) {
            call.reject("Invalid UDP port", Failure.BAD_REQUEST)
            return
        }

        val packet = ByteArray(102)
        for (i in 0 until 6) packet[i] = 0xFF.toByte()
        for (i in 0 until 16) {
            System.arraycopy(macBytes, 0, packet, 6 + i * 6, 6)
        }

        io.execute {
            try {
                val address = InetAddress.getByName(broadcast)
                DatagramSocket().use { socket ->
                    socket.broadcast = true
                    val datagram = DatagramPacket(packet, packet.size, address, port)
                    socket.send(datagram)
                }
                call.resolve()
            } catch (e: Exception) {
                call.reject(
                    Failure.sanitize(e.message, "Wake-on-LAN send failed"),
                    Failure.UNREACHABLE,
                )
            }
        }
    }

    @PluginMethod
    fun discoverVncHosts(call: PluginCall) {
        val timeoutMs = (call.getInt("timeoutMs") ?: 2_000).coerceIn(500, 4_000).toLong()
        val nsd = context.getSystemService(Context.NSD_SERVICE) as? NsdManager
        if (nsd == null) {
            call.resolve(JSObject().put("hosts", JSArray()))
            return
        }

        io.execute {
            val hosts = ConcurrentHashMap<String, Triple<String, String, Int>>()
            val seenNames = ConcurrentHashMap.newKeySet<String>()
            val resolveExecutor = Executors.newSingleThreadExecutor()
            val stopped = AtomicBoolean(false)
            val active = AtomicBoolean(false)
            val failedLatch = CountDownLatch(1)

            val discoveryListener = object : NsdManager.DiscoveryListener {
                override fun onDiscoveryStarted(serviceType: String) {
                    if (stopped.get()) {
                        try { nsd.stopServiceDiscovery(this) } catch (_: Exception) {}
                    } else {
                        active.set(true)
                    }
                }

                override fun onServiceFound(serviceInfo: NsdServiceInfo) {
                    if (stopped.get()) return
                    if (serviceInfo.serviceType?.contains("_rfb._tcp") != true) return
                    val serviceName = serviceInfo.serviceName?.trim().orEmpty()
                    if (serviceName.isEmpty() || !seenNames.add(serviceName)) return
                    try {
                        resolveExecutor.execute {
                            if (!stopped.get()) resolveNsdService(nsd, serviceInfo, hosts)
                        }
                    } catch (_: Exception) {
                        // executor already shutting down
                    }
                }

                override fun onServiceLost(serviceInfo: NsdServiceInfo) {}

                override fun onDiscoveryStopped(serviceType: String) {
                    active.set(false)
                }

                override fun onStartDiscoveryFailed(serviceType: String, errorCode: Int) {
                    active.set(false)
                    failedLatch.countDown()
                }

                override fun onStopDiscoveryFailed(serviceType: String, errorCode: Int) {
                    active.set(false)
                }
            }

            try {
                nsd.discoverServices("_rfb._tcp.", NsdManager.PROTOCOL_DNS_SD, discoveryListener)
                failedLatch.await(timeoutMs, TimeUnit.MILLISECONDS)
            } catch (_: Exception) {
                // Return any hosts resolved prior to failure.
            } finally {
                stopped.set(true)
                if (active.compareAndSet(true, false)) {
                    try {
                        nsd.stopServiceDiscovery(discoveryListener)
                    } catch (_: Exception) {}
                }
                resolveExecutor.shutdown()
                try {
                    resolveExecutor.awaitTermination(400, TimeUnit.MILLISECONDS)
                } catch (_: InterruptedException) {
                    Thread.currentThread().interrupt()
                }
                resolveExecutor.shutdownNow()
            }

            val arr = JSArray()
            for (name in hosts.keys.sorted()) {
                val entry = hosts[name] ?: continue
                arr.put(
                    JSObject()
                        .put("name", entry.first)
                        .put("host", entry.second)
                        .put("port", entry.third),
                )
            }
            call.resolve(JSObject().put("hosts", arr))
        }
    }

    @Suppress("DEPRECATION")
    private fun resolveNsdService(
        nsd: NsdManager,
        serviceInfo: NsdServiceInfo,
        hosts: ConcurrentHashMap<String, Triple<String, String, Int>>,
    ) {
        val done = CountDownLatch(1)
        try {
            nsd.resolveService(
                serviceInfo,
                object : NsdManager.ResolveListener {
                    override fun onResolveFailed(info: NsdServiceInfo, errorCode: Int) {
                        done.countDown()
                    }

                    override fun onServiceResolved(info: NsdServiceInfo) {
                        val name = info.serviceName?.trim().orEmpty()
                        val rawHost = info.host?.hostAddress?.trim().orEmpty()
                        // Strip IPv6 scope zone IDs (e.g. "fe80::1%wlan0") so URLs stay valid.
                        val host = rawHost.substringBefore('%')
                        val port = if (info.port in 1..65535) info.port else 5900
                        if (name.isNotEmpty() && host.isNotEmpty()) {
                            hosts.putIfAbsent(name, Triple(name, host, port))
                        }
                        done.countDown()
                    }
                },
            )
            done.await(800, TimeUnit.MILLISECONDS)
        } catch (_: Exception) {
            // Ignore single-service resolve failure.
        }
    }

    private fun parseMacAddress(raw: String): ByteArray? {
        val trimmed = raw.trim()
        val hex = when (trimmed.length) {
            12 -> trimmed
            17 -> {
                val sep = trimmed[2]
                if (sep != ':' && sep != '-') return null
                val sb = StringBuilder(12)
                for (i in 0 until 17) {
                    if (i % 3 == 2) {
                        if (trimmed[i] != sep) return null
                    } else {
                        sb.append(trimmed[i])
                    }
                }
                sb.toString()
            }
            else -> return null
        }
        val out = ByteArray(6)
        for (i in 0 until 6) {
            val hi = Character.digit(hex[i * 2], 16)
            val lo = Character.digit(hex[i * 2 + 1], 16)
            if (hi < 0 || lo < 0) return null
            out[i] = ((hi shl 4) or lo).toByte()
        }
        return out
    }

    override fun handleOnDestroy() {
        for (s in sockets.values) {
            s.discard()
            s.webSocket?.cancel()
        }
        sockets.clear()
        for (id in tcpSockets.keys.toList()) closeTcpInternal(id, null)
        synchronized(loopbackServerLock) {
            loopbackServer?.shutdown()
            loopbackServer = null
        }
        io.shutdownNow()
    }

    // ---- SocketEvents -------------------------------------------------------------------

    override fun onSocketOpen(id: String, protocol: String?) {
        val e = JSObject().put("id", id).put("type", "open")
        if (protocol != null) e.put("protocol", protocol)
        notifyListeners("socket", e)
    }

    override fun onSocketMessages(id: String, messages: List<String>) {
        // Opt-6: coalesce batch into a single self-delimiting Guacamole payload string to
        // eliminate JSArray bridge marshaling overhead on Android WebView.
        val payload = if (messages.size == 1) messages[0] else messages.joinToString("")
        notifyListeners(
            "socket",
            JSObject().put("id", id).put("type", "messages").put("payload", payload),
        )
    }

    override fun onSocketClose(id: String, code: Int, reason: String, error: String?, der: ByteArray?) {
        sockets.remove(id)
        val e = JSObject().put("id", id).put("type", "close").put("code", code).put("reason", reason)
        if (error != null) e.put("error", error)
        if (der != null) e.put("der", Base64.encodeToString(der, Base64.NO_WRAP))
        notifyListeners("socket", e)
    }

    private companion object {
        const val SEND_LOW_WATER = 1L * 1024 * 1024
        const val MAX_HANDSHAKE_BYTES = 16 * 1024
        const val MAX_WS_FRAME_BYTES = 16 * 1024 * 1024
        const val LOOPBACK_HANDSHAKE_TIMEOUT_MS = 5_000
        const val LOOPBACK_SUBPROTOCOL_PREFIX = "omg."
        const val LOOPBACK_TOKEN_HEX_LEN = 64
        const val WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
        val HEX_DIGITS = "0123456789abcdef".toCharArray()

        fun constantTimeEquals(a: ByteArray, b: ByteArray): Boolean {
            if (a.size != b.size || a.isEmpty()) return false
            var diff = 0
            for (i in a.indices) {
                diff = diff or (a[i].toInt() xor b[i].toInt())
            }
            return diff == 0
        }

        fun truncateUtf8(text: String, maxBytes: Int): ByteArray {
            val raw = text.toByteArray(Charsets.UTF_8)
            if (raw.size <= maxBytes) return raw
            var end = maxBytes
            while (end > 0 && (raw[end].toInt() and 0xC0) == 0x80) {
                end -= 1
            }
            return raw.copyOf(end)
        }
    }
}
