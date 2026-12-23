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
    """Path, header lines and body, or None when the client has gone."""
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
    return lines[0].split(b" ")[1].decode(), [line.decode() for line in lines[1:]], body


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
        self.context.sni_callback = lambda conn, name, _: setattr(conn, "asked_for", name)
        self.listener = socket.create_server(("127.0.0.1", 443))
        threading.Thread(target=self.accept, daemon=True).start()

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
                path, headers, body = request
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
                self.answer(conn, host, path)
        except OSError:
            pass

    def look(self, host, path, headers, body):
        login = any(h.lower().startswith("authorization:") for h in headers)
        if login != (host == GRAPH):
            self.wrong.append(f"{'a' if login else 'no'} token in a request to {host}")
        if host == STORAGE and path != SIGNED:
            self.wrong.append(f"the signed URL arrived as {path}")
        if host == LOGIN and sorted(urllib.parse.parse_qsl(body.decode())) != sorted(self.form.items()):
            self.wrong.append(f"the token request arrived as {body.decode()}")

    def answer(self, conn, host, path):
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
        names = sys.argv[3:] or list(CASES)
        results = [run(cli, extension, work, ca, cert, key, name) for name in names]
    sys.exit(0 if all(results) else 1)


if __name__ == "__main__":
    main()
