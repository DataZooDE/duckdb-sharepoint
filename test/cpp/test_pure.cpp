// Catch2 pure-logic tests. No DuckDB linkage, no network, no credentials --
// runnable by anyone who can build. `make unit_test`.
#include "sharepoint_blockcache.hpp"
#include "sharepoint_counters.hpp"
#include "sharepoint_errors.hpp"
#include "sharepoint_glob.hpp"
#include "sharepoint_identity.hpp"
#include "sharepoint_upload.hpp"
#include "sharepoint_uri.hpp"
#include "sharepoint_version.hpp"

#include <chrono>
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <atomic>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace duckdb::sharepoint;

TEST_CASE("version is CalVer", "[version]") {
	auto v = SharepointVersion();
	REQUIRE(v.size() == std::string("2026.10.18").size());
	REQUIRE(v[4] == '.');
}

TEST_CASE("path URIs parse into segments", "[uri]") {
	auto r = ParseSharepointUri("sharepoint://Finance/2026/actuals.parquet");
	REQUIRE(r.ok);
	REQUIRE(r.uri.kind == SharepointUriKind::PATH);
	REQUIRE(r.uri.segments.size() == 3);
	REQUIRE(r.uri.FileName() == "actuals.parquet");
	REQUIRE(r.uri.RootRelativePath() == "Finance/2026/actuals.parquet");
	REQUIRE(r.uri.ParentPath() == "sharepoint://Finance/2026");
}

TEST_CASE("repeated and trailing slashes collapse", "[uri]") {
	auto r = ParseSharepointUri("sharepoint://a//b/c/");
	REQUIRE(r.ok);
	REQUIRE(r.uri.segments.size() == 3);
	REQUIRE(r.uri.RootRelativePath() == "a/b/c");
}

TEST_CASE("empty path is the drive root", "[uri]") {
	auto r = ParseSharepointUri("sharepoint://");
	REQUIRE(r.ok);
	REQUIRE(r.uri.segments.empty());
	REQUIRE(r.uri.FileName().empty());
}

TEST_CASE("dot and dotdot segments are rejected", "[uri]") {
	REQUIRE_FALSE(ParseSharepointUri("sharepoint://a/../b").ok);
	REQUIRE_FALSE(ParseSharepointUri("sharepoint://./b").ok);
}

TEST_CASE("id: form parses and forbids trailing segments", "[uri]") {
	auto ok = ParseSharepointUri("sharepoint://id:01ABCDEF");
	REQUIRE(ok.ok);
	REQUIRE(ok.uri.kind == SharepointUriKind::FILE_ID);
	REQUIRE(ok.uri.item_id == "01ABCDEF");
	REQUIRE(ok.uri.ToString() == "sharepoint://id:01ABCDEF");

	REQUIRE(ParseSharepointUri("sharepoint://id:01ABCDEF/").ok); // trailing slash tolerated
	REQUIRE_FALSE(ParseSharepointUri("sharepoint://id:").ok);
	REQUIRE_FALSE(ParseSharepointUri("sharepoint://id:abc/oops").ok); // a real typo still rejects
}

TEST_CASE("id: values are restricted to Graph's id alphabet", "[uri]") {
	// The id is spliced into /items/<id> URLs (including DELETE), so anything
	// that could change the URL's meaning is refused at parse time.
	REQUIRE(ParseSharepointUri("sharepoint://id:01KNPSQFNSEEL3YBPKXNGZ3JSQ5W7MTKIC").ok);
	REQUIRE(ParseSharepointUri("sharepoint://id:b!AbC-d_e.f").ok);
	for (const char *bad : {"sharepoint://id:..", "sharepoint://id:.", "sharepoint://id:x?$expand=children",
	                        "sharepoint://id:x#frag", "sharepoint://id:%2F..", "sharepoint://id:a b",
	                        "sharepoint://id:x&y", "sharepoint://id:x;y"}) {
		INFO(bad);
		REQUIRE_FALSE(ParseSharepointUri(bad).ok);
	}
}

TEST_CASE("?version= addresses an earlier version of a file", "[uri][versions]") {
	// '?' cannot appear in a SharePoint name, so the suffix is unambiguous.
	auto p = ParseSharepointUri("sharepoint://Finance/actuals.parquet?version=3.0");
	REQUIRE(p.ok);
	REQUIRE(p.uri.RootRelativePath() == "Finance/actuals.parquet");
	REQUIRE(p.uri.version == "3.0");
	REQUIRE(p.uri.ToString() == "sharepoint://Finance/actuals.parquet?version=3.0");

	auto id = ParseSharepointUri("sharepoint://id:01ABC?version=12.0");
	REQUIRE(id.ok);
	REQUIRE(id.uri.item_id == "01ABC");
	REQUIRE(id.uri.version == "12.0");
	REQUIRE(id.uri.ToString() == "sharepoint://id:01ABC?version=12.0");

	REQUIRE(ParseSharepointUri("sharepoint://a.csv").uri.version.empty());
	// A version id is SharePoint's "major.minor"; nothing else is spliced into a URL.
	REQUIRE_FALSE(ParseSharepointUri("sharepoint://a.csv?version=").ok);
	REQUIRE_FALSE(ParseSharepointUri("sharepoint://a.csv?version=1.0/../x").ok);
	REQUIRE_FALSE(ParseSharepointUri("sharepoint://a.csv?version=1.0&x=1").ok);
	REQUIRE_FALSE(ParseSharepointUri("sharepoint://?version=1.0").ok); // the root has no versions
	// Any other '?' stays part of the path (a glob character).
	auto glob = ParseSharepointUri("sharepoint://data/file?.csv");
	REQUIRE(glob.ok);
	REQUIRE(glob.uri.version.empty());
	REQUIRE(glob.uri.FileName() == "file?.csv");
}

TEST_CASE("names SharePoint forbids are caught before Graph sees them", "[uri]") {
	// ':' is also Graph's root:/path: delimiter -- sent through, it surfaced as
	// "Resource not found for the segment 'root:'", which explains nothing.
	REQUIRE(ForbiddenNameChar("report.csv") == '\0');
	REQUIRE(ForbiddenNameChar("it's #1 %41+b & {x} ü.txt") == '\0');
	for (char c : std::string("\"*:<>?\\|")) {
		INFO(c);
		REQUIRE(ForbiddenNameChar(std::string("a") + c + "b") == c);
	}
}

TEST_CASE("the drive root is recognised in every spelling", "[uri]") {
	REQUIRE(IsDriveRoot(ParseSharepointUri("sharepoint://").uri));
	REQUIRE(IsDriveRoot(ParseSharepointUri("sharepoint:///").uri));
	REQUIRE(IsDriveRoot(ParseSharepointUri("sharepoint:////").uri));
	REQUIRE_FALSE(IsDriveRoot(ParseSharepointUri("sharepoint://a").uri));
	REQUIRE_FALSE(IsDriveRoot(ParseSharepointUri("sharepoint://id:01ABC").uri));
}

TEST_CASE("non-sharepoint URIs are rejected", "[uri]") {
	REQUIRE_FALSE(IsSharepointUri("s3://bucket/x"));
	REQUIRE_FALSE(ParseSharepointUri("gdrive://a/b").ok);
}

TEST_CASE("core's fallback-glob probe on an id: URI is recognised", "[uri]") {
	// The synthesized shape must be recognised so Glob returns empty ...
	REQUIRE(IsFileIdFallbackGlobProbe("sharepoint://id:01ABC/**/*.parquet"));
	// ... but a genuine user typo must NOT be, so it keeps surfacing the error.
	REQUIRE_FALSE(IsFileIdFallbackGlobProbe("sharepoint://id:01ABC/oops"));
	REQUIRE_FALSE(IsFileIdFallbackGlobProbe("sharepoint://Finance/**/*.parquet"));
}

TEST_CASE("immutable-prefix matching is per-segment", "[uri]") {
	REQUIRE(PathMatchesAnyPrefix("sharepoint://lake/data/x.parquet", "sharepoint://lake"));
	REQUIRE(PathMatchesAnyPrefix("sharepoint://lake", "sharepoint://lake"));
	REQUIRE_FALSE(PathMatchesAnyPrefix("sharepoint://lakehouse/x", "sharepoint://lake"));
	REQUIRE(PathMatchesAnyPrefix("sharepoint://b/x", " a/ , sharepoint://b "));
	REQUIRE_FALSE(PathMatchesAnyPrefix("sharepoint://a/x", ""));
}

