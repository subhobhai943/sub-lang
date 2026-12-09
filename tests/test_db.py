#!/usr/bin/env python3
"""
End-to-end test suite for SUB Language database support:
  - SQLite3 (dynamic libsqlite3 loader): CRUD, types, parameterized SQL
    injection defense, transactions, file persistence, foreign keys, stdlib.
  - PostgreSQL Wire Protocol v3.0 (pure-C client):
      * URI & libpq key=value connection strings
      * Cleartext, MD5, and RFC 5802 SCRAM-SHA-256 authentication
      * SCRAM server-signature verification (rejects forged server signature)
      * SSLRequest -> TLS 1.2/1.3 upgrade (verify-full, require, prefer)
      * Extended Query Protocol (Parse/Bind/Describe/Execute/Sync)
      * Typed OID decoding (INT4/INT8, FLOAT8, BOOL, TEXT, NULL)
      * CommandComplete rows_affected, ErrorResponse recovery, transactions
  - Runs all suites under BOTH interpreter (subi) and compiled binaries (subc).
"""

import base64
import hashlib
import hmac
import os
import secrets
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SUBI = os.path.join(ROOT, "subi")
SUBC = os.path.join(ROOT, "subc")

PASS = 0
FAIL = 0


def check(cond, name, detail=""):
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"  PASS: {name}")
    else:
        FAIL += 1
        print(f"  FAIL: {name}" + (f" -- {detail}" if detail else ""))


def run_subi(code, workdir):
    path = os.path.join(workdir, "prog.sb")
    with open(path, "w", encoding="utf-8") as f:
        f.write(code)
    p = subprocess.run([SUBI, path], capture_output=True, text=True, timeout=20, cwd=ROOT)
    return p.returncode, p.stdout, p.stderr


def run_subc(code, workdir):
    path = os.path.join(workdir, "prog.sb")
    out_bin = os.path.join(workdir, "prog_bin")
    with open(path, "w", encoding="utf-8") as f:
        f.write(code)
    comp = subprocess.run([SUBC, path, "-o", out_bin], capture_output=True, text=True, timeout=30, cwd=ROOT)
    if comp.returncode != 0:
        return comp.returncode, comp.stdout, "COMPILE FAILED:\n" + comp.stderr
    p = subprocess.run([out_bin], capture_output=True, text=True, timeout=20, cwd=ROOT)
    return p.returncode, p.stdout, p.stderr


# =============================================================================
# Spec-Compliant Local PostgreSQL Wire Protocol v3.0 Test Server
# =============================================================================

def pg_msg(tag_byte, payload):
    return tag_byte + struct.pack("!I", len(payload) + 4) + payload


def pg_error(code, message):
    body = b"SERROR\x00C" + code.encode() + b"\x00M" + message.encode() + b"\x00\x00"
    return pg_msg(b"E", body)


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("client disconnected")
        buf.extend(chunk)
    return bytes(buf)


