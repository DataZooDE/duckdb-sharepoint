# How we work on duckdb-sharepoint

This is a DuckDB C++ extension registering a `sharepoint://` filesystem over
Microsoft Graph. It is the sibling of `duckdb-gdrive`; when a question is not
answered here, that repo's `CLAUDE.md` and code are the reference.

## Tests — two layers, no mocks anywhere

1. **Pure-logic layer (Catch2).** Sources with no `#include "duckdb.hpp"` and no
   I/O — URI parsing, glob matching, error classification, version. They are
   compiled into both the extension and `sharepoint_unit_tests`, and because
   they do no I/O there is nothing to mock. `make unit_test`.
2. **Live SQL layer.** Everything Graph-facing is proven only by SQL tests
   against a **real** Microsoft Graph tenant — no fake, no replay. Without
   credentials they skip cleanly (`require-env`), so `make test` stays green
   locally; `make test_live` fails loudly when credentials are absent (CI).

A local server may break connections (`scripts/test_broken_tls.py`); it never
stands for Microsoft's behaviour.

`make test` runs BOTH layers. A task is done when the live SQL test for it
passes against a real tenant.

## The C++17 / picojson / HTTP gotchas

Inherited wholesale from gdrive — see `extension_config.cmake` and
`CMakeLists.txt` comments:
- Force `CMAKE_CXX_STANDARD 17` for the **entire** build (weak/strong symbol
  split on Linux; MSVC `fmt` inline variables otherwise).
- Define `PICOJSON_USE_INT64` project-wide (else parsed numbers are doubles —
  an ODR trap, not a preference).
- Every request goes through `datazoo-http` (`sharepoint_http.hpp`), never through
  httplib or OpenSSL directly: it keeps a dropped connection from ending DuckDB,
  ends waits on Ctrl-C and obeys `enable_external_access`.

## Secrets