TEST_CASE("glob matches within a segment", "[glob]") {
	REQUIRE(MatchSegment("*.parquet", "actuals.parquet"));
	REQUIRE(MatchSegment("part-*.csv", "part-0001.csv"));
	REQUIRE(MatchSegment("file-??.txt", "file-07.txt"));
	REQUIRE_FALSE(MatchSegment("*.parquet", "actuals.csv"));
	REQUIRE_FALSE(MatchSegment("file-??.txt", "file-7.txt"));
	REQUIRE(HasGlobMetacharacters("*.parquet"));
	REQUIRE_FALSE(HasGlobMetacharacters("actuals.parquet"));
}

// A synthetic drive tree for the recursive-glob tests. No Graph, no I/O: the
// lister just reads this map, so GlobFiles is exercised end to end in the pure
// binary. Keys are root-relative folder paths ("" == the drive root).
static GlobLister TreeLister(const std::map<std::string, std::vector<GlobEntry>> &tree) {
	return [tree](const std::string &folder) -> std::vector<GlobEntry> {
		auto it = tree.find(folder);
		return it == tree.end() ? std::vector<GlobEntry> {} : it->second;
	};
}

static std::vector<std::string> Sorted(std::vector<std::string> v) {
	std::sort(v.begin(), v.end());
	return v;
}

TEST_CASE("recursive ** glob walks folders", "[glob]") {
	// ""              -> Finance/, readme.md
	// Finance         -> 2025/, 2026/, summary.parquet
	// Finance/2025    -> q1.parquet, q2.csv
	// Finance/2026    -> q1.parquet
	const std::map<std::string, std::vector<GlobEntry>> tree = {
	    {"", {{"Finance", true}, {"readme.md", false}}},
	    {"Finance", {{"2025", true}, {"2026", true}, {"summary.parquet", false}}},
	    {"Finance/2025", {{"q1.parquet", false}, {"q2.csv", false}}},
	    {"Finance/2026", {{"q1.parquet", false}}},
	};
	auto list = TreeLister(tree);

	// ** matches any depth (including zero: summary.parquet sits directly in Finance).
	REQUIRE(Sorted(GlobFiles({"Finance", "**", "*.parquet"}, list)) ==
	        std::vector<std::string> {"Finance/2025/q1.parquet", "Finance/2026/q1.parquet",
	                                  "Finance/summary.parquet"});

	// A single * is exactly one folder level -- summary.parquet (depth 0) is excluded.
	REQUIRE(Sorted(GlobFiles({"Finance", "*", "*.parquet"}, list)) ==
	        std::vector<std::string> {"Finance/2025/q1.parquet", "Finance/2026/q1.parquet"});

	// ** from the root, matching by extension across the whole tree.
	REQUIRE(Sorted(GlobFiles({"**", "*.csv"}, list)) == std::vector<std::string> {"Finance/2025/q2.csv"});

	// A trailing ** is every file beneath the folder (folders themselves excluded).
	REQUIRE(Sorted(GlobFiles({"Finance", "**"}, list)) ==
	        std::vector<std::string> {"Finance/2025/q1.parquet", "Finance/2025/q2.csv", "Finance/2026/q1.parquet",
	                                  "Finance/summary.parquet"});

	// No match -> empty, and each file is emitted exactly once (no ** double-count).
	REQUIRE(GlobFiles({"Finance", "**", "*.orc"}, list).empty());
	REQUIRE(GlobFiles({"**", "q1.parquet"}, list).size() == 2);
}

TEST_CASE("upload chunk size rounds down to a 320 KiB multiple", "[upload]") {
	// A default that is already a multiple is unchanged.
	REQUIRE(NormalizeUploadChunkSize(10ull * 1024 * 1024) == 10ull * 1024 * 1024);
	REQUIRE(NormalizeUploadChunkSize(kGraphUploadChunkMultiple) == kGraphUploadChunkMultiple);
	// A non-multiple rounds DOWN (the last chunk carries the remainder).
	REQUIRE(NormalizeUploadChunkSize(kGraphUploadChunkMultiple * 3 + 5) == kGraphUploadChunkMultiple * 3);
	// Below one multiple clamps up, never to zero -- the loop must progress.
	REQUIRE(NormalizeUploadChunkSize(1) == kGraphUploadChunkMultiple);
	REQUIRE(NormalizeUploadChunkSize(0) == kGraphUploadChunkMultiple);
	// Graph rejects any single request of 60 MiB or more: clamp to the largest
	// 320-KiB multiple below that, so one SET cannot make every upload fail.
	REQUIRE(kGraphUploadChunkMax < 60ull * 1024 * 1024);
	REQUIRE(kGraphUploadChunkMax % kGraphUploadChunkMultiple == 0);
	REQUIRE(NormalizeUploadChunkSize(1ull << 40) == kGraphUploadChunkMax);
	REQUIRE(NormalizeUploadChunkSize(60ull * 1024 * 1024) == kGraphUploadChunkMax);
}

TEST_CASE("content-range header is byte-inclusive", "[upload]") {
	REQUIRE(UploadContentRange(0, kGraphUploadChunkMultiple, 1000000) == "bytes 0-327679/1000000");
	// A final, ragged chunk: start 655360, length 344640 -> last byte 999999.
	REQUIRE(UploadContentRange(655360, 344640, 1000000) == "bytes 655360-999999/1000000");
}

TEST_CASE("absolute upload URL splits into origin and path", "[upload]") {
	std::string origin, rest;
	REQUIRE(SplitAbsoluteUrl("https://host.sharepoint.com/_api/v2.0/drive/items/x/upload?guid=abc", origin, rest));
	REQUIRE(origin == "https://host.sharepoint.com");
	REQUIRE(rest == "/_api/v2.0/drive/items/x/upload?guid=abc");

	REQUIRE(SplitAbsoluteUrl("https://host:8443/p", origin, rest));
	REQUIRE(origin == "https://host:8443");
	REQUIRE(rest == "/p");

	// No path -> the remainder defaults to "/".
	REQUIRE(SplitAbsoluteUrl("https://host.example.com", origin, rest));
	REQUIRE(origin == "https://host.example.com");
	REQUIRE(rest == "/");

	// A bare path is not an absolute URL.
	REQUIRE_FALSE(SplitAbsoluteUrl("/just/a/path", origin, rest));
}

TEST_CASE("only https URLs are followed or uploaded to", "[upload]") {
	// A redirect target / uploadUrl is itself a credential (tempauth), so a
	// downgrade to plain http must never be followed.
	REQUIRE(IsHttpsUrl("https://tenant.sharepoint.com/_layouts/15/download.aspx?tempauth=x"));
	REQUIRE(IsHttpsUrl("HTTPS://tenant.sharepoint.com/"));
	REQUIRE_FALSE(IsHttpsUrl("http://tenant.sharepoint.com/"));
	REQUIRE_FALSE(IsHttpsUrl("/relative/path"));
	REQUIRE_FALSE(IsHttpsUrl("https:/missing-slash"));
	REQUIRE_FALSE(IsHttpsUrl(""));
}

TEST_CASE("nextExpectedRanges start offset parses", "[upload]") {
	std::uint64_t s = 999;
	REQUIRE(ParseRangeStart("512-1023", s));
	REQUIRE(s == 512);
	REQUIRE(ParseRangeStart("655360-", s));
	REQUIRE(s == 655360);
	REQUIRE_FALSE(ParseRangeStart("-1", s));
	REQUIRE_FALSE(ParseRangeStart("", s));
}

