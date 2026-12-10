"""TEST-ONLY: protocol-aware MySQL relay that can lose the acknowledgement of one COMMIT (matrix group H).

The relay sits between one test client and a disposable mysqld, both on Unix sockets. It frames every packet in both
directions, follows the handshake and the negotiated capabilities, and in the command phase recognises:
- COM_QUERY text, with or without the query-attribute block (CLIENT_QUERY_ATTRIBUTES), parsed by length and type;
- COM_STMT_PREPARE of a COMMIT, the statement ID taken from the server's PREPARE_OK reply, and COM_STMT_EXECUTE of that
  ID. IDs are per connection and are dropped on COM_STMT_CLOSE, COM_RESET_CONNECTION and COM_CHANGE_USER;
  COM_STMT_RESET keeps them.

A COMMIT is the statement COMMIT [WORK] [AND [NO] CHAIN] [[NO] RELEASE] with optional ';', surrounded only by
whitespace and ordinary comments. Anything the relay cannot classify with certainty is "ambiguous" (executable or
hint comments, several statements, unterminated comments, malformed attribute blocks, split packets, unknown commands)
and a connection it cannot read is "opaque" (TLS, compression, pre-4.1 protocol). Ambiguous and opaque traffic is
relayed unchanged and recorded: it is never faulted and never counts as a fault. An armed relay that did not fire
exactly once on the expected kind reports that, so a missed fault cannot become a pass.

Modes when armed: "applied" relays the COMMIT, reads the server's reply, records whether it was OK or an error, then
closes both sides without forwarding it; "not_applied" closes both sides without sending the COMMIT. "skip" lets that
many matching COMMITs through first.
"""
import select
import socket
import threading
import time

COM_QUIT, COM_INIT_DB, COM_QUERY, COM_FIELD_LIST, COM_STATISTICS, COM_DEBUG, COM_PING = 1, 2, 3, 4, 9, 13, 14
COM_CHANGE_USER, COM_STMT_PREPARE, COM_STMT_EXECUTE, COM_STMT_SEND_LONG_DATA = 17, 22, 23, 24
COM_STMT_CLOSE, COM_STMT_RESET, COM_SET_OPTION, COM_STMT_FETCH, COM_RESET_CONNECTION = 25, 26, 27, 28, 31
NO_REPLY = {COM_QUIT, COM_STMT_SEND_LONG_DATA, COM_STMT_CLOSE}
KNOWN_COMMANDS = {COM_QUIT, COM_INIT_DB, COM_QUERY, COM_FIELD_LIST, COM_STATISTICS, COM_DEBUG, COM_PING,
                  COM_CHANGE_USER, COM_STMT_PREPARE, COM_STMT_EXECUTE, COM_STMT_SEND_LONG_DATA, COM_STMT_CLOSE,
                  COM_STMT_RESET, COM_SET_OPTION, COM_STMT_FETCH, COM_RESET_CONNECTION}

CLIENT_COMPRESS, CLIENT_PROTOCOL_41, CLIENT_SSL = 1 << 5, 1 << 9, 1 << 11
CLIENT_ZSTD, CLIENT_QUERY_ATTRIBUTES = 1 << 26, 1 << 27

COMMIT_KINDS = ("commit", "commit_chain", "commit_release")
IMPLICIT_COMMIT_WORDS = {"BEGIN", "START", "CREATE", "ALTER", "DROP", "RENAME", "TRUNCATE", "LOCK", "UNLOCK",
                         "GRANT", "REVOKE", "SET", "LOAD", "ANALYZE", "OPTIMIZE", "REPAIR", "FLUSH", "INSTALL",
                         "UNINSTALL", "CACHE", "RESET"}


