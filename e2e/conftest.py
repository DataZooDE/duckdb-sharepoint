"""Shared fixtures for the live harness (ported from duckdb-gdrive's e2e/).

Everything provisions against a REAL Microsoft Graph tenant. Without
credentials the suite skips with a message saying what to set, so a developer
without a tenant still gets a clean run.

Credentials: SHAREPOINT_TENANT_ID / _CLIENT_ID / _CLIENT_SECRET / _DRIVE_ID in
the environment, or in a git-ignored `.env.sharepoint` at the repo root.
"""

from __future__ import annotations

import os
import re
import subprocess
import uuid
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[1]


def _load_dotenv() -> None:
    """Load .env.sharepoint (app-only) and .env.sharepoint.delegated / .personal
    (written by scripts/delegated_login.py) without a dependency. The
    environment wins."""
    for name in (".env.sharepoint", ".env.sharepoint.delegated", ".env.sharepoint.personal"):
        _load_env_file(REPO_ROOT / name)


def _load_env_file(env_file: Path) -> None:
    if not env_file.exists():
        return
    for line in env_file.read_text().splitlines():
        line = line.strip().removeprefix("export ").strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, _, value = line.partition("=")
        os.environ.setdefault(key.strip(), value.strip().strip('"').strip("'"))


def scrub(text: str) -> str:
    """Remove credential values, bearer tokens and signed URLs from text that
    may end up in a failure report (and so in CI logs)."""
    for name in ("SHAREPOINT_USER_REFRESH_TOKEN", "SHAREPOINT_CLIENT_SECRET", "SHAREPOINT_SELECTED_CLIENT_SECRET",
                 "SHAREPOINT_SELECTED_CLIENT_ID", "SHAREPOINT_CERTIFICATE_PASSWORD", "SHAREPOINT_CERT_CLIENT_ID",
                 "SHAREPOINT_DELEGATED_CLIENT_ID", "SHAREPOINT_PERSONAL_REFRESH_TOKEN", "SHAREPOINT_PERSONAL_CLIENT_ID",
                 "SHAREPOINT_CLIENT_ID", "SHAREPOINT_TENANT_ID"):
        value = os.environ.get(name)
        if value:
            text = text.replace(value, f"<{name}>")
    text = re.sub(r"eyJ[A-Za-z0-9_-]{10,}\.[A-Za-z0-9_.-]+", "<jwt>", text)
    return re.sub(r"tempauth=[^&\s'\"]+", "tempauth=<redacted>", text, flags=re.I)

_load_dotenv()

from helpers.graph import Graph, credentials_available  # noqa: E402
from helpers.sweep import SCRATCH_ROOT  # noqa: E402


@pytest.fixture(scope="session")
def graph() -> Graph:
    if not credentials_available():
        pytest.skip("live Graph credentials not configured -- set SHAREPOINT_TENANT_ID, "
                    "SHAREPOINT_CLIENT_ID, SHAREPOINT_CLIENT_SECRET, SHAREPOINT_DRIVE_ID")
    return Graph.from_env()


@pytest.fixture
def scratch(graph: Graph):
    """A per-test scratch folder path, permanently deleted on teardown.

    Per test so a failure cannot leak state into the next one and concurrent
    runs never collide; under one root so `make sweep_orphans` can find leaks.
    """
    path = f"{SCRATCH_ROOT}/run-{uuid.uuid4().hex[:12]}"
    if graph.stat(SCRATCH_ROOT) is None:
        graph.mkdir(SCRATCH_ROOT)
    graph.mkdir(path)
    try:
        yield path
    finally:
        try:
            graph.delete(path, permanent=True)
        except Exception as e:  # teardown must not mask a test failure
            print(f"WARNING: could not clean up scratch {path}: {e}")


