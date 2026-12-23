#!/usr/bin/env python3
"""A TLS connection that breaks must not end DuckDB, nor hold it up.

OpenSSL writes without MSG_NOSIGNAL, so a write into a closed connection raises
SIGPIPE, which the DuckDB CLI does not ignore. Each case runs a stock CLI with
the loadable extension and breaks one connection; the CLI has to survive and
answer the next statement. A server that falls silent must not outlast Ctrl-C.
On the way, every request is looked at: a signed URL has to arrive byte for
byte and without the token.

This is a transport test, not a stand-in for Graph: the few canned replies only
carry a request far enough to reach the connection that is broken. Graph
behaviour is still proven against a real tenant alone.

The extension sends credentials to Microsoft's hosts only, and that check stays.
Instead the run gets its own user, mount and network namespace (`unshare`), in
which those names resolve to 127.0.0.1, a throw-away CA is trusted and there is
no network but loopback. Linux only; needs `unshare`, `ip`, `mount`, `openssl`.

Usage:
    python3 scripts/test_broken_tls.py <extension_path> <duckdb_cli>
    (in CI: sudo python3 scripts/test_broken_tls.py ...)
"""

import json
import os
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

LOGIN = "login.microsoftonline.com"
GRAPH = "graph.microsoft.com"
STORAGE = "contoso.sharepoint.com"
IDENTITY = "localhost"  # IDENTITY_ENDPOINT, the managed identity of App Service
INSIDE = "BROKEN_TLS_TEST_NAMESPACE"
# parameters neither sorted nor encoded the way an HTTP library would do it
SIGNED = "/download?tempauth=v1.aa%2Fbb%3D%3D&z='1'&a=x%20y&c="


def reset(conn):
    """Close with a TCP RST, without a TLS goodbye."""
    conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    conn.close()


def read_request(conn):
    """Method, path, header lines and body, or None when the client has gone."""
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = conn.recv(65536)
        if not chunk:
            return None
        data += chunk
    head, _, body = data.partition(b"\r\n\r\n")
    lines = head.split(b"\r\n")
    length = 0
    for line in lines:
        if line.lower().startswith(b"content-length:"):
            length = int(line.split(b":")[1])
    while len(body) < length:
        chunk = conn.recv(65536)
        if not chunk:
            return None
        body += chunk
    method, path = lines[0].decode().split(" ")[:2]
    return method, path, [line.decode() for line in lines[1:]], body


def reply(conn, status, body=b"", headers=()):
    head = [f"HTTP/1.1 {status}", f"Content-Length: {len(body)}", "Content-Type: application/json", *headers]
    conn.sendall("\r\n".join(head).encode() + b"\r\n\r\n" + body)


