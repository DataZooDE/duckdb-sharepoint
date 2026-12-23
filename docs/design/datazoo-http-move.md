# Moving duckdb-sharepoint to datazoo-http

Status: done, as recommended in section 9. Not yet run against Microsoft. What it looks like now: `docs/hld.md`, section 22.

`datazoo-http` is the renamed `datazoo-oauth2`. It now has an HTTP core (`datazoo::http`), the DuckDB side of it
(`http_duckdb`) and token grants (`datazoo::oauth2`). This extension has three HTTP senders of its own: a client per thread for
Graph, a client per call for tokens and lookups, and hand-written TLS for signed URLs. All three go.

**Why.** When a server drops a TLS connection during a write, OpenSSL raises SIGPIPE and the DuckDB process ends. The branch
`fix/sigpipe` guards each sender against that. The library sends on a thread that blocks signals, so the guards become unnecessary.

**How facts are marked.** [M] was measured offline, on the loopback interface or without a network: small programs against the two
bundled httplib versions, the library's scripted test transport, and the release build of this branch on DuckDB 2.0.1.
Everything else was read in the code. **Nothing was measured against Microsoft, and the extension itself was not run on 1.5.6.**

## 1. The parts afterwards

```text
 file system   lists   Excel   OneNote   mail   search   permissions ...
      |          |       |        |        |       |          |
      +----------+-------+--- GraphClient (interface unchanged)
                               paths, upload sessions, commit check, $batch, 404 rules
                                         |
      product layer:  sharepoint_http    one Send(): request class, error text, counters, log
                      sharepoint_tokens  Entra provider, grants, write-back of refresh tokens
                      sharepoint_wire    process-wide pool, governors, transports, fork
                                         |
                 datazoo::http, http_duckdb, datazoo::oauth2
```

| Today | Afterwards |
|---|---|
| `GraphConnection`, `SendWithRetry` (`sharepoint_client.cpp`) | deleted: Exchange, pool, Policy |
| `PreauthenticatedRequest`, `sharepoint_preauth.*`, most of `sharepoint_rawhttp.*` | deleted. `AcceptRangeReply`, `IsAllowedUploadUrl` and the URL checks stay |
| `PostToken`, `MintToken`, token cache, mint locks, `GraphGetObject`'s own retry loop (`sharepoint_auth.cpp`) | deleted: grants, `TokenStore`, `Send()` |
| Managed identity, workload identity, `az`, device code | stay as product code, as own `Grant`s. They send through `Send()` |
| `erpl_web::OAuth2Server` | deleted: `LoopbackListener`, `ExchangeCode` |
| `ParseTokenReply`, `DelegatedErrorMessage` (AADSTS texts), `sharepoint_errors.*` texts | stay |
| Caches of drives, libraries, shared items and blocks | stay, with their keys |
| `sharepoint_tls.hpp` | deleted |

The telemetry library has an HTTP client of its own. It is a separate library and not part of this move.

## 2. Every place that sends a request

Four classes of request, chosen at the call and nowhere else:

| Class | Repeated after | Ctrl-C |
|---|---|---|
| **read** | broken connection, 429, every 5xx, a throttling code in an error body | ends it at once |
| **repeatable write**: same result if done twice | as a read | before it is sent and in pauses; a sent one is waited for |
| **single write**: twice would duplicate | only if it never left, or Graph refused it (question 1) | as above |
| **clean-up** | as a repeatable write, with a short deadline | never: it must run *because* the query was interrupted |

| Place | Request | Host, login | Class |
|---|---|---|---|
| `StatByPath`, `StatById`, `StatVersion`, `ListChildren`, `GraphGet` | GET, pages by `nextLink` | Graph | read |
| `ReadRange`, step 1 | GET `/content` with Range, answered by 302 | Graph | read, redirect not followed by the library |
| `ReadRange`, step 2 | GET signed URL with Range | tenant host, **no login** | read; 401 or 403 gets one new signed URL |
| `PutContent` | PUT, at most one chunk | Graph | repeatable write |
| `OpenUploadSession` | POST `createUploadSession` | Graph | repeatable write |
| `SendUploadChunk` | PUT with Content-Range; GET to resynchronise | tenant host, **no login** | own loop stays: after a failure the server is asked what it has |
| `CommitUploadSession` | POST signed URL; then size and cTag are compared | tenant host, **no login** | own loop stays |
| `AbortUploadSession` | DELETE, 10 s, 2 tries | tenant host, **no login** | clean-up |
| `DeleteItem`, `MoveById`, `MoveByPath`, `CreateFolder` | DELETE, POST, PATCH | Graph | repeatable write; 404 and 409 rules stay here |
| Excel: createSession, clear, range and rename PATCH | POST, PATCH | Graph | repeatable write |
| Excel: closeSession, also from a destructor | POST | Graph | clean-up |
| Excel: worksheets/add, tables/add, rows/add, convertToRange | POST | Graph | single write |
| Lists: create; `$batch` with creates | POST | Graph | single write; the loop over refused parts stays |
| Lists: `$batch` with updates or deletes; people lookup; `search/query` | POST | Graph | repeatable write or read |
| OneNote: pages and sections | POST, PATCH | Graph | single write |
| `SharepointRestGet` (attachments) | GET | tenant host, token **for that host** | read |
| `GraphGetObject` (site, drive, library, shared item) | GET | Graph | read, now with one new token after 401 |