TEST_CASE("block plan splits a read across block boundaries", "[blockcache]") {
	// A 25-byte file in blocks of 10: [0,10) [10,20) [20,25).
	auto p = PlanBlockCopies(8, 7, 10, 25); // 8..14 -> 2 bytes from block0, 5 from block1
	REQUIRE(p.size() == 2);
	REQUIRE(p[0].block_index == 0);
	REQUIRE(p[0].block_offset == 0);
	REQUIRE(p[0].block_length == 10);
	REQUIRE(p[0].src_in_block == 8);
	REQUIRE(p[0].dest_offset == 0);
	REQUIRE(p[0].length == 2);
	REQUIRE(p[1].block_index == 1);
	REQUIRE(p[1].block_offset == 10);
	REQUIRE(p[1].src_in_block == 0);
	REQUIRE(p[1].dest_offset == 2);
	REQUIRE(p[1].length == 5);

	// A read wholly inside the short final block.
	auto q = PlanBlockCopies(22, 3, 10, 25);
	REQUIRE(q.size() == 1);
	REQUIRE(q[0].block_index == 2);
	REQUIRE(q[0].block_offset == 20);
	REQUIRE(q[0].block_length == 5); // clamped to file
	REQUIRE(q[0].src_in_block == 2);
	REQUIRE(q[0].length == 3);
}

TEST_CASE("block cache fetches each block once and serves hits", "[blockcache]") {
	const std::string file = "0123456789abcdefghijklmno"; // 25 bytes
	int fetches = 0;
	auto fetch = [&](std::uint64_t off, std::uint64_t len) {
		fetches++;
		return file.substr(off, len);
	};
	SharepointBlockCache cache(1024);
	auto read = [&](std::uint64_t off, std::uint64_t len) {
		std::string out(len, '\0');
		cache.Read("id|ctag", 10, file.size(), off, len, &out[0], fetch);
		return out;
	};

	REQUIRE(read(0, 5) == "01234"); // block 0 fetched
	REQUIRE(fetches == 1);
	REQUIRE(read(5, 5) == "56789"); // block 0 hit
	REQUIRE(fetches == 1);
	REQUIRE(read(8, 7) == "89abcde"); // block 0 hit + block 1 fetch
	REQUIRE(fetches == 2);
	REQUIRE(read(20, 5) == "klmno"); // short block 2 fetch
	REQUIRE(fetches == 3);
	REQUIRE(read(0, 25) == file); // fully cached now
	REQUIRE(fetches == 3);
}

TEST_CASE("block cache never serves a block cut for another block size", "[blockcache]") {
	// Two sessions with different sharepoint_block_size_bytes read the same
	// file. Block 0 at size 4 must not be served for block 0 at size 10 -- the
	// copy would run past the end of the 4-byte block.
	const std::string file = "0123456789abcdefghij"; // 20 bytes
	int fetches = 0;
	auto fetch = [&](std::uint64_t off, std::uint64_t len) {
		fetches++;
		return file.substr(off, len);
	};
	SharepointBlockCache cache(1024);
	std::string small(4, '\0'), big(10, '\0');
	cache.Read("id|ctag", 4, file.size(), 0, 4, &small[0], fetch);
	cache.Read("id|ctag", 10, file.size(), 0, 10, &big[0], fetch);
	REQUIRE(small == "0123");
	REQUIRE(big == "0123456789");
	REQUIRE(fetches == 2);
}

TEST_CASE("a failed block fetch is not cached and does not wedge eviction", "[blockcache]") {
	const std::string file(300, 'q'); // 3 blocks of 100
	bool fail = true;
	int fetches = 0;
	auto fetch = [&](std::uint64_t off, std::uint64_t len) -> std::string {
		fetches++;
		if (fail) {
			throw std::runtime_error("HTTP 503");
		}
		return file.substr(off, len);
	};
	SharepointBlockCache cache(150); // room for one block
	std::string out(100, '\0');
	REQUIRE_THROWS(cache.Read("f", 100, 300, 200, 100, &out[0], fetch));
	REQUIRE(cache.ResidentBytes() == 0);

	// The failure left nothing behind: later loads still evict down to budget
	// (an unloaded block at the LRU tail must not block eviction forever)...
	fail = false;
	cache.Read("f", 100, 300, 0, 100, &out[0], fetch);
	cache.Read("f", 100, 300, 100, 100, &out[0], fetch);
	REQUIRE(cache.ResidentBytes() <= 150);
	// ...and a retry of the failed block fetches it afresh.
	cache.Read("f", 100, 300, 200, 100, &out[0], fetch);
	REQUIRE(fetches == 4);
	REQUIRE(cache.ResidentBytes() <= 150);
}

TEST_CASE("block cache accounting stays exact under concurrent loads", "[blockcache][concurrency]") {
	// Many threads load and evict blocks of several files through a cache that
	// holds only two blocks. Accounting and eviction must agree exactly: a
	// block evicted before its own bytes were counted used to drive the
	// unsigned resident counter below zero (wrapping) or past the budget.
	const std::uint64_t kBlock = 64;
	const std::string file(kBlock * 4, 'b');
	auto fetch = [&](std::uint64_t off, std::uint64_t len) {
		std::this_thread::yield();
		return file.substr(off, len);
	};
	SharepointBlockCache cache(2 * kBlock);
	std::atomic<bool> bad {false};
	std::vector<std::thread> threads;
	for (int t = 0; t < 8; t++) {
		threads.emplace_back([&, t] {
			std::string out(kBlock, '\0');
			for (int i = 0; i < 3000; i++) {
				const std::string key = "f" + std::to_string((t + i) % 5);
				const std::uint64_t block = static_cast<std::uint64_t>((i * 7 + t) % 4);
				cache.Read(key, kBlock, file.size(), block * kBlock, kBlock, &out[0], fetch);
				if (out != file.substr(block * kBlock, kBlock)) {
					bad = true;
				}
				const auto resident = cache.ResidentBytes();
				if (resident > 4 * kBlock || resident % kBlock != 0) {
					bad = true; // wrapped, or over budget by more than in-flight loads
				}
			}
		});
	}
	for (auto &th : threads) {
		th.join();
	}
	REQUIRE_FALSE(bad);
	REQUIRE(cache.ResidentBytes() <= 2 * kBlock);
}

TEST_CASE("block cache evicts LRU when over budget", "[blockcache]") {
	const std::string file(300, 'z'); // 3 blocks of 100
	int fetches = 0;
	auto fetch = [&](std::uint64_t off, std::uint64_t len) {
		fetches++;
		return file.substr(off, len);
	};
	// Budget holds only two 100-byte blocks.
	SharepointBlockCache cache(200);
	auto touch = [&](std::uint64_t block) {
		std::string out(100, '\0');
		cache.Read("k", 100, file.size(), block * 100, 100, &out[0], fetch);
	};

	touch(0);
	touch(1);
	REQUIRE(fetches == 2);
	REQUIRE(cache.ResidentBytes() == 200);
	touch(2); // evicts block 0 (LRU)
	REQUIRE(fetches == 3);
	REQUIRE(cache.ResidentBytes() == 200);
	touch(0); // block 0 was evicted -> refetched
	REQUIRE(fetches == 4);
}

TEST_CASE("graph errors classify by status and code", "[errors]") {
	REQUIRE(ClassifyGraphError(404, "itemNotFound") == GraphErrorKind::NOT_FOUND);
	REQUIRE(ClassifyGraphError(401, "") == GraphErrorKind::UNAUTHENTICATED);
	REQUIRE(ClassifyGraphError(429, "") == GraphErrorKind::THROTTLED);
	REQUIRE(ClassifyGraphError(503, "") == GraphErrorKind::THROTTLED);
	// A 400 that is really throttling, per the code.
	REQUIRE(ClassifyGraphError(400, "activityLimitReached") == GraphErrorKind::THROTTLED);
	REQUIRE(ClassifyGraphError(200, "") == GraphErrorKind::OK);
	REQUIRE(IsRetryable(GraphErrorKind::THROTTLED));
	REQUIRE_FALSE(IsRetryable(GraphErrorKind::UNAUTHENTICATED));
}

TEST_CASE("a plain 400 is the caller's bad request, not 'error'", "[errors]") {
	REQUIRE(ClassifyGraphError(400, "invalidRequest") == GraphErrorKind::BAD_REQUEST);
	REQUIRE(ClassifyGraphError(400, "") == GraphErrorKind::BAD_REQUEST);
	REQUIRE_FALSE(IsRetryable(GraphErrorKind::BAD_REQUEST));
	REQUIRE(ClassifyGraphError(418, "") == GraphErrorKind::OTHER);
}