class Server:
    """Answers for all four hosts on port 443 and breaks the ones `faulty` names."""

    def __init__(self, cert, key, faulty, fault, content, form):
        self.form = form  # what a token request has to say
        self.faulty, self.fault, self.content = faulty, fault, content
        self.connections = 0
        self.wrong = []  # requests that are not as they have to be
        self.asked = threading.Event()  # the silent host has a request
        self.read = threading.Event()  # the file's bytes went out
        self.kept = []  # connections to Graph that the client keeps
        self.stop = threading.Event()
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.context.load_cert_chain(cert, key)
        self.context.sni_callback = self.hello
        self.listener = socket.create_server(("127.0.0.1", 443))
        threading.Thread(target=self.accept, daemon=True).start()

    def hello(self, conn, name, _):
        conn.asked_for = name

    def accept(self):
        while True:
            try:
                raw, _ = self.listener.accept()
            except OSError:
                return
            self.connections += 1
            threading.Thread(target=self.serve, args=(raw,), daemon=True).start()

    def serve(self, raw):
        try:
            conn = self.context.wrap_socket(raw, server_side=True)
            host = getattr(conn, "asked_for", None) or IDENTITY
            broken = host == self.faulty
            if broken and self.fault == "reset-after-handshake":
                reset(conn)
                return
            while True:
                request = read_request(conn)
                if request is None:
                    return
                method, path, headers, body = request
                self.look(host, path, headers, body)
                if broken and self.fault == "reset-while-awaited":
                    time.sleep(0.3)
                    reset(conn)
                    return
                if broken and self.fault in ("silent", "interrupt"):  # never answer, never say goodbye
                    self.asked.set()
                    self.stop.wait()
                    return
                if host == GRAPH and conn not in self.kept:
                    self.kept.append(conn)
                self.answer(conn, host, method, path, headers, body)
        except OSError:
            pass

    def look(self, host, path, headers, body):
        login = any(h.lower().startswith("authorization:") for h in headers)
        if login != (host == GRAPH):
            self.wrong.append(f"{'a' if login else 'no'} token in a request to {host}")
        if host == STORAGE and path.split("&item=")[0] != SIGNED:
            self.wrong.append(f"the signed URL arrived as {path}")
        if host == LOGIN and sorted(urllib.parse.parse_qsl(body.decode())) != sorted(self.form.items()):
            self.wrong.append(f"the token request arrived as {body.decode()}")

    def answer(self, conn, host, method, path, headers, body):
        if host in (LOGIN, IDENTITY):
            reply(conn, "200 OK", json.dumps({"access_token": "invented-token", "expires_in": 3600,
                                              "expires_on": str(int(time.time()) + 3600)}).encode())
        elif host == GRAPH and "/content" in path:
            reply(conn, "302 Found", headers=[f"Location: https://{STORAGE}{SIGNED}"])
        elif host == GRAPH and path.endswith("/createUploadSession"):
            reply(conn, "200 OK", json.dumps({"uploadUrl": f"https://{STORAGE}{SIGNED}"}).encode())
        elif host == GRAPH:
            reply(conn, "200 OK", json.dumps({"id": "item1", "name": "a.txt", "size": len(self.content), "file": {},
                                              "cTag": "c1", "eTag": "e1",
                                              "lastModifiedDateTime": "2026-01-01T00:00:00Z"}).encode())
        else:
            reply(conn, "200 OK", self.content)
            self.read.set()

    def drop_kept(self):
        """The server ends the idle connections: first its half, then a reset."""
        for conn in self.kept:
            try:
                socket.socket.shutdown(conn, socket.SHUT_WR)
                time.sleep(0.1)
                socket.socket.shutdown(conn, socket.SHUT_RD)  # ends the recv() in serve(); close() alone would not
                time.sleep(0.1)
                reset(conn)
            except OSError:
                pass
        time.sleep(0.2)

    def close(self):
        self.stop.set()
        self.listener.shutdown(socket.SHUT_RDWR)  # wakes accept(), or port 443 stays taken
        self.listener.close()