class MockPostgresServer:
    """Implements PostgreSQL Wire Protocol v3.0 with SSLRequest, Cleartext,
    MD5, SCRAM-SHA-256, Simple Query, and Extended Query Protocol."""

    def __init__(self, auth_mode="scram", password="secret", user="alice",
                 ssl_mode="off", ssl_ctx=None, corrupt_scram_sig=False):
        self.auth_mode = auth_mode          # "trust", "cleartext", "md5", "scram"
        self.password = password
        self.user = user
        self.ssl_mode = ssl_mode            # "off" (reply N), "on" (reply S + wrap TLS)
        self.ssl_ctx = ssl_ctx
        self.corrupt_scram_sig = corrupt_scram_sig
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        self.sock.listen(8)
        self.sock.settimeout(0.5)
        self._stop = threading.Event()
        self.recorded_binds = []
        self.tls_upgraded_count = 0
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def stop(self):
        self._stop.set()
        try:
            self.sock.close()
        except OSError:
            pass
        self.thread.join(timeout=2)

    def _serve(self):
        while not self._stop.is_set():
            try:
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle_client, args=(conn,), daemon=True).start()

    def _handle_client(self, conn):
        conn.settimeout(5.0)
        try:
            # 1. Startup / SSLRequest loop
            while True:
                hdr = recv_exact(conn, 8)
                length, code = struct.unpack("!II", hdr)
                if code == 80877103:  # SSLRequest
                    if self.ssl_mode == "on" and self.ssl_ctx is not None:
                        conn.sendall(b"S")
                        conn = self.ssl_ctx.wrap_socket(conn, server_side=True)
                        self.tls_upgraded_count += 1
                    else:
                        conn.sendall(b"N")
                    continue
                if code != 196608:  # protocol 3.0
                    conn.sendall(pg_error("0A000", "unsupported protocol"))
                    return
                startup_payload = recv_exact(conn, length - 8)
                break

            # Parse startup params
            parts = startup_payload.split(b"\x00")
            params = {}
            for i in range(0, len(parts) - 1, 2):
                if parts[i]:
                    params[parts[i].decode()] = parts[i + 1].decode()
            client_user = params.get("user", "")

            # 2. Authentication
            if self.auth_mode == "cleartext":
                conn.sendall(pg_msg(b"R", struct.pack("!I", 3)))
                mtype = recv_exact(conn, 1)
                mlen = struct.unpack("!I", recv_exact(conn, 4))[0]
                pw = recv_exact(conn, mlen - 4).rstrip(b"\x00").decode()
                if mtype != b"p" or client_user != self.user or pw != self.password:
                    conn.sendall(pg_error("28P01", "password authentication failed"))
                    return
                conn.sendall(pg_msg(b"R", struct.pack("!I", 0)))

            elif self.auth_mode == "md5":
                salt = secrets.token_bytes(4)
                conn.sendall(pg_msg(b"R", struct.pack("!I", 5) + salt))
                mtype = recv_exact(conn, 1)
                mlen = struct.unpack("!I", recv_exact(conn, 4))[0]
                pw = recv_exact(conn, mlen - 4).rstrip(b"\x00").decode()
                h1 = hashlib.md5((self.password + self.user).encode()).hexdigest()
                expected = "md5" + hashlib.md5(h1.encode() + salt).hexdigest()
                if mtype != b"p" or client_user != self.user or pw != expected:
                    conn.sendall(pg_error("28P01", "md5 authentication failed"))
                    return
                conn.sendall(pg_msg(b"R", struct.pack("!I", 0)))

            elif self.auth_mode == "scram":
                conn.sendall(pg_msg(b"R", struct.pack("!I", 10) + b"SCRAM-SHA-256\x00\x00"))
                # Read SASLInitialResponse ('p')
                mtype = recv_exact(conn, 1)
                mlen = struct.unpack("!I", recv_exact(conn, 4))[0]
                body = recv_exact(conn, mlen - 4)
                if mtype != b"p":
                    return
                nul = body.index(b"\x00")
                mech = body[:nul].decode()
                if mech != "SCRAM-SHA-256":
                    conn.sendall(pg_error("28000", "unsupported SASL mechanism"))
                    return
                cfirst_len = struct.unpack("!I", body[nul + 1:nul + 5])[0]
                cfirst = body[nul + 5:nul + 5 + cfirst_len].decode()
                # cfirst = "n,,n=,r=<cnonce>"
                cfirst_bare = cfirst[3:]
                cnonce = cfirst_bare.split("r=")[1]
                snonce = cnonce + base64.b64encode(secrets.token_bytes(12)).decode()
                salt = secrets.token_bytes(16)
                iterations = 4096
                sfirst = f"r={snonce},s={base64.b64encode(salt).decode()},i={iterations}"
                conn.sendall(pg_msg(b"R", struct.pack("!I", 11) + sfirst.encode()))

                # Read SASLResponse ('p')
                mtype = recv_exact(conn, 1)
                mlen = struct.unpack("!I", recv_exact(conn, 4))[0]
                cfinal = recv_exact(conn, mlen - 4).decode()
                attrs = dict(item.split("=", 1) for item in cfinal.split(","))
                cfinal_no_proof = f"c={attrs['c']},r={attrs['r']}"

                salted_pw = hashlib.pbkdf2_hmac("sha256", self.password.encode(), salt, iterations, 32)
                client_key = hmac.new(salted_pw, b"Client Key", hashlib.sha256).digest()
                stored_key = hashlib.sha256(client_key).digest()
                auth_msg = f"{cfirst_bare},{sfirst},{cfinal_no_proof}".encode()
                client_sig = hmac.new(stored_key, auth_msg, hashlib.sha256).digest()
                expected_proof = bytes(a ^ b for a, b in zip(client_key, client_sig))
                got_proof = base64.b64decode(attrs["p"])

                if client_user != self.user or not hmac.compare_digest(got_proof, expected_proof):
                    conn.sendall(pg_error("28P01", "SCRAM authentication failed"))
                    return

                server_key = hmac.new(salted_pw, b"Server Key", hashlib.sha256).digest()
                server_sig = hmac.new(server_key, auth_msg, hashlib.sha256).digest()
                if self.corrupt_scram_sig:
                    server_sig = bytes([server_sig[0] ^ 0xFF]) + server_sig[1:]
                sfinal = f"v={base64.b64encode(server_sig).decode()}"
                conn.sendall(pg_msg(b"R", struct.pack("!I", 12) + sfinal.encode()))
                conn.sendall(pg_msg(b"R", struct.pack("!I", 0)))
            else:
                conn.sendall(pg_msg(b"R", struct.pack("!I", 0)))

            # ParameterStatus + ReadyForQuery
            conn.sendall(pg_msg(b"S", b"server_version\x0016.2\x00"))
            conn.sendall(pg_msg(b"Z", b"I"))

            # 3. Query loop (in-memory table + tx status)
            tx_state = b"I"
            parsed_sql = ""
            bound_params = []

            def send_rows(cols, rows, tag="SELECT"):
                # cols: list of (name, oid)
                desc = bytearray(struct.pack("!H", len(cols)))
                for cname, oid in cols:
                    desc.extend(cname.encode() + b"\x00")
                    desc.extend(struct.pack("!IhIhih", 0, 0, oid, -1, -1, 0))
                conn.sendall(pg_msg(b"T", bytes(desc)))
                for row in rows:
                    dr = bytearray(struct.pack("!H", len(row)))
                    for val in row:
                        if val is None:
                            dr.extend(struct.pack("!i", -1))
                        else:
                            raw = str(val).encode()
                            dr.extend(struct.pack("!i", len(raw)) + raw)
                    conn.sendall(pg_msg(b"D", bytes(dr)))
                conn.sendall(pg_msg(b"C", f"{tag} {len(rows)}\x00".encode()))

            def exec_sql(sql, pvals):
                nonlocal tx_state
                s = sql.strip()
                su = s.upper()
                if su == "BEGIN":
                    tx_state = b"T"
                    conn.sendall(pg_msg(b"C", b"BEGIN\x00"))
                elif su == "COMMIT":
                    tx_state = b"I"
                    conn.sendall(pg_msg(b"C", b"COMMIT\x00"))
                elif su == "ROLLBACK":
                    tx_state = b"I"
                    conn.sendall(pg_msg(b"C", b"ROLLBACK\x00"))
                elif su.startswith("SELECT 1"):
                    send_rows([("ok", 23)], [[1]])
                elif su.startswith("SELECT TYPED_ECHO"):
                    # Echo bound parameters back with PostgreSQL native OIDs!
                    # $1=name(TEXT 25), $2=age(INT4 23), $3=score(FLOAT8 701), $4=active(BOOL 16), $5=bio(TEXT 25/NULL)
                    self.recorded_binds.append((sql, list(pvals)))
                    b_val = "t" if pvals[3] in ("true", "t", "1") else "f"
                    send_rows(
                        [("name", 25), ("age", 23), ("score", 701), ("active", 16), ("bio", 25)],
                        [[pvals[0], pvals[1], pvals[2], b_val, pvals[4]]]
                    )
                elif su.startswith("UPDATE"):
                    self.recorded_binds.append((sql, list(pvals)))
                    conn.sendall(pg_msg(b"C", b"UPDATE 3\x00"))
                elif su.startswith("INSERT"):
                    self.recorded_binds.append((sql, list(pvals)))
                    conn.sendall(pg_msg(b"C", b"INSERT 0 1\x00"))
                elif su.startswith("BAD_SQL"):
                    conn.sendall(pg_error("42601", "syntax error at BAD_SQL"))
                else:
                    conn.sendall(pg_msg(b"C", b"OK 0\x00"))

            while True:
                mtype = recv_exact(conn, 1)
                mlen = struct.unpack("!I", recv_exact(conn, 4))[0]
                body = recv_exact(conn, mlen - 4)
                if mtype == b"X":
                    break
                elif mtype == b"Q":
                    sql = body.rstrip(b"\x00").decode()
                    exec_sql(sql, [])
                    conn.sendall(pg_msg(b"Z", tx_state))
                elif mtype == b"P":
                    # Parse: stmt_name\0 query\0 nparams(u16) ...
                    nul1 = body.index(b"\x00")
                    nul2 = body.index(b"\x00", nul1 + 1)
                    parsed_sql = body[nul1 + 1:nul2].decode()
                    conn.sendall(pg_msg(b"1", b""))
                elif mtype == b"B":
                    # Bind: portal\0 stmt\0 nfmt(u16) fmts... nvals(u16) vals... nresfmt(u16)
                    pos = body.index(b"\x00") + 1
                    pos = body.index(b"\x00", pos) + 1
                    nfmt = struct.unpack("!H", body[pos:pos + 2])[0]
                    pos += 2 + 2 * nfmt
                    nvals = struct.unpack("!H", body[pos:pos + 2])[0]
                    pos += 2
                    bound_params = []
                    for _ in range(nvals):
                        vlen = struct.unpack("!i", body[pos:pos + 4])[0]
                        pos += 4
                        if vlen < 0:
                            bound_params.append(None)
                        else:
                            bound_params.append(body[pos:pos + vlen].decode())
                            pos += vlen
                    conn.sendall(pg_msg(b"2", b""))
                elif mtype == b"D":
                    # Describe: no-op (RowDescription sent in Execute)
                    pass
                elif mtype == b"E":
                    exec_sql(parsed_sql, bound_params)
                elif mtype == b"S":
                    conn.sendall(pg_msg(b"Z", tx_state))
        except (EOFError, OSError, ssl.SSLError):
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass


def gen_self_signed_cert(workdir):
    cert = os.path.join(workdir, "pg_cert.pem")
    key = os.path.join(workdir, "pg_key.pem")
    subprocess.run([
        "openssl", "req", "-x509", "-newkey", "rsa:2048",
        "-keyout", key, "-out", cert, "-days", "1", "-nodes",
        "-subj", "/CN=127.0.0.1",
        "-addext", "subjectAltName=IP:127.0.0.1,DNS:localhost"
    ], check=True, capture_output=True)
    return cert, key


# =============================================================================
# Test Suites
# =============================================================================

def test_sqlite_suite(runner_name, runner_fn, workdir):
    print(f"\n[SQLite3 Suite - {runner_name}]")
    db_file = os.path.join(workdir, f"persist_{runner_name}.db")
    code = f'''
import "sqlite"

println("AVAIL=" + str(sqlite_available()))
println("VER_OK=" + str(len(sqlite_version()) > 0))

let db = sqlite_memory()
println("DRV=" + db_driver(db))

let ddl = sqlite_exec(db, "CREATE TABLE users (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, score REAL, active INTEGER, bio TEXT); CREATE TABLE posts (id INTEGER PRIMARY KEY, user_id INTEGER NOT NULL REFERENCES users(id), title TEXT);")
println("DDL_OK=" + str(ddl["ok"]))

let r1 = sqlite_exec_params(db, "INSERT INTO users (name, score, active, bio) VALUES (?, ?, ?, ?);", ["Alice", 98.5, true, "Founder"])
let r2 = sqlite_exec_params(db, "INSERT INTO users (name, score, active, bio) VALUES (?, ?, ?, ?);", ["Bob", 77.25, false, null])
println("INS1=" + str(r1["ok"]) + ":" + str(r1["rows_affected"]) + ":" + str(r1["last_insert_id"]))
println("INS2=" + str(r2["ok"]) + ":" + str(r2["last_insert_id"]))

# SQL injection attempt as bound parameter must be treated strictly as literal data
let sqli = "' OR 1=1; DROP TABLE users; --"
let r3 = sqlite_exec_params(db, "INSERT INTO users (name, score, active, bio) VALUES (?, ?, ?, ?);", [sqli, 10.0, true, "literal"])
let q_sqli = sqlite_query_params(db, "SELECT name, bio FROM users WHERE name = ?;", [sqli])
println("SQLI_SAFE=" + str(len(q_sqli)) + ":" + str(q_sqli[0]["bio"]))

# Foreign key enforcement check (must fail for non-existent user_id 999)
let fk = sqlite_exec_params(db, "INSERT INTO posts (user_id, title) VALUES (?, ?);", [999, "orphan"])
println("FK_BLOCKED=" + str(!fk["ok"]) + ":" + str(len(fk["error"]) > 0))

# Transactions: commit & rollback
sqlite_begin(db)
sqlite_exec_params(db, "UPDATE users SET score = ? WHERE name = ?;", [100.0, "Alice"])
sqlite_commit(db)

sqlite_begin(db)
sqlite_exec_params(db, "DELETE FROM users WHERE name = ?;", ["Bob"])
sqlite_rollback(db)

let rows = sqlite_query(db, "SELECT id, name, score, active, bio FROM users ORDER BY id;")
println("ROW_COUNT=" + str(len(rows)))
println("ROW0=" + str(rows[0]["name"]) + ":" + str(rows[0]["score"]) + ":" + str(rows[0]["active"]) + ":" + str(rows[0]["bio"]))
println("ROW1_BIO_NULL=" + str(rows[1]["bio"] == null))

# Stdlib helpers: db_query_one_params, db_scalar_int, sqlite_tables
let one = sqlite_query_one(db, "SELECT name, score FROM users WHERE id = ?;", [1])
println("ONE=" + str(one["name"]) + ":" + str(one["score"]))
println("CNT=" + str(db_scalar_int(db, "SELECT COUNT(*) AS c FROM users;", "c")))
let tbls = sqlite_tables(db)
println("TABLES=" + str(len(tbls)))

# Error handling + recovery
let bad = sqlite_query(db, "SELECT * FROM nonexistent_table;")
println("ERR_NULL=" + str(bad == null) + ":" + str(len(db_last_error()) > 0))
let still_ok = db_scalar_int(db, "SELECT 42 AS n;", "n")
println("RECOVERED=" + str(still_ok))
println("CLOSED=" + str(sqlite_close(db)))

# File persistence + sqlite:// URI + WAL mode
let fdb = db_open("sqlite://{db_file}")
sqlite_enable_wal(fdb)
db_exec(fdb, "CREATE TABLE kv (k TEXT PRIMARY KEY, v TEXT);")
db_exec(fdb, "INSERT INTO kv (k, v) VALUES (?, ?);", ["lang", "SUB"])
db_close(fdb)

let fdb2 = db_open("{db_file}")
let kv = db_query_one_params(fdb2, "SELECT v FROM kv WHERE k = ?;", ["lang"])
println("PERSIST=" + str(kv["v"]))
db_close(fdb2)
'''
    rc, out, err = runner_fn(code, workdir)
    check(rc == 0, f"{runner_name}: SQLite script exits 0", err)
    lines = dict(line.split("=", 1) for line in out.strip().splitlines() if "=" in line)
    check(lines.get("AVAIL") == "true" and lines.get("VER_OK") == "true", f"{runner_name}: SQLite available + version", out)
    check(lines.get("DRV") == "sqlite", f"{runner_name}: db_driver == sqlite", out)
    check(lines.get("DDL_OK") == "true", f"{runner_name}: multi-statement DDL", out)
    check(lines.get("INS1") == "true:1:1" and lines.get("INS2") == "true:2", f"{runner_name}: rows_affected + last_insert_id", out)
    check(lines.get("SQLI_SAFE") == "1:literal", f"{runner_name}: parameterized SQL injection defense", out)
    check(lines.get("FK_BLOCKED") == "true:true", f"{runner_name}: foreign keys enabled by default", out)
    check(lines.get("ROW_COUNT") == "3", f"{runner_name}: rollback preserved deleted row", out)
    check(lines.get("ROW0") == "Alice:100:1:Founder", f"{runner_name}: committed update + typed fields", out)
    check(lines.get("ROW1_BIO_NULL") == "true", f"{runner_name}: SQL NULL decoded as null", out)
    check(lines.get("ONE") == "Alice:100" and lines.get("CNT") == "3" and lines.get("TABLES") == "2", f"{runner_name}: stdlib helpers", out)
    check(lines.get("ERR_NULL") == "true:true" and lines.get("RECOVERED") == "42", f"{runner_name}: error reporting + recovery", out)
    check(lines.get("CLOSED") == "true", f"{runner_name}: db_close", out)
    check(lines.get("PERSIST") == "SUB", f"{runner_name}: file persistence + WAL + sqlite:// URI", out)