TEST_CASE("a request that is not idempotent is re-sent only when Graph refused it", "[errors]") {
	// Throttling (429/503) means Graph did not apply the request: safe to send
	// again. A 5xx may have been applied before it failed -- re-sending a
	// rows/add would append the rows twice.
	REQUIRE(IsRetryableWhenNotIdempotent(GraphErrorKind::THROTTLED));
	REQUIRE_FALSE(IsRetryableWhenNotIdempotent(GraphErrorKind::SERVER));
	REQUIRE_FALSE(IsRetryableWhenNotIdempotent(GraphErrorKind::BAD_REQUEST));
	REQUIRE_FALSE(IsRetryableWhenNotIdempotent(GraphErrorKind::OTHER));
	REQUIRE(IsRetryable(GraphErrorKind::SERVER)); // unchanged for idempotent requests
}

TEST_CASE("errors map to DuckDB exception types", "[errors]") {
	REQUIRE(ExceptionTypeFor(GraphErrorKind::FORBIDDEN) == GraphExceptionType::PERMISSION);
	REQUIRE(ExceptionTypeFor(GraphErrorKind::BAD_REQUEST) == GraphExceptionType::INVALID_INPUT);
	REQUIRE(ExceptionTypeFor(GraphErrorKind::THROTTLED) == GraphExceptionType::IO);
	REQUIRE(ExceptionTypeFor(GraphErrorKind::SERVER) == GraphExceptionType::IO);
	REQUIRE(ExceptionTypeFor(GraphErrorKind::UNAUTHENTICATED) == GraphExceptionType::IO);
}

TEST_CASE("Retry-After is honoured in its seconds form only", "[errors]") {
	REQUIRE(ParseRetryAfterSeconds("") == 0);
	REQUIRE(ParseRetryAfterSeconds("7") == 7);
	REQUIRE(ParseRetryAfterSeconds(" 12 ") == 12);
	REQUIRE(ParseRetryAfterSeconds("Wed, 21 Oct 2026 07:28:00 GMT") == 0); // HTTP-date: not trusted
	REQUIRE(ParseRetryAfterSeconds("-3") == 0);
	REQUIRE(ParseRetryAfterSeconds("99999999999999999999") == kMaxRetryAfterSeconds); // clamped, no overflow
	REQUIRE(ParseRetryAfterSeconds("100000") == kMaxRetryAfterSeconds);
}

TEST_CASE("backoff doubles from 500 ms, caps at 20 s, honours Retry-After", "[errors]") {
	// jitter 1.0 = the nominal schedule.
	REQUIRE(BackoffDelayMs(1, 0, 1.0) == 500);
	REQUIRE(BackoffDelayMs(2, 0, 1.0) == 1000);
	REQUIRE(BackoffDelayMs(3, 0, 1.0) == 2000);
	REQUIRE(BackoffDelayMs(10, 0, 1.0) == 20000);
	REQUIRE(BackoffDelayMs(64, 0, 1.0) == 20000); // no shift overflow
	// +/-25% jitter, clamped to that band whatever the caller passes.
	REQUIRE(BackoffDelayMs(1, 0, 0.75) == 375);
	REQUIRE(BackoffDelayMs(1, 0, 1.25) == 625);
	REQUIRE(BackoffDelayMs(1, 0, 9.0) == 625);
	REQUIRE(BackoffDelayMs(1, 0, 0.0) == 375);
	// The server's Retry-After is a floor, never shortened by jitter.
	REQUIRE(BackoffDelayMs(1, 3, 0.75) == 3000);
	REQUIRE(BackoffDelayMs(5, 1, 1.0) == 8000);
}

TEST_CASE("graph error messages carry the code and stay one line", "[errors]") {
	const auto msg = FormatGraphError("move 'a' -> 'b'", 409, "nameAlreadyExists", "Name already exists");
	REQUIRE(msg == "sharepoint: move 'a' -> 'b' failed: HTTP 409 (conflict, nameAlreadyExists): Name already exists");
	REQUIRE(FormatGraphError("stat 'x'", 503, "", "") == "sharepoint: stat 'x' failed: HTTP 503 (throttled)");
	// Graph's message is truncated and newline-free.
	const auto long_msg = FormatGraphError("op", 400, "invalidRequest", std::string(1000, 'm') + "\nsecond line");
	REQUIRE(long_msg.size() < 400);
	REQUIRE(long_msg.find('\n') == std::string::npos);
}

TEST_CASE("a 403 says how to grant access, including Sites.Selected", "[errors]") {
	const auto msg = FormatGraphError("site 'Other'", 403, "accessDenied", "Access denied");
	REQUIRE(msg.find("HTTP 403 (forbidden, accessDenied): Access denied") != std::string::npos);
	REQUIRE(msg.find("Sites.Selected") != std::string::npos);
	REQUIRE(msg.find('\n') == std::string::npos);
	// Throttling sent as a 403 is not a permission problem: no hint.
	REQUIRE(FormatGraphError("op", 403, "activityLimitReached", "").find("Sites.Selected") == std::string::npos);
	REQUIRE(FormatGraphError("op", 404, "itemNotFound", "").find("Sites.Selected") == std::string::npos);
}

// ---------------------------------------------------------------------------
// Verbatim HTTP/1.1 for Graph's pre-authenticated URLs. httplib 0.27 (DuckDB
// 1.5) re-sorts a request's query parameters, and SharePoint's signed
// download/upload URLs then answer 401 -- so these are sent byte for byte.
// ---------------------------------------------------------------------------
TEST_CASE("raw request keeps the target byte for byte", "[rawhttp]") {
	std::string req;
	const std::string target = "/_layouts/15/download.aspx?UniqueId=abc&Translate=false&tempauth=v1.x&ApiVersion=2.0";
	REQUIRE(BuildRawHttpRequest("GET", "tenant.sharepoint.com", 443, target, {{"Range", "bytes=0-4"}}, "", req));
	REQUIRE(req == "GET " + target +
	                   " HTTP/1.1\r\nHost: tenant.sharepoint.com\r\nConnection: close\r\nRange: bytes=0-4\r\n"
	                   "Content-Length: 0\r\n\r\n");

	REQUIRE(BuildRawHttpRequest("PUT", "h", 443, "/u?a=1", {}, "xyz", req));
	REQUIRE(req.size() >= 3);
	REQUIRE(req.substr(req.size() - 3) == "xyz");
	REQUIRE(req.find("Content-Length: 3\r\n") != std::string::npos);
}

TEST_CASE("raw request refuses header and request-line injection", "[rawhttp]") {
	std::string req;
	REQUIRE_FALSE(BuildRawHttpRequest("GET", "h", 443, "/a b", {}, "", req));
	REQUIRE_FALSE(BuildRawHttpRequest("GET", "h", 443, "/a\r\nX: y", {}, "", req));
	REQUIRE_FALSE(BuildRawHttpRequest("GET", "h", 443, "no-leading-slash", {}, "", req));
	REQUIRE_FALSE(BuildRawHttpRequest("GET", "h\r\nX: y", 443, "/", {}, "", req));
	REQUIRE_FALSE(BuildRawHttpRequest("GET", "h", 443, "/", {{"Range", "bytes=0-1\r\nEvil: 1"}}, "", req));
	REQUIRE_FALSE(BuildRawHttpRequest("GET", "h", 443, "/", {{"Bad Name", "v"}}, "", req));
	REQUIRE_FALSE(BuildRawHttpRequest("G T", "h", 443, "/", {}, "", req));
}