class Drive(Server):
    """Keeps what is written, so that a request can be lost, refused or repeated in the middle of a statement."""

    def __init__(self, cert, key, name):
        super().__init__(cert, key, None, "none", CONTENT, FORM)
        self.name = name
        self.lock = threading.Lock()
        self.files, self.folders = {}, set()  # id -> path
        if name == "failed-copy-keeps-old-file":
            self.files["old"] = "out/old.csv"
        self.puts = self.sites = self.tokens = self.alerts = self.stored = self.pages = self.downloads = 0
        self.committed = False
        self.commits = self.aborts = 0
        self.old_token, self.refused = False, 0  # invented-1 is not taken any more, and how often it came all the same
        self.unavailable, self.gap = 0, 99  # when a file last answered 503, and how long after that another one was asked for
        self.tokens_used = []
        self.database = b""  # what db.duckdb holds

    def hello(self, conn, name, context):
        super().hello(conn, name, context)
        due = (self.name == "read-one-failed-handshake" and name == GRAPH or
               self.name == "upload-one-failed-handshake" and name == STORAGE and self.stored)
        if due and not self.alerts:
            self.alerts += 1
            return ssl.ALERT_DESCRIPTION_INTERNAL_ERROR
        return None

    def answer(self, conn, host, method, path, headers, body):
        if host == LOGIN:
            self.tokens += 1
            token = {"access_token": f"invented-{self.tokens}", "expires_in": 3600}
            return reply(conn, "200 OK", json.dumps(token).encode())
        with self.lock:
            answer = (self.storage if host == STORAGE else self.graph)(method, path, headers, body)
        if host == STORAGE and self.name == "read-after-one-429":
            time.sleep(0.25)
        if answer == "reset":
            return reset(conn)
        if answer[1:] == ("slow",):
            self.asked.set()
            time.sleep(1.2)
            answer = answer[0]
        status, content, *more = answer
        return reply(conn, status, content if isinstance(content, bytes) else json.dumps(content).encode(), more)

    def storage(self, method, path, headers, body):
        if method == "DELETE":
            self.aborts += 1
            return "204 No Content", b""
        if method == "PUT":
            if self.name == "upload-then-pause-then-ctrl-c":
                self.asked.set()
                return "429 Too Many Requests", {}, "Retry-After: 60"
            self.stored += len(body)
            more = ["Connection: close"] if self.name == "upload-one-failed-handshake" else []
            return "202 Accepted", {"nextExpectedRanges": [f"{self.stored}-"]}, *more
        if method == "POST":
            self.commits += 1
            if self.committed:
                return "404 Not Found", {"error": {"code": "itemNotFound", "message": "no such session"}}
            self.committed = True
            return "reset"  # it has acted, and its answer is lost
        if path.endswith("&item=db.duckdb"):
            first, last = [h for h in headers if h.lower().startswith("range:")][0].split("=")[1].split("-")
            return ("206 Partial Content", self.database[int(first):int(last) + 1],
                    f"Content-Range: bytes {first}-{last}/{len(self.database)}")
        self.downloads += 1
        if self.name == "read-after-one-429":
            if self.downloads == 1:
                return "429 Too Many Requests", {}, "Retry-After: 1"
            return "206 Partial Content", b"1\n2\n", "Content-Range: bytes 0-3/4"
        return "200 OK", {"nextExpectedRanges": [f"{self.stored}-"]}

    def graph(self, method, path, headers, body):
        token = [h.split(" ")[-1] for h in headers if h.lower().startswith("authorization:")][0]
        self.tokens_used.append(token)
        if self.name == "one-new-token" and token == "invented-1" and len(self.tokens_used) > 1:
            return "401 Unauthorized", {"error": {"code": "InvalidAuthenticationToken"}}
        if self.old_token and token == "invented-1":
            self.refused += 1
            return "401 Unauthorized", {"error": {"code": "InvalidAuthenticationToken"}}
        if self.name == "new-permission" and token == "invented-1":
            return "403 Forbidden", {"error": {"code": "accessDenied"}}
        if self.name == "bare-503-of-one-file":
            if "down.txt" in path:
                self.unavailable = time.time()
                return "503 Service Unavailable", b"<html>"
            if self.unavailable:
                self.gap = min(self.gap, time.time() - self.unavailable)
        if self.name == "answer-over-64-mib":
            return "200 OK", b'{"value":[],"filler":"' + b"x" * (70 << 20) + b'"}'
        if "/onenote/" in path:
            if method == "POST":
                self.pages += 1
                if self.old_token:
                    return "201 Created", {"id": "page", "title": "Minutes"}
                return "reset" if self.name.endswith("lost-reply") else ("503 Service Unavailable", b"<html>")
            self.old_token = self.name == "page-with-a-revoked-token"
            name = "Q4" if "/sections" in path else "Projects"
            return "200 OK", {"value": [{"id": "1-abc", "displayName": name}]}
        if path.endswith("/createUploadSession"):
            return "200 OK", {"uploadUrl": f"https://{STORAGE}{SIGNED}"}
        if "/content" in path and method == "PUT":
            self.puts += 1
            self.old_token = self.name == "token-ends-between-writes" and self.puts >= 10
            if self.name == "copy-then-pause-then-ctrl-c" and self.puts == 4:
                self.asked.set()
                return "429 Too Many Requests", {}, "Retry-After: 60"
            key = f"item{self.puts}"
            self.files[key] = path.split("root:/")[1].split(":/")[0]
            put = "201 Created", self.item(key)
            # so that the query is stopped in the middle
            slow = self.puts >= 4 and self.name in ("copy-then-ctrl-c", "copy-then-time-out")
            return (put, "slow") if slow else put
        if "/content" in path:
            item = path.split("/items/")[1].split("/")[0]
            return "302 Found", b"", f"Location: https://{STORAGE}{SIGNED}&item={item}"
        if method == "DELETE":
            self.files.pop(path.split("/")[-1], None)
            self.folders.discard(path.split("/")[-1])
            return "204 No Content", b""
        if method == "POST":
            self.folders.add(json.loads(body)["name"])
            return "201 Created", {"id": "folder", "folder": {}, "name": "folder"}
        if "root:/" not in path:
            return "200 OK", {"id": "root", "folder": {}, "name": "root", "parentReference": {"siteId": "site1"},
                              "value": [{"name": "many", "folder": {}}]}
        wanted, _, rest = path.split("root:/")[1].partition(":/")
        wanted = wanted.split("?")[0]
        if rest.startswith("children"):
            return "200 OK", {"value": [{"name": f"f{i}.bin", "file": {}} for i in range(64)]
                              if wanted == "many" else []}
        name = wanted.split("/")[-1]
        if wanted == "out/big.csv" and self.committed:
            return "200 OK", {"id": "big", "name": name, "size": self.stored, "file": {}, "cTag": "new"}
        for key, stored in self.files.items():
            if stored == wanted:
                return "200 OK", self.item(key)
        if name == "db.duckdb":
            return "200 OK", {"id": name, "name": name, "size": len(self.database), "file": {}, "cTag": "c"}
        if name.endswith(".bin") or name == "a.txt":
            return "200 OK", {"id": name, "name": name, "size": 4, "file": {}, "cTag": "c"}
        if name in self.folders or name == "many":
            return "200 OK", {"id": name, "name": name, "folder": {}}
        return "404 Not Found", {"error": {"code": "itemNotFound"}}

    def item(self, key):
        return {"id": key, "name": self.files[key].split("/")[-1], "size": 3, "file": {}, "cTag": "c"}