@pytest.fixture(scope="session")
def secret_sql(graph: Graph) -> str:
    """CREATE SECRET for the test principal. The values are read by DuckDB
    with getenv(), so the SQL text itself never holds a credential -- it can
    appear in argv, in a traceback or in a log without leaking anything."""
    return (
        "CREATE OR REPLACE SECRET sp_e2e (TYPE sharepoint, PROVIDER client_credentials, "
        "TENANT_ID getenv('SHAREPOINT_TENANT_ID'), CLIENT_ID getenv('SHAREPOINT_CLIENT_ID'), "
        "CLIENT_SECRET getenv('SHAREPOINT_CLIENT_SECRET'), DRIVE_ID getenv('SHAREPOINT_DRIVE_ID'));"
    )


@pytest.fixture(scope="session")
def duckdb_cli() -> Path:
    """The built duckdb shell with the extension loaded.

    scripts/duckdb_shell.sh, not build/release/duckdb itself: the DuckDB 2.0
    shell no longer links the extension statically, so the wrapper LOADs the
    built artifact (and adds nothing on a 1.x build that still links it)."""
    if not (REPO_ROOT / "build" / "release" / "duckdb").exists():
        pytest.skip("build/release/duckdb not built -- run `make` first")
    return REPO_ROOT / "scripts" / "duckdb_shell.sh"


@pytest.fixture
def isolated_home(tmp_path: Path) -> dict:
    """An environment whose HOME is a temp dir: no developer ~/.duckdb leaks in,
    persistent secrets land somewhere disposable, and telemetry is off."""
    env = dict(os.environ)
    env["HOME"] = str(tmp_path)
    env["DATAZOO_DISABLE_TELEMETRY"] = "1"
    return env


@pytest.fixture
def sql(duckdb_cli: Path, isolated_home: dict):
    """Run SQL through the built duckdb shell (one process per call)."""
    def _run(statements: str, expect_error: bool = False, db: str | None = None) -> str:
        __tracebackhide__ = True  # keep the SQL out of failure reports
        args = [str(duckdb_cli), "-noheader", "-list"]
        if db:
            args.append(db)
        # Over stdin, never argv: a CREATE SECRET on the command line is
        # readable by every user of the machine via ps / /proc.
        proc = subprocess.run(args, input=statements, capture_output=True, text=True,
                              timeout=900, env=isolated_home)
        output = proc.stdout + proc.stderr
        if expect_error:
            if proc.returncode == 0:
                raise AssertionError(f"expected an error, got success:\n{scrub(output)}")
        elif proc.returncode != 0:
            raise AssertionError(f"duckdb failed ({proc.returncode}):\n{scrub(output)}")
        return output.strip()

    return _run


class Session:
    """One long-lived duckdb process: state (caches, secrets) survives across
    statements, which is what a stale-cache test needs. Each statement's last
    output line is tagged so the reader knows where its answer ends."""

    def __init__(self, exe: Path, env: dict):
        self.proc = subprocess.Popen([str(exe), "-noheader", "-list"], stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, bufsize=1, env=env)
        self.n = 0

    def query(self, sql: str) -> list[str]:
        __tracebackhide__ = True  # keep the SQL out of failure reports
        self.n += 1
        marker = f"__end_{self.n}__"
        assert self.proc.stdin and self.proc.stdout
        self.proc.stdin.write(sql.rstrip().rstrip(";") + f";\nSELECT '{marker}';\n")
        self.proc.stdin.flush()
        lines = []
        for line in self.proc.stdout:
            line = line.rstrip("\n")
            if line == marker:
                return lines
            lines.append(line)
        raise AssertionError(scrub(f"duckdb exited mid-query; output so far: {lines}"))

    def close(self) -> None:
        if self.proc.stdin:
            self.proc.stdin.close()
        self.proc.wait(timeout=120)


@pytest.fixture
def session(duckdb_cli: Path, isolated_home: dict, secret_sql: str):
    s = Session(duckdb_cli, isolated_home)
    s.query(secret_sql)
    try:
        yield s
    finally:
        s.close()