**Signed URLs.** The URL is a credential and SharePoint checks the query as sent; reordering gives a 401 (`docs/hld.md`, 7a). The
library keeps the target byte for byte. `Send()` has a separate call for them that takes no login at all, so a login cannot be added
by mistake. Redirects stay off, only https is accepted, and `IsAllowedUploadUrl` stays in front of the first upload request.
Tests compare the request line byte for byte and assert that no `Authorization` header is there.

**Two hosts.** Tokens are bound to an origin. The Graph token cannot reach the tenant host. `nextLink`s are still reduced to
path and query and sent to the configured Graph endpoint.

## 3. What each part relies on

| Subject | Today | Afterwards |
|---|---|---|
| Redirects | never followed automatically; one 302 by hand, all headers rebuilt | same |
| Tries | 5, pauses 0.5 to 20 s, ±25 % jitter | 5 tries, same pauses, no jitter (library change 5) |
| `Retry-After` | seconds only, as a minimum, up to 120 s; `0` keeps the own pause | also a date; up to 120 s; `0` keeps the own pause (library change 5, today 5 tries in 0 ms [M]) |
| Who waits | the request that was throttled | every request with the same login on that host. Suits Graph, which limits per app and tenant |
| Requests at once | no limit | high ceiling, set once per governor; a throttled site lowers it. The library's default of 1 would make Parquet reads serial |
| Time-outs | connect 30 s; Graph 300 s without data; signed URLs 300 s **in total**; tokens 120 s; managed identity 1 s and 10 s | same, but signed URLs 300 s without data |
| Connections | Graph: one per thread, kept. Signed URLs: a new one for each block and chunk | pool for all reads; writes get a new one (section 8) |
| Ranges | body limit is the range's end, up to 64 MiB; 200 instead of 206 is checked by `AcceptRangeReply` | same checks; an oversized answer is not fetched again |
| Compression | none asked for | gzip for JSON; never with a Range, so file blocks stay as they are |
| Memory, reading | block cache 8 MiB per database, counted by size | same. A body that grows piece by piece ends with 15.8 MiB of capacity for 8 MiB [M], so the library must reserve (change 4) |
| Memory, writing | one chunk per open file | same; the chunk is sent through `body_source`, without a copy |
| Token cache | key: SHA-256 of the credentials, for refresh tokens of the first token (lineage) | same key as the identity in `TokenStore`; the REST token of a tenant host has its own |
| Block cache | key: login, item, cTag; one thread loads, others wait | same; the wait can be cancelled |
| TLS | verification on, 1.2 or newer. Graph honours `SSL_CERT_FILE`, signed URLs only the system store | one rule for all: `SSL_CERT_FILE`, then the system store |
| Proxy | none has an effect | same (question 6) |
| Log | nothing in DuckDB's HTTP log | one entry per try, without query and headers. The id of a sharing link in `/shares/u!...` is redacted too, because the link can be a credential |
| Fork | a kept TLS connection is shared with the child | the child starts with an empty pool |
| Threads | connections are thread-local | the pool is shared and locked; each request runs on a thread of its own |

**The query.** A file handle has no `ClientContext`, only what the opener gave when the file was opened. It keeps a weak reference.
If the context is gone or never existed (a database file attached from SharePoint), the request runs but cannot be cancelled and is
logged for the database.

## 4. Tokens

| Login | Afterwards |
|---|---|
| Client secret | `ClientCredentialsGrant` |
| Certificate, federated token | the same grant; the signed assertion is made anew for each try. Today a repeat sends the same `jti` |
| Refresh token | `RefreshGrant` with `refresh_tokens_rotate=false`, so a refresh whose answer was lost is repeated, as today |
| Device code | product grant. One broken poll no longer ends the sign-in |
| Browser | listener on port 8020 as today; the code is sent again only if Entra cannot have seen it |
| Managed identity, App Service, `az` | product grants; `az` is still started as a process |