READ = "SELECT content FROM read_text('sharepoint://a.txt');\n"
SHARED = f"SELECT content FROM read_text('https://{STORAGE}/:t:/s/Team/EaInvented?e=x');\n"
STILL = "SELECT 'still here';\n"
WRITE = ("SET sharepoint_upload_chunk_bytes = 327680;\n"
         "COPY (SELECT repeat('x', 1000) FROM range(3000)) TO 'sharepoint://out/big.csv';\n")
CONTENT = b"invented bytes"
FORM = {"client_id": "invented", "client_secret": "invented secret&+", "grant_type": "client_credentials",
        "scope": f"https://{GRAPH}/.default"}
REFRESH_FORM = {"client_id": "invented", "refresh_token": "invented refresh", "grant_type": "refresh_token",
                "scope": f"https://{GRAPH}/Files.ReadWrite.All https://{GRAPH}/Sites.ReadWrite.All offline_access"}
#: a file that reads like a refusal of Graph is still a file
LIKE_AN_ERROR = b'{"error":{"code":"activityLimitReached"}}'

#: name -> (faulty host, fault, text the output must contain, longest run in seconds)
CASES = {
    "login-reset-while-awaited": (LOGIN, "reset-while-awaited", "sharepoint: token request to", 40),
    "login-reset-after-handshake": (LOGIN, "reset-after-handshake", "sharepoint: token request to", 40),
    "identity-reset-while-awaited": (IDENTITY, "reset-while-awaited", "no endpoint answered", 30),
    "identity-reset-after-handshake": (IDENTITY, "reset-after-handshake", "no endpoint answered", 30),
    # 10 s is the extension's read time-out there; twice that means it waited for a goodbye too
    "identity-silent": (IDENTITY, "silent", "no endpoint answered", 16),
    "graph-reset-while-awaited": (GRAPH, "reset-while-awaited", "failed at the transport layer", 60),
    "graph-reset-after-handshake": (GRAPH, "reset-after-handshake", "failed at the transport layer", 60),
    "graph-kept-reset-then-query": (None, "kept", "invented bytes", 30),
    "graph-kept-reset-then-exit": (None, "kept", "invented bytes", 30),
    "download-reset-while-awaited": (STORAGE, "reset-while-awaited", "contoso.sharepoint.com", 60),
    "download-reset-after-handshake": (STORAGE, "reset-after-handshake", "contoso.sharepoint.com", 60),
    "upload-reset-while-awaited": (STORAGE, "reset-while-awaited", "big.csv' failed after", 90),
    "upload-reset-after-handshake": (STORAGE, "reset-after-handshake", "big.csv' failed after", 90),
    "refresh-token": (None, "none", "invented bytes", 5),
    # the values of a signed URL, a sharing link and the token stay out of DuckDB's log
    "http-log": (None, "none", f"https://{STORAGE}/download?tempauth=redacted&z=redacted", 5),
    # no connection at all, not even for a token
    "no-external-access": (None, "none", "Microsoft 365 cannot be reached", 5),
    "file-like-an-error": (None, "none", "activityLimitReached", 5),
    # a CLI that reads from a pipe says nothing more after Ctrl-C and ends: it has to do so soon
    "login-silent-then-ctrl-c": (LOGIN, "interrupt", "", 10),
    "graph-silent-then-ctrl-c": (GRAPH, "interrupt", "", 10),
    "download-silent-then-ctrl-c": (STORAGE, "interrupt", "", 10),
}


