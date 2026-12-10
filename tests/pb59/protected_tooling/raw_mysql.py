"""TEST-ONLY: a minimal MySQL classic-protocol client that sends exactly the packets a test asks for.

It exists so the COMMIT relay can be exercised with packets the stock clients do not produce on demand (a prepared
COMMIT by statement ID, a stale ID after COM_RESET_CONNECTION, an ID reused on a second connection, a malformed
query-attribute block). Authentication: caching_sha2_password (fast path, or the full path in clear text, which the
server accepts only on a secure transport such as this Unix socket) and mysql_native_password after an auth switch.
"""
import hashlib
import socket
import ssl

CAPS = (1 << 0) | (1 << 9) | (1 << 13) | (1 << 15) | (1 << 17) | (1 << 18) | (1 << 19) | (1 << 21) | (1 << 24)
#       LONG_PASSWORD PROTOCOL_41 TRANSACTIONS SECURE_CONN MULTI_RESULTS PS_MULTI_RESULTS PLUGIN_AUTH
#       PLUGIN_AUTH_LENENC DEPRECATE_EOF
QUERY_ATTRIBUTES = 1 << 27
CLIENT_SSL = 1 << 11


class Lost(Exception):
    """The connection ended before a reply arrived."""


def _xor(a, b):
    return bytes(x ^ y for x, y in zip(a, b))


def scramble(plugin, password, nonce):
    pw = password.encode()
    if not pw:
        return b""
    if plugin == "mysql_native_password":
        h1 = hashlib.sha1(pw).digest()
        return _xor(h1, hashlib.sha1(nonce + hashlib.sha1(h1).digest()).digest())
    if plugin == "caching_sha2_password":
        h1 = hashlib.sha256(pw).digest()
        return _xor(h1, hashlib.sha256(hashlib.sha256(h1).digest() + nonce).digest())
    raise ValueError(f"unsupported auth plugin {plugin}")


def lenenc_int(n):
    if n < 0xFB:
        return bytes([n])
    if n < 1 << 16:
        return b"\xfc" + n.to_bytes(2, "little")
    if n < 1 << 24:
        return b"\xfd" + n.to_bytes(3, "little")
    return b"\xfe" + n.to_bytes(8, "little")


def lenenc_str(b):
    return lenenc_int(len(b)) + b