Fixed values: `scope_in_every_request` on, `default_lifetime` 3600 s. `sharepoint_debug_token_max_age_seconds` stays, because the live
tests use it. The newest refresh token is still written back to the secret at the start of the next statement.

**The trap.** Entra does not invalidate a refresh token that was used (`docs/hld.md`, 5.2). The library treats a token that got
`invalid_grant` as dead for the rest of the process, **also with `refresh_tokens_rotate=false`** [M: the second call fails without
a request]. Entra answers `invalid_grant` for missing consent (AADSTS65001) and for conditional access too. A user whose administrator
has just given consent would have to restart DuckDB. Today the next statement works. Library change 3 is therefore required.

## 5. `enable_external_access`

What the 2.0.1 build does today with `enable_external_access = false` [M]:

| Statement | Result |
|---|---|
| `read_text('sharepoint://...')`, `remove_file` | DuckDB refuses it, no request |
| the same below a path in `allowed_directories` | runs, as DuckDB intends |
| `read_sharepoint_list`, `read_excel_table` | **a token request is sent** |

Afterwards, table functions, `COPY` formats and attached catalogs check the setting before anything else: before a token, before `az`
is started and before a browser opens. The file system does **not** check it itself, because DuckDB has already decided
there and a second check would break `allowed_directories`. This is a **breaking change** for sessions that rely on today's gap.

## 6. What a user notices

**Bugs that end**

| Subject | Before | After |
|---|---|---|
| Server drops a TLS connection | DuckDB ends (before `fix/sigpipe`) | an ordinary error |
| A JSON file on SharePoint | each block is parsed as a possible error message: 8 MiB of JSON take 200 ms and 94 MiB [M]. A file with the content `{"error":{"code":"activityLimitReached"}}` counts as throttled and cannot be read (read in the code, not tried) | only answers with an error status are parsed |
| Range ignored by the server | the oversized answer is fetched up to 5 times | once |
| Slow but moving transfer | ends after 300 s | ends after 300 s without data |
| Ctrl-C | waits for the request, up to 300 s, and for pauses | a read ends at once, a sent write is waited for, a pause ends at once |
| Ctrl-C in the browser sign-in | waits 60 s | ends at once |
| Graph writes of 1 KiB and more on 2.0.1 | wait 1 s if the server ignores `Expect: 100-continue` [M: 1001 ms; 1.5.6: none]. **Whether Graph ignores it is unknown** | no such header |
| `enable_external_access = false` | section 5 | **breaking:** refused |

**Different, on purpose**

| Subject | Before | After |
|---|---|---|
| One throttled request | only this one waits | all with the same login wait |
| `User-Agent` | `cpp-httplib/0.53.1` [M], none for signed URLs | `duckdb-sharepoint/<version>` |
| Query encoding | rebuilt by httplib: `%20` becomes `+`, `%27` becomes `'`, inner `=` becomes `%3D`; 1.5.6 also sorts the parameters [M] | sent as written, the same on both lines |
| HTTP log | empty | filled |
| Page after a browser sign-in | today's text | the library's page |

The live tests pass with the new query encoding, so Graph accepts it. A raw space or control character
is refused by the library, so a test runs every path builder through that check.

**Stays, pinned by tests first:** error texts with Graph's code, the permission and input exceptions for 403 and 400, the counters
of `sharepoint_stats()` and what they count, the settings, 404 as "no file", one new token after 401.
One exception: a pasted `ACCESS_TOKEN` that is refused is not sent a second time, so `auth_refresh` stays 0.

**DuckDB 2.0 and memory of `COPY`.** The growth described for PR 136 comes from DuckDB's queue of finished blocks in front of the
file system, not from this extension. The move does not change it. The README's `SET async_threads = 0` stays. Peak memory
is compared old against new.

## 7. Library changes

Small, without vendor names, each with a test. On a branch of their own from `feat/http-core`.