PARTS = ("SET threads=1; SET partitioned_write_max_open_files=2;\n"
         "COPY (SELECT i, i%40 AS p FROM range(400) t(i)) TO 'sharepoint://out' (FORMAT csv, PARTITION_BY (p));\n")
UPLOAD = WRITE.replace("csv'", "csv' (USE_TMP_FILE false)")
PAGE = "COPY (SELECT 'Minutes' AS title, 'text' AS content) TO 'Projects/Q4' (FORMAT onenote);\n"

#: name -> (statements, texts the output must contain, what the server saw that must be true, longest run in seconds)
DRIVE_CASES = {
    # what a stopped COPY had finished is taken away again
    "copy-then-ctrl-c": (PARTS, [], [lambda d: d.puts >= 4, lambda d: not d.files], 20),
    "copy-then-time-out": ("SET max_execution_time=700;\n" + PARTS, ["Error"],
                           [lambda d: d.puts >= 4, lambda d: not d.files], 20),
    # DuckDB calls a query interrupted after every error
    "copy-then-error": ("SET partitioned_write_flush_threshold=100;\n" + PARTS.replace(
        "range(400) t(i)", "range(200000) t(i) WHERE i < 199000 OR error('boom') IS NULL"), ["boom"],
                        [lambda d: d.puts >= 4, lambda d: not d.files], 40),
    # DuckDB 1.5.6 removes the target of a failed COPY, also when it was there before
    "failed-copy-keeps-old-file": (
        "COPY (SELECT i FROM range(200000) t(i) WHERE i < 199000 OR error('boom') IS NULL) "
        "TO 'sharepoint://out/old.csv' (FORMAT csv, USE_TMP_FILE false);\n", ["boom"],
        [lambda d: "old" in d.files], 20),
    # the commit took effect, its answer was lost, and the session is gone: that is a success
    "commit-reply-lost": (UPLOAD, [], [lambda d: d.commits == 2], 30),
    "answer-over-64-mib": ("SELECT count(*) AS sites FROM sharepoint_sites();\n", ["sites"], [], 30),
    "read-one-failed-handshake": ("SELECT size FROM read_blob('sharepoint://a.txt');\n", ["size"],
                                  [lambda d: d.alerts == 1], 20),
    "upload-one-failed-handshake": (UPLOAD, [], [lambda d: d.alerts == 1, lambda d: d.committed], 30),
    # a page is added, so it is not sent again when it may be there
    "page-lost-reply": (PAGE, ["(it may or may not have been applied)"], [lambda d: d.pages == 1], 20),
    "page-bare-503": (PAGE, ["HTTP 503 (unavailable) (it may or may not have been applied)"],
                      [lambda d: d.pages == 1], 20),
    "read-after-one-429": (  # alone when it is refused, then one of many
        "SELECT octet_length(content) FROM read_blob('sharepoint://many/f1.bin');\nSET threads=16;\n"
        "SELECT count(*) FROM read_csv('sharepoint://many/*.bin', header=false, "
        "auto_detect=false, columns={'a': 'INT'});\n", ["128"], [lambda d: d.downloads == 65], 8),
    "one-new-token": ("SELECT size FROM read_blob('sharepoint://a.txt');\n", ["size"],
                      [lambda d: d.tokens == 2, lambda d: d.tokens_used.count("invented-1") == 2], 20),
    # each request that is refused is sent once more, with a new token that the others use too
    "token-ends-between-writes": (PARTS, [], [
        lambda d: len(d.files) == 40, lambda d: d.puts == 40, lambda d: d.tokens == 2,
        lambda d: d.refused <= 10], 20),  # those under way at that moment; 30 writes follow
    "page-with-a-revoked-token": (PAGE, [], [lambda d: d.pages == 1, lambda d: d.tokens == 2,
                                             lambda d: d.refused == 1], 20),
    # one file that is not available holds up no other
    "bare-503-of-one-file": (
        "SELECT size FROM read_blob('sharepoint://down.txt');\nSELECT size FROM read_blob('sharepoint://a.txt');\n",
        ["HTTP 503 (unavailable)", "size"], [lambda d: d.gap < 1], 20),
    # the login is told to wait for a minute; what the stopped query left behind is taken away all the same
    "copy-then-pause-then-ctrl-c": (PARTS, [], [lambda d: d.puts >= 4, lambda d: not d.files], 20),
    "upload-then-pause-then-ctrl-c": (UPLOAD, [], [lambda d: d.aborts == 1], 20),
    # a permission is in the next token; an hour with the old one is too long
    "new-permission": (
        "SELECT size FROM read_blob('sharepoint://a.txt');\nSELECT size AS again FROM read_blob('sharepoint://a.txt');\n",
        ["accessDenied", "again"], [lambda d: d.tokens == 2], 20),
    "no-external-access-after-prepare": (
        "PREPARE q AS SELECT content FROM read_text('sharepoint://a.txt');\nSET enable_external_access = false;\n"
        "EXECUTE q;\n", ["disabled by configuration"], [lambda d: d.downloads == 0], 20),
}