def test_postgres_suite(runner_name, runner_fn, workdir, cert_path, key_path):
    print(f"\n[PostgreSQL Wire v3.0 Suite - {runner_name}]")

    # 1. SCRAM-SHA-256 + TLS (verify-full with custom CA) + Extended Query + Types + Errors + Tx
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(certfile=cert_path, keyfile=key_path)
    srv_scram = MockPostgresServer(auth_mode="scram", password="s3cr3t@pass", user="alice",
                                   ssl_mode="on", ssl_ctx=ctx)
    # 2. MD5 + plaintext (prefer falls back to N)
    srv_md5 = MockPostgresServer(auth_mode="md5", password="md5password", user="bob", ssl_mode="off")
    # 3. Cleartext + require SSL against no-SSL server (must fail!) + disable succeeds
    srv_clear = MockPostgresServer(auth_mode="cleartext", password="clearpass", user="carol", ssl_mode="off")
    # 4. SCRAM with forged server signature (must be REJECTED by client!)
    srv_forged = MockPostgresServer(auth_mode="scram", password="secret", user="alice",
                                    ssl_mode="off", corrupt_scram_sig=True)

    try:
        code = f'''
import "postgres"

# A. SCRAM-SHA-256 + TLS verify-full + percent-encoded '@' in password
let pg = db_open("postgres://alice:s3cr3t%40pass@127.0.0.1:{srv_scram.port}/appdb?sslmode=verify-full&sslrootcert={cert_path}")
println("SCRAM_TLS_OPEN=" + str(pg >= 1) + ":" + db_driver(pg))
println("PING=" + str(pg_ping(pg)))

# Parameterized Extended Query Protocol ($1..$5) with SQLi string, int, float, bool, null
let rows = pg_query_params(pg, "SELECT TYPED_ECHO($1, $2, $3, $4, $5)", ["O'Reilly; DROP TABLE users;--", 42, 3.5, true, null])
println("EXT_LEN=" + str(len(rows)))
let r = rows[0]
println("EXT_NAME=" + str(r["name"]))
println("EXT_AGE=" + str(r["age"] + 8))
println("EXT_SCORE=" + str(r["score"]))
println("EXT_ACTIVE=" + str(r["active"]))
println("EXT_BIO_NULL=" + str(r["bio"] == null))

# CommandComplete rows_affected
let upd = pg_exec_params(pg, "UPDATE users SET active = $1 WHERE id = $2", [false, 7])
println("UPD=" + str(upd["ok"]) + ":" + str(upd["rows_affected"]))

# Transactions
println("TX=" + str(pg_begin(pg)) + ":" + str(pg_commit(pg)) + ":" + str(pg_begin(pg)) + ":" + str(pg_rollback(pg)))

# Server ErrorResponse + connection stays synced for next query
let bad = pg_exec(pg, "BAD_SQL")
println("PG_ERR=" + str(!bad["ok"]) + ":" + str(contains(bad["error"], "42601")))
println("PG_RECOVER=" + str(pg_ping(pg)))
pg_close(pg)

# B. Bad password fails cleanly without leaking password
let badpw = pg_connect("postgres://alice:wrong_secret_xyz@127.0.0.1:{srv_scram.port}/appdb?sslmode=verify-full&sslrootcert={cert_path}")
println("BADPW=" + str(badpw < 0) + ":" + str(contains(db_last_error(), "28P01")) + ":" + str(!contains(db_last_error(), "wrong_secret_xyz")))

# C. MD5 auth + libpq key=value conninfo + sslmode=prefer fallback
let pg_md5 = pg_connect("host=127.0.0.1 port={srv_md5.port} user=bob password=md5password dbname=mydb sslmode=prefer")
println("MD5_OK=" + str(pg_md5 >= 1 && pg_ping(pg_md5)))
pg_close(pg_md5)

# D. sslmode=require against non-SSL server MUST fail (no silent downgrade!)
let no_ssl = pg_connect("postgres://carol:clearpass@127.0.0.1:{srv_clear.port}/db?sslmode=require")
println("SSL_REQ_FAIL=" + str(no_ssl < 0))

# E. Cleartext auth with explicit sslmode=disable
let pg_clr = pg_connect("postgres://carol:clearpass@127.0.0.1:{srv_clear.port}/db?sslmode=disable")
println("CLEAR_OK=" + str(pg_clr >= 1 && pg_ping(pg_clr)))
pg_close(pg_clr)

# F. Forged SCRAM-SHA-256 server signature MUST be rejected
let forged = pg_connect("postgres://alice:secret@127.0.0.1:{srv_forged.port}/db?sslmode=disable")
println("FORGED_REJ=" + str(forged < 0))
'''
        rc, out, err = runner_fn(code, workdir)
        check(rc == 0, f"{runner_name}: PostgreSQL script exits 0", err)
        lines = dict(line.split("=", 1) for line in out.strip().splitlines() if "=" in line)
        check(lines.get("SCRAM_TLS_OPEN") == "true:postgres" and srv_scram.tls_upgraded_count >= 1,
              f"{runner_name}: SCRAM-SHA-256 + TLS SSLRequest verify-full", out)
        check(lines.get("PING") == "true", f"{runner_name}: pg_ping", out)
        check(lines.get("EXT_LEN") == "1" and lines.get("EXT_NAME") == "O'Reilly; DROP TABLE users;--",
              f"{runner_name}: Extended Query Protocol parameterized SQLi string", out)
        check(lines.get("EXT_AGE") == "50" and lines.get("EXT_SCORE") == "3.5" and
              lines.get("EXT_ACTIVE") == "true" and lines.get("EXT_BIO_NULL") == "true",
              f"{runner_name}: PostgreSQL OID typed decoding (INT/FLOAT/BOOL/NULL)", out)
        check(lines.get("UPD") == "true:3", f"{runner_name}: CommandComplete rows_affected", out)
        check(lines.get("TX") == "true:true:true:true", f"{runner_name}: PG transactions begin/commit/rollback", out)
        check(lines.get("PG_ERR") == "true:true" and lines.get("PG_RECOVER") == "true",
              f"{runner_name}: PG ErrorResponse + protocol resync recovery", out)
        check(lines.get("BADPW") == "true:true:true", f"{runner_name}: bad password rejected without credential leak", out)
        check(lines.get("MD5_OK") == "true", f"{runner_name}: MD5 auth + libpq key=value + sslmode=prefer", out)
        check(lines.get("SSL_REQ_FAIL") == "true", f"{runner_name}: sslmode=require blocks plaintext downgrade", out)
        check(lines.get("CLEAR_OK") == "true", f"{runner_name}: CleartextPassword auth + sslmode=disable", out)
        check(lines.get("FORGED_REJ") == "true", f"{runner_name}: forged SCRAM server signature rejected", out)
        check(len(srv_scram.recorded_binds) >= 2 and srv_scram.recorded_binds[0][1] == [
              "O'Reilly; DROP TABLE users;--", "42", "3.5", "true", None],
              f"{runner_name}: server verified raw Extended Query Bind parameters", str(srv_scram.recorded_binds))
    finally:
        srv_scram.stop()
        srv_md5.stop()
        srv_clear.stop()
        srv_forged.stop()


