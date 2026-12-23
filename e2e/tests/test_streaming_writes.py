"""Streaming writes: a large write is uploaded chunk by chunk while it is being
written, so it needs ~one chunk of memory instead of the whole file, and the
file is published only by the commit on close.

Memory is proven twice over: by the extension's own high-water mark
(sharepoint_stats() 'upload_buffer_peak') and by the duckdb process's peak RSS
as the kernel reports it (wait4), against a file several times larger.
"""

from __future__ import annotations

import hashlib
import os
import subprocess
import sys
import threading
import time

import pytest

from conftest import scrub

pytestmark = pytest.mark.live

MiB = 1024 * 1024
CHUNK = 10 * MiB  # the default sharepoint_upload_chunk_bytes


def _run_measured(duckdb_cli, env, statements: str) -> tuple[int, str, int]:
    """Run SQL in a fresh duckdb process; return (exit code, output, peak RSS
    in bytes) -- the RSS of THAT process, from wait4, not of any other child."""
    proc = subprocess.Popen([str(duckdb_cli), "-noheader", "-list"], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
    assert proc.stdin and proc.stdout
    proc.stdin.write(statements)
    proc.stdin.close()
    out = proc.stdout.read()
    _, status, usage = os.wait4(proc.pid, 0)
    proc.returncode = os.waitstatus_to_exitcode(status)
    return proc.returncode, out, usage.ru_maxrss * 1024  # Linux reports KiB


@pytest.mark.slow
@pytest.mark.skipif(sys.platform != "linux", reason="ru_maxrss is KiB only on Linux")
def test_large_copy_streams_in_bounded_memory(graph, scratch, duckdb_cli, isolated_home, secret_sql):
    # ~400 MB of CSV from a generator that itself needs almost no memory.
    rows = 3_600_000
    uri = f"sharepoint://{scratch}/big.csv"
    version = subprocess.run([str(duckdb_cli), "-version"], capture_output=True, text=True, check=True).stdout
    async_off = "" if version.startswith("v1.") else "SET async_threads = 0;"  # new in 2.0
    code, out, rss = _run_measured(duckdb_cli, isolated_home, f"""{secret_sql}
        -- DuckDB 2.0's async COPY writer queues output faster than an upload
        -- drains it, so with async I/O on, peak RSS grows with the file
        -- whatever this extension does (README: "Memory on DuckDB 2.0").
        -- async_threads = 0 is the documented workaround and isolates what
        -- this test is about: the extension holds one chunk, not the file.
        {async_off}
        CALL sharepoint_reset_stats();
        COPY (SELECT i, repeat('x', 100) AS pad FROM range({rows}) t(i)) TO '{uri}' (HEADER);
        SELECT metric || '=' || value FROM sharepoint_stats()
         WHERE metric IN ('upload_session', 'upload_chunk', 'upload_commit', 'upload_put', 'upload_buffer_peak');
        SELECT 'size=' || file_size('{uri}');
    """)
    assert code == 0, scrub(out)
    stats = dict(line.split("=", 1) for line in out.splitlines() if "=" in line)
    size = int(stats["size"])
    assert size > 350 * MiB
    assert stats["upload_session"] == "1"
    assert stats["upload_commit"] == "1"
    assert stats["upload_put"] == "0"
    assert int(stats["upload_chunk"]) == -(-size // CHUNK)
    # The extension never held more than one chunk...
    assert int(stats["upload_buffer_peak"]) == CHUNK
    # ...and the process as a whole stayed far below the file size. Buffering
    # the file (the old behaviour) cannot finish under `size` bytes of RSS.
    print(f"peak RSS {rss / MiB:.0f} MiB for a {size / MiB:.0f} MiB upload")
    assert rss < size / 2, f"peak RSS {rss / MiB:.0f} MiB for a {size / MiB:.0f} MiB file"

    # And Graph holds exactly those bytes.
    assert graph.stat(f"{scratch}/big.csv")["size"] == size


def test_streamed_bytes_round_trip_exactly(scratch, sql, secret_sql, tmp_path):
    # Several chunks at the 320-KiB minimum, compared byte for byte with the
    # same COPY to local disk.
    uri = f"sharepoint://{scratch}/s.csv"
    local = tmp_path / "s.csv"
    out = sql(f"""{secret_sql}
        SET sharepoint_upload_chunk_bytes = 327680;
        CALL sharepoint_reset_stats();
        COPY (SELECT i, md5(i::VARCHAR) AS h FROM range(60000) t(i)) TO '{uri}' (HEADER);
        COPY (SELECT i, md5(i::VARCHAR) AS h FROM range(60000) t(i)) TO '{local}' (HEADER);
        SELECT (SELECT value FROM sharepoint_stats() WHERE metric = 'upload_chunk') || '|' ||
               (SELECT md5(content) FROM read_blob('{uri}')) || '|' ||
               (SELECT md5(content) FROM read_blob('{local}'));""")
    chunks, remote_md5, local_md5 = out.splitlines()[-1].split("|")
    assert int(chunks) == -(-local.stat().st_size // 327680) and int(chunks) > 3
    assert remote_md5 == local_md5


SMALL = 327680  # the 320-KiB minimum chunk


@pytest.mark.parametrize("size", [0, SMALL - 1, SMALL, SMALL + 1, 2 * SMALL])
def test_chunk_boundaries_pick_put_or_session(scratch, sql, secret_sql, size, tmp_path):
    # Up to one chunk: one PUT, no session. Above: one deferCommit session
    # whose FINAL chunk carries the total -- including a full final chunk
    # (2 * chunk), which is the case a "/*"-then-total protocol could get wrong.
    data = os.urandom(size)
    local = tmp_path / "in.bin"
    local.write_bytes(data)
    uri = f"sharepoint://{scratch}/b_{size}.bin"
    out = sql(f"""{secret_sql}
        SET sharepoint_upload_chunk_bytes = {SMALL};
        CALL sharepoint_reset_stats();
        SELECT write_blob('{uri}', content) FROM read_blob('{local}');
        SELECT string_agg(metric || '=' || value, ',') FROM sharepoint_stats()
         WHERE metric IN ('upload_put', 'upload_session', 'upload_chunk', 'upload_commit');
        SELECT md5(content) FROM read_blob('{uri}');""")
    lines = out.splitlines()
    stats = dict(kv.split("=") for kv in lines[-2].split(","))
    if size <= SMALL:
        assert stats == {"upload_put": "1", "upload_session": "0", "upload_chunk": "0", "upload_commit": "0"}
    else:
        assert stats == {"upload_put": "0", "upload_session": "1",
                         "upload_chunk": str(-(-size // SMALL)), "upload_commit": "1"}
    assert lines[-1] == hashlib.md5(data).hexdigest()


def test_failure_mid_stream_publishes_nothing(graph, scratch, duckdb_cli, isolated_home, secret_sql):
    """The destination's folder vanishes while the upload is streaming. The COPY
    must FAIL (not report success for a file that is not there), and nothing may
    be left at the destination."""
    graph.mkdir(f"{scratch}/doomed")
    uri = f"sharepoint://{scratch}/doomed/x.csv"
    proc = subprocess.Popen([str(duckdb_cli), "-noheader", "-list"], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=isolated_home)
    assert proc.stdin
    # Big enough to still be streaming when the folder goes (~200 MB in 320 KiB
    # chunks), written straight to the target name so the placeholder Graph
    # shows for an open session is visible to the poll below.
    proc.stdin.write(f"""{secret_sql}
        SET sharepoint_upload_chunk_bytes = 327680;
        COPY (SELECT i, repeat('x', 100) AS pad FROM range(2000000) t(i)) TO '{uri}' (HEADER, USE_TMP_FILE false);
        SELECT 'copy-returned';
    """)
    proc.stdin.close()
    output: list[str] = []
    reader = threading.Thread(target=lambda: output.append(proc.stdout.read()), daemon=True)
    reader.start()

    try:
        deadline = time.time() + 120
        # SharePoint shows a 0-byte placeholder item (stat finds it; a folder
        # listing does not) as soon as an upload session is open on the path.
        while time.time() < deadline and graph.stat(f"{scratch}/doomed/x.csv") is None:
            time.sleep(0.5)
        assert graph.stat(f"{scratch}/doomed/x.csv") is not None, "the upload session never opened"
        assert graph.delete(f"{scratch}/doomed", permanent=True)
        proc.wait(timeout=900)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=30)
    reader.join(timeout=30)
    text = scrub("".join(output))
    assert proc.returncode != 0 or "copy-returned" not in text, f"COPY reported success:\n{text}"
    assert "Error" in text, text
    print("mid-stream failure surfaced as:", [l for l in text.splitlines() if "Error" in l][:1])
    assert graph.stat(f"{scratch}/doomed/x.csv") is None
    assert graph.stat(f"{scratch}/doomed") is None