def leaves_files(cli, work):
    """DuckDB 1.5.6 does not remove the finished files of a failed COPY, wherever they are."""
    folder = os.path.join(work, "local")
    failing = DRIVE_CASES["copy-then-error"][0].replace("sharepoint://out", folder)
    subprocess.run([cli, "-no-init"], input=failing, text=True, capture_output=True, timeout=60, env={"HOME": work})
    left = any(files for _, _, files in os.walk(folder))
    shutil.rmtree(folder, ignore_errors=True)
    return left


def run_drive(cli, extension, work, ca, cert, key, name):
    statements, texts, facts, limit = DRIVE_CASES[name]
    if name.startswith("copy-then") and leaves_files(cli, work):
        print(f"skip {name}: this DuckDB never removes the files of a failed COPY", flush=True)
        return True
    env = {"HOME": work, "PATH": work, "SSL_CERT_FILE": ca, "DATAZOO_DISABLE_TELEMETRY": "1", "DUCKDB_AGENT_MODE": "0"}
    secret = (f"LOAD '{extension}';\nCREATE SECRET s (TYPE sharepoint, PROVIDER client_credentials, "
              "TENANT_ID 'contoso.onmicrosoft.com', CLIENT_ID 'invented', CLIENT_SECRET 'invented secret&+', "
              "DRIVE_ID 'drive1');\n")
    server = Drive(cert, key, name)
    started = time.time()
    problems = []
    try:
        cli_run = subprocess.Popen([cli, "-unsigned", "-no-init"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, text=True, env=env, cwd=work)
        cli_run.stdin.write(secret + statements)
        cli_run.stdin.flush()
        if name.endswith("ctrl-c"):
            server.asked.wait(30)
            time.sleep(0.3)
            cli_run.send_signal(signal.SIGINT)
        try:
            output, _ = cli_run.communicate(STILL, timeout=90)
        except subprocess.TimeoutExpired:
            cli_run.kill()
            output, _ = cli_run.communicate()
    finally:
        server.close()
    took = time.time() - started
    if "unrecognized configuration parameter" in output:
        print(f"skip {name}: this DuckDB does not have the setting", flush=True)
        return True
    if cli_run.returncode < 0:
        problems.append(f"DuckDB was killed by signal {-cli_run.returncode}")
    if not name.endswith("ctrl-c") and "still here" not in output:
        problems.append("the next statement was not answered")
    problems += [f"'{text}' is missing from the output" for text in texts if text not in output]
    may_fail = name.endswith("ctrl-c") or any(t in str(texts) for t in ("Error", "applied", "disabled", "boom", "unavailable", "accessDenied"))
    if not may_fail and "Error" in output:
        problems.append("a statement failed")
    problems += [f"check {i + 1} of what the server saw is false" for i, fact in enumerate(facts) if not fact(server)]
    problems += sorted(set(server.wrong))
    if took > limit:
        problems.append(f"took {took:.1f}s, limit {limit}s")
    print(f"{'FAIL' if problems else 'ok  '} {name} ({took:.1f}s)" + "".join(f"\n     {p}" for p in problems),
          flush=True)
    if problems:
        print(f"files left: {len(server.files)}, folders: {server.folders}\n{output[-1500:]}")
    return not problems


ATTACHED = f"""# group: [attached]
require sharepoint

statement ok con1
SET sharepoint_block_size_bytes = 0;

statement ok con1
CREATE SECRET s (TYPE sharepoint, PROVIDER client_credentials, TENANT_ID 'contoso.onmicrosoft.com',
    CLIENT_ID 'invented', CLIENT_SECRET 'invented secret&+', DRIVE_ID 'drive1');

statement ok con1
ATTACH 'sharepoint://db.duckdb' AS remote (READ_ONLY);

statement ok con1
CALL enable_logging('HTTP', storage='memory');

query I con2
SELECT sum(length(s)) FROM remote.t;
----
9600000

# they are not the requests of the connection that attached the file
query I con1
SELECT DISTINCT connection_id FROM duckdb_logs WHERE type = 'HTTP';
----
NULL
"""


def run_attached(cli, extension, work, ca, cert, key, name):
    """An attached file is read by every connection, not only by the one that attached it: what happens to that one must
    not reach the others. Takes DuckDB's test program, as the CLI has one connection."""
    unittest = os.path.join(os.path.dirname(extension), "../../test/unittest")
    if not os.path.exists(unittest):
        print(f"skip {name}: no {unittest}", flush=True)
        return True
    database = os.path.join(work, "db.duckdb")
    subprocess.run([cli, "-no-init", database, "CREATE TABLE t AS SELECT md5(i::VARCHAR) AS s FROM range(300000) t(i)"],
                   env={"HOME": work, "PATH": work, "DUCKDB_AGENT_MODE": "0"}, check=True, capture_output=True)
    os.makedirs(os.path.join(work, "test/sql"), exist_ok=True)
    script = os.path.join(work, "test/sql/attached.test")
    with open(script, "w") as out:
        out.write(ATTACHED)
    env = {"HOME": work, "PATH": work, "SSL_CERT_FILE": ca, "DATAZOO_DISABLE_TELEMETRY": "1"}
    server = Drive(cert, key, name)
    with open(database, "rb") as data:
        server.database = data.read()
    try:
        done = subprocess.run([unittest, "--test-dir", work, "test/sql/attached.test"], capture_output=True,
                              text=True, timeout=90, cwd=work, env=env)
    finally:
        server.close()
    good = done.returncode == 0 and "All tests passed" in done.stdout
    print(f"{'ok  ' if good else 'FAIL'} {name}", flush=True)
    if not good:
        print((done.stdout + done.stderr)[-2500:])
    return good


def run(cli, extension, work, ca, cert, key, name):
    faulty, fault, expected, limit = CASES[name]
    env = {"HOME": work, "PATH": work, "SSL_CERT_FILE": ca, "DATAZOO_DISABLE_TELEMETRY": "1",
           "DUCKDB_AGENT_MODE": "0"}  # else the CLI may add a line to every error
    if faulty == IDENTITY:
        env.update(IDENTITY_ENDPOINT=f"https://{IDENTITY}/msi", IDENTITY_HEADER="invented")
        provider = "PROVIDER credential_chain"
    else:
        provider = ("PROVIDER client_credentials, TENANT_ID 'contoso.onmicrosoft.com', "
                    "CLIENT_ID 'invented', CLIENT_SECRET 'invented secret&+'")
    if name == "refresh-token":
        provider = ("PROVIDER config, TENANT_ID 'contoso.onmicrosoft.com', CLIENT_ID 'invented', "
                    "REFRESH_TOKEN 'invented refresh'")
    setup = f"LOAD '{extension}';\nCREATE SECRET s (TYPE sharepoint, {provider}, DRIVE_ID 'drive1');\n"
    server = Server(cert, key, faulty, fault, LIKE_AN_ERROR if name == "file-like-an-error" else CONTENT,
                    REFRESH_FORM if name == "refresh-token" else FORM)
    started = time.time()
    try:
        cli_run = subprocess.Popen([cli, "-unsigned", "-no-init"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, text=True, env=env, cwd=work)
        rest = setup + (WRITE if name.startswith("upload") else READ) + STILL
        if name == "http-log":
            rest = ("CALL enable_logging('HTTP', storage='memory');\n" + setup + READ + SHARED +
                    ".mode list\nSELECT message FROM duckdb_logs WHERE type = 'HTTP';\n" + STILL)
        if name == "no-external-access":
            rest = setup + "SET enable_external_access = false;\nSELECT * FROM sharepoint_sites();\n" + STILL
        if fault == "kept":
            cli_run.stdin.write(setup + READ)
            cli_run.stdin.flush()
            server.read.wait(30)
            time.sleep(1)
            server.drop_kept()
            rest = (READ if name.endswith("query") else "") + STILL
        if fault == "interrupt":
            cli_run.stdin.write(setup + READ)
            cli_run.stdin.flush()
            server.asked.wait(30)
            time.sleep(0.5)
            cli_run.send_signal(signal.SIGINT)
            rest = STILL
        try:
            output, _ = cli_run.communicate(rest, timeout=90)
        except subprocess.TimeoutExpired:
            cli_run.kill()
            output, _ = cli_run.communicate()
    finally:
        server.close()
    took = time.time() - started
    problems = []
    if cli_run.returncode < 0:
        problems.append(f"DuckDB was killed by signal {-cli_run.returncode}")
    if fault == "interrupt":
        if not server.asked.is_set():
            problems.append("the silent host was never asked")
    elif "still here" not in output:
        problems.append("the next statement was not answered")
    if expected not in output:
        problems.append(f"'{expected}' is missing from the output")
    if fault == "kept" and "Error" in output:  # the dropped connection is replaced, unnoticed
        problems.append("a statement failed")
    if name == "http-log":
        problems += [f"the log contains {secret}" for secret in ("v1.aa", "x%20y", "invented-token", "invented secret", "u!")
                     if secret in output.split("Success")[-1]]
    if name == "no-external-access" and server.connections:
        problems.append(f"{server.connections} connections were opened")
    problems += sorted(set(server.wrong))
    if took > limit:
        problems.append(f"took {took:.1f}s, limit {limit}s")
    print(f"{'FAIL' if problems else 'ok  '} {name} ({took:.1f}s)" + "".join(f"\n     {p}" for p in problems),
          flush=True)
    if problems and cli_run.returncode >= 0:
        print(output[-2000:])
    return not problems


def certificates(work):
    """A CA and a server certificate for the four names, for this run only."""

    def openssl(*args):
        subprocess.run(["openssl", *args], check=True, capture_output=True, cwd=work)

    openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1", "-subj", "/CN=test CA",
            "-keyout", "ca.key", "-out", "ca.pem")
    openssl("req", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=test", "-keyout", "key.pem", "-out", "csr.pem")
    with open(os.path.join(work, "ext.cnf"), "w") as ext:
        ext.write("subjectAltName=" + ",".join(f"DNS:{h}" for h in (LOGIN, GRAPH, STORAGE, IDENTITY)) +
                  "\nextendedKeyUsage=serverAuth\n")
    openssl("x509", "-req", "-in", "csr.pem", "-CA", "ca.pem", "-CAkey", "ca.key", "-CAcreateserial",
            "-days", "1", "-extfile", "ext.cnf", "-out", "cert.pem")
    return [os.path.join(work, f) for f in ("ca.pem", "cert.pem", "key.pem")]


def redirect_names(work, ca):
    """Inside the namespace only: loopback up, the four names on it, the CA trusted."""
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    files = {"/etc/hosts": f"127.0.0.1 localhost {LOGIN} {GRAPH} {STORAGE}\n",
             "/etc/nsswitch.conf": "hosts: files\n"}
    for target, text in files.items():
        source = os.path.join(work, os.path.basename(target))
        with open(source, "w") as out:
            out.write(text)
        subprocess.run(["mount", "--bind", source, target], check=True)
    # the downloads trust the system store, whatever SSL_CERT_FILE says
    for bundle in ("/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt"):
        if os.path.exists(bundle):
            subprocess.run(["mount", "--bind", ca, bundle], check=True)


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    if not os.environ.get(INSIDE):
        flags = "-mn" if os.geteuid() == 0 else "-rmn"
        os.environ[INSIDE] = "1"
        os.execvp("unshare", ["unshare", flags, sys.executable, os.path.abspath(__file__), *sys.argv[1:]])
    extension, cli = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    with tempfile.TemporaryDirectory() as work:
        ca, cert, key = certificates(work)
        redirect_names(work, ca)
        names = sys.argv[3:] or [*CASES, *DRIVE_CASES, "attached-file-of-another-connection"]
        results = []
        for name in names:
            how = run if name in CASES else run_drive if name in DRIVE_CASES else run_attached
            results.append(how(cli, extension, work, ca, cert, key, name))
    sys.exit(0 if all(results) else 1)


if __name__ == "__main__":
    main()