def test_native_flag(workdir):
    print("\n[Native Compiler Fallback & --native Guard]")
    p_sb = os.path.join(workdir, "native_guard.sb")
    with open(p_sb, "w", encoding="utf-8") as f:
        f.write('let db = sqlite_open(":memory:")\nprintln(db >= 1)\ndb_close(db)\n')
    res = subprocess.run([SUBC, p_sb, "--native", "-o", os.path.join(workdir, "ng_bin")],
                         capture_output=True, text=True, timeout=20, cwd=ROOT)
    check(res.returncode != 0 and "C backend" in (res.stderr + res.stdout),
          "subc --native declines DB builtins with clear C-backend message", res.stderr + res.stdout)


def main():
    workdir = tempfile.mkdtemp(prefix="sub_db_test_")
    try:
        cert_path, key_path = gen_self_signed_cert(workdir)
        test_sqlite_suite("subi", run_subi, workdir)
        test_sqlite_suite("subc", run_subc, workdir)
        test_postgres_suite("subi", run_subi, workdir, cert_path, key_path)
        test_postgres_suite("subc", run_subc, workdir, cert_path, key_path)
        test_native_flag(workdir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)

    print(f"\nDatabase test results: {PASS} passed, {FAIL} failed")
    return 0 if FAIL == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