| # | Change | Why; what happens today |
|---|---|---|
| 1 | The caller can judge an answer: throttled, repeat, or final | 500, 501, 507 and 509 end after one try [M]; a code in the body is not seen; a refused single write with 503 is not repeated [M] |
| 2 | A repeatable write that is waited for once sent; a new token after 401 for every class | only reads get a new token [M]. A 401 was refused, so repeating is safe |
| 3 | With `refresh_tokens_rotate=false`, `invalid_grant` does not ban a token | section 4 [M] |
| 4 | Reserve the body from Content-Length, up to the caller's limit | twice the memory for cached blocks [M: growth of the string] |
| 5 | A minimum pause next to `Retry-After`; optional jitter | 5 tries in 0 ms [M] |
| 6 | Log the length of a body sent through `body_source` | missing for uploads |
| 7 | CMake option that leaves the old client out | another move needs the same; done once |

Without 1 to 3 the move would lose behaviour. 4 to 6 could be worked around, but only worse.

## 8. Order of work

1. **Pin** today's behaviour where no Microsoft answer is needed: composed URLs, headers, error texts, counters' rules, range checks,
   token bodies. Pure tests in Catch2.
2. **Crash tests** (`scripts/test_broken_tls.py`, 11 cases) stay and must stay green. The rule "no mocks anywhere" gets one
   sentence: *a local server may break connections; it never stands for Microsoft's behaviour.*
3. **Library** changes 1 to 7; submodule renamed, `DATAZOO_HTTP_TRANSPORT=ON`, `zlib` in `vcpkg.json`.
4. `sharepoint_wire` and `sharepoint_http`; then `GraphClient`: reads, writes, signed URLs, upload session, one commit each.
5. Tokens, one login after the other.
6. External access, cancelling, log.
7. **Delete** the old senders; check with `nm` that no httplib client of the old library is left.
8. **Prove** on 2.0.1 and 1.5.6: all suites, sanitizers, time and memory old against new.

**Later, separately: async I/O on DuckDB 2.0.** `PagedScan` helps where a scan waits for one page after the other: `read_sharepoint_list`,
mail, changes, OneNote. The largest gain should be the content of attachments, which is fetched one per row today. Pages linked by
`nextLink` can only be read ahead, not in parallel. Parquet ranges already run on DuckDB's threads. Not measured.

**Live tests needed** (run by the maintainer, both DuckDB lines)

- `make test_live` and `make e2e` with app-only and delegated logins: ranged Parquet, streaming upload, failed `COPY` and its
  discarded session, lists, Excel, OneNote, mail, search, permissions, attachments, versions, changes.
- New: every query with `$expand`, `$filter`, `$orderby` and `search` in its new spelling; signed URLs over a reused connection; many
  small writes, old against new; the time of a Graph write of 1 KiB and more.
- By hand: certificate, managed identity, device code, browser, `invalid_grant` followed by consent. National clouds were never tested.

**Risks**

- **A new connection for each write.** Batches of list rows keep one connection today and would pay a TLS handshake per request. If
  the live comparison shows a loss, the library needs a rule for repeatable writes on kept connections.
- **A pause of the governor can delay a clean-up.** The deadline then drops the discard, as a failed discard does today: the
  session ends when Graph expires it.
- **Duplicate rows.** httplib 0.53.1 has code that sends a request again on a connection the server has just closed, POST included. I could not
  provoke it [M: 200 broken POSTs over TLS arrived 200 times]. The library does not use kept connections for single writes.
- Windows and macOS are built only by CI. The WebAssembly build stays excluded.

## 9. Questions

| # | Question | Recommendation |
|---|---|---|
| 1 | A single write (new rows, new page) that gets 503: today it is sent again. A 503 may also come from a gateway after Graph has acted. Keep it? | Send it again only if the answer has `Retry-After` or one of Graph's throttling codes. A bare 503 becomes an error that says the result is unknown |
| 2 | Reads after 500, 501, 507 and 509: today repeated up to 5 times. Keep it? | Keep it for reads and repeatable writes, except 501 and 507 (not implemented, storage full), which do not go away |
| 3 | `enable_external_access = false` as in section 5, with paths in `allowed_directories` still open? | Yes. It is DuckDB's own rule for files, and everything else is refused |
| 4 | Signed URLs: replace the total limit of 300 s by 300 s without data? | Yes. Large chunks on slow lines work, and Ctrl-C ends a read |
| 5 | `quotaLimitReached` is repeated 5 times today. A full quota does not empty in seconds. Stop? | Keep it. For Graph it can mean a rate quota, and the pauses add up to about 8 s unless Graph asks for more |
| 6 | Support company proxies or a private CA setting as part of the move? | No. Both are new features; the library makes them easy later |
| 7 | Wait longer than 60 s for the browser sign-in, now that Ctrl-C ends it? | Yes, 5 minutes. Signing in with a second factor takes time |