TEST_CASE("raw response parses content-length, chunked and EOF bodies", "[rawhttp]") {
	RawHttpResponse r;
	REQUIRE(ParseRawHttpResponse("HTTP/1.1 206 Partial Content\r\nContent-Length: 5\r\n"
	                             "Content-Range: bytes 0-4/11\r\n\r\nhelloEXTRA",
	                             r));
	REQUIRE(r.status == 206);
	REQUIRE(r.body == "hello");
	REQUIRE(r.Header("content-range") == "bytes 0-4/11");

	REQUIRE(ParseRawHttpResponse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
	                             "5\r\nhello\r\n6;ext=1\r\n world\r\n0\r\n\r\n",
	                             r));
	REQUIRE(r.status == 200);
	REQUIRE(r.body == "hello world");

	// Neither header: the body runs to connection close.
	REQUIRE(ParseRawHttpResponse("HTTP/1.1 202 Accepted\r\nX: y\r\n\r\n{\"a\":1}", r));
	REQUIRE(r.status == 202);
	REQUIRE(r.body == "{\"a\":1}");

	// Truncated: promised more bytes than arrived.
	REQUIRE_FALSE(ParseRawHttpResponse("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort", r));
	REQUIRE_FALSE(ParseRawHttpResponse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhel", r));
	REQUIRE_FALSE(ParseRawHttpResponse("garbage", r));
	REQUIRE_FALSE(ParseRawHttpResponse("HTTP/1.1 200 OK\r\nContent-Length: 5", r)); // no end of head
}

TEST_CASE("https origin splits into host and port", "[rawhttp]") {
	std::string host;
	int port = 0;
	REQUIRE(SplitHttpsOrigin("https://tenant.sharepoint.com", host, port));
	REQUIRE(host == "tenant.sharepoint.com");
	REQUIRE(port == 443);
	REQUIRE(SplitHttpsOrigin("https://h:8443", host, port));
	REQUIRE(host == "h");
	REQUIRE(port == 8443);
	REQUIRE_FALSE(SplitHttpsOrigin("http://h", host, port));
	REQUIRE_FALSE(SplitHttpsOrigin("https://", host, port));
	REQUIRE_FALSE(SplitHttpsOrigin("https://h:0", host, port));
	REQUIRE_FALSE(SplitHttpsOrigin("https://h:99999", host, port));
	REQUIRE_FALSE(SplitHttpsOrigin("https://h:x", host, port));
}

TEST_CASE("raw request: reserved headers, non-ASCII values, Host port", "[rawhttp]") {
	std::string req;
	// The builder owns framing and routing headers; a caller copy would smuggle.
	for (const char *h : {"Content-Length", "transfer-encoding", "Host", "Connection"}) {
		INFO(h);
		REQUIRE_FALSE(BuildRawHttpRequest("GET", "h", 443, "/", {{h, "1"}}, "", req));
	}
	REQUIRE_FALSE(BuildRawHttpRequest("GET", "h", 443, "/", {{"X", "caf\xc3\xa9"}}, "", req));
	REQUIRE(BuildRawHttpRequest("GET", "h", 8443, "/", {}, "", req));
	REQUIRE(req.find("Host: h:8443\r\n") != std::string::npos);
	REQUIRE_FALSE(BuildRawHttpRequest("GET", "h", 0, "/", {}, "", req));
}

TEST_CASE("raw response framing is strict", "[rawhttp]") {
	RawHttpResponse r;
	// Conflicting framing is refused rather than guessed at.
	REQUIRE_FALSE(ParseRawHttpResponse("HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nab", r));
	REQUIRE_FALSE(ParseRawHttpResponse(
	    "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", r));
	REQUIRE_FALSE(
	    ParseRawHttpResponse("HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999999\r\n\r\n", r));
	// Identical duplicates are harmless.
	REQUIRE(ParseRawHttpResponse("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\nab", r));
	REQUIRE(r.body == "ab");
}

TEST_CASE("raw response completeness lets the reader stop before EOF", "[rawhttp]") {
	// A peer that ignores `Connection: close` must not make every request wait
	// for the socket timeout: a framed response is done when its body is.
	REQUIRE_FALSE(RawHttpResponseComplete("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n"));
	REQUIRE_FALSE(RawHttpResponseComplete("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhel"));
	REQUIRE(RawHttpResponseComplete("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello"));
	REQUIRE_FALSE(RawHttpResponseComplete("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n"));
	REQUIRE(RawHttpResponseComplete("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n"));
	// Unframed: only EOF ends it.
	REQUIRE_FALSE(RawHttpResponseComplete("HTTP/1.1 200 OK\r\n\r\nabc"));
}

TEST_CASE("https origin and absolute URL edge cases", "[rawhttp]") {
	std::string host;
	int port = 0;
	for (const char *bad : {"https://user@h", "https://h?x", "https://h#x", "https://[::1]", "https://h/p"}) {
		INFO(bad);
		REQUIRE_FALSE(SplitHttpsOrigin(bad, host, port));
	}
	std::string origin, rest;
	// A query with no path keeps its query.
	REQUIRE(SplitAbsoluteUrl("https://h?a=1&b=2", origin, rest));
	REQUIRE(origin == "https://h");
	REQUIRE(rest == "/?a=1&b=2");
}

TEST_CASE("ranged reply acceptance", "[rawhttp]") {
	std::string body = "hello";
	REQUIRE(AcceptRangeReply(206, "bytes 10-14/100", body, 10, 5));
	REQUIRE(body == "hello");
	// 206 of the wrong length or for the wrong start is not our range.
	body = "hell";
	REQUIRE_FALSE(AcceptRangeReply(206, "", body, 10, 5));
	body = "hello";
	REQUIRE_FALSE(AcceptRangeReply(206, "bytes 0-4/100", body, 10, 5));
	// 200 = whole file: sliced, or refused if too short.
	body = "0123456789abcdef";
	REQUIRE(AcceptRangeReply(200, "", body, 10, 5));
	REQUIRE(body == "abcde");
	body = "0123";
	REQUIRE_FALSE(AcceptRangeReply(200, "", body, 10, 5));
	body = "x";
	REQUIRE_FALSE(AcceptRangeReply(404, "", body, 0, 1));
}

// ---------------------------------------------------------------------------
// Identity: which endpoints may receive credentials, and how credential
// material is framed before it is hashed into a cache key.
// ---------------------------------------------------------------------------
TEST_CASE("only Microsoft cloud endpoints may receive credentials", "[identity]") {
	// sharepoint_graph_endpoint / sharepoint_login_endpoint are session
	// settings: without an allowlist any SQL user could point them at a host
	// they control and receive bearer tokens -- or the client secret itself.
	for (const char *ok : {"https://graph.microsoft.com", "https://graph.microsoft.com/", "https://graph.microsoft.us",
	                       "https://dod-graph.microsoft.us", "https://microsoftgraph.chinacloudapi.cn",
	                       "HTTPS://Graph.Microsoft.com"}) {
		INFO(ok);
		REQUIRE(IsAllowedGraphEndpoint(ok));
	}
	for (const char *ok : {"https://login.microsoftonline.com", "https://login.microsoftonline.us",
	                       "https://login.partner.microsoftonline.cn", "https://login.chinacloudapi.cn"}) {
		INFO(ok);
		REQUIRE(IsAllowedLoginEndpoint(ok));
	}
	for (const char *bad :
	     {"http://graph.microsoft.com", "https://graph.microsoft.com.evil.example", "https://evil.example",
	      "https://graph.microsoft.com:8443", "https://graph.microsoft.com/v1.0", "https://user@graph.microsoft.com",
	      "https://login.microsoftonline.com", ""}) {
		INFO(bad);
		REQUIRE_FALSE(IsAllowedGraphEndpoint(bad));
	}
	REQUIRE_FALSE(IsAllowedLoginEndpoint("https://graph.microsoft.com"));
	REQUIRE_FALSE(IsAllowedLoginEndpoint("http://login.microsoftonline.com"));
}