# ---- SQL text --------------------------------------------------------------------------------------------------
def _tokens(text):
    """Words and ';' outside comments. Returns (tokens, problem). problem is set for anything uncertain."""
    tokens, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if c.isspace():
            i += 1
        elif text.startswith("/*", i):
            if text.startswith("/*!", i) or text.startswith("/*+", i):
                return tokens, "executable or hint comment"
            end = text.find("*/", i + 2)
            if end < 0:
                return tokens, "unterminated comment"
            i = end + 2
        elif c == "#" or (text.startswith("--", i) and (i + 2 == n or text[i + 2].isspace() or ord(text[i + 2]) < 32)):
            end = text.find("\n", i)
            i = n if end < 0 else end + 1
        elif c == ";":
            tokens.append(";")
            i += 1
        elif c in "'\"`":
            j = i + 1
            while j < n:
                if text[j] == "\\" and c != "`":
                    j += 2
                elif text[j] == c and text.startswith(c * 2, j):
                    j += 2
                elif text[j] == c:
                    break
                else:
                    j += 1
            if j >= n:
                return tokens, "unterminated quoted string"
            tokens.append("<quoted>")
            i = j + 1
        elif c.isalpha() or c == "_":
            j = i
            while j < n and (text[j].isalnum() or text[j] in "_$"):
                j += 1
            tokens.append(text[i:j].upper())
            i = j
        else:
            tokens.append(c)  # quotes, digits, operators: never part of a COMMIT
            i += 1
    return tokens, None


def classify_sql(raw):
    """bytes -> (kind, detail). kind: commit | commit_chain | commit_release | not_commit | implicit_commit |
    unsupported | ambiguous."""
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError:
        return "ambiguous", "statement text is not UTF-8"
    tokens, problem = _tokens(text)
    if problem:
        return "ambiguous", problem
    body = tokens[:-1] if tokens and tokens[-1] == ";" else tokens
    if ";" in body:
        return "ambiguous", "several statements"
    if not body:
        return "not_commit", "empty statement"
    first = body[0]
    if first == "XA" and "COMMIT" in body:
        return "unsupported", "XA COMMIT is not tracked"
    if first in ("EXECUTE", "PREPARE", "DEALLOCATE"):
        return "unsupported", "SQL-level prepared statements are not tracked"
    if first != "COMMIT":
        if first in IMPLICIT_COMMIT_WORDS:
            return "implicit_commit", f"{first} may commit implicitly; never faulted"
        return "not_commit", first
    rest = body[1:]
    kind, i = "commit", 0
    if i < len(rest) and rest[i] == "WORK":
        i += 1
    if i < len(rest) and rest[i] == "AND":
        if rest[i + 1:i + 2] == ["CHAIN"]:
            kind, i = "commit_chain", i + 2
        elif rest[i + 1:i + 3] == ["NO", "CHAIN"]:
            i += 3
        else:
            return "ambiguous", "malformed AND [NO] CHAIN"
    if i < len(rest) and rest[i] == "RELEASE":
        if kind == "commit_chain":
            return "ambiguous", "CHAIN with RELEASE"
        kind, i = "commit_release", i + 1
    elif rest[i:i + 2] == ["NO", "RELEASE"]:
        i += 2
    if i != len(rest):
        return "ambiguous", f"unexpected words after COMMIT: {rest[i:]}"
    return kind, "COMMIT"


# ---- binary helpers --------------------------------------------------------------------------------------------
class Malformed(Exception):
    pass


def lenenc(buf, i):
    if i >= len(buf):
        raise Malformed("length-encoded integer past end")
    b = buf[i]
    if b < 0xFB:
        return b, i + 1
    width = {0xFC: 2, 0xFD: 3, 0xFE: 8}.get(b)
    if width is None or i + 1 + width > len(buf):
        raise Malformed("bad length-encoded integer")
    return int.from_bytes(buf[i + 1:i + 1 + width], "little"), i + 1 + width


FIXED = {1: 1, 2: 2, 13: 2, 3: 4, 9: 4, 4: 4, 8: 8, 5: 8, 6: 0}
LENGTH_PREFIXED_TIME = {7, 10, 11, 12}
STRINGS = {0, 15, 16, 245, 246, 247, 248, 249, 250, 251, 252, 253, 254, 255}