Never commit a credential. `.gitignore` + `scripts/check_no_credentials.sh`
enforce it. The OAuth scope option is `GRAPH_SCOPE`, never `SCOPE` (DuckDB
reserves `SCOPE` for the secret's path-prefix list).

## Working contract

- Red → green: write the failing test first (the pure layer where possible, the
  live SQL layer for anything Graph-facing).
- One logical change per PR; keep the DuckDB submodule pinned (`make check_pin`).
- When a non-obvious Graph behaviour bites (throttling shapes, upload-session
  chunk rules, cTag vs eTag), write it down in `docs/hld.md` or a discovered
  note so it is not rediscovered.

## Pitfall: a failed COPY "cleans up" its target (2026-11-13)

On DuckDB v1.5.6 a COPY that fails after its writer initialised calls
`TryRemoveFile` on every path in `created_files`. The destructor of
`CopyToFunctionGlobalState` does this, and the COPY's target is always in
that list. For the in-place writers (excel_range / excel_table, which are
`USE_TMP_FILE false`) the target is the user's workbook. Measured before the
fix, on a sharepoint:// path, a browser URL or a sharing link: the DELETE went
out (`delete = 1` in `sharepoint_stats()`). Only Graph's `423 resourceLocked`
stopped it, because the failed COPY left its workbook session open. That held
even after 420 s of idle, but it is luck and not design. With a BARE target
('Finance/plan.xlsx') the cleanup went to the LOCAL filesystem. A same-named
file in the working directory was deleted. Fixed: the writer registers its
target (`InPlaceCopyTarget`), `SharepointFileSystem::TryRemoveFile` skips a
registered path, and the Excel rewrite adds `sharepoint://` to a bare target.
`e2e/tests/test_failed_copy.py` asserts `delete = 0` and not just "the
workbook survived", because the 423 makes the second check pass without the
fix. Not covered: `sharepoint_list` and OneNote targets ('Orders',
'Notebook/Section') are not sharepoint paths, so their cleanup still goes to
the local filesystem. Since 2026-12-23 every write handle registers its path
until it has published: with `USE_TMP_FILE false` the DELETE took the user's
old CSV or Parquet file (`failed-copy-keeps-old-file` in
`scripts/test_broken_tls.py`). Found first in duckdb-gdrive (FORMAT sheet_range,
DataZooDE/duckdb-gdrive#56).

A failed Excel COPY also left its workbook session open: only finalize closed
it (and a guard during init). The workbook stayed locked (423 on delete) for
minutes, so the user could not replace their own file and the e2e `scratch`
teardown left folders for `make sweep_orphans`. Fixed: `~ExcelWriteGlobalState`
sends `closeSession` when the session is still open, i.e. on any failure. It
does not flush queued rows, so a failed COPY writes nothing it had not already
sent. `test_a_failed_copy_closes_its_workbook_session` deletes the workbook
right after the failed COPY. Keep the `InPlaceCopyTarget` guard: closing the
session removes the 423 that used to stop the cleanup's DELETE by accident.

## Pitfall: DuckDB 2.0 builds stamp a commit hash unless told the version (2026-11-21)

DuckDB 2.0's CMake no longer reads `git describe`: without `DUCKDB_VERSION`
(env) or `OVERRIDE_GIT_DESCRIBE` it builds `v2.0.0-devN` and stamps the
artifact `8d78114e90` instead of `v2.0.1`, and no stock DuckDB loads it.
extension-ci-tools sets `DUCKDB_VERSION`; the Makefile now derives it for a
plain `make` from the `duckdb/` submodule's exact tag. Also, 2.0 renamed its
CLI release assets (`duckdb-cli-<os>-<arch>.tar.gz`, Windows `.zip`), so
`scripts/smoke_test.py` picks names by major version. Same in duckdb-gdrive.

## Pitfall: DuckDB 2.0 COPY memory to a remote sink (found 2026-11-21, root-caused 2026-11-22)

2.0 routes COPY output through `AsyncFileWriter` (`async_threads`, default
128). Against Graph, where a
write is an HTTP round trip, peak RSS grows with the file: 124 MiB -> ~240 MiB,
373 MiB -> 470-840 MiB, while `upload_buffer_peak_bytes` stays one chunk.

It is core, not us -- proven, not inferred:
- **No extension needed.** Stock v2.0.1 CLI, `COPY ... TO '/dev/stdout'`
  drained by a reader that sleeps 5 ms per 256 KiB: 373 MiB of output peaks at
  433 MiB RSS (379 MiB with `threads=1`, 42 MiB with `async_threads=0`; v1.5.6:
  29 MiB). The script is in the upstream-issue draft (duckdb-gdrive's `.crew/`).
- **Our heap is flat.** heaptrack sees every allocation the extension makes
  (system malloc): 34 MB peak while RSS was 310 MB.
- **The growth is DuckDB's own allocator.** The binary statically links its
  bundled jemalloc (`duckdb_je_malloc`), which heaptrack and `LD_PRELOAD`
  cannot see. So `LD_PRELOAD` jemalloc/tcmalloc, `MALLOC_ARENA_MAX=1` and
  `MALLOC_MMAP_THRESHOLD_` change nothing, and that is not evidence about us.
  It is live, not retained: `allocator_background_threads` and
  `allocator_flush_threshold='8MB'` move it by <15%. Thread stacks: ~1 MiB.
- **Why it is unbounded.** The backlog budget (`ManagedAsyncMemoryGovernor`,
  async_memory_governor.cpp:16) is `min(64 MiB * threads, memory_limit / 8)`
  per writer -- ~1.5 GiB at 24 threads, more than the file -- and a SEQUENTIAL
  target drains one request at a time, so the queue fills at producer speed.
  Even at `threads=1` RSS exceeds the nominal 64 MiB, so core's accounting
  understates what the queue holds; not pinned down further.
- **Our API use is right.** `GetWriteMode` (SEQUENTIAL), `OnDiskFile`,
  `CanSeek` are truthful; changing them cannot move the bound. No 2.0 FileSystem
  hook opts a filesystem out; `TryGetNetworkThroughput` is read-side only.

Decision: document `SET async_threads = 0` in the README, run the memory e2e
tests with it (they test the extension, not core), report upstream (draft in duckdb-gdrive's
`.crew/upstream-duckdb-async-copy-memory.md`). For failure-path tests: a COPY
that errors early may have handed the extension NOTHING yet (non-local targets
wait for 8 MiB before the first drain) -- the failing-query test produces
~108 MB first. Not caught for weeks because e2e had only ever run on 1.5.6.

Our upload path writes from its buffer directly (no httplib body copy); the
same investigation found and removed such a copy in duckdb-gdrive.

## Current status

Verified end to end against a real tenant (2026-10-10): `make test`,
`make test_live` and `make e2e` (out-of-band changes, restarts, 16-thread
scans, DuckLake, ATTACH, two drives) are green on DuckDB v1.5.6. Since
2026-11-21 the local target is v2.0.1 (`scripts/duckdb_version.env`); CI builds,
smoke-tests and deploys both v2.0.1 and v1.5.6 (1.4.x LTS is no longer supported). Structurally aligned with duckdb-gdrive (CI/pin gates,
stats, banner/telemetry, glob syntax, shared VFS functions, e2e harness).
Writes stream in bounded memory (one chunk, `deferCommit` upload session;
2026-10-14, hld §7 item 6a). `docs/hld.md` §7/§7a has the remaining work and the Graph behaviours found
live; `docs/exploratory-testing.md` the exploratory findings. Repo secrets
`SHAREPOINT_*` must be set for the CI live job. First release: v2026.10.16;
the release and community-extensions procedure is `docs/RELEASE.md`.