TEST_CASE("upload session URLs must be on the cloud's SharePoint host", "[identity][upload]") {
	// Observed live (2026-10-14): a SharePoint drive's uploadUrl is
	// https://<tenant>.sharepoint.com/[sites/<site>/]_api/v2.0/drives/.../uploadSession?...
	// and a OneDrive for Business drive's https://<tenant>-my.sharepoint.com/personal/...
	const std::string q = "/_api/v2.0/drives/b!x/items/01ABC/uploadSession?guid=g&overwrite=True&rename=False"
	                      "&dc=0&tempauth=v1.eyJ";
	const char *global = "https://graph.microsoft.com";
	for (const char *ok : {"https://contoso.sharepoint.com", "https://contoso-my.sharepoint.com",
	                       "https://Contoso.SharePoint.com", "HTTPS://contoso.sharepoint.com"}) {
		INFO(ok);
		REQUIRE(IsAllowedUploadUrl(std::string(ok) + q, global));
		REQUIRE(IsAllowedUploadUrl(std::string(ok) + q, "https://graph.microsoft.com/")); // trailing slash
	}
	REQUIRE(IsAllowedUploadUrl("https://contoso.sharepoint.com/sites/team/_api/v2.0/drives/x/uploadSession?a=b",
	                           global));
	REQUIRE(IsAllowedUploadUrl("https://contoso.sharepoint.com?a=b", global));

	// National clouds: the SharePoint suffix Microsoft documents for each.
	REQUIRE(IsAllowedUploadUrl("https://contoso.sharepoint.us" + q, "https://graph.microsoft.us"));
	REQUIRE(IsAllowedUploadUrl("https://contoso.sharepoint-mil.us" + q, "https://dod-graph.microsoft.us"));
	REQUIRE(IsAllowedUploadUrl("https://contoso.sharepoint.cn" + q, "https://microsoftgraph.chinacloudapi.cn"));
	// ... and only for that cloud.
	REQUIRE_FALSE(IsAllowedUploadUrl("https://contoso.sharepoint.com" + q, "https://graph.microsoft.us"));
	REQUIRE_FALSE(IsAllowedUploadUrl("https://contoso.sharepoint.us" + q, global));
	REQUIRE_FALSE(IsAllowedUploadUrl("https://contoso.sharepoint-mil.us" + q, "https://graph.microsoft.us"));
	REQUIRE_FALSE(IsAllowedUploadUrl("https://contoso.sharepoint.us" + q, "https://dod-graph.microsoft.us"));
	REQUIRE_FALSE(IsAllowedUploadUrl("https://contoso.sharepoint.cn" + q, global));
	// An endpoint that is not a known Graph cloud allows nothing.
	REQUIRE_FALSE(IsAllowedUploadUrl("https://contoso.sharepoint.com" + q, "https://evil.example"));
	REQUIRE_FALSE(IsAllowedUploadUrl("https://contoso.sharepoint.com" + q, "http://graph.microsoft.com"));
	REQUIRE_FALSE(IsAllowedUploadUrl("https://contoso.sharepoint.com" + q, ""));

	for (const char *bad : {
	         "http://contoso.sharepoint.com",              // not https
	         "contoso.sharepoint.com",                     // no scheme
	         "https://user@contoso.sharepoint.com",        // userinfo
	         "https://evil.example@contoso.sharepoint.com", // userinfo
	         "https://contoso.sharepoint.com@evil.example", // userinfo, real host evil
	         "https://user:pw@contoso.sharepoint.com",     // userinfo
	         "https://evil-sharepoint.com",                // look-alike
	         "https://contoso.evil-sharepoint.com",        // look-alike
	         "https://contososharepoint.com",              // no label boundary
	         "https://sharepoint.com.evil.net",            // suffix in the middle
	         "https://contoso.sharepoint.com.evil.net",    // suffix in the middle
	         "https://sharepoint.com",                     // the bare suffix is no tenant
	         "https://.sharepoint.com",                    // empty tenant label
	         "https://a.b.sharepoint.com",                 // exactly one tenant label
	         "https://contoso.sharepoint.com.",            // trailing dot
	         "https://contoso.sharepoint.com:443",         // any explicit port
	         "https://contoso.sharepoint.com:8443",        // port
	         "https://contoso.sharepoint.com:",            // empty port
	         "https://1.2.3.4",                            // IPv4 literal
	         "https://[::1]",                              // IPv6 literal
	         "https://[2001:db8::1]/x",                    // IPv6 literal
	         "https://contoso.sharepoint.com\\@evil.example", // backslash tricks
	         "https://contoso_x.sharepoint.com",           // not a hostname character
	         "https://contoso%2esharepoint.com",           // percent-encoded host
	         "https://contoso.sharepoint.com%2f@evil.example", "https:///contoso.sharepoint.com", "https://",
	         "", "https://files.contoso.com",              // vanity / custom domain
	         "https://graph.microsoft.com/v1.0/x",         // not a SharePoint host
	     }) {
		INFO(bad);
		REQUIRE_FALSE(IsAllowedUploadUrl(std::string(bad) + q, global));
		REQUIRE_FALSE(IsAllowedUploadUrl(bad, global));
	}
}

TEST_CASE("the upload allow-list accepts any tenant on the cloud's suffix", "[identity][upload]") {
	// A recorded decision, not an oversight (docs/hld.md 7a): the check pins
	// the CLOUD, not the tenant. Another tenant's host passes; trust that the
	// label is ours rests on the TLS reply from the allow-listed Graph host.
	const char *global = "https://graph.microsoft.com";
	REQUIRE(IsAllowedUploadUrl("https://attacker.sharepoint.com/_api/v2.0/drives/x/uploadSession?tempauth=t", global));
	REQUIRE(IsAllowedUploadUrl("https://attacker-my.sharepoint.com/personal/u/_api/v2.0/drive/items/i/uploadSession",
	                           global));
	REQUIRE(IsAllowedUploadUrl("https://attacker-my.sharepoint.us/x", "https://graph.microsoft.us"));
}