def query_text(payload, attributes):
    """COM_QUERY payload -> (text, attribute names). attributes: CLIENT_QUERY_ATTRIBUTES negotiated."""
    if not attributes:
        return payload[1:], []
    count, i = lenenc(payload, 1)
    sets, i = lenenc(payload, i)
    if sets != 1:
        raise Malformed(f"parameter_set_count {sets}")
    names = []
    if count:
        if count > 4096:
            raise Malformed("implausible attribute count")
        nulls = payload[i:i + (count + 7) // 8]
        i += (count + 7) // 8
        if i >= len(payload) or payload[i] != 1:
            raise Malformed("new_params_bind_flag is not 1")
        i += 1
        types = []
        for _ in range(count):
            if i + 2 > len(payload):
                raise Malformed("attribute type past end")
            types.append(payload[i])
            i += 2
            size, i = lenenc(payload, i)
            names.append(payload[i:i + size])
            i += size
        if len(nulls) != (count + 7) // 8:
            raise Malformed("null bitmap past end")
        for k, t in enumerate(types):
            if nulls[k // 8] & (1 << (k % 8)):
                continue
            if t in FIXED:
                i += FIXED[t]
            elif t in LENGTH_PREFIXED_TIME:
                if i >= len(payload):
                    raise Malformed("time value past end")
                i += 1 + payload[i]
            elif t in STRINGS:
                size, i = lenenc(payload, i)
                i += size
            else:
                raise Malformed(f"unknown attribute type {t}")
            if i > len(payload):
                raise Malformed("attribute value past end")
    return payload[i:], names


class Framer:
    """Splits a byte stream into (sequence, payload) packets."""

    def __init__(self):
        self.buf = b""

    def feed(self, data):
        self.buf += data
        out = []
        while len(self.buf) >= 4:
            size = int.from_bytes(self.buf[:3], "little")
            if len(self.buf) < 4 + size:
                break
            out.append((self.buf[3], self.buf[4:4 + size], self.buf[:4 + size]))
            self.buf = self.buf[4 + size:]
        return out


# ---- connection state ------------------------------------------------------------------------------------------
class Conn:
    def __init__(self, ident):
        self.ident, self.phase, self.caps, self.server_caps = ident, "greeting", 0, 0
        self.statements, self.pending, self.opaque, self.continuing = {}, [], None, False

    def classify_command(self, seq, payload):
        """Client packet in the command phase -> (kind, detail). Updates statement and reply bookkeeping."""
        if self.continuing:
            self.continuing = len(payload) == 0xFFFFFF
            return "ambiguous", "continuation of a split packet"
        if seq != 0:
            return "data", "not a command (sequence > 0)"
        if len(payload) == 0xFFFFFF:
            self.continuing = True
            self.pending.append(("split", None))
            return "ambiguous", "split command packet"
        if not payload:
            return "ambiguous", "empty command packet"
        cmd = payload[0]
        if cmd not in KNOWN_COMMANDS:
            self.pending.append(("unknown", None))
            return "ambiguous", f"unknown command 0x{cmd:02x}"
        if cmd not in NO_REPLY:
            self.pending.append((cmd, None))
        if cmd == COM_QUERY:
            try:
                text, names = query_text(payload, bool(self.caps & CLIENT_QUERY_ATTRIBUTES))
            except Malformed as e:
                return "ambiguous", f"malformed COM_QUERY: {e}"
            kind, detail = classify_sql(text)
            return kind, f"COM_QUERY {detail}" + (f" attributes={[n.decode('utf-8', 'replace') for n in names]}"
                                                  if names else "")
        if cmd == COM_STMT_PREPARE:
            kind, detail = classify_sql(payload[1:])
            self.pending[-1] = (cmd, (kind, detail))
            return "prepare", f"{kind}: {detail}"
        if cmd == COM_STMT_EXECUTE:
            if len(payload) < 5:
                return "ambiguous", "short COM_STMT_EXECUTE"
            sid = int.from_bytes(payload[1:5], "little")
            if sid not in self.statements:
                return "execute_unknown", f"statement {sid} is not tracked on this connection"
            kind, detail = self.statements[sid]
            return kind, f"COM_STMT_EXECUTE {sid} ({detail})"
        if cmd == COM_STMT_CLOSE:
            sid = int.from_bytes(payload[1:5], "little") if len(payload) >= 5 else None
            self.statements.pop(sid, None)
            return "lifecycle", f"close {sid}"
        if cmd == COM_STMT_RESET:
            return "lifecycle", "reset keeps the statement"
        if cmd == COM_RESET_CONNECTION:
            self.statements.clear()
            return "lifecycle", "reset connection drops statements"
        if cmd == COM_CHANGE_USER:
            self.statements.clear()
            self.pending.clear()
            self.phase = "auth"
            return "lifecycle", "change user drops statements"
        return "other", f"command 0x{cmd:02x}"

    def server_packet(self, seq, payload):
        """Bookkeeping on the server side. Returns an event or None."""
        if self.phase == "greeting":
            self.phase = "response"
            if not payload or payload[0] != 10:
                self.opaque = "not protocol 10"
                return ("opaque", self.opaque)
            end = payload.index(b"\0", 1)
            low = int.from_bytes(payload[end + 1 + 4 + 8 + 1:end + 1 + 4 + 8 + 3], "little")
            high = int.from_bytes(payload[end + 1 + 4 + 8 + 6:end + 1 + 4 + 8 + 8], "little")
            self.server_caps = low | (high << 16)
            return None
        if self.phase == "auth":
            if payload[:1] == b"\x00":
                self.phase = "command"
                return ("handshake_done", f"capabilities 0x{self.caps:08x}")
            if payload[:1] == b"\xff":
                self.phase = "closed"
            return None
        if self.phase == "command" and seq == 1 and self.pending:
            cmd, info = self.pending.pop(0)
            if cmd == COM_STMT_PREPARE and payload[:1] == b"\x00" and len(payload) >= 12:
                sid = int.from_bytes(payload[1:5], "little")
                self.statements[sid] = info
                return ("prepared", f"statement {sid}: {info[0]}")
        return None

    def client_handshake(self, payload):
        caps = int.from_bytes(payload[:4], "little") if len(payload) >= 4 else 0
        if not caps & CLIENT_PROTOCOL_41:
            self.opaque = "pre-4.1 client"
        elif caps & CLIENT_SSL and len(payload) == 32:
            self.opaque = "TLS requested"
        elif caps & (CLIENT_COMPRESS | CLIENT_ZSTD) & self.server_caps:
            self.opaque = "compression negotiated"
        self.caps = caps & self.server_caps
        self.phase = "auth"
        return ("opaque", self.opaque) if self.opaque else ("handshake", f"client capabilities 0x{caps:08x}")


class Proxy:
    def __init__(self, path, target, mode=None, kinds=COMMIT_KINDS, skip=0):
        self.path, self.target, self.mode, self.kinds = str(path), str(target), mode, set(kinds)
        self.skip, self.lock, self.events, self.fired, self.conns = skip, threading.Lock(), [], [], 0
        self.listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.listener.bind(self.path)
        self.listener.listen(8)
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def log(self, conn, kind, detail):
        with self.lock:
            self.events.append({"conn": conn.ident, "kind": kind, "detail": detail, "t": time.monotonic()})

    def serve(self):
        while True:
            try:
                client, _ = self.listener.accept()
            except OSError:
                return
            with self.lock:
                self.conns += 1
                ident = self.conns
            threading.Thread(target=self.relay, args=(client, Conn(ident)), daemon=True).start()

    def _take(self, kind):
        """True when this COMMIT is the one to fault."""
        with self.lock:
            if not self.mode or kind not in self.kinds or self.fired:
                return False
            if self.skip > 0:
                self.skip -= 1
                return False
            return True

    def relay(self, client, conn):
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.connect(self.target)
        up, down = Framer(), Framer()
        try:
            while True:
                ready, _, _ = select.select([client, server], [], [], 60)
                if not ready:
                    self.log(conn, "idle_timeout", "")
                    return
                if server in ready:
                    data = server.recv(65536)
                    if not data:
                        return
                    if not conn.opaque:
                        for seq, payload, _raw in down.feed(data):
                            ev = conn.server_packet(seq, payload)
                            if ev:
                                self.log(conn, *ev)
                    client.sendall(data)
                if client in ready:
                    data = client.recv(65536)
                    if not data:
                        return
                    if conn.opaque:
                        server.sendall(data)
                        continue
                    for seq, payload, raw in up.feed(data):
                        if conn.opaque:
                            # Became opaque earlier in this read (TLS request): pass the rest on byte for byte.
                            server.sendall(raw)
                            continue
                        if conn.phase == "response":
                            self.log(conn, *conn.client_handshake(payload))
                            server.sendall(raw)
                            continue
                        if conn.phase != "command":
                            server.sendall(raw)
                            continue
                        kind, detail = conn.classify_command(seq, payload)
                        if kind != "data":
                            self.log(conn, kind, detail)
                        if kind in COMMIT_KINDS and self._take(kind):
                            return self._fault(conn, client, server, raw, kind, detail, down)
                        if kind in COMMIT_KINDS:
                            self.log(conn, "commit_passed", detail)
                        server.sendall(raw)
                    if conn.opaque and up.buf:
                        server.sendall(up.buf)
                        up.buf = b""
        except (BrokenPipeError, ConnectionResetError, OSError) as e:
            self.log(conn, "socket_error", repr(e))
        finally:
            client.close()
            server.close()

    def _fault(self, conn, client, server, raw, kind, detail, down):
        if self.mode == "not_applied":
            with self.lock:
                self.fired.append({"conn": conn.ident, "kind": kind, "detail": detail, "server_reply": None})
            self.log(conn, "commit_dropped_before_server", detail)
            return
        server.sendall(raw)
        reply = None
        deadline = time.monotonic() + 30
        while reply is None and time.monotonic() < deadline:
            ready, _, _ = select.select([server], [], [], 1)
            if not ready:
                continue
            data = server.recv(65536)
            if not data:
                break
            for seq, payload, _raw in down.feed(data):
                if seq == 1:
                    reply = payload
                    break
        status = None if reply is None else "ok" if reply[:1] == b"\x00" else \
            f"error {int.from_bytes(reply[1:3], 'little')}" if reply[:1] == b"\xff" else "unexpected"
        with self.lock:
            self.fired.append({"conn": conn.ident, "kind": kind, "detail": detail, "server_reply": status})
        self.log(conn, "commit_reply_swallowed", f"{detail} server reply {status}")

    def outcome(self, expect_kind=None):
        """(ok, reason): exactly one fault fired (of expect_kind, if given), with a server OK in applied mode, and no
        ambiguous, opaque or unsupported traffic was seen."""
        with self.lock:
            fired, events = list(self.fired), list(self.events)
        bad = [e for e in events if e["kind"] in ("ambiguous", "opaque", "unsupported", "socket_error")]
        if bad:
            return False, f"uncertain traffic: {[(e['kind'], e['detail']) for e in bad]}"
        if len(fired) != 1:
            return False, f"{len(fired)} faults fired"
        if expect_kind and fired[0]["kind"] != expect_kind:
            return False, f"fired on {fired[0]['kind']}, expected {expect_kind}"
        if self.mode == "applied" and fired[0]["server_reply"] != "ok":
            return False, f"server reply to the faulted COMMIT was {fired[0]['server_reply']}"
        return True, fired[0]["detail"]

    def close(self):
        self.listener.close()


def legacy_matcher(payload):
    """The pre-hardening rule from run_grant_txn_db_acceptance.Proxy, kept only to document what it missed."""
    return payload[:1] == b"\x03" and len(payload) <= 9 and payload.lower().endswith(b"commit")
