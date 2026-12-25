# duckdb-sharepoint — high-level design

## 1. Purpose

Register a `sharepoint://` virtual filesystem in DuckDB backed by **Microsoft
Graph**, so every path-taking DuckDB surface (`read_parquet`, `read_csv`,
`COPY`, `glob`, DuckLake `DATA_PATH`) can address a SharePoint / OneDrive
document library directly. The design mirrors the sibling
[`duckdb-gdrive`](https://github.com/DataZooDE/duckdb-gdrive); this document
records only where SharePoint differs and what remains to implement.

## 2. Why this extension exists

escurel's `LaneStore` has a DuckDB-VFS backend (`duckvfs`) that speaks no
provider API — it issues scheme-generic SQL (`read_blob`, `glob`, `write_blob`,
`remove_file`, `move_file`, `file_size`) and lets DuckDB dispatch on the URL
scheme. It already runs on `gdrive://`. Pointing it at `sharepoint://` needs a
DuckDB `FileSystem` registered for that scheme — this extension — plus the same
four mutation SQL functions, which ship here verbatim from gdrive.

## 3. What Graph makes simpler than Drive

| concern | Google Drive (gdrive) | Microsoft Graph (here) |
|---|---|---|
| path → object | **no path addressing**; one `files.list` per segment; needs a path→id cache (the project's biggest risk, `R-1`) | **native**: `/drives/{id}/root:/{path}` resolves in one call — **no cache needed** |
| duplicate names | allowed; needs `R-4` disambiguation to an `id:` form | **forbidden** by SharePoint; `R-4` does not arise |
| content addressing | `files/{id}?alt=media` | `/items/{id}/content` (302 → pre-authed URL), honours `Range` |
| version tag | `headRevisionId` | `cTag` (content tag; `eTag` also moves on metadata edits) |
| write | streamed through a resumable session, published on close | same, over a `deferCommit` **upload session** |

The net effect: this filesystem is materially smaller than gdrive's. There is
no `sharepoint_path_cache.*`, no `DisambiguatePath`, and `Glob`/`ListFiles` map
straight onto `/children`.

## 4. Addressing

```
sharepoint://Finance/2026/actuals.parquet   -> /drives/{drive}/root:/Finance/2026/actuals.parquet
sharepoint://id:01ABCDEF                     -> /drives/{drive}/items/01ABCDEF
```

Which drive (and site) is a property of the **secret** (`DRIVE_ID`, or
`SITE_ID` → the site's default document library via `/sites/{id}/drive`), never
of the URI — so a corpus is portable across tenants by swapping the secret.
Parsing lives in the pure `sharepoint_uri.*` and is unit-tested.

## 5. Authentication (`sharepoint_auth.*`)

App-only **client credentials** is the default and the escurel path:

```
POST {login}/{tenant}/oauth2/v2.0/token
  grant_type=client_credentials & client_id & client_secret
  & scope=https://graph.microsoft.com/.default
```

Tokens are cached in-process keyed by a **SHA-256 fingerprint of the
credential material** (provider, tenant, client id/secret, refresh token,
scope, login endpoint) — never by the secret's name, which a recreated or
per-connection secret can reuse with different credentials. The block cache
and the move same-drive check key on a fingerprint of credentials + Graph cloud
+ drive. File handles hold a `TokenSource`, not a token, so a long scan or an
ATTACHed database re-mints before expiry (and once on an unexpected 401). The
Graph and login endpoints are session settings, so only Microsoft cloud hosts
over https are accepted. A `config` secret with a bare `ACCESS_TOKEN` is used
as-is; with a `REFRESH_TOKEN` it uses the `refresh_token` grant
(`CLIENT_SECRET` optional — a public-client token refreshes without one).

### 5.1 Delegated (user) auth — `device_code` / `authorization_code`

Both providers are **public clients** of the Microsoft identity platform v2: an
Entra app with *Allow public client flows* enabled (device code) and/or an
`http://localhost` *Mobile and desktop applications* redirect (authorization
code; Entra ignores the port on a localhost redirect), with the delegated
`Files.ReadWrite.All`, `Sites.ReadWrite.All` and `offline_access` permissions
consented. There is no `CLIENT_SECRET` option. `TENANT_ID` defaults to
`common`. `CLIENT_ID` will default to a DataZoo app on the global cloud; none is
registered yet (`kDefaultPublicClientId` is empty), so it is required. The
scope is `<graph>/Files.ReadWrite.All offline_access` when the tenant is
`consumers`, or `TENANT_ID` is omitted and no `SITE_URL` / `SITE_ID` is named.
Otherwise it defaults to
`<graph>/Files.ReadWrite.All <graph>/Sites.ReadWrite.All offline_access` for
the configured Graph cloud (`GRAPH_SCOPE` overrides; `offline_access` is what
makes Entra issue a refresh token).

```
device_code         POST {login}/{tenant}/oauth2/v2.0/devicecode  client_id & scope
                    -> print ONE line: verification_uri + user_code (stderr)
                    POST .../token  grant_type=urn:ietf:params:oauth:grant-type:device_code
                    every `interval` s (5 if absent; +5 on slow_down -- RFC 8628),
                    until success / expired_token / declined / sharepoint_device_code_timeout_seconds
authorization_code  PKCE S256 + state, browser, loopback server on REDIRECT_PORT (8020)
                    POST .../token  grant_type=authorization_code & code_verifier
```

Like gdrive, `CREATE SECRET` only stores configuration; the sign-in runs at
**first use** (so SQL never blocks at creation and creation is testable
offline). It needs a client connection (it writes the result back); an ATTACH
opener without one gets a teaching error. Afterwards the **refresh token is
written back into the secret** through the secret manager (on disk for a
`PERSISTENT` secret, redacted in `duckdb_secrets()`), and the access token is
seeded into the token cache; only the refresh token is persisted, never a
bearer token. From then on the secret is an ordinary refresh-token secret:
`MintingTokenSource` → `MintToken` → `grant_type=refresh_token` with no client
secret, exactly the `config` path. `REFRESH_TOKEN` can be passed at creation to
skip the sign-in (that is how the live suite and CI drive it).

**Write-back from inside a statement is intentional**, and guarded: the
sign-in can wait minutes for a human, so the secret is re-fetched by name and
storage first, and written only if its configuration (every field but
`refresh_token` / `refresh_token_lineage`, the provider and the SCOPE paths)
still equals the snapshot the statement started from and its refresh token is
still the one expected. A secret replaced or dropped meanwhile is left alone
(the statement still uses its tokens). Verified locally (2026-10-14): a write
from `GetAuthContext` is visible to the next open in the same statement and
survives a restart for a persistent secret, with no catalog deadlock.

**No side cache of sign-ins.** The sign-in is serialised per secret (name,
storage, provider, tenant, client id, scope, login host); a thread that waited
re-reads the secret manager and finds the refresh token the first one stored,
so a parallel scan prints one code. A secret recreated without
`REFRESH_TOKEN` — the recovery the "rejected" message teaches — really signs
in again, and a same-named secret for another user inherits nothing.

**Cache identity and rotation.** Entra issues a new refresh token on every
refresh grant. The credential fingerprint keys on the token's **lineage** —
SHA-256 of the refresh token the secret was first given (at creation or
sign-in), stored as the redacted `refresh_token_lineage` beside the token —
not on the current token, so rotation does not orphan the token cache, the
mint lock or the block-cache/same-drive identity. `MintToken` remembers the
newest rotated token per fingerprint (every later mint presents it, never a
superseded one), and `GetAuthContext` writes it back through the same guarded
write-back (best effort: a statement never fails because of it). A secret thus
stays usable past the first token's 90-day window as long as it is used.
Transport: all token requests go through `datazoo-http` (§22), without following
redirects.

Reuse: the browser launcher, the listener for the redirect, PKCE and state, the
grants and the token cache are those of the `datazoo-http` submodule. RFC 8628
is not in the library: the device-code poll is `sharepoint_delegated_flow.cpp`.
The pure parts (scopes, reply classification, polling interval, messages) are
`sharepoint_delegated.cpp`, covered by Catch2.

Errors are classified from Entra's `error` + first `error_codes` entry, never
the description: `authorization_pending`/`slow_down` keep polling;
`expired_token`, `authorization_declined`/`access_denied`, AADSTS65001
(consent), AADSTS7000218 (public client flows disabled), `invalid_grant`
(refresh token expired/revoked → sign in again), `invalid_client`/`invalid_scope`
each get a message naming the fix.

### 5.2 Refresh-token rotation for CI (`RotateRefreshToken.yml`)

The live CI job drives the delegated suite with the repo secret
`SHAREPOINT_USER_REFRESH_TOKEN` (a test user's token from
`scripts/delegated_login.py`). Entra rotates the token on every redemption and
the extension rotates it in-process, but a job cannot write a repo secret, so
the stored one would age out (~90 days unused, earlier on a policy revocation).

`.github/workflows/RotateRefreshToken.yml` runs weekly (Mon 04:23 UTC) and on
`workflow_dispatch` (with a `dry_run` input). It runs
`scripts/rotate_refresh_token.py`, which:

1. validates its inputs (the shared `delegated_login.endpoints()`), then
   redeems the token at `{login}/{tenant}/oauth2/v2.0/token`,
   `grant_type=refresh_token`, public client (no secret), scope
   `<graph>/Files.ReadWrite.All <graph>/Sites.ReadWrite.All offline_access`,
   over the same no-redirect POST as the login script; a reply that is not a
   JSON object is treated as a failure;
2. emits `::add-mask::<new token>` before any other line, checks the token's
   shape (the login script's charset), and prints only SHA-256 fingerprints;
3. writes it with `gh secret set SHAREPOINT_USER_REFRESH_TOKEN --repo …`, the
   token on **stdin** (never argv), `GH_TOKEN` = `SECRETS_ROTATION_TOKEN`. The
   `gh` child's environment is an **allowlist** (`PATH`, `HOME`, locale,
   `TMPDIR`, CA and proxy variables, plus `GH_TOKEN`/`GH_PROMPT_DISABLED`), so
   no runner token, OIDC request token or tenant credential reaches it.

It fails loudly on `invalid_grant` (the token is dead: run
`make delegated_login` as the test user, then
`gh secret set SHAREPOINT_USER_REFRESH_TOKEN --repo DataZooDE/duckdb-sharepoint`
with the token on stdin), and up front when `SECRETS_ROTATION_TOKEN` is
missing. `--dry-run` redeems and validates but writes nothing (no PAT needed).
Offline tests: `e2e/tests/test_rotate_refresh_token_script.py` (stubbed POST,
stubbed and fake-executable `gh`, the CLI as a subprocess), run with the login
script's tests by the credential-free `scripts-offline` job in `Checks.yml`, so
fork PRs cover them too.

**Where the credentials live, and why.** `workflow_dispatch` can target any
branch, and the job runs that branch's copy of the script. A branch with a
modified script must never see the PAT, which can write *every* secret of the
repo. So:

| Secret | Where | Who can read it |
|---|---|---|
| `SECRETS_ROTATION_TOKEN` | **only** the `secrets-rotation` environment | jobs on `main` (environment deployment branches: `main` only) |
| `SHAREPOINT_USER_REFRESH_TOKEN`, `SHAREPOINT_TENANT_ID`, `SHAREPOINT_DELEGATED_CLIENT_ID` | repository secrets | the rotate job and the `Checks.yml` live job (which needs them) |

The rotate job sets `environment: secrets-rotation` and also guards on
`github.ref == 'refs/heads/main'` (defence in depth: a dispatch from another
branch is skipped, never rejected half-way). A dispatch with `dry_run: true`
does not put the PAT into the step's environment at all. The refresh token
stays a repo secret, so it is exactly as exposed to same-repo branches as it
was before this workflow (the live job already reads it); only the
secrets-write PAT is fenced off.

**`SECRETS_ROTATION_TOKEN`** — `GITHUB_TOKEN` can never write secrets, so the
workflow needs its own credential. A fine-grained PAT: GitHub → Settings →
Developer settings → Fine-grained tokens → Generate new token; *Resource
owner* `DataZooDE` (the org must allow fine-grained PATs, and may require
approval); *Expiration* as long as the org allows; *Repository access* → Only
select repositories → `duckdb-sharepoint`; *Repository permissions* →
**Secrets: Read and write** (Metadata: Read-only is added automatically);
nothing else. Store it in Settings → Environments → `secrets-rotation` →
Environment secrets (deployment branches: *Selected branches* → `main`), **not**
as a repository secret. A GitHub App installation token with the same single
permission on this one repository works equally.

| PAT record | |
|---|---|
| Owner | Joachim Rosskopf (the account that created it; its removal from the org kills the PAT) |
| Expires | *record the date here when the PAT is created or renewed* |

**Failure alerting.** A failed scheduled run would otherwise notify one
person at most. The `alert` job (`needs: rotate`, `if: failure()`, its own
`permissions: issues: write`, no secret but `GITHUB_TOKEN`) opens the issue
"Delegated refresh-token rotation failed", or comments on it if one is already
open, with the run link and the two usual fixes (`invalid_grant` → re-login;
`gh` 401/403 → PAT expired or under-scoped). The secrets-bearing job keeps
`contents: read`.

**Silent stops that alerting cannot see.**
- GitHub **disables scheduled workflows in a repository with no activity for
  60 days**; the weekly run then simply stops, so no run fails and no issue is
  opened. The token then dies ~90 days after the last redemption (the last
  rotation or live run). Re-enable the workflow in the Actions tab; any push
  to the repo resets the 60-day clock.
- An **expired PAT** does fail the run (gh 401) and is alerted, but only on the
  next weekly run; renew it before the date in the table above.

**Race with the live job, checked live (2026-10-14).** Entra does *not* revoke
a refresh token when it is redeemed: the same stored token, redeemed twice in a
row by `--dry-run`, succeeded both times and returned a different rotated token
each time. So a live job that read the secret before a rotation wrote it keeps
a working token, and the rotation never invalidates a token in flight. The
`rotate-refresh-token` concurrency group stops two rotations overlapping. What
does revoke every token of the lineage: a password reset, an admin "revoke
sessions", a Conditional Access change, or 90 days without any redemption.

## 6. Read / write / mutate (`sharepoint_client.*`, `sharepoint_filesystem.*`)

- **Read** — ranged `GET /items/{id}/content`. A shared block cache (as in
  gdrive, amortising per-request latency over larger blocks) is *declared*
  (`sharepoint_block_size_bytes`) but not yet implemented; reads are exact
  ranges for now.
- **Write** — streamed (see §7 item 6a): the handle holds at most one chunk;
  a single `PUT .../content` on `Close()` for files ≤
  `sharepoint_upload_chunk_bytes`, a `deferCommit` upload session fed chunk
  by chunk for larger ones. Positional writes and `Truncate`/`Trim` throw
  (Graph replaces whole files).
- **Delete** — `DELETE /items/{id}` (recycle bin; `Prefer: permanent-delete`
  behind `sharepoint_permanent_delete`).
- **Move** — `PATCH /items/{id}` with `parentReference` + `name`. Not atomic —
  documented, as in gdrive.
- **Glob / list** — `GET .../children` with `@odata.nextLink` paging.

## 7. Remaining work (the honest TODO list)

1. ~~**Compile against a pinned DuckDB submodule.**~~ **Done (2026-08-05).**
   Pinned **duckdb `v1.4.5`** (latest 1.4 LTS — the line `extension_config.cmake`
   is written for) and **extension-ci-tools `v1.4-andium`**; vcpkg at the
   `MainDistributionPipeline.yml` commit. The scaffold compiles clean and both
   test layers pass (pure Catch2 green; live SQL skips via `require-env`).
   `scripts/check_duckdb_pin.sh` now asserts the tag. The `FileSystem` /
   `SecretManager` / `FileOpener` signatures all matched the scaffold as
   written; only two build wiring fixes were needed, both worth remembering:
   - **picojson** — the vcpkg port (≥1.3.0) installs the header at
     `include/picojson/picojson.h`, but the sources spell it `<picojson.h>`
     (as gdrive does). `CMakeLists.txt` now `find_path`s the subdir and adds it
     to the include path, rather than rewriting every `#include`.
   - **`FileOpener`** — `file_system.hpp` only forward-declares it, so calling
     `FileOpener::TryGetClientContext` needs an explicit
     `#include "duckdb/common/file_opener.hpp"` (added to `sharepoint_filesystem.cpp`).

   The submodule **gitlinks** are recorded in the pin commit (they were
   direct-cloned into place first), and `MainDistributionPipeline.yml` is
   aligned to the same pins (`duckdb_version: v1.4.5`, the reusable workflow ref
   and `ci_tools_version` both the v1.4-andium commit `1f04702`).
2. ~~**Resumable upload session** (`PutContent`, large-file branch).~~
   **Implemented (2026-08-05); verified live 2026-10-10.** After
   `createUploadSession`, the `uploadUrl` is sent as it is and with
   **no** auth header. Chunks are `NormalizeUploadChunkSize`d down to a 320-KiB multiple,
   each PUT carries a `Content-Range`; 202 advances, and a transport/5xx/429
   failure resumes from the session's `nextExpectedRanges` (`ParseRangeStart`,
   `QueryUploadSession`) for up to `kMaxUploadChunkRetries` attempts. The
   four pure helpers live in `sharepoint_upload.*` and are Catch2-tested; the
   PUT loop is in `sharepoint_client.cpp`. Since 2026-10-14 the session is fed
   by the streaming write path (6a), not by a whole-file buffer.
3. ~~**Block cache** for reads (`sharepoint_block_size_bytes`), single-flight per
   block, identity-keyed.~~ **Implemented (2026-08-05); verified live 2026-10-10.**
   `SharepointBlockCache` (`sharepoint_blockcache.*`, pure — the byte fetch is
   injected) serves reads from fixed-size blocks: a ranged GET pays a round trip
   regardless of size, so a Parquet scan's many small adjacent reads collapse
   onto a few cached blocks. Single-flight per block (a per-block load mutex, so
   concurrent readers of one block share one fetch), byte-bounded LRU eviction,
   and process-wide (the FileSystem is one object for the DatabaseInstance). Keys
   are `identity | item-id | cTag`, so it is never a cross-tenant or stale-version
   hit. `FileSystem::Read` routes through it, supplying a fetch backed by
   `GraphClient::ReadRange`; `sharepoint_block_size_bytes = 0`, or an
   out-of-bounds read, falls back to the exact-range path. The block math and the
   cache (fetch-count, hit, and LRU-eviction behaviour) are Catch2-tested with a
   synthetic fetcher; the concurrency is single-flight by construction but only
   single-thread-tested here, and no cache has run against a live tenant.
4. ~~**Recursive `**` glob** across folders (currently one folder level).~~
   **Implemented (2026-08-05); verified live 2026-10-10.** `Glob()` now walks
   the folder tree: `*`/`?` match within a segment, `**` matches zero or more
   whole levels, and only files are emitted (a trailing `**` yields every file
   beneath the folder). A fully literal path keeps its one-`Stat` fast path. The
   walk itself is a pure matcher (`GlobFiles` in `sharepoint_glob.*`, driven by
   an injected lister and unit-tested over a synthetic tree, each folder listed
   at most once); `FileSystem::Glob` only adapts the lister to
   `GraphClient::ListChildren`. Live proof (a real nested library) is owed to
   the §7.5 harness. Note: `GlobFiles` is deliberately called qualified —
   `FileSystem` has a same-named member that would otherwise shadow it.
5. **Live SQL suite** (`test/sql/live/`, `make test_live`) against a real
   tenant. **SQL layer scaffolded (2026-08-05); a Python e2e harness (fixtures,
   API-call-count assertions) is still owed.** `test/sql/sharepoint.live.template`
   (committed, placeholders only) exercises the full surface end to end: the
   write/read/size round trip, idempotent `remove_file`, `COPY`→`read_parquet`,
   the **>1-chunk resumable upload** (§7.2, forced by `SET
   sharepoint_upload_chunk_bytes=327680` + a 900 KB blob), the **nested `**`
   glob** (§7.4), and `move_file`. `scripts/run_live_tests.sh` substitutes the
   run's real ids into the git-ignored `test/sql/live/` (scrubbed on exit) and
   runs it through `build/release/test/unittest`. Verified end to end with dummy
   credentials: it materialises, loads, parses, and **fails loudly** at the first
   Graph call — a real tenant is all that is missing.
   - **Gotcha worth keeping:** DuckDB's sqllogictest runner defaults to
     `ignore_error_messages = {"HTTP", "Unable to connect"}` and *skips* any test
     whose error contains them. Our Graph errors read `HTTP <status>`, so without
     intervention every real failure would be a false green. The template resets
     the list to a never-matching sentinel (`set ignore_error_messages
     __sharepoint_never_ignore__`) so failures fail.
6. **`authorization_code` / `device_code`** delegated providers via the
   `datazoo-http` submodule. **Implemented (2026-10-14), §5.1.** Proven live
   so far: the real `/devicecode` request + RFC 8628 polling and the delegated
   refresh-error path (app-only app registration). *Open:* the end-to-end user
   round trip (`sharepoint_delegated.live.template`, `e2e/tests/test_delegated.py`)
   needs the `duckdb-sharepoint-delegated` app and a refresh token from
   `scripts/delegated_login.py`; the human device-code round trip is
   `e2e/tests/test_delegated.py::test_interactive_device_code_round_trip`
   (`SHAREPOINT_INTERACTIVE=1 ... pytest -s -k interactive`); an interactive
   `authorization_code` sign-in has only been exercised up to the browser
   launch. Rotated refresh tokens are written back (§5.1); a secret unused for
   ~90 days still needs a new sign-in. The CI repo secret
   `SHAREPOINT_USER_REFRESH_TOKEN` is rotated weekly by
   `RotateRefreshToken.yml` (§5.2), once `SECRETS_ROTATION_TOKEN` exists in
   the `secrets-rotation` environment.
6b. **DNS and the deadline.** The caller no longer waits for the resolver: the
   request runs on a thread of its own, and a cancelled one is left behind.
6a. ~~**Streaming writes.**~~ **Implemented and verified live 2026-10-14**
   (crew round 3, F6). The write handle holds a pure `ChunkedUploadBuffer`
   (`sharepoint_upload.*`, Catch2-tested) of at most one chunk. A file that
   never outgrows it is one `PUT` on close. The first byte past one chunk opens
   an upload session with **`deferCommit: true`** and every full chunk is `PUT`
   to the verbatim `uploadUrl` with `Content-Range: bytes a-b/*` as it fills;
   close sends the last chunk with the total, then `POST`s the empty-body
   commit, which is what publishes the file. A full chunk is sent only once
   MORE bytes arrive, so the final chunk is never empty and a file of exactly
   one chunk never opens a session. Per-chunk retry with the shared backoff,
   resuming from `nextExpectedRanges` (a `416` after a lost `202` is resynced
   the same way); a lost commit reply is recognised by size + changed eTag. A
   failed chunk or close, or a handle destroyed without a successful close (a
   `COPY` whose query errored mid-stream), `DELETE`s the session; a failed
   close throws. Counters: `upload_chunk`, `upload_commit`, `upload_abort`,
   high-water mark `upload_buffer_peak`. Measured: a 373 MiB `COPY` peaks at
   ~120 MiB RSS (local-disk `COPY` of the same: ~105 MiB), against ~520 MiB
   buffered. Live: `sharepoint.live.template` §4b, e2e
   `test_streaming_writes.py` (incl. the destination folder deleted
   mid-stream: the `COPY` fails with a 404 and nothing is left).
7. **CI**: ~~wire `MainDistributionPipeline.yml` to the DuckDB extension-ci-tools
   reusable workflow~~ **done**, plus **erpl.io deployment wired (2026-08-06)** —
   `_extension_deploy.yml` + `scripts/extension-upload.sh` ported from the
   sibling anofox-statistics, with a `duckdb-lts-deploy` job (gated to
   `main`/`v*` tags so PRs never need OIDC) publishing to the erpl.io bucket, so
   users can `INSTALL sharepoint FROM 'http://get.erpl.io'` (DuckDB `-unsigned`).
   Two org-side prerequisites must be granted for the deploy to succeed: the
   repo variable `DEPLOY_S3_BUCKET`, and adding `DataZooDE/duckdb-sharepoint` to
   the trust policy of the `ErplGithubOicdRole` IAM role. Still open: the
   community-extensions submission, and a signing key (`DUCKDB_EXTENSION_SIGNING_PK`)
   if a signed build is ever wanted.

8. **Excel workbooks (#50, #52).** Read side implemented 2026-11-02:
   `read_excel_table` / `read_excel_range` (§9). Open: verified live in CI
   (`test/sql/sharepoint_excel.live.template`, `e2e/tests/test_excel_workbook.py`).
   Write side implemented 2026-11-02: `COPY ... (FORMAT excel_table|excel_range)`
   (§9.1); `OVERWRITE` replaces a table's rows / clears a range first
   (2026-11-02). 1904 date system detected (2026-11-03, #64).
9. **SharePoint lists (#49).** Read side implemented 2026-11-02:
   `read_sharepoint_list` (§10). Open: verified live (e2e, which needs the
   app's Sites.Manage.All to create its fixture lists once); multi-choice and
   person columns untested live; filter pushdown on indexed columns. Write
   side implemented 2026-11-02: `COPY ... (FORMAT sharepoint_list)` (§10.1).

## 7a. Discovered on the first live runs (2026-10-10)

Things the Graph docs do not tell you, each found against a real tenant and
each guarded by a test so it is not rediscovered:

- **Signed URLs must be sent byte for byte.** `GET .../items/{id}/content`
  302s to `https://<tenant>.sharepoint.com/.../download.aspx?UniqueId=..&
  Translate=false&tempauth=..&ApiVersion=2.0`; the upload session's
  `uploadUrl` has the same shape. SharePoint validates the query string AS
  SENT: re-encoding it is fine, but **any reordering is a 401**. cpp-httplib
  0.27 (bundled with DuckDB 1.5) parses a request query into a key-sorted
  `std::multimap` and re-serialises it; `datazoo-http` sends the target as
  written. The download host also accepts
  the request with or without the Graph bearer; we never send it there.
- **The download host is not reachable with a Graph token directly** —
  `/_api/v2.x/drives/.../content` on the tenant host is a 401 for a
  `graph.microsoft.com` audience token, so the redirect is unavoidable.
- **`Prefer: permanent-delete` is ignored** on SharePoint drives (the item goes
  to the recycle bin). Permanent deletion is `POST .../items/{id}/permanentDelete`.
- **DuckDB's COPY moves a `tmp_` file onto the final name**, so a move must send
  `?@microsoft.graph.conflictBehavior=replace`, or every re-run of a COPY is a
  409 `nameAlreadyExists`.
- **SharePoint forbids `" * : < > ? / \ |` in names** (Graph answers 400). JSON
  bodies are still built with picojson; the legal "hostile" set (`' # % + & ;
  { }`, spaces, non-ASCII) round-trips and is in the live suite.
- **DuckDB 1.5's Parquet reader calls `GetLastModifiedTime`**; it is served from
  `lastModifiedDateTime` (RFC 3339).
- **`/devicecode` answers for a confidential app too** (2026-10-14): the
  app-only registration gets a code (`verification_uri`
  `https://login.microsoft.com/device`, `expires_in` 900, `interval` 5, numbers
  as JSON integers) and polling returns `authorization_pending` (AADSTS70016).
  That is what lets the live suite prove the device-code path without a human.
  A malformed refresh token is `invalid_grant` AADSTS9002313; a malformed device
  code `invalid_grant` AADSTS7000014.
- **App-only writes are attributed to a pseudo-user "SharePoint-App"**
  (`lastModifiedBy.user.displayName`), next to `application: Microsoft Graph`.
  "Has a `user`" therefore does not prove a delegated write; the e2e test
  checks the name.

Found while building streaming writes (2026-10-14):

- **An upload session refuses an unknown total — unless it is `deferCommit`.**
  `Content-Range: bytes 0-327679/*` is a `400 invalidRequest` ("Content-Range
  must include a total length") on a normal session, and accepted (`202`) on a
  session created with `"deferCommit": true`. With `deferCommit`, even the
  final chunk answers `202` with `nextExpectedRanges: []`; the item appears
  only on `POST <uploadUrl>` (empty body), which answers `201` (new) / `200`
  (replaced) with the driveItem. Non-final chunks need not even be 320-KiB
  multiples under `/*`, but we keep the rule.
- **A NEW file shows a 0-byte placeholder while its session is open** — `GET
  /root:/path` finds it (size 0) from `createUploadSession` on; a folder
  listing does not. `DELETE <uploadUrl>` (`204`) removes it. An EXISTING file
  keeps its old content and size until the commit, and is untouched by a
  discarded session.
- **DuckDB's own failure cleanup removes the COPY target.** A `COPY` that fails
  calls `TryRemoveFile` on every file it created; with `USE_TMP_FILE false`
  that is the real target, so an overwrite that fails mid-stream deletes the
  old file — exactly as on local disk. With the default tmp-file staging, the
  old file survives.

- **The `uploadUrl` is on the tenant's SharePoint host, and is allow-listed.**
  Observed live (2026-10-14, global cloud, app-only and delegated): a
  SharePoint document library's session URL is
  `https://<tenant>.sharepoint.com/[sites/<site>/]_api/v2.0/drives/<drive>/items/<item>/uploadSession?<signed query>`
  and a OneDrive for Business drive's is
  `https://<tenant>-my.sharepoint.com/personal/<user>/_api/v2.0/drive/items/<item>/uploadSession?<signed query>`
  -- https, no port, no userinfo, one host label in front of `sharepoint.com`.
  The query carries `guid`, `overwrite`, `rename`, `dc` and the `tempauth`
  credential. The chunk `PUT`s, the state `GET`, the commit `POST` and the
  discard `DELETE` (`204`) all go to that same URL. Since it is sent without a
  bearer and the URL alone authorises the write, `IsAllowedUploadUrl`
  (`sharepoint_identity.*`, Catch2-tested) refuses any URL off the cloud's
  SharePoint suffix before it is stored -- so no chunk, commit or `DELETE`
  can reach it -- with an
  `InvalidInputException` naming only the origin, never the query string.
  Rules: `https://`, an authority that is exactly `<label>.<suffix>` (label of
  letters, digits and `-`; so no userinfo, no port -- not even `:443` -- no IP
  literal, no trailing dot, no deeper subdomain), where the suffix follows
  `sharepoint_graph_endpoint`, per Microsoft's documented SharePoint Online
  endpoints:
  `graph.microsoft.com` -> `sharepoint.com`
  ([worldwide](https://learn.microsoft.com/en-us/microsoft-365/enterprise/urls-and-ip-address-ranges));
  `graph.microsoft.us` (GCC High) -> `sharepoint.us`
  ([GCC High](https://learn.microsoft.com/en-us/microsoft-365/enterprise/microsoft-365-u-s-government-gcc-high-endpoints));
  `dod-graph.microsoft.us` -> `sharepoint-mil.us`
  ([DoD](https://learn.microsoft.com/en-us/microsoft-365/enterprise/microsoft-365-u-s-government-dod-endpoints));
  `microsoftgraph.chinacloudapi.cn` -> `sharepoint.cn`
  ([21Vianet](https://learn.microsoft.com/en-us/microsoft-365/enterprise/urls-and-ip-address-ranges-21vianet)).
  Only the global cloud is verified live; the national suffixes are from those
  docs alone.
  **What is accepted, plainly: ANY tenant's host on the cloud's SharePoint
  suffix** -- `other-tenant.sharepoint.com` passes for a `contoso` drive (a
  Catch2 case records this). The check pins the cloud, not the tenant: it
  stops non-SharePoint hosts, other clouds, userinfo / port / IP-literal
  tricks and look-alike domains. That the label is *our* tenant rests on the
  uploadUrl arriving in a TLS reply from the allow-listed Graph host -- the
  same trust root as every other Graph answer. Exact-host pinning is **future
  work**: it needs a host source independent of that reply (the drive's
  `webUrl` comes from the same Graph reply, so it adds nothing), i.e. an
  admin-scoped setting, never a session setting.
  The sender's URL parser (`datazoo::http::ParseUrl`) and the
  allow-list both end the authority at the first `/`, `?` or `#`; a Catch2
  case asserts that for every allowed URL the sender reaches exactly the
  checked host on 443. The refusal text (`UploadUrlRefusalMessage`) is pure
  and Catch2-tested never to carry the path, query or userinfo. **Gap:** the
  refusal path in `GraphClient` itself has no live test -- with no mocks, a
  real tenant never hands out a non-matching uploadUrl, and pointing
  `sharepoint_graph_endpoint` at another cloud fails at token / Graph level
  before any session is opened. The DoD list also names `*.dps.mil`, which is not a tenant
  SharePoint host and is not allowed. **Custom (vanity) SharePoint domains are
  refused**: Graph hands out the tenant's `*.sharepoint.<cloud>` host for every
  drive we have seen, and allowing an arbitrary domain would defeat the check.
  A tenant that ever gets one sees a clear refusal (nothing is uploaded, the
  write fails) and it would need an explicit, admin-scoped opt-in -- not a
  session setting, which any SQL user can change. The `/content` download
  redirect is a read (no file content leaves the client) and is not covered.

Residuals of streaming writes, accepted and recorded (crew review 2026-10-14):

- **Discarding a session is one best-effort `DELETE`** (10 s timeout, one
  retry on transport error / 5xx), and it can run from the write handle's
  destructor while a failed `COPY` unwinds -- so a failed `COPY` can wait up
  to ~20 s for it. If it still fails, the session lingers until Graph expires
  it, and for a NEW file so does its 0-byte placeholder. `upload_abort` counts
  only discards that took.
- **A retried `createUploadSession` whose first reply was lost** may leave an
  orphaned session (and placeholder) behind. Not verified live.
- **Lost commit reply**: recognised by size + a changed **cTag** (the content
  tag); a concurrent writer of exactly the same size in that window is the
  remaining ambiguity. A 200/201 commit is success whatever its body says.
- **Memory**: the pending chunk is the only copy -- a chunk is sent
  straight from it (`body_source`), never copied into a request -- and it grows with what was written (a small file never
  allocates a whole chunk).
- **Seek on a write handle** to anywhere but the current position throws and
  marks the write failed (nothing is published). No DuckDB writer is known to
  do it; it is refused rather than allowed to desync the stream.


### Discovered on the first live runs of the workbook and list features (2026-11-02)

- **Excel for the web keeps a workbook it has opened locked.** A `DELETE` of
  the item right after workbook-API writes got HTTP 423 (`notAllowed`,
  "resource ... is locked"). The live suite therefore leaves its run folder to
  the nightly sweep (`LIVE_EXCEL_ROOT`, 24 h). An open session holds the lock
  longer, so a COPY that fails after `createSession` closes the session
  (`~ExcelWriteGlobalState`; until 2026-11-13 only a failure during init did,
  and a COPY that failed mid-stream left the workbook locked for minutes).
- **`createSession` answers a transient HTTP 504 (`UnknownError`).** It is
  retried like a read; a duplicate session after a lost reply is harmless
  (it expires unused).
- **A table or worksheet created in a workbook session is not at once
  visible outside it** (2026-11-03, both seen in live CI): after
  `tables/add` (or `worksheets/add`) and `closeSession`, a sessionless read
  got 404 `ItemNotFound`. A COPY that creates either now polls it until it is
  visible (bounded; the rows are written either way).
- **A missing workbook table is a 404 `ItemNotFound`**, with the message in
  the tenant's language ("Die angeforderte Ressource ist nicht vorhanden."),
  so tests match the name we put in the message, never Graph's text.
- **Read windows hold whole rows**: at 20,000 cells and 6 columns a window is
  3,333 rows, so 10,000 rows take four requests, not ⌈60,000 / 20,000⌉ = 3.
- **Creating a list needs `Sites.Manage.All`.** With only `Sites.ReadWrite.All`
  (application), `POST /sites/{id}/lists` is 403 `accessDenied`; reading and
  writing items is not. Only the e2e fixtures create lists.
- **Concurrent live runs share the suite's fixed paths.** CI concurrency is
  per branch, so several PRs run against the tenant at once; four re-runs
  started together made one run's `big.bin` disappear under another
  (404 `itemNotFound` on a read by id). Not a product bug -- stagger re-runs,
  and give new suites run-unique paths (`@RUN_ID@`), as the Excel suite does.
- **DuckDB's xlsx writer finishes its file after COPY's tmp_ move**
  (2026-11-04, #96). `COPY ... (FORMAT xlsx)` over an existing file writes
  `tmp_<name>`; DuckDB moves it onto the target, and the writer writes the
  rest of the zip only when its state is destroyed, afterwards (fine on a
  local disk: a renamed file keeps its writes). Here a file is published on
  close, so the move found no source; publishing the open handle before the
  move published a truncated zip and the later writes aborted. Not fixable
  in the filesystem: overwrite with `USE_TMP_FILE false` (documented, and
  what the e2e test does).
- **SharePoint rewrites an uploaded Office file** (2026-11-05, #104): a
  1917-byte .docx uploaded through Graph was 9573 bytes when listed later --
  SharePoint embeds its document properties (property demotion) into Office
  files. Its text and tables are unchanged, but size and hash are not the
  bytes sent: never compare an Office file in SharePoint with its upload by
  size or content hash.
- **An item's permissions, as listed** (2026-11-04, #98): for a file in a
  fresh folder, `GET /items/{id}/permissions` (app-only) gave the site's
  groups (owner / member / visitor, as `group` and `siteGroup`) with **no
  `inheritedFrom`**, although the file inherits them, and the organization
  link just created **without `link.webUrl`**. So `granted_by` is `direct`
  for them and `link_url` NULL -- what Graph says, not what the docs suggest.
- **An ungranted site under Sites.Selected: 403 or 404?** Not settled yet
  (#70). The first required run got 404 `itemNotFound` for
  `SHAREPOINT_UNGRANTED_SITE`, but the full-permission app got the same 404:
  the site did not exist at that path. `ResolveSite` puts the grant hint on
  a site 404 as well as on the 403, and the e2e test first resolves the site
  with the full-permission app, so a missing site fails as such. Record the
  real answer here once the test passes.
- **Delegated-app setup failures**, met recreating the public-client app for
  #47: `AADSTS700016` (client ID and tenant from different places -- take both
  from the app's Overview page), `AADSTS7000218` (*Allow public client flows*
  off; it must be switched on *and saved*), `AADSTS50173` (the stored refresh
  token expired; `make delegated_login` again).

- **Checked against duckdb-gdrive's review, 2026-11-07.** A crew review and
  exploratory testing of the sibling found bugs in code shaped like ours;
  each was checked here, live, red first:
  - A write onto a FOLDER's name is refused by Graph -- an upload answers
    `501 notSupported` ("Cannot upload content to an item representing a
    folder"), a move `409 nameAlreadyExists`, even with
    `conflictBehavior=replace`. Not data loss here (in gdrive it was); the
    error now says "is a folder".
  - The delta reports a renamed or moved FOLDER, not its children, whose
    paths then go stale in a mirror. `sharepoint_changes` lists a changed
    folder's subtree (by id: the delta can describe a folder at a path it has
    since left, and that path 404s).
  - A drive-wide delta filtered by path drops a move OUT of the folder, so a
    mirror kept the moved file. `outside := true` reports it, and a folder
    moved out with its subtree, as path-less deletes. An ANCESTOR of the
    watched folder also appears in the delta (its children changed) and must
    be skipped: walked as "moved out", it deleted the folder's own files from
    the mirror -- caught by the mirror test.
  - `sharepoint_permissions` over a glob saw files only; a folder shared
    with everyone escaped an audit. `read_sharepoint_files` returned zero rows
    for a missing path and the CURRENT metadata under a `?version=` path.

## 8. Two-actor note

The extension binary is built and released from **this** repo (ghcr / the
community-extensions registry). escurel consumes it purely as a config change:
`ESCUREL_STORAGE_DUCKVFS_ROOT=sharepoint://…`, a `sharepoint` secret, and the
built `sharepoint.duckdb_extension` path — no escurel code change once the
`duckvfs` config is generalised to scheme-agnostic secret params (a small,
separately-tracked escurel PR).

## 9. Excel workbooks: `read_excel_table` / `read_excel_range` (#50)

Decided 2026-11-02 (#52): Excel before lists; **in this extension**, as table
functions beside `sharepoint://` over the same secret, auth and Graph client --
the filesystem's behaviour is untouched; **names as proposed in #50**.

`sharepoint://` already reads a saved `.xlsx` as bytes (the `excel`
extension's `read_xlsx` over the filesystem). These functions read the
**workbook API** instead -- what Excel for the web holds now, by table name or
address, without downloading the file -- which is what writing back (next
step) needs too.

- **Addressing.** The first argument is a `sharepoint://` path (scheme
  optional) or `id:<itemId>`, resolved with one stat to the item id; then
  `/drives/{d}/items/{id}/workbook/...`. Sessionless: each call opens the
  saved workbook. A non-persistent session would be faster for many windows
  but is one more call and a session to close; not needed yet.
- **Calls.** A table: `tables/{name}/headerRowRange?$select=values` (column
  names -- unique in an Excel table), `tables/{name}/dataBodyRange?$select=address`,
  then the rows. A range: the address as given, or for a bare sheet
  `worksheets/{s}/usedRange(valuesOnly=true)?$select=address`. Rows are read as
  `worksheets/{s}/range(address='A2:F5001')?$select=values,valueTypes,numberFormat`
  in windows of at most 20,000 cells (`kCellsPerRequest`): Graph rejects or
  times out on very large range requests. Counted as `workbook` in
  `sharepoint_stats()`; a small table is 1 stat + 3 workbook calls.
- **Whole read at bind.** Column types depend on every row, so bind reads the
  range and keeps the cells; the scan only converts. Fine for the sizes Excel
  is used at (tested at 10,000 rows); a sheet of millions of cells belongs in
  Parquet.
- **Types** (pure, `sharepoint_excel.*`, Catch2): booleans -> BOOLEAN; numbers
  by number format -- date-only -> DATE, date+time -> TIMESTAMP, time-only ->
  TIME, plain integral -> BIGINT, else DOUBLE, dates mixed with plain numbers
  -> DOUBLE; anything mixed with text -> VARCHAR. Dates are 1900-system
  serials (with Lotus' phantom 1900-02-29), rounded to the millisecond. Error
  cells (`#DIV/0!`) are NULL in a typed column. `all_varchar := true` reads
  text, dates as ISO text. A workbook in the 1904 date system (old Mac
  Excel) has serials 1462 days smaller; the workbook API does not say which
  system a workbook uses, so `xl/workbook.xml` is read for
  `<workbookPr date1904="1">` by three ranged reads (the zip's end record,
  its central directory, the entry), inflated through DuckDB's gzip decoder
  in a gzip frame (miniz itself is not exported to a loadable extension).
  Reads add the offset and writes take it off; anything unexpected in the
  zip means the 1900 system, never an error (#64).
- **Header.** A table's header row; for a range the first row unless
  `header := false`. Empty names become `column<N>`, duplicates get `_2`
  (case-insensitive, as DuckDB names are).

### 9.1 Writing back: `COPY ... (FORMAT excel_table | excel_range)`

```sql
COPY (SELECT ...) TO 'Finance/plan.xlsx' (FORMAT excel_table, TABLE 'Forecast');   -- append; create if missing
COPY (SELECT ...) TO 'Finance/plan.xlsx' (FORMAT excel_range, RANGE 'Out!B2');     -- overwrite from B2
```

- **In place, never by replacing the file.** Writes go through the workbook
  API inside one `createSession` (`persistChanges: true`) per COPY, so people
  can keep the workbook open in Excel. Nothing ever uploads or renames the
  `.xlsx`.
- **Why the public formats are a rewrite.** DuckDB's COPY TO an *existing*
  target defaults to `USE_TMP_FILE`: the writer is handed `tmp_<name>` and the
  operator `MoveFile`s it over the target at the end (bind_copy.cpp: the
  default is "file exists and not a known remote prefix" -- and
  `sharepoint://` is not one). For a workbook that rename would be our
  filesystem moving `tmp_plan.xlsx` over `plan.xlsx`. So `excel_table` /
  `excel_range` carry only `CopyFunction::plan` (the hook DuckDB's own JSON
  writer uses): it copies the statement, sets `USE_TMP_FILE false` plus a
  private marker option, points FORMAT at `__sharepoint_excel_table|range`,
  and calls `Binder::Bind` again. The internal writers refuse to bind without
  the marker (the binder strips `USE_TMP_FILE` itself before `copy_to_bind`),
  and an explicit `USE_TMP_FILE true` is refused. Same hook and option flow on
  1.5.6 and 2.0 (2.0's options are keyed by Identifier).
- **A failed COPY keeps the workbook.** On v1.5.6 a failed COPY's cleanup
  (`CopyToFunctionGlobalState`'s destructor) calls `TryRemoveFile` on the
  target, which for these writers is the user's workbook. The writer's global
  state registers its target (`InPlaceCopyTarget`), and
  `SharepointFileSystem::TryRemoveFile` refuses a registered path. The state
  is a member of the operator's state, so it is still alive while the
  destructor body runs. A bare target gets `sharepoint://` in the rewrite, so
  that cleanup is routed here and not to the local filesystem. 2.0's
  `copy_output_lifecycle.cpp` already keeps targets that existed before the
  COPY.
- **excel_range.** The block starts at RANGE's top-left cell (A1 for a bare
  sheet); a missing sheet is created (`worksheets/add`). `HEADER` (default
  true) writes the column names first. Rows go out as `PATCH .../range(...)`
  in windows of <= 20k cells, in query order (`REGULAR_COPY_TO_FILE`: one
  writer). Cells beyond what is written are left as they were.
- **excel_table.** An existing table: COPY columns are matched to the table's
  columns **by name** (case-insensitive, any order); one not in the table is
  an error that lists the table's columns, a table column not in the COPY
  stays empty. Rows go out as `POST tables/{name}/rows/add`. A missing table
  is created: on the sheet named by `SHEET` (default: the table's name),
  created if missing and refused if it already holds data, the header and
  rows written as a range, then `tables/add` + a rename.
- **Values.** Numbers and booleans as such; NULL and non-finite numbers clear
  the cell. DATE / TIMESTAMP / TIME go out as serials with a number format
  (`yyyy-mm-dd`, `yyyy-mm-dd hh:mm:ss`, `hh:mm:ss`) so they read back typed;
  for an appended table block the formats are a second PATCH over the new
  rows. Text is written with a leading apostrophe (`ExcelTextInput`): Graph
  sets values *as if typed*, so `=1+1` would become a formula and `00123` a
  number. Other types are written as their text. TIMESTAMPTZ is written in
  UTC. Excel keeps 15 significant digits.
- **OVERWRITE.** COPY's own `OVERWRITE` (a file option the binder would
  consume) is carried past it by the rewrite as a private option, so it never
  reaches DuckDB's file handling; `OVERWRITE_OR_IGNORE` and `APPEND` are
  refused. `excel_table` + OVERWRITE replaces an existing table:
  `tables/{name}/range` (its address, header included), `convertToRange`,
  `clear` (`applyTo: All`) of those cells, then the create path from the old
  top-left cell -- same name and place, the COPY's columns, Excel's default
  table style. `excel_range` + OVERWRITE first clears (`applyTo: Contents`,
  formatting kept) everything from the anchor down and right within the
  sheet's used range (`ExcelClearRegion`, pure), so a shorter rewrite leaves
  no stale rows.
- **Retries.** `rows/add`, `tables/add` and `worksheets/add` are not
  idempotent: they are re-sent only after throttling (§22: not applied),
  never after a 5xx or a lost reply, which may have been applied and would
  append the rows twice (`JudgeGraphReply`). A range PATCH is
  idempotent and retried like any read.

## 10. SharePoint lists: `read_sharepoint_list` (#49)

Decided 2026-11-02 (#52): in this extension, names as proposed in #49, after
the Excel functions.

```sql
SELECT * FROM read_sharepoint_list('Orders');                  -- the secret's site
SELECT * FROM read_sharepoint_list('id:4f2c...');              -- by list id
SELECT * FROM read_sharepoint_list('Orders', site := 'Sales'); -- /sites/Sales on the same host
```

- **Which site.** The secret names a drive (DRIVE_ID, or SITE_ID's default
  library), so the default site is the drive's: `GET /drives/{d}/list` ->
  `parentReference.siteId`. `site :=` takes a Graph site id (`host,guid,guid`),
  `host:/sites/x`, or a path on the same host (`Sales` = `sites/Sales`,
  `teams/Ops`). Lists have no path, so the secret used is the one in scope for
  `sharepoint://` (an unscoped one).
- **Calls.** `lists/{name|id}?$select=id` (Graph takes the list's name in
  place of its id), `lists/{id}/columns`, then
  `lists/{id}/items?$expand=fields&$top=999`, following `@odata.nextLink`.
  The page size is `sharepoint_list_page_size` (default 999); the e2e test
  pages a 300-item fixture 50 at a time instead of building a 5,000-item list:
  creating that many items is throttled to a crawl, and nextLink paging is the
  same at any size.
  Paging alone works past the 5,000-item list view threshold. Counted as
  `list` in `sharepoint_stats()`.
- **When the items are read, and WHERE pushdown (#61).** A choice column
  shown as check boxes (or with no `displayAs`) may hold several values, and
  only the data says whether it does; such a list is read at bind, as the
  Excel reads are, and nothing is pushed down. Every other list is read at
  init, after `pushdown_complex_filter` has turned the WHERE predicates on
  **indexed** columns into `$filter` (past 5,000 items Graph refuses a filter
  on a non-indexed column; the `Prefer: HonorNonIndexedQueriesWarningMayFailRandomly`
  header is unreliable and not used). DuckDB keeps every predicate, so a
  pushed clause only has to be never stricter than its SQL
  (`ODataClause`, pure): text `=`, `IN` and `LIKE 'x%'` (SharePoint compares
  case-insensitively, a superset); number `=`, `IN`, and ranges made
  inclusive; timestamp ranges widened to whole seconds. No `<>`, no text
  ranges, no booleans. A filter Graph refuses falls back to the full read.
  EXPLAIN shows it as `Graph $filter`. Expressions are walked with
  `ExpressionIterator` and expression types only: 2.0 made comparisons
  function expressions.
- **Columns** (pure, `sharepoint_list.*`): `id` first, `created` / `modified`
  last (UTC); every column neither hidden nor read-only, named by its display
  name, ContentType and Attachments left out. The system names win a clash
  (a user column "Created" becomes `Created_2`).
- **Types.** text -> VARCHAR, number -> DOUBLE, currency -> DECIMAL(18,4),
  boolean -> BOOLEAN, dateTime -> TIMESTAMP (Graph returns UTC), a date-only
  dateTime (or calculated date) -> DATE (#64), choice -> VARCHAR or VARCHAR[], hyperlink ->
  the URL, calculated -> by its output type, other -> VARCHAR (JSON text).
  Lookup -> the display value plus `<name>_id` (`<internal>LookupId`). Person
  (#63) -> `<name>`, `<name>_email`, `<name>_id`, lists for
  `allowMultipleSelection`; Author/Editor -> `created_by*` / `modified_by*`
  after `modified`. Graph gives a person's id in the site's User Information
  List; for several people it may instead send `<internal>` as
  `[{LookupId, LookupValue, Email}]`, which is selected and used when
  present. Otherwise names and emails are looked up in that list
  (`lists/User Information List/items/{id}`, `$batch` of 20), at init and
  only for the columns read (projection pushdown). Best effort: a person
  missing from the list, or a refused call, leaves the name NULL. A field missing from an item (Graph omits empty ones) is
  NULL.

- **Date-only columns (#64).** Graph returns a date-only value as midnight
  in the *site's* time zone, in UTC (2026-03-15 on a UTC+1 site is
  `2026-03-14T23:00:00Z`), and v1.0 has no call for the site's time zone.
  For every offset from UTC-10:00 to UTC+13:30, local midnight is before
  10:30 UTC on that date or from 10:30 UTC the day before, so that cut-off
  gives the date without one (`DateOnlyDays`); UTC-11, UTC-12, UTC+13:45 and
  UTC+14 are wrong by a day. A DATE is written as 10:15 UTC on that date
  (`FormatDateOnly`), which is on that date in the same range of zones. Date
  -only columns are not pushed down (#61).

### 10.1 Writing: `COPY ... TO '<list>' (FORMAT sharepoint_list)`

```sql
COPY (SELECT 'A-17' AS Title, 120.0 AS Amount, 2 AS Customer_id) TO 'Orders' (FORMAT sharepoint_list);   -- create
COPY (SELECT id, Amount * 1.1 AS Amount FROM read_sharepoint_list('Orders') WHERE Status = 'open')
TO 'Orders' (FORMAT sharepoint_list);                                                                   -- update by id
```

- **Create or update, per row.** A row with an `id` updates that item
  (`PATCH items/{id}/fields`, only the columns given); a row without one -- no
  `id` column, or a NULL id -- creates an item (`POST items`). The COPY target
  is the list's name (or `id:<listId>`), `SITE` as for reading.
- **Columns** are matched like the Excel table writer: by result name, any
  case, or by internal name (`PlanListWrite`, pure). `created`, `modified` and
  a lookup's display column are skipped -- Graph sets them, and a lookup is
  set through `<name>_id` -- so a `read_sharepoint_list` result can be changed
  and written back as it is. Any other name the list lacks is an error that
  lists its columns.
- **Values.** NULL clears the field; dates and timestamps as RFC 3339 UTC;
  numbers and booleans as such; a lookup id as a string (as Graph takes it); a
  LIST as a multi-choice value with its `@odata.type` annotation.
- **Requests.** `$batch` calls of 20 (Graph's limit). Each part is checked on
  its own: throttled parts are re-sent; an update that failed with a 5xx too
  (idempotent); a create that failed with a 5xx is reported, not re-sent --
  it may have been applied, and re-sending would create the item twice. A
  batch holding any create is itself sent as non-idempotent.
- **In place.** The target is a list, not a file, but COPY's temp-file rename
  would still be attempted for a name that exists as a local file; the same
  rewrite as the Excel writers (`sharepoint_copy_rewrite.hpp`) rules it out.
- **Upsert by KEY (#97).** `KEY '<column>'` (a written column, checked at
  bind) reads every item's id and key once, at the start of the COPY
  (`items?$expand=fields($select=id,<key>)`, paged), into a `ListKeyIndex`
  (pure, Catch2-tested). Each row without an `id` is then a PATCH of the item
  with its key or a POST. Text keys compare exactly, numbers canonically
  (`ListKeyOfNumber`: 17 = 17.0). Refused, because which item or row should
  win is not ours to guess: a NULL key, a key two items share, a key repeated
  in the rows written. A refusal mid-COPY leaves the batches already sent
  written (a COPY to a list is not transactional). One read of the whole key
  column per COPY rather than a `$filter` per batch: a list sync writes many
  rows, and a filter needs the key indexed.
- **Attachments (#97).** `read_sharepoint_list_attachments` resolves the
  list and its site through Graph, then reads SharePoint's own REST API on
  the site's host -- Graph v1.0 has no attachment API. One request lists
  every item's `AttachmentFiles` (`$expand`, paged by `odata.nextLink`, which
  is followed only on the same host); content is one
  `GetFileByServerRelativePath(...)/$value` per row, and only when the
  `content` column is projected. The token is the same secret's credentials
  for the resource `https://<host>` (`GetSharepointRestTokens`: scope
  `https://<host>/.default`, app-only or a refresh token redeemed for it; the
  host must be a SharePoint host). SharePoint's API refuses app-only tokens
  from a client secret; the error says so and names `client_certificate`.
  The app also needs a SharePoint API permission ("Office 365 SharePoint
  Online"), not only Graph's. Paths, pages and errors are pure
  (`sharepoint_attachments`, Catch2-tested).

## 11. File versions: `sharepoint_versions` and `?version=` (#66)

- **Addressing.** `sharepoint://<path or id:...>?version=<label>` (labels
  are SharePoint's `major.minor`, digits and one dot). `?` cannot occur in a
  SharePoint name, so the suffix never collides with a real path; any other
  `?` stays a glob character. A path rather than a named parameter, because
  then every reader takes it (`read_parquet`, `read_csv`, `read_blob`, ...).
- **Reading.** `GET /items/{id}/versions/{v}` for the size and time, then
  ranged reads of `/items/{id}/versions/{v}/content` through the same 302 ->
  pre-authenticated URL path as `/content`. Blocks are cached under
  `version:<v>` in place of the cTag: a version never changes. The
  immutable-prefix metadata cache is bypassed. `Glob` returns such a path
  as it is (DuckDB globs it, because of the `?`).
- **Read-only.** Writing to it, and `remove_file`, `move_file` and the
  directory calls on it, are refused: with the version stripped, the path
  names the current file, which a delete of `x?version=1.0` must not hit.
- **`sharepoint_versions(path)`.** `GET /items/{id}/versions`, paged; Graph
  lists the current version first, and its `path` is the plain one.

## 12. Certificate credentials: `PROVIDER client_certificate` (#71)

- The client-credentials grant with `client_assertion_type =
  urn:ietf:params:oauth:client-assertion-type:jwt-bearer` and a JWT signed
  RS256 with the certificate's key: header `{alg: RS256, typ: JWT, x5t}`
  (base64url SHA-1 of the DER certificate), claims `aud` (this tenant's
  token endpoint), `iss = sub = client id`, a random `jti`, `nbf = iat = now`,
  `exp = now + 10 min`. A fresh assertion per token request.
- Pure split: the JWT shape is `sharepoint_assertion.*` (in both unit-test
  binaries); thumbprint and signature are `sharepoint_certificate.*`
  (OpenSSL over PEM text, no file I/O; tested with a certificate made at test
  time, so only in the main build's unit tests).
- `CERTIFICATE_PATH` is read on every `GetAuthContext` and validated there
  (no certificate -> an error naming the path, never its content). Its
  content and the password are part of the credential fingerprint: a renewed
  certificate gets its own token, and two secrets with different keys never
  share one.

## 13. `read_sharepoint_files` (#65)

- The files come from the filesystem's `Glob` (its syntax, the
  immutable-prefix cache); each file's driveItem, with
  `$expand=listItem($expand=fields($select=...))`, is fetched by path in
  `$batch` calls of 20 (throttled parts retried; a 404 part means the file
  went away after the glob).
- Fixed columns from the driveItem (people come with names and emails, no
  User Information List lookup); then the library's columns from
  `/drives/{d}/list/columns`, planned by `PlanListColumns` without its
  system columns and `FileLeafRef` (that is `name`). A choice column is a
  list only when its definition says multi-select (one row per file: no data
  to decide from). Person columns are resolved through the User Information
  List of the library's site.
- Read at bind, like the Excel functions.

## 14. `search_sharepoint` (#67)

- `POST /search/query`, `entityTypes` driveItem + listItem by default
  (`types :=`), paged with `from`/`size` (200) while
  `moreResultsAvailable`, up to `max_results`.
- **Region.** App-only search must name the tenant's data location; delegated
  search must not. The first search goes without one; on Graph's 400
  "Region is required" the known codes are tried (NAM, EUR, APC, ...) and the
  one that works is kept per identity for the process. `region :=` skips that.
- A driveItem in the secret's drive gets a `sharepoint://` path from
  `parentReference.path`, or `id:` when the hit has none; list items carry
  `site_id`/`list_id`, for `read_sharepoint_list('id:<list_id>', site := ...)`.
- The live test searches for a probe file kept between runs: the index lags
  by minutes, so the run that creates the probe skips.

## 15. `sharepoint_changes` (#62, files)

- `GET /drives/{d}/root/delta` (SharePoint has delta on the drive root
  only), paged to the `@odata.deltaLink`; its `token` parameter is returned
  in a final `checkpoint` row, so a sync never loses its place even when
  nothing changed. Stateless: the caller stores the token.
- Filtered to the folder asked about client-side, by `parentReference.path`
  (whole segments). A deleted item often has no path, so deletes are always
  reported (by id). An item seen twice in one delta keeps its last state; the
  root folder itself is skipped.
- `token := 'latest'` gives a token without enumerating the drive. An expired
  token (410 `resyncRequired`) is an error telling to start over.
- Lists: `sharepoint_list_changes` over `/sites/{s}/lists/{l}/items/delta`
  with the list column plan, people lookup and choice typing of
  `read_sharepoint_list`; a deleted item (`deleted` / `@removed`) has only
  `id`. Same checkpoint row and token rules.

## 16. `PROVIDER credential_chain` (#72)

- Order as `DefaultAzureCredential`: workload identity (the federated token
  file as a client assertion, the same grant as `client_certificate`), then a
  managed identity -- App Service (`IDENTITY_ENDPOINT` + `X-IDENTITY-HEADER`,
  api 2019-08-01) *or* IMDS (`169.254.169.254`, `Metadata: true`, api
  2018-02-01; 1 s connect timeout) -- then `az account get-access-token`.
  The first token wins; with none, every source's reason is in the error.
  Pure parts (order, query strings, reply parsing) are
  `sharepoint_credential_chain.*`.
- Tokens are cached like the others, keyed by the environment that picks the
  identity (`AZURE_*`, `IDENTITY_ENDPOINT`, `AZURE_CONFIG_DIR`) and the
  user-assigned `CLIENT_ID`.
- Live: CI has no managed identity but has `az`; the e2e test signs the CLI
  in as the CI app in a throwaway `AZURE_CONFIG_DIR` and reads and writes
  through the chain. The managed identity paths were checked against a local
  stand-in endpoint; an Azure VM test needs Azure.

## 17. `ATTACH ... (TYPE sharepoint)` (#60)

- A storage extension: the catalog has one schema, `main`; its tables are the
  site's lists that are not hidden, from one `lists?$expand=columns` call per
  page, loaded on first use and kept for the attach. No Graph call at ATTACH.
- Column types come from the definitions only (a catalog declares them before
  data is read): a choice column that may hold several values is always
  `VARCHAR[]`. A table's scan is `read_sharepoint_list`'s table function with
  bind data from `BindListForCatalog` (same plan, `fixed_types`); a list whose
  columns changed since the ATTACH is refused rather than scanned into the
  wrong columns; the error names the first column that differs.
- `TableCatalogEntry`'s constructor moves `info.columns` out, so a subclass
  that keeps its own copy (needed in 2.0, where the base holds none) must
  take it before the base runs -- here as a delegating constructor's
  argument. Copied in the member initializer, it was empty, and every
  attached list was refused as changed on the first live runs.
- UPDATE and DELETE bind only when the scan names its base table; without it
  the binder says "Can only update base table" (seen live). 1.5 reads it from
  `get_bind_info` (`BindInfo(table)`), 2.0 from a separate
  `TableFunction::get_table_entry`; `SetListBaseTable` picks by whether that
  member exists. INSERT does not scan, so it worked without either.
- Writes: `SharepointModify`, one sink operator for INSERT / UPDATE / DELETE
  over the `$batch` item writer (`ListItemWriter`). INSERT maps
  `column_index_map` so unnamed columns are left out (SharePoint defaults).
  UPDATE evaluates the new values as PhysicalUpdate does; the row id -- which
  the list scan emits as the item id -- is the child's last column. DELETE
  sends `DELETE items/{id}` (a 404 counts as done).
- 1.5 / 2.0: the catalog API is the same but for names (`string` vs
  `Identifier`: `FunctionName`, `SetQualifiedName` via SFINAE), a few pure
  virtuals (no `override`), and `Expression::GetReturnType()`.
- CREATE TABLE (#97): `SharepointSchema::CreateList` POSTs a generic list
  (`CreateListForCatalog`: VARCHAR text, numbers number, BOOLEAN boolean,
  DATE dateOnly, TIMESTAMP dateTime; `Title` is the list's own; the internal
  name keeps letters, digits and `_`, the display name is the column name),
  then builds the catalog entry from the new list's own column plan
  (`CatalogListOf`), so the scan's column check sees what a fresh ATTACH
  would. CREATE TABLE AS is `PlanCreateTableAs` -> the INSERT operator with a
  `CreateTarget`: the list is created when the operator's sink state is made,
  as DuckDB's postgres scanner does it, then the rows stream through the
  item writer. `OR REPLACE` is refused (it would mean deleting a list).
- Workbooks (#100): `ATTACH ... (WORKBOOKS '<folder>')` adds one schema per
  `.xlsx` under the folder (glob `**/*.xlsx`, listed at the first schema
  lookup or scan), named by its path. A `WorkbookSchema` lists the workbook's
  tables (`workbook/tables`) and types each by `read_excel_table`'s bind --
  reading its values, since an Excel column has no declared type. The scan
  rebinds and refuses a table whose columns or types moved since; INSERT is
  `WorkbookInsert`, which drives the `excel_table` COPY writer
  (`ExcelTableAppender`). UPDATE / DELETE are refused.
- Transactions: none -- each statement goes straight to Graph.

## 18. Planner and To Do (#68)

- Here rather than a sibling extension: same secret, Graph client and
  install (#52's proposal). `read_planner_tasks`: the plan by id, or by name
  among a group's plans (app-only) or the user's (delegated); buckets by
  name; assignees are user ids (the keys of `assignments`).
  `read_todo_tasks`: `/me` or `/users/{u}` (app-only has no `/me`), every
  list or one by name; To Do dates come as `dateTime` + `timeZone` (UTC by
  default) and are read as UTC.
- Not verified live: needs `Tasks.Read.All` for the CI app and a test plan
  (`SHAREPOINT_PLANNER_PLAN_ID`, `SHAREPOINT_TODO_USER`).

## 19. Browser addresses, `SITE_URL`, `sharepoint_sites` / `sharepoint_drives` (#95)

- **Which filesystem.** DuckDB gives a path to the *last* registered
  filesystem whose `CanHandleFile` accepts it, unless one returns
  `IsManuallySet()`. httpfs claims every `https://`, so a SharePoint URL would
  go to whichever loaded last -- httpfs autoloads on the first other https
  path. `SharepointFileSystem::IsManuallySet()` returns true, and
  `CanHandleFile` claims only `https://*.sharepoint.com` (and the US Gov /
  China hosts); every other https URL stays with httpfs (checked locally,
  httpfs loaded after sharepoint).
- **Where it resolves.** Every filesystem entry point (and `OpenWorkbook`,
  `sharepoint_versions`) calls `ResolveSharepointPath` instead of
  `GetAuthContext`: a `sharepoint://` path is itself; a direct URL becomes
  (the library's drive, `sharepoint://<path in it>`) by matching the site's
  libraries' `webUrl` (one `/sites/{host}:/{path}` and one `/drives` call per
  site, cached per credentials); a sharing link becomes
  `sharepoint://id:<item>` on the item's drive via
  `GET /shares/u!{base64url}/driveItem` (cached). The auth context gets that
  drive and the identity `Fingerprint(credential_fp, graph, drive)` --
  the same formula as for `sharepoint://`, so the block cache and the
  same-drive check on moves see one file whichever way it is named.
- **Back to URLs.** A glob under a browser URL returns browser URLs (the
  library's webUrl + percent-encoded path), and `sharepoint_versions(url)`
  returns `url?version=<label>`; a `sharepoint://` result there would bind to
  the *secret's* drive. `version=` is the one query parameter kept; the
  browser's own (`web=1`, `d=`, `e=`) are dropped. `/:x:/r/<path>` (a redirect
  link) carries its path and is direct; `/:x:/s/...` and `_layouts/...Doc.aspx`
  go to `/shares`.
- **Secrets without a drive.** `GetAuthContext(..., require_drive=false)`
  for the discovery functions, browser URLs and `site :=`: a secret may name
  no drive at all. `SITE_URL` (+ `DRIVE` by name, or a library's own address)
  resolves like `SITE_ID`, once per credentials + site + library.
- **Scope.** `read_sharepoint_files` and `sharepoint_changes` keep
  `sharepoint://` only: their output paths are relative to the secret's drive.

## 20. OneNote: `read_onenote_pages` (#102), `COPY ... (FORMAT onenote)` (#105)

- **Reading.** `GET /sites/{id}/onenote/notebooks`, then each notebook's
  sections, then each section's pages (`$top=100`, paged). Pages are fetched
  at bind, because a notebook is small next to a list. `content := true` adds
  `GET …/pages/{id}/content` (HTML), one request per page.
- **Writing.** `COPY ... TO '<notebook>/<section>' (FORMAT onenote)` uses the
  in-place rewrite of §9.1, and its target is parsed by `ParseOneNoteTarget`
  (pure). The columns are `title`, `content` and `id` (`PlanOneNoteWrite`,
  pure); anything else is refused at bind.
  - **Create.** A row without an id becomes `POST …/sections/{id}/pages` with
    an HTML document as `text/html` (`OneNotePageDocument`: the body is
    wrapped and the title escaped; a whole document is sent unchanged).
  - **Append.** A row with an id becomes `PATCH …/pages/{id}/content` with
    `[{target: body, action: append, content}]`.
  - **Not re-sent.** Neither request is sent again after a lost reply,
    because a second POST makes a duplicate page. Throttled requests are
    re-sent.
  - **Sections.** A missing section is created
    (`POST …/notebooks/{id}/sections`). A missing notebook is an error that
    lists the notebooks there are.
- **Signed-in users only.** Microsoft has removed app-only access to the
  OneNote API. A 401 or 403 is explained with the scope to add (`Notes.Read`
  to read, `Notes.ReadWrite` to write).
- **What the API does not offer.** Graph v1.0 cannot delete a notebook or a
  section, only a page. So the e2e test writes into one fixed section,
  `duckdb-e2e`, and creates one page per run.

## 21. Outlook mail: `read_outlook_messages` (#126)

- **Request.** `GET {/me | /users/{upn}}[/mailFolders/{f}]/messages`, with
  the columns read in `$select`, `$orderby=receivedDateTime desc` and
  `$top=100` (`MailMessagesPath`, pure). `since :=` is sent as
  `$filter=receivedDateTime ge <UTC>`, which Graph accepts together with an
  `$orderby` on the same property. `body := true` adds `body` and sends
  `Prefer: outlook.body-content-type="text"`, so the body comes as text.
- **Folders.** A well-known name (`inbox`, `sentitems`, ...) is used as it
  is. Any other name is looked up among the top-level `mailFolders` by
  display name (or id); child folders are not searched.
- **Streaming.** Unlike the list, task and OneNote readers, this one does
  not read everything at bind. The scan fetches one page at a time and
  follows `@odata.nextLink`, because a mailbox can be large and a `LIMIT`
  should stop the requests.
- **Refusals.**
  - `/me` with an app-only token ("only valid with delegated") becomes "name
    one with user :=".
  - `MailboxNotEnabledForRESTAPI` becomes "the user has no Exchange Online
    mailbox".
  - A 401 or 403 names `Mail.Read`, and the application access policy that
    may leave this mailbox out.
- **Not yet.** `messages/delta`, attachments and sending mail.

## 22. One way out: `datazoo-http`

Every request (Graph, signed URLs, SharePoint REST, tokens, managed identity)
goes through the `datazoo-http` submodule. `sharepoint_wire.*` holds the
connection pool, governor and token cache of the process; `sharepoint_http.*`
says what a request of this extension looks like. The reasons for each choice
are in [design/datazoo-http-move.md](design/datazoo-http-move.md).

- **What is sent again** is decided by the pure `JudgeGraphReply`. Reads and
  repeatable writes: after a throttled or 5xx reply (not 501, 507) or a broken
  connection. A single write (new rows, a new page): only if Graph refused it,
  that is 429, or 503 with `Retry-After` or a throttling code. After a bare 503
  or a lost reply the error says that it may have been applied. Parts of a
  `$batch` follow the same rule.
  A failed TLS handshake is repeated for every request, as nothing was sent;
  a refused certificate never is.
- **The commit of an upload** hands every failure back to its loop, also that of
  a kept connection. A repeat the loop did not know of made a commit that had
  succeeded look like a failure: the second one got a 404. A 404 is always
  checked against the file.
- **Throttling** holds back all requests with the same login, not just the one.
  A bare 503 is about one address and holds back nothing else. Cleaning up (an
  upload session, a workbook session, the files of a failed `COPY`) does not
  join such a pause: it has seconds, and there is no later.
- **After a 403** the login's next request gets a new token. Permissions are
  written into a token, so one from before an administrator granted them would
  fail for up to an hour.
- **Ctrl-C** ends a read, a pause, a sign-in and the wait for a block another
  thread loads. A single write already sent is waited for. A running `az` is
  not ended.
- **Cleaning up outlives the query.** DuckDB removes the files of a `COPY` that
  failed while the query is marked as stopped, which it is after every error.
  Those requests are sent all the same (`RequestScope::OutliveQuery`): 10 s
  each, until the site has not answered for 30 s, and never with a sign-in.
  DuckDB 1.5.6 names the target of a single file too, and with `USE_TMP_FILE
  false` that is the user's old file. What a handle has not published is
  therefore left alone (`InPlaceCopyTarget`). For several files 1.5.6 does not
  clean up at all.
- **An attached database file** belongs to no query
  (`http::OwningQuery`). DuckDB opens it with the context of the
  connection that attaches it, and every connection reads it. Its requests run
  to their end and are logged for the database, without a connection id.
- **An answer** may have 512 MiB (an attachment 250 MB); downloads, upload
  replies and device codes have tighter limits of their own.
- **`enable_external_access = false`** refuses every request, before a token.
  Paths that DuckDB lets through (`allowed_directories`, `allowed_paths`) keep
  working in the file system and in functions that name a file.
- **Signed URLs** end after 300 s without data; a slow transfer that moves is
  not cut off.
- **DuckDB's HTTP log** has an entry per try: address without the query's
  values, no headers, sharing ids redacted.
- **A broken TLS connection.** OpenSSL raises SIGPIPE on a write into a
  connection the peer has dropped, which ends the DuckDB CLI. The library sends
  on threads that block the signal. `scripts/test_broken_tls.py` breaks each
  kind of connection in a stock CLI.
