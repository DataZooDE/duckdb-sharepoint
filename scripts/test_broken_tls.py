#!/usr/bin/env python3
"""A TLS connection that breaks must not end DuckDB.

OpenSSL writes without MSG_NOSIGNAL, so a write into a closed connection raises
SIGPIPE, which the DuckDB CLI does not ignore. Each case runs a stock CLI with
the loadable extension and breaks one connection; the CLI has to survive and
answer the next statement.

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
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time

LOGIN = "login.microsoftonline.com"
GRAPH = "graph.microsoft.com"
STORAGE = "contoso.sharepoint.com"
IDENTITY = "localhost"  # IDENTITY_ENDPOINT, the managed identity of App Service
INSIDE = "BROKEN_TLS_TEST_NAMESPACE"


def reset(conn):
    """Close with a TCP RST, without a TLS goodbye."""
    conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    conn.close()


def read_request(conn):
    """The request line's path, or None when the client has gone."""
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
    return lines[0].split(b" ")[1].decode()


def reply(conn, status, body=b"", headers=()):
    head = [f"HTTP/1.1 {status}", f"Content-Length: {len(body)}", "Content-Type: application/json", *headers]
    conn.sendall("\r\n".join(head).encode() + b"\r\n\r\n" + body)


class Server:
    """Answers for all four hosts on port 443 and breaks the ones `faulty` names."""

    def __init__(self, cert, key, faulty, fault):
        self.faulty, self.fault = faulty, fault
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
                path = read_request(conn)
                if path is None:
                    return
                if broken and self.fault == "reset-while-awaited":
                    time.sleep(0.3)
                    reset(conn)
                    return
                if broken and self.fault == "silent":  # never answer, never say goodbye
                    self.stop.wait()
                    return
                if host == GRAPH and conn not in self.kept:
                    self.kept.append(conn)
                self.answer(conn, host, path)
        except OSError:
            pass

    def answer(self, conn, host, path):
        if host in (LOGIN, IDENTITY):
            reply(conn, "200 OK", json.dumps({"access_token": "invented-token", "expires_in": 3600,
                                              "expires_on": str(int(time.time()) + 3600)}).encode())
        elif host == GRAPH and "/content" in path:
            reply(conn, "302 Found", headers=[f"Location: https://{STORAGE}/download"])
        elif host == GRAPH:
            reply(conn, "200 OK", json.dumps({"id": "item1", "name": "a.txt", "size": 14, "file": {},
                                              "cTag": "c1", "eTag": "e1",
                                              "lastModifiedDateTime": "2026-01-01T00:00:00Z"}).encode())
        else:
            reply(conn, "200 OK", b"invented bytes")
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
STILL = "SELECT 'still here';\n"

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
    "download-reset-while-awaited": (STORAGE, "reset-while-awaited", "from contoso.sharepoint.com", 60),
    "download-reset-after-handshake": (STORAGE, "reset-after-handshake", "contoso.sharepoint.com", 60),
}


def run(cli, extension, work, ca, cert, key, name):
    faulty, fault, expected, limit = CASES[name]
    env = {"HOME": work, "PATH": work, "SSL_CERT_FILE": ca, "DATAZOO_DISABLE_TELEMETRY": "1"}
    if faulty == IDENTITY:
        env.update(IDENTITY_ENDPOINT=f"https://{IDENTITY}/msi", IDENTITY_HEADER="invented")
        provider = "PROVIDER credential_chain"
    else:
        provider = ("PROVIDER client_credentials, TENANT_ID 'contoso.onmicrosoft.com', "
                    "CLIENT_ID 'invented', CLIENT_SECRET 'invented'")
    setup = f"LOAD '{extension}';\nCREATE SECRET s (TYPE sharepoint, {provider}, DRIVE_ID 'drive1');\n"
    server = Server(cert, key, faulty, fault)
    started = time.time()
    try:
        cli_run = subprocess.Popen([cli, "-unsigned", "-no-init"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT, text=True, env=env, cwd=work)
        rest = setup + READ + STILL
        if fault == "kept":
            cli_run.stdin.write(setup + READ)
            cli_run.stdin.flush()
            server.read.wait(30)
            time.sleep(1)
            server.drop_kept()
            rest = (READ if name.endswith("query") else "") + STILL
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
    if "still here" not in output:
        problems.append("the next statement was not answered")
    if expected not in output:
        problems.append(f"'{expected}' is missing from the output")
    if fault == "kept" and "Error" in output:  # the dropped connection is replaced, unnoticed
        problems.append("a statement failed")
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