TEST_CASE("the upload allow-list and the sender agree on the host", "[identity][upload]") {
	// The allow-list parses the URL itself; the request is sent to the host
	// SplitAbsoluteUrl + SplitHttpsOrigin extract. Whenever the allow-list
	// says yes, the sender must reach exactly the host that was checked, on
	// 443. Both end the authority at the first of '/', '?' or '#'.
	struct Case {
		const char *url;
		const char *host; // expected (lowercased) host if allowed, else nullptr
	};
	const Case cases[] = {
	    {"https://contoso.sharepoint.com/_api/v2.0/x/uploadSession?tempauth=t", "contoso.sharepoint.com"},
	    {"https://contoso-my.sharepoint.com/personal/u?x=1", "contoso-my.sharepoint.com"},
	    {"https://Contoso.SharePoint.com/x", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com?tempauth=t", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com#frag", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com?x=@evil.example", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com#@evil.example", "contoso.sharepoint.com"},
	    {"https://contoso.sharepoint.com/@evil.example", "contoso.sharepoint.com"},
	    {"https://evil.example?@contoso.sharepoint.com", nullptr},
	    {"https://evil.example#.contoso.sharepoint.com", nullptr},
	    {"https://evil.example/.contoso.sharepoint.com", nullptr},
	    {"https://contoso.sharepoint.com@evil.example/x", nullptr},
	    {"https://contoso.sharepoint.com:443/x", nullptr},
	    {"https://contoso.sharepoint.com\\.evil.example/x", nullptr},
	};
	for (const auto &c : cases) {
		INFO(c.url);
		const bool allowed = IsAllowedUploadUrl(c.url, "https://graph.microsoft.com");
		REQUIRE(allowed == (c.host != nullptr));
		if (!allowed) {
			continue;
		}
		std::string origin, target, host;
		int port = 0;
		REQUIRE(SplitAbsoluteUrl(c.url, origin, target));
		REQUIRE(SplitHttpsOrigin(origin, host, port));
		std::string lower = host;
		std::transform(lower.begin(), lower.end(), lower.begin(),
		               [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
		REQUIRE(lower == c.host);
		REQUIRE(port == 443);
		REQUIRE(target.front() == '/');
	}
}

TEST_CASE("the upload refusal never carries the signed query", "[identity][upload]") {
	for (const char *url : {"https://evil.example/_api/v2.0/x/uploadSession?guid=g&tempauth=SECRET",
	                        "https://SECRETUSER:SECRETPW@evil.example:8443/SECRETPATH?tempauth=SECRET#SECRET",
	                        "http://contoso.sharepoint.com/SECRETPATH?tempauth=SECRET",
	                        "garbage?tempauth=SECRET", "https://evil.example?tempauth=SECRET"}) {
		for (const char *endpoint : {"https://graph.microsoft.com", "https://graph.microsoft.us", "https://bogus"}) {
			INFO(url << " / " << endpoint);
			REQUIRE_FALSE(IsAllowedUploadUrl(url, endpoint));
			const std::string msg = UploadUrlRefusalMessage(url, endpoint);
			REQUIRE(msg.find("SECRET") == std::string::npos);
			REQUIRE(msg.find("tempauth") == std::string::npos);
			REQUIRE(msg.find("refusing upload session URL") != std::string::npos);
		}
	}
	const std::string m =
	    UploadUrlRefusalMessage("https://evil.example/x?tempauth=SECRET", "https://graph.microsoft.com");
	REQUIRE(m.find("'https://evil.example'") != std::string::npos);
	REQUIRE(m.find("https://<tenant>.sharepoint.com") != std::string::npos);
	REQUIRE(UploadUrlRefusalMessage("https://x.sharepoint.cn/x", "https://microsoftgraph.chinacloudapi.cn")
	            .find("https://<tenant>.sharepoint.cn") != std::string::npos);
}

TEST_CASE("an upload URL is shown without its signed query", "[identity][upload]") {
	REQUIRE(UrlOriginForDisplay("https://contoso.sharepoint.com/_api/v2.0/x/uploadSession?tempauth=SECRET") ==
	        "https://contoso.sharepoint.com");
	REQUIRE(UrlOriginForDisplay("https://user:pw@evil.example:8443/p?tempauth=SECRET#f") ==
	        "https://evil.example:8443");
	REQUIRE(UrlOriginForDisplay("https://evil.example?tempauth=SECRET") == "https://evil.example");
	REQUIRE(UrlOriginForDisplay("http://evil.example#x") == "http://evil.example");
	REQUIRE(UrlOriginForDisplay("no scheme?tempauth=SECRET") == "<unparseable URL>");
	REQUIRE(UrlOriginForDisplay("") == "<unparseable URL>");
	for (const char *u : {"https://a.example/?tempauth=SECRET", "https://SECRET@a.example/", "x?SECRET"}) {
		INFO(u);
		REQUIRE(UrlOriginForDisplay(u).find("SECRET") == std::string::npos);
	}
}

TEST_CASE("credential material framing is unambiguous", "[identity]") {
	// "a|b" + "c" and "a" + "b|c" must never frame to the same key material.
	REQUIRE(FrameCredentialMaterial({"a|b", "c"}) != FrameCredentialMaterial({"a", "b|c"}));
	REQUIRE(FrameCredentialMaterial({"ab", ""}) != FrameCredentialMaterial({"a", "b"}));
	REQUIRE(FrameCredentialMaterial({"", ""}) != FrameCredentialMaterial({""}));
	REQUIRE(FrameCredentialMaterial({"x", "y"}) == FrameCredentialMaterial({"x", "y"}));
}

TEST_CASE("the default scope follows the Graph cloud", "[identity]") {
	REQUIRE(DefaultGraphScope("https://graph.microsoft.com") == "https://graph.microsoft.com/.default");
	REQUIRE(DefaultGraphScope("https://graph.microsoft.us/") == "https://graph.microsoft.us/.default");
}

TEST_CASE("tenant ids are a GUID or a domain", "[identity]") {
	// The tenant is spliced into the token URL path: "/<tenant>/oauth2/...".
	REQUIRE(IsValidTenantId("72f988bf-86f1-41af-91ab-2d7cd011db47"));
	REQUIRE(IsValidTenantId("contoso.onmicrosoft.com"));
	REQUIRE(IsValidTenantId("organizations"));
	for (const char *bad : {"", "a/b", "x?y", "x#y", "..", "a b", "contoso.com/../evil", "%2e%2e"}) {
		INFO(bad);
		REQUIRE_FALSE(IsValidTenantId(bad));
	}
}

TEST_CASE("call counters count, snapshot by name and reset", "[counters]") {
	ResetCounters();
	IncrementCounter(Counter::STAT);
	IncrementCounter(Counter::STAT);
	IncrementCounter(Counter::BYTES_READ, 4096);
	std::map<std::string, std::uint64_t> snap;
	std::set<std::string> names;
	for (const auto &kv : SnapshotCounters()) {
		snap[kv.first] = kv.second;
		names.insert(kv.first);
		REQUIRE(std::string(kv.first) != "unknown"); // every counter is named
	}
	REQUIRE(names.size() == static_cast<std::size_t>(Counter::COUNT_)); // names are unique
	REQUIRE(snap["stat"] == 2);
	REQUIRE(snap["bytes_read"] == 4096);
	REQUIRE(snap["read_range"] == 0);
	REQUIRE(snap.count("workbook") == 1);
	REQUIRE(snap.count("list") == 1);
	ResetCounters();
	for (const auto &kv : SnapshotCounters()) {
		REQUIRE(kv.second == 0);
	}
}

// ---------------------------------------------------------------------------
// Streaming writes: the write-handle state machine. A handle holds at most one
// chunk; a full chunk is flushed (as a non-final session chunk, total "*") only
// when MORE bytes arrive, so a file of exactly one chunk stays a single PUT and
// the final chunk is never empty.
// ---------------------------------------------------------------------------
namespace {

//! Drive a ChunkedUploadBuffer through StreamInto -- the SAME loop
//! SharepointFileSystem::Write runs -- and record each non-final chunk's
//! Content-Range. Returns the close action.
ChunkedUploadBuffer::CloseAction Stream(ChunkedUploadBuffer &buf, const std::vector<std::size_t> &writes,
                                        std::vector<std::string> &flushed) {
	for (auto n : writes) {
		std::string data(n, 'x');
		StreamInto(buf, data.data(), n, [&] {
			REQUIRE(buf.Pending().size() == buf.ChunkBytes());
			flushed.push_back(buf.ContentRange(false));
		});
		REQUIRE(buf.Pending().size() <= buf.ChunkBytes());
	}
	return buf.OnClose();
}

} // namespace

TEST_CASE("streaming upload: small files stay a single PUT", "[upload][streaming]") {
	const std::uint64_t C = kGraphUploadChunkMultiple;
	for (std::uint64_t size : {std::uint64_t(0), std::uint64_t(1), C - 1, C}) {
		INFO(size);
		ChunkedUploadBuffer buf(C);
		std::vector<std::string> flushed;
		auto action = Stream(buf, {static_cast<std::size_t>(size)}, flushed);
		REQUIRE(flushed.empty());
		REQUIRE(action == ChunkedUploadBuffer::CloseAction::SINGLE_REQUEST);
		REQUIRE_FALSE(buf.SessionStarted());
		REQUIRE(buf.Total() == size);
	}
}

TEST_CASE("streaming upload: large files flush full chunks as they fill", "[upload][streaming]") {
	const std::uint64_t C = kGraphUploadChunkMultiple;
	ChunkedUploadBuffer buf(C);
	std::vector<std::string> flushed;
	// 3 full chunks + 17 bytes, arriving in awkward, chunk-straddling writes.
	auto action = Stream(buf, {1000, static_cast<std::size_t>(C), static_cast<std::size_t>(2 * C - 1000), 17},
	                     flushed);
	REQUIRE(action == ChunkedUploadBuffer::CloseAction::FINAL_CHUNK);
	REQUIRE(buf.SessionStarted());
	REQUIRE(flushed == std::vector<std::string> {"bytes 0-327679/*", "bytes 327680-655359/*",
	                                              "bytes 655360-983039/*"});
	REQUIRE(buf.Offset() == 3 * C);
	REQUIRE(buf.Pending().size() == 17);
	REQUIRE(buf.Total() == 3 * C + 17);
	REQUIRE(buf.ContentRange(true) == "bytes 983040-983056/983057");
	// Memory bound: the buffer never held more than one chunk.
	REQUIRE(buf.Peak() == C);
}

TEST_CASE("streaming upload: an exact multiple keeps its last chunk for close", "[upload][streaming]") {
	const std::uint64_t C = kGraphUploadChunkMultiple;
	ChunkedUploadBuffer buf(C);
	std::vector<std::string> flushed;
	// 2 chunks exactly: the second is NOT flushed early, because nobody knows
	// yet that it is the last -- it goes up on close carrying the total.
	auto action = Stream(buf, {static_cast<std::size_t>(2 * C)}, flushed);
	REQUIRE(flushed.size() == 1);
	REQUIRE(action == ChunkedUploadBuffer::CloseAction::FINAL_CHUNK);
	REQUIRE(buf.Pending().size() == C);
	REQUIRE(buf.ContentRange(true) == "bytes 327680-655359/655360");
}

TEST_CASE("streaming upload: one huge write is still chunked, not buffered whole", "[upload][streaming]") {
	const std::uint64_t C = kGraphUploadChunkMultiple;
	ChunkedUploadBuffer buf(C);
	std::vector<std::string> flushed;
	Stream(buf, {static_cast<std::size_t>(10 * C + 5)}, flushed);
	REQUIRE(flushed.size() == 10);
	REQUIRE(buf.Peak() == C);
}

TEST_CASE("streaming upload: chunk size is normalised to the Graph multiple", "[upload][streaming]") {
	ChunkedUploadBuffer buf(kGraphUploadChunkMultiple * 3 + 5);
	REQUIRE(buf.ChunkBytes() == kGraphUploadChunkMultiple * 3);
	ChunkedUploadBuffer tiny(1);
	REQUIRE(tiny.ChunkBytes() == kGraphUploadChunkMultiple);
}

TEST_CASE("streaming upload: a resume offset must fall inside the pending chunk", "[upload][streaming]") {
	const std::uint64_t C = kGraphUploadChunkMultiple;
	ChunkedUploadBuffer buf(C);
	std::vector<std::string> flushed;
	Stream(buf, {static_cast<std::size_t>(C + 100)}, flushed); // offset C, 100 pending
	std::size_t skip = 999;
	REQUIRE(buf.ResumeSkip(C, skip));
	REQUIRE(skip == 0);
	REQUIRE(buf.ResumeSkip(C + 40, skip));
	REQUIRE(skip == 40);
	REQUIRE(buf.ResumeSkip(C + 100, skip)); // server has it all
	REQUIRE(skip == 100);
	// Before the chunk: those bytes are gone from memory, cannot be resent.
	REQUIRE_FALSE(buf.ResumeSkip(C - 1, skip));
	// Past what we ever sent: nonsense.
	REQUIRE_FALSE(buf.ResumeSkip(C + 101, skip));
}

TEST_CASE("max counters keep the high-water mark", "[counters]") {
	ResetCounters();
	RecordMaxCounter(Counter::UPLOAD_BUFFER_PEAK, 10);
	RecordMaxCounter(Counter::UPLOAD_BUFFER_PEAK, 30);
	RecordMaxCounter(Counter::UPLOAD_BUFFER_PEAK, 20);
	std::map<std::string, std::uint64_t> snap;
	for (const auto &kv : SnapshotCounters()) {
		snap[kv.first] = kv.second;
	}
	REQUIRE(snap["upload_buffer_peak"] == 30);
	REQUIRE(snap.count("upload_commit") == 1);
	REQUIRE(snap.count("upload_abort") == 1);
	ResetCounters();
}

TEST_CASE("streaming upload: a failed send leaves the chunk pending and unsent", "[upload][streaming]") {
	const std::uint64_t C = kGraphUploadChunkMultiple;
	ChunkedUploadBuffer buf(C);
	std::string data(static_cast<std::size_t>(C + 10), 'x');
	REQUIRE_THROWS(StreamInto(buf, data.data(), data.size(), [] { throw std::runtime_error("network"); }));
	// Nothing was marked sent: the full chunk is still pending, offset 0.
	REQUIRE(buf.Offset() == 0);
	REQUIRE(buf.Pending().size() == C);
	REQUIRE_FALSE(buf.SessionStarted());
}

TEST_CASE("streaming upload: content range of a resumed chunk", "[upload][streaming]") {
	const std::uint64_t C = kGraphUploadChunkMultiple;
	ChunkedUploadBuffer buf(C);
	std::vector<std::string> flushed;
	Stream(buf, {static_cast<std::size_t>(C + 100)}, flushed); // offset C, 100 pending
	REQUIRE(buf.ContentRange(false, 40) == "bytes 327720-327779/*");
	REQUIRE(buf.ContentRange(true, 40) == "bytes 327720-327779/327780");
	REQUIRE(buf.ContentRange(true, 0) == "bytes 327680-327779/327780");
}

TEST_CASE("streaming upload: a small file does not allocate a whole chunk", "[upload][streaming]") {
	// A handle per open file (COPY ... PARTITION_BY keeps many open): memory
	// must follow what was written, not the chunk size.
	ChunkedUploadBuffer buf(kGraphUploadChunkMax);
	const char one = 'x';
	REQUIRE(buf.Fill(&one, 1) == 1);
	REQUIRE(buf.Pending().capacity() < 4096);
	std::string some(100000, 'y');
	REQUIRE(buf.Fill(some.data(), some.size()) == some.size());
	REQUIRE(buf.Pending().capacity() < 4 * 100001);
}

TEST_CASE("raw request head is the request minus its body", "[rawhttp]") {
	// The body is sent separately (no copy of a chunk into a request string).
	std::string head, whole;
	REQUIRE(BuildRawHttpHead("PUT", "h", 443, "/u?a=1", {{"Content-Range", "bytes 0-2/3"}}, 3, head));
	REQUIRE(BuildRawHttpRequest("PUT", "h", 443, "/u?a=1", {{"Content-Range", "bytes 0-2/3"}}, "xyz", whole));
	REQUIRE(whole == head + "xyz");
	REQUIRE_FALSE(BuildRawHttpHead("PUT", "h", 443, "/u", {{"Content-Length", "9"}}, 3, head));
}

TEST_CASE("GlobItems also returns the folders a pattern matches", "[glob]") {
	// For sharepoint_permissions: a folder shared with everyone exposes its
	// whole tree, so an audit must see the folders a glob matches too. Found
	// by exploratory testing of duckdb-gdrive, 2026-11-07.
	const std::map<std::string, std::vector<GlobEntry>> tree = {
	    {"", {{"Finance", true}, {"readme.md", false}}},
	    {"Finance", {{"2025", true}, {"summary.parquet", false}}},
	    {"Finance/2025", {{"q1.parquet", false}}},
	};
	auto list = TreeLister(tree);
	REQUIRE(Sorted(GlobItems({"Finance", "*"}, list)) ==
	        std::vector<std::string> {"Finance/2025", "Finance/summary.parquet"});
	REQUIRE(Sorted(GlobItems({"Finance", "**"}, list)) ==
	        std::vector<std::string> {"Finance/2025", "Finance/2025/q1.parquet", "Finance/summary.parquet"});
	// A file pattern matches no folder: GlobItems is GlobFiles plus folders.
	REQUIRE(Sorted(GlobItems({"**", "*.parquet"}, list)) == Sorted(GlobFiles({"**", "*.parquet"}, list)));
	// GlobFiles is unchanged: files only.
	REQUIRE(Sorted(GlobFiles({"Finance", "*"}, list)) == std::vector<std::string> {"Finance/summary.parquet"});
}

TEST_CASE("a read that waits for another thread's fetch can be stopped", "[blockcache]") {
	SharepointBlockCache cache;
	std::atomic<bool> fetching {false}, go_on {false};
	std::thread slow([&] {
		char out[4];
		cache.Read("f", 4, 4, 0, 4, out, [&](uint64_t, uint64_t) {
			fetching = true;
			// as long as it takes, but not for ever if the test fails
			for (int i = 0; i < 300 && !go_on; i++) {
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			return std::string("data");
		});
	});
	while (!fetching) {
		std::this_thread::yield();
	}
	bool own_fetch = false;
	char out[4];
	const auto start = std::chrono::steady_clock::now();
	auto stopped = [&] {
		cache.Read(
		    "f", 4, 4, 0, 4, out,
		    [&](uint64_t, uint64_t) {
			    own_fetch = true;
			    return std::string("data");
		    },
		    [] { throw std::logic_error("stopped"); });
	};
	CHECK_THROWS_AS(stopped(), std::logic_error);
	CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
	CHECK_FALSE(own_fetch);
	go_on = true;
	slow.join();
	// the fetch itself was not harmed
	cache.Read("f", 4, 4, 0, 4, out, [&](uint64_t, uint64_t) -> std::string { throw std::logic_error("not cached"); });
	CHECK(std::string(out, 4) == "data");
}