def query_payload(sql, attrs=(), negotiated=True):
    """COM_QUERY payload. attrs: [(name, value)] where value is a str (VAR_STRING), an int (LONGLONG) or None (NULL).
    Without negotiated query attributes the attributes are not sent at all."""
    if not negotiated:
        return b"\x03" + sql.encode()
    body = b"\x03" + lenenc_int(len(attrs)) + lenenc_int(1)
    if attrs:
        nulls = bytearray((len(attrs) + 7) // 8)
        for k, (_, value) in enumerate(attrs):
            if value is None:
                nulls[k // 8] |= 1 << (k % 8)
        body += bytes(nulls) + b"\x01"
        for name, value in attrs:
            body += bytes([8 if isinstance(value, int) else 253, 0]) + lenenc_str(name.encode())
        for _, value in attrs:
            if value is None:
                continue
            body += value.to_bytes(8, "little", signed=True) if isinstance(value, int) else lenenc_str(value.encode())
    return body + sql.encode()


class Raw:
    def __init__(self, sock_path, user, password, attributes=True, timeout=20, tls=False):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(str(sock_path))
        self.buf, self.user, self.password = b"", user, password
        seq, greet = self.read()
        end = greet.index(b"\0", 1)
        pos = end + 1
        nonce = greet[pos + 4:pos + 12]
        server_caps = int.from_bytes(greet[pos + 13:pos + 15], "little") | \
            (int.from_bytes(greet[pos + 18:pos + 20], "little") << 16)
        data_len = greet[pos + 20]
        rest = greet[pos + 31:]
        nonce += rest[:max(13, data_len - 8) - 1]
        plugin = rest[max(13, data_len - 8):].split(b"\0")[0].decode()
        self.caps = (CAPS | (QUERY_ATTRIBUTES if attributes else 0) | (CLIENT_SSL if tls else 0)) & server_caps
        self.nonce = nonce
        prefix = self.caps.to_bytes(4, "little") + (1 << 24).to_bytes(4, "little") + bytes([255]) + b"\0" * 23
        if tls:
            if not self.caps & CLIENT_SSL:
                raise RuntimeError("server does not offer TLS")
            self.send(prefix, seq + 1)  # SSLRequest, then the rest of the handshake runs inside TLS
            seq += 1
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
            context.check_hostname = False
            context.verify_mode = ssl.CERT_NONE  # disposable server's self-generated certificate
            self.sock = context.wrap_socket(self.sock)
        auth = scramble(plugin, password, nonce)
        self.send(prefix + user.encode() + b"\0" + lenenc_str(auth) + plugin.encode() + b"\0", seq + 1)
        self.authenticate()

    # ---- framing ------------------------------------------------------------------------------------------------
    def send(self, payload, seq=0):
        self.sock.sendall(len(payload).to_bytes(3, "little") + bytes([seq & 0xFF]) + payload)

    def read(self):
        while len(self.buf) < 4 or len(self.buf) < 4 + int.from_bytes(self.buf[:3], "little"):
            try:
                data = self.sock.recv(65536)
            except (ConnectionResetError, socket.timeout, ssl.SSLError) as e:
                raise Lost(repr(e))
            if not data:
                raise Lost("connection closed")
            self.buf += data
        size = int.from_bytes(self.buf[:3], "little")
        seq, payload = self.buf[3], self.buf[4:4 + size]
        self.buf = self.buf[4 + size:]
        return seq, payload

    def authenticate(self):
        while True:
            seq, p = self.read()
            if p[:1] == b"\x00":
                return
            if p[:1] == b"\xff":
                raise RuntimeError(f"auth error {int.from_bytes(p[1:3], 'little')}: {p[9:].decode(errors='replace')}")
            if p[:1] == b"\xfe":  # auth switch
                plugin, nonce = p[1:].split(b"\0", 1)
                self.send(scramble(plugin.decode(), self.password, nonce.rstrip(b"\0")), seq + 1)
            elif p[:2] == b"\x01\x03":  # fast auth success; OK follows
                continue
            elif p[:2] == b"\x01\x04":  # full auth: clear text, secure transport only
                self.send(self.password.encode() + b"\0", seq + 1)
            else:
                raise RuntimeError(f"unexpected auth packet {p[:8]!r}")

    # ---- replies ------------------------------------------------------------------------------------------------
    def reply(self):
        """-> ("ok", None) | ("error", code) | ("rows", [rows]). Reads one complete reply."""
        seq, p = self.read()
        if p[:1] == b"\x00":
            return "ok", None
        if p[:1] == b"\xff":
            return "error", int.from_bytes(p[1:3], "little")
        ncols = p[0]
        for _ in range(ncols):
            self.read()
        rows = []
        while True:
            seq, p = self.read()
            if p[:1] == b"\xfe" and len(p) < 0xFFFFFF:
                return "rows", rows
            if p[:1] == b"\xff":
                return "error", int.from_bytes(p[1:3], "little")
            row, i = [], 0
            while i < len(p):
                if p[i] == 0xFB:
                    row.append(None)
                    i += 1
                    continue
                n = p[i]
                i += 1
                if n >= 0xFB:
                    width = {0xFC: 2, 0xFD: 3, 0xFE: 8}[n]
                    n, i = int.from_bytes(p[i:i + width], "little"), i + width
                row.append(p[i:i + n].decode())
                i += n
            rows.append(row)

    # ---- commands -----------------------------------------------------------------------------------------------
    def query_payload(self, sql, attrs=()):
        return query_payload(sql, attrs, bool(self.caps & QUERY_ATTRIBUTES))

    def query(self, sql, attrs=()):
        self.send(self.query_payload(sql, attrs))
        return self.reply()

    def raw_command(self, payload, expect_reply=True):
        self.send(payload)
        return self.reply() if expect_reply else None

    def prepare(self, sql):
        self.send(b"\x16" + sql.encode())
        seq, p = self.read()
        if p[:1] == b"\xff":
            return None, int.from_bytes(p[1:3], "little")
        sid = int.from_bytes(p[1:5], "little")
        ncols, nparams = int.from_bytes(p[5:7], "little"), int.from_bytes(p[7:9], "little")
        for _ in range(nparams + ncols):
            self.read()
        return sid, None

    def execute(self, sid):
        self.send(b"\x17" + sid.to_bytes(4, "little") + b"\x00" + (1).to_bytes(4, "little"))
        return self.reply()

    def close_statement(self, sid):
        self.send(b"\x19" + sid.to_bytes(4, "little"))

    def reset_statement(self, sid):
        self.send(b"\x1a" + sid.to_bytes(4, "little"))
        return self.reply()

    def reset_connection(self):
        self.send(b"\x1f")
        return self.reply()

    def change_user(self, user, password):
        self.password = password
        auth = scramble("caching_sha2_password", password, self.nonce)
        self.send(b"\x11" + user.encode() + b"\0" + bytes([len(auth)]) + auth + b"\0" +
                  (255).to_bytes(2, "little") + b"caching_sha2_password\0")
        self.authenticate()

    def close(self):
        try:
            self.send(b"\x01")
        except OSError:
            pass
        self.sock.close()
