// The sharepoint:// virtual filesystem: DuckDB's FileSystem API mapped onto
// Graph driveItems (GraphClient), with the shared block cache for reads and
// the immutable-prefix metadata cache. Proven by the live SQL suite and e2e.
#include "sharepoint_filesystem.hpp"
#include "sharepoint_banner.hpp"
#include "sharepoint_uri.hpp"
#include "sharepoint_counters.hpp"
#include "sharepoint_glob.hpp"
#include "sharepoint_weburl.hpp"

#include "datazoo/http_duckdb/query.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/file_opener.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/client_context.hpp"

#include <cstdint>
#include <cstring>
#include <unordered_set>

namespace duckdb {
namespace sharepoint {

namespace {

SharepointUri ParseOrThrow(const string &path) {
	auto parsed = ParseSharepointUri(path);
	if (!parsed.ok) {
		throw IOException("sharepoint: %s", parsed.error);
	}
	return parsed.uri;
}

//! For a call that changes something: an earlier version is read-only (and
//! its path, version stripped, names the current file -- which must not be
//! what a delete or move of "x?version=1.0" hits).
SharepointUri ParseForChange(const string &path) {
	auto uri = ParseOrThrow(path);
	if (!uri.version.empty()) {
		throw IOException("sharepoint: '%s' is an earlier version, which is read-only", path);
	}
	return uri;
}

//! The item a read URI names: by path or id, and for "?version=" that version.
DriveItemMeta StatUri(GraphClient &client, const SharepointUri &uri) {
	auto meta = uri.kind == SharepointUriKind::FILE_ID ? client.StatById(uri.item_id)
	                                                   : client.StatByPath(uri.RootRelativePath());
	if (uri.version.empty() || !meta.found || meta.is_folder) {
		return meta;
	}
	return client.StatVersion(meta.id, uri.version);
}

// Secrets and settings are resolved through the opener, which works for a
// client connection AND for the database-level opener DuckDB uses when it
// opens an ATTACHed database file (which has no ClientContext).
optional_ptr<FileOpener> RequireOpener(optional_ptr<FileOpener> opener, const char *op) {
	if (!FileOpener::TryGetSecretManager(opener)) {
		throw IOException("sharepoint: %s needs a database context to look up secrets, but none was available", op);
	}
	return opener;
}

idx_t UploadChunkBytes(optional_ptr<FileOpener> opener) {
	Value v;
	if (FileOpener::TryGetCurrentSetting(opener, "sharepoint_upload_chunk_bytes", v) && !v.IsNull()) {
		return v.GetValue<idx_t>();
	}
	return 10ULL * 1024 * 1024;
}

idx_t BlockSizeBytes(optional_ptr<FileOpener> opener) {
	Value v;
	if (FileOpener::TryGetCurrentSetting(opener, "sharepoint_block_size_bytes", v) && !v.IsNull()) {
		const auto requested = v.GetValue<idx_t>();
		if (requested == 0) {
			return 0; // cache disabled: exact ranges
		}
		// Clamped to [64 KiB, 64 MiB]: each block is one ranged GET held in
		// memory, so an unbounded value turns small reads into whole-file
		// downloads, and a tiny one costs a redirect + TLS handshake per block.
		return MaxValue<idx_t>(64ULL * 1024, MinValue<idx_t>(requested, 64ULL * 1024 * 1024));
	}
	return 8ULL * 1024 * 1024;
}

string ImmutablePrefixes(optional_ptr<FileOpener> opener) {
	Value v;
	if (FileOpener::TryGetCurrentSetting(opener, "sharepoint_immutable_prefixes", v) && !v.IsNull()) {
		return v.ToString();
	}
	return string();
}

//! Entries the immutable-prefix metadata cache may hold before it is simply
//! cleared: a few hundred bytes each, so ~5 MB worst case.
constexpr idx_t kMaxMetaCacheEntries = 20000;

//! Refuse to CREATE an item whose name SharePoint forbids -- before Graph
//! answers with an opaque 400.
void CheckCreatableNames(const SharepointUri &uri, const string &path) {
	for (const auto &segment : uri.segments) {
		const char bad = ForbiddenNameChar(segment);
		if (bad != '\0') {
			throw InvalidInputException("sharepoint: '%s': SharePoint does not allow '%s' in file or folder names "
			                            "(forbidden: \" * : < > ? \\ |)",
			                            path, string(1, bad));
		}
	}
}

bool PermanentDelete(optional_ptr<FileOpener> opener) {
	Value v;
	if (FileOpener::TryGetCurrentSetting(opener, "sharepoint_permanent_delete", v) && !v.IsNull()) {
		return v.GetValue<bool>();
	}
	return false;
}

} // namespace

SharepointFileHandle::SharepointFileHandle(FileSystem &fs, string path, FileOpenFlags flags, AuthContext auth)
    : FileHandle(fs, std::move(path), flags), auth(std::move(auth)) {
}

SharepointFileHandle::~SharepointFileHandle() {
	// A handle destroyed with an upload session still open was never
	// successfully closed (an exception unwound through the writer, e.g. a
	// COPY whose query failed mid-stream). Discard the session so nothing is
	// published -- not even SharePoint's 0-byte placeholder. Never throws.
	if (session.IsOpen()) {
		GraphClient client(auth);
		client.AbortUploadSession(session);
	}
}

void SharepointFileHandle::CancelWrite() noexcept {
	if (!is_write) {
		return;
	}
	// Same outcome as a failed Close(): nothing is committed, ever. Mark the
	// handle so a Close() that still follows cannot publish what was written.
	is_write = false;
	write_failed = true;
	if (session.IsOpen()) {
		try {
			GraphClient client(auth);
			client.AbortUploadSession(session);
		} catch (...) { // NOLINT: best effort; an abandoned session expires on its own
		}
	}
	upload.reset();
}

void SharepointFileHandle::Close() {
	if (!is_write) {
		return;
	}
	is_write = false; // a second Close() must not publish twice
	GraphClient client(auth);
	if (write_failed || !upload) {
		// A write already failed: never publish a truncated file.
		client.AbortUploadSession(session);
		return;
	}
	string written_id;
	try {
		DriveItemMeta written;
		if (upload->OnClose() == ChunkedUploadBuffer::CloseAction::SINGLE_REQUEST) {
			// Never outgrew one chunk: one PUT. A zero-length write still
			// creates an empty file, matching local-fs semantics.
			written = client.PutContent(write_root_relative, upload->Pending());
		} else {
			// The last chunk carries the total; the commit publishes the file.
			client.SendUploadChunk(session, *upload, /*final=*/true);
			written = client.CommitUploadSession(session, upload->Total());
		}
		written_id = written.id;
	} catch (...) {
		// A failed close is a failed write: discard the session (nothing is
		// published) and let the error surface.
		write_failed = true;
		client.AbortUploadSession(session);
		static_cast<SharepointFileSystem &>(file_system).InvalidateMeta(auth.identity + "|" + write_root_relative);
		throw;
	}
	upload.reset();
	unpublished.reset();
	auto &fs = static_cast<SharepointFileSystem &>(file_system);
	fs.InvalidateMeta(auth.identity + "|" + write_root_relative);
	// After the invalidation, which also forgets earlier writes of this path.
	if (!written_id.empty()) {
		fs.RememberWrite(auth.identity + "|" + write_root_relative, written_id);
	}
}

bool SharepointFileSystem::MetaCacheGet(const string &key, DriveItemMeta &out) {
	lock_guard<mutex> guard(meta_cache_lock);
	auto it = meta_cache.find(key);
	if (it == meta_cache.end()) {
		return false;
	}
	out = it->second;
	return true;
}

void SharepointFileSystem::MetaCachePut(const string &key, const DriveItemMeta &meta) {
	lock_guard<mutex> guard(meta_cache_lock);
	if (meta_cache.size() >= kMaxMetaCacheEntries) {
		meta_cache.clear(); // crude but bounded; a miss only costs one stat
	}
	meta_cache[key] = meta;
}

void SharepointFileSystem::InvalidateMetaById(const string &item_id) {
	lock_guard<mutex> guard(meta_cache_lock);
	for (auto it = meta_cache.begin(); it != meta_cache.end();) {
		if (it->second.id == item_id) {
			it = meta_cache.erase(it);
		} else {
			++it;
		}
	}
}

void SharepointFileSystem::RememberWrite(const string &key, const string &item_id) {
	lock_guard<mutex> guard(meta_cache_lock);
	if (recent_writes.size() >= kMaxMetaCacheEntries) {
		recent_writes.clear();
	}
	recent_writes[key] = item_id;
}

bool SharepointFileSystem::RecentWrite(const string &key, string &item_id) {
	lock_guard<mutex> guard(meta_cache_lock);
	auto it = recent_writes.find(key);
	if (it == recent_writes.end()) {
		return false;
	}
	item_id = it->second;
	return true;
}

void SharepointFileSystem::InvalidateMeta(const string &key) {
	lock_guard<mutex> guard(meta_cache_lock);
	meta_cache.erase(key);
	recent_writes.erase(key);
	const string folder_prefix = key + "/";
	for (auto it = meta_cache.begin(); it != meta_cache.end();) {
		if (it->first.compare(0, folder_prefix.size(), folder_prefix) == 0) {
			it = meta_cache.erase(it);
		} else {
			++it;
		}
	}
}

bool SharepointFileSystem::CanHandleFile(const string &fpath) {
	return IsSharepointUri(fpath) || IsBrowserUrl(fpath);
}

unique_ptr<FileHandle> SharepointFileSystem::OpenFile(const string &path, FileOpenFlags flags,
                                                      optional_ptr<FileOpener> opener) {
	DATAZOO_GUARDED_BLOCK(SHAREPOINT_BANNER, {
		auto context = RequireOpener(opener, "open");
		auto target = ResolveSharepointPath(context, path);
		auto uri = ParseOrThrow(target.path);
		auto &auth = target.auth;

		if (flags.OpenForAppending()) {
			// Graph replaces whole files; "append" would silently drop the existing
			// content. Refuse instead.
			throw NotImplementedException("sharepoint: appending to '%s' is not supported -- Graph replaces whole files",
			                              path);
		}
		if (flags.OpenForWriting()) {
			if (!uri.version.empty()) {
				throw IOException("sharepoint: '%s' is an earlier version, which is read-only", path);
			}
			if (uri.kind != SharepointUriKind::PATH) {
				if (IsConsumerOneDriveUrl(path)) {
					throw IOException("sharepoint: '%s' is a personal OneDrive address, which names one existing "
					                  "file; to write, use a sharepoint:// path",
					                  path);
				}
				if (IsSharepointWebUrl(path)) {
					throw IOException("sharepoint: '%s' is a sharing link, which names one existing file; to write, "
					                  "use the folder's address from the browser or a sharepoint:// path",
					                  path);
				}
				throw IOException("sharepoint: writing addresses a path, not an id: form ('%s')", path);
			}
			CheckCreatableNames(uri, path);
			auto handle = make_uniq<SharepointFileHandle>(*this, path, flags, std::move(auth));
			handle->is_write = true;
			handle->write_root_relative = uri.RootRelativePath();
			handle->upload = make_uniq<ChunkedUploadBuffer>(UploadChunkBytes(context));
			handle->unpublished = make_uniq<InPlaceCopyTarget>(path);
			return std::move(handle);
		}

		// Read: resolve metadata once -- or not at all, for a file under a prefix
		// the user declared immutable whose metadata we already hold.
		const string prefixes =
		    uri.kind == SharepointUriKind::PATH && uri.version.empty() ? ImmutablePrefixes(context) : string();
		const bool immutable = !prefixes.empty() && PathMatchesAnyPrefix(path, prefixes);
		const string meta_key = auth.identity + "|" + uri.RootRelativePath();
		DriveItemMeta meta;
		if (immutable && MetaCacheGet(meta_key, meta)) {
			IncrementCounter(Counter::META_CACHE_HIT);
		} else {
			GraphClient client(auth);
			meta = StatUri(client, uri);
			if (immutable && meta.found && !meta.is_folder) {
				MetaCachePut(meta_key, meta);
			}
		}
		if (meta.found && meta.is_folder) {
			// A folder is not "absent": returning null here made remove_file report
			// false and file_size NULL for an existing folder.
			throw IOException("sharepoint: '%s' is a directory, not a file", path);
		}
		if (!meta.found) {
			if (flags.ReturnNullIfNotExists()) {
				return nullptr;
			}
			throw IOException("sharepoint: no such file: '%s'", path);
		}
		auto handle = make_uniq<SharepointFileHandle>(*this, path, flags, std::move(auth));
		handle->meta = std::move(meta);
		handle->version = uri.version;
		handle->block_size_bytes = BlockSizeBytes(context);
		handle->auth.scope->HandOver(http::OwningQuery(opener, flags));
		return std::move(handle);
	});
}

void SharepointFileSystem::Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) {
	auto &h = handle.Cast<SharepointFileHandle>();
	if (nr_bytes <= 0) {
		return;
	}

	// Out of bounds: answer locally with the short-read error DuckDB expects,
	// instead of a ranged GET that Graph rejects with 416. Written so that
	// location + nr_bytes cannot wrap.
	const idx_t size = static_cast<idx_t>(h.meta.size);
	if (location > size || static_cast<idx_t>(nr_bytes) > size - location) {
		throw IOException("sharepoint: short read of '%s' (wanted %lld bytes at %llu, file has %llu)",
		                  handle.path.c_str(), (long long)nr_bytes, (unsigned long long)location,
		                  (unsigned long long)size);
	}

	// Cache disabled (block size 0), or no cTag to version the blocks by (a
	// rewrite would then hit stale blocks): go straight to a ranged GET.
	if (h.block_size_bytes == 0 || h.meta.ctag.empty()) {
		GraphClient client(h.auth);
		string chunk;
		client.ReadRange(h.meta.id, static_cast<int64_t>(location), nr_bytes, chunk, h.version);
		if (static_cast<int64_t>(chunk.size()) < nr_bytes) {
			throw IOException("sharepoint: short read of '%s' (wanted %lld, got %llu)", handle.path.c_str(),
			                  (long long)nr_bytes, (unsigned long long)chunk.size());
		}
		std::memcpy(buffer, chunk.data(), nr_bytes);
		return;
	}

	// Cached path: block key carries identity + item + cTag so it is never a
	// cross-tenant or stale-version hit (the cache adds the block size).
	// Missing blocks come from a ranged GET.
	const string key = h.auth.identity + "|" + h.meta.id + "|" + h.meta.ctag;
	const AuthContext auth = h.auth;
	const string item = h.meta.id;
	const string version = h.version;
	block_cache.Read(
	    key, static_cast<uint64_t>(h.block_size_bytes), static_cast<uint64_t>(h.meta.size),
	    static_cast<uint64_t>(location), static_cast<uint64_t>(nr_bytes), static_cast<char *>(buffer),
	    [&auth, &item, &version](uint64_t block_offset, uint64_t block_length) {
		    string chunk;
		    GraphClient(auth).ReadRange(item, static_cast<int64_t>(block_offset),
		                                static_cast<int64_t>(block_length), chunk, version);
		    if (chunk.size() < block_length) {
			    throw IOException("sharepoint: short read of block at %llu (wanted %llu, got %llu)",
			                      (unsigned long long)block_offset, (unsigned long long)block_length,
			                      (unsigned long long)chunk.size());
		    }
		    return chunk;
	    },
	    [&auth] { auth.scope->Check(); });
}

int64_t SharepointFileSystem::Read(FileHandle &handle, void *buffer, int64_t nr_bytes) {
	auto &h = handle.Cast<SharepointFileHandle>();
	int64_t remaining = static_cast<int64_t>(h.meta.size) - static_cast<int64_t>(h.position);
	if (remaining <= 0) {
		return 0;
	}
	int64_t to_read = MinValue<int64_t>(nr_bytes, remaining);
	Read(handle, buffer, to_read, h.position);
	h.position += to_read;
	return to_read;
}

void SharepointFileSystem::Write(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) {
	// Positional write: Graph replaces whole files and cannot write at an
	// offset. Fail loudly rather than silently drop or corrupt -- and mark the
	// write failed, so a caller that catches this and closes publishes nothing.
	handle.Cast<SharepointFileHandle>().write_failed = true;
	throw IOException("sharepoint: cannot write at a byte offset -- Graph replaces whole files. Write "
	                  "sequentially (the file is streamed in chunks and published on close).");
}

int64_t SharepointFileSystem::Write(FileHandle &handle, void *buffer, int64_t nr_bytes) {
	auto &h = handle.Cast<SharepointFileHandle>();
	if (!h.is_write || !h.upload) {
		throw IOException("sharepoint: '%s' was not opened for writing", handle.path.c_str());
	}
	if (h.write_failed) {
		throw IOException("sharepoint: a previous write to '%s' already failed; this handle can only be closed",
		                  handle.path.c_str());
	}
	auto &buf = *h.upload;
	try {
		// The pure loop (StreamInto, Catch2-tested): at most one chunk is held;
		// a full chunk is sent as a non-final session chunk once more arrives.
		StreamInto(buf, static_cast<const char *>(buffer), static_cast<std::size_t>(nr_bytes), [&] {
			GraphClient client(h.auth);
			if (!h.session.IsOpen()) {
				client.OpenUploadSession(h.write_root_relative, h.session);
			}
			client.SendUploadChunk(h.session, buf, /*final=*/false);
		});
	} catch (...) {
		// Never publish what we have so far as if it were the whole file:
		// discard the session now, and Close() then publishes nothing.
		h.write_failed = true;
		GraphClient client(h.auth);
		client.AbortUploadSession(h.session);
		throw;
	}
	RecordMaxCounter(Counter::UPLOAD_BUFFER_PEAK, buf.Peak());
	h.position += nr_bytes;
	return nr_bytes;
}

int64_t SharepointFileSystem::GetFileSize(FileHandle &handle) {
	auto &h = handle.Cast<SharepointFileHandle>();
	return h.is_write && h.upload ? static_cast<int64_t>(h.upload->Total()) : h.meta.size;
}

namespace {

//! RFC 3339 (Graph's lastModifiedDateTime) -> DuckDB timestamp, as in the
//! sibling gdrive. Graph sends a 'T' separator and a 'Z'; Timestamp::FromString
//! wants a space and an explicit offset. Unparseable -> epoch rather than a
//! failed scan: the time is metadata, never data.
timestamp_t ParseRfc3339(const string &rfc3339) {
	if (rfc3339.empty()) {
		return timestamp_t(0);
	}
	string normalised = rfc3339;
	auto t_pos = normalised.find('T');
	if (t_pos != string::npos) {
		normalised[t_pos] = ' ';
	}
	if (normalised.back() == 'Z') {
		normalised.pop_back();
		normalised += "+00";
	}
	try {
		return Timestamp::FromString(normalised, true);
	} catch (...) {
		return timestamp_t(0);
	}
}

} // namespace

timestamp_t SharepointFileSystem::GetLastModifiedTime(FileHandle &handle) {
	return ParseRfc3339(handle.Cast<SharepointFileHandle>().meta.last_modified);
}

string SharepointFileSystem::GetVersionTag(FileHandle &handle) {
	auto &h = handle.Cast<SharepointFileHandle>();
	return h.meta.ctag; // content tag: changes on every content change
}

bool SharepointFileSystem::FileExists(const string &filename, optional_ptr<FileOpener> opener) {
	// Speculative probes during binding may arrive with no opener; answer
	// false rather than throw (the leniency sharepoint_vfs_functions.cpp's
	// ConfirmedAbsent accounts for).
	if (!HasAnySharepointSecret(opener)) {
		return false;
	}
	if (!IsBrowserUrl(filename) && !ParseSharepointUri(filename).ok) {
		return false;
	}
	auto target = ResolveSharepointPath(opener, filename);
	auto parsed = ParseSharepointUri(target.path);
	if (!parsed.ok) {
		return false;
	}
	GraphClient client(target.auth);
	auto meta = StatUri(client, parsed.uri);
	return meta.found && !meta.is_folder;
}

bool SharepointFileSystem::DirectoryExists(const string &directory, optional_ptr<FileOpener> opener) {
	if (!HasAnySharepointSecret(opener)) {
		return false;
	}
	if (!IsBrowserUrl(directory) && !ParseSharepointUri(directory).ok) {
		return false;
	}
	auto target = ResolveSharepointPath(opener, directory);
	auto parsed = ParseSharepointUri(target.path);
	if (!parsed.ok || parsed.uri.kind == SharepointUriKind::FILE_ID) {
		return false;
	}
	if (parsed.uri.RootRelativePath().empty()) {
		return true; // the drive root always exists
	}
	GraphClient client(target.auth);
	auto meta = client.StatByPath(parsed.uri.RootRelativePath());
	return meta.found && meta.is_folder;
}

void SharepointFileSystem::CreateDirectory(const string &directory, optional_ptr<FileOpener> opener) {
	DATAZOO_GUARDED_BLOCK(SHAREPOINT_BANNER, {
		auto context = RequireOpener(opener, "create directory");
		auto target = ResolveSharepointPath(context, directory);
		auto uri = ParseForChange(target.path);
		CheckCreatableNames(uri, directory);
		GraphClient(target.auth).CreateFolder(uri.RootRelativePath());
	});
}

void SharepointFileSystem::RemoveDirectory(const string &directory, optional_ptr<FileOpener> opener) {
	DATAZOO_GUARDED_BLOCK(SHAREPOINT_BANNER, {
		// A directory is a driveItem too; resolve and delete it (recursively, as
		// Graph deletes a folder and its contents).
		auto context = RequireOpener(opener, "remove directory");
		auto target = ResolveSharepointPath(context, directory);
		auto uri = ParseForChange(target.path);
		if (uri.kind != SharepointUriKind::PATH || IsDriveRoot(uri)) {
			// The empty path is the drive root: a recursive delete of the whole
			// library is never what `remove directory` on a URI typo should do.
			throw IOException("sharepoint: refusing to remove '%s' (the drive root, or not a folder path)", directory);
		}
		auto &auth = target.auth;
		GraphClient client(auth);
		auto meta = client.StatByPath(uri.RootRelativePath());
		if (!meta.found) {
			return;
		}
		if (!meta.is_folder) {
			throw IOException("sharepoint: '%s' is a file, not a directory", directory);
		}
		client.DeleteItem(meta.id, PermanentDelete(context));
		InvalidateMeta(auth.identity + "|" + uri.RootRelativePath());
	});
}

bool SharepointFileSystem::ListFiles(const string &directory,
                                     const std::function<void(const string &, bool)> &callback,
                                     FileOpener *opener) {
	DATAZOO_GUARDED_BLOCK(SHAREPOINT_BANNER, {
		auto context = RequireOpener(opener, "list files");
		auto target = ResolveSharepointPath(context, directory);
		auto uri = ParseOrThrow(target.path);
		bool found = false;
		auto children = GraphClient(target.auth).ListChildren(uri.RootRelativePath(), &found);
		for (auto &c : children) {
			callback(c.name, c.is_folder);
		}
		// FileSystem contract: true if the directory exists -- an empty folder too.
		return found;
	});
}

void SharepointFileSystem::MoveFile(const string &source, const string &target, optional_ptr<FileOpener> opener) {
	DATAZOO_GUARDED_BLOCK(SHAREPOINT_BANNER, {
		auto context = RequireOpener(opener, "move");
		auto source_target = ResolveSharepointPath(context, source);
		auto target_target = ResolveSharepointPath(context, target);
		auto src = ParseForChange(source_target.path);
		auto dst = ParseForChange(target_target.path);
		if (src.kind != SharepointUriKind::PATH || dst.kind != SharepointUriKind::PATH) {
			throw IOException("sharepoint: move addresses paths on both sides, not id: forms");
		}
		CheckCreatableNames(dst, target);
		auto &auth = source_target.auth;
		// The target may fall under a different secret (scoped secrets) and hence a
		// different drive. Graph moves within one drive here; silently moving into
		// the SOURCE's drive instead would put the file somewhere nobody asked for.
		if (target_target.auth.identity != auth.identity) {
			throw IOException("sharepoint: cannot move '%s' to '%s': they resolve to different secrets or drives",
			                  source, target);
		}
		string written_id;
		if (RecentWrite(auth.identity + "|" + src.RootRelativePath(), written_id)) {
			GraphClient(auth).MoveById(written_id, src.RootRelativePath(), dst.RootRelativePath());
		} else {
			try {
				GraphClient(auth).MoveByPath(src.RootRelativePath(), dst.RootRelativePath());
			} catch (IOException &e) {
				lock_guard<mutex> guard(meta_cache_lock);
				throw IOException("%s (no write of it recorded in this process; %llu recorded)", ErrorData(e).RawMessage(),
				                  (unsigned long long)recent_writes.size());
			}
		}
		InvalidateMeta(auth.identity + "|" + src.RootRelativePath());
		InvalidateMeta(auth.identity + "|" + dst.RootRelativePath());
	});
}

namespace {
//! False if there is no such file. A folder is an error, or none if `file_only`.
bool Remove(SharepointFileSystem &fs, const string &filename, optional_ptr<FileOpener> opener, bool file_only) {
	DATAZOO_GUARDED_BLOCK(SHAREPOINT_BANNER, {
		auto context = RequireOpener(opener, "remove");
		auto target = ResolvePathToRemove(context, filename);
		auto uri = ParseForChange(target.path);
		if (IsDriveRoot(uri)) {
			throw IOException("sharepoint: refusing to remove '%s': it is the drive root", filename);
		}
		auto &auth = target.auth;
		GraphClient client(auth);
		// RemoveFile removes FILES. Graph's DELETE on a folder is recursive, so
		// any caller of the FileSystem API (not only remove_file, which checks)
		// could otherwise delete a whole subtree -- permanently, with
		// sharepoint_permanent_delete.
		auto meta = uri.kind == SharepointUriKind::FILE_ID ? client.StatById(uri.item_id)
		                                                   : client.StatByPath(uri.RootRelativePath());
		if (!meta.found) {
			return false; // already gone
		}
		if (meta.is_folder) {
			if (file_only) {
				return false;
			}
			throw IOException("sharepoint: '%s' is a directory, not a file", filename);
		}
		client.DeleteItem(meta.id, PermanentDelete(context));
		if (uri.kind == SharepointUriKind::PATH) {
			fs.InvalidateMeta(auth.identity + "|" + uri.RootRelativePath());
		} else {
			fs.InvalidateMetaById(meta.id);
		}
		return true;
	});
}
} // namespace

void SharepointFileSystem::RemoveFile(const string &filename, optional_ptr<FileOpener> opener) {
	Remove(*this, filename, opener, false);
}

namespace {
mutex &InPlaceTargetsLock() {
	static mutex m;
	return m;
}
//! A multiset: two concurrent COPYs may name the same workbook.
unordered_map<string, idx_t> &InPlaceTargets() {
	static unordered_map<string, idx_t> targets;
	return targets;
}
} // namespace

InPlaceCopyTarget::InPlaceCopyTarget(string path_p) : path(std::move(path_p)) {
	lock_guard<mutex> guard(InPlaceTargetsLock());
	InPlaceTargets()[path]++;
}

InPlaceCopyTarget::~InPlaceCopyTarget() {
	lock_guard<mutex> guard(InPlaceTargetsLock());
	auto &targets = InPlaceTargets();
	auto entry = targets.find(path);
	if (entry != targets.end() && --entry->second == 0) {
		targets.erase(entry);
	}
}

bool IsInPlaceCopyTarget(const string &path) {
	lock_guard<mutex> guard(InPlaceTargetsLock());
	return InPlaceTargets().count(path) > 0;
}

bool SharepointFileSystem::TryRemoveFile(const string &filename, optional_ptr<FileOpener> opener) {
	// A failed COPY's cleanup (v1.5.6) names an in-place writer's target, the
	// user's workbook: it was never "created". Without this guard the DELETE
	// went out and only SharePoint's lock on the still-open workbook session
	// (423 resourceLocked) kept the workbook -- by accident, and not once that
	// session has expired. See CLAUDE.md, 2026-11-13. The same for a file that
	// the COPY was to replace and has not.
	if (IsInPlaceCopyTarget(filename)) {
		return false;
	}
	if (!HasAnySharepointSecret(opener) || (!IsBrowserUrl(filename) && !ParseSharepointUri(filename).ok)) {
		return false; // as FileExists
	}
	// In one step: DuckDB cleans up with this after Ctrl-C too, when FileExists
	// would only say that the query is to stop.
	return Remove(*this, filename, opener, true);
}

vector<OpenFileInfo> SharepointFileSystem::Glob(const string &path, FileOpener *opener) {
	DATAZOO_GUARDED_BLOCK(SHAREPOINT_BANNER, {
		vector<OpenFileInfo> result;
		// Core synthesizes "sharepoint://id:<id>/**/*.<ext>" when a literal path
		// resolves to nothing; an id: form is never a directory, so the honest
		// answer is empty rather than the id:-cannot-have-segments error.
		if (IsFileIdFallbackGlobProbe(path)) {
			return result;
		}
		if (IsSharepointUri(path)) {
			auto uri = ParseOrThrow(path);
			if (uri.kind == SharepointUriKind::FILE_ID || !uri.version.empty()) {
				// A bare id, or an earlier version, addresses exactly one item; DuckDB
				// globs it before opening (the '?' of "?version=" looks like a glob).
				result.emplace_back(path);
				return result;
			}
		}
		auto context = RequireOpener(opener, "glob");
		auto target = ResolveSharepointPath(context, path);
		auto uri = ParseOrThrow(target.path);
		if (uri.kind == SharepointUriKind::FILE_ID || !uri.version.empty()) {
			// A sharing link, or a URL with version=: one item, as given (rebuilt
			// from the library's address it would lose the version).
			result.emplace_back(path);
			return result;
		}
		auto &auth = target.auth;
		GraphClient client(auth);

		// {a,b} alternation first, over the whole root-relative pattern (an
		// alternative may contain '/'); each expansion is then globbed on its own.
		const auto patterns = ExpandBraces(uri.RootRelativePath());
		if (patterns.empty()) {
			throw InvalidInputException("sharepoint: glob pattern '%s' expands to too many alternatives", path);
		}
		std::unordered_set<string> seen;
		auto emit = [&](const string &rel) {
			if (seen.insert(rel).second) {
				// In the caller's form: under a browser URL, a browser URL.
				result.emplace_back(WebPathOf(target, rel));
			}
		};
		for (const auto &pattern : patterns) {
			auto parsed = ParseSharepointUri(string(SHAREPOINT_SCHEME) + pattern);
			if (!parsed.ok || parsed.uri.kind != SharepointUriKind::PATH || parsed.uri.segments.empty()) {
				continue;
			}
			const auto &segs = parsed.uri.segments;

			// A fully literal path is one Stat, not a tree walk -- and it is the only
			// case where a matching item may be a folder (DuckDB globs a bare path
			// before opening it).
			bool has_meta = false;
			for (auto &seg : segs) {
				if (HasGlobMetacharacters(seg)) {
					has_meta = true;
					break;
				}
			}
			if (!has_meta) {
				// Files only, as on every other filesystem (and gdrive): a
				// folder is not a glob match.
				auto meta = client.StatByPath(parsed.uri.RootRelativePath());
				if (meta.found && !meta.is_folder) {
					emit(parsed.uri.RootRelativePath());
				}
				continue;
			}

			// Wildcard pattern: walk folders through GraphClient::ListChildren. `**`
			// recurses across levels; `*`/`?`/`[...]` stay within a segment. The
			// matcher is pure (sharepoint_glob.*) and unit-tested; here we only adapt
			// the lister.
			auto lister = [&client](const string &folder) -> vector<GlobEntry> {
				vector<GlobEntry> entries;
				for (auto &c : client.ListChildren(folder)) {
					entries.push_back(GlobEntry {c.name, c.is_folder});
				}
				return entries;
			};
			// Qualify: FileSystem also declares a GlobFiles member, which unqualified
			// would shadow our pure matcher here inside a FileSystem subclass.
			for (auto &rel : sharepoint::GlobFiles(segs, lister)) {
				emit(rel);
			}
		}
		// Names may legitimately contain glob characters ("report[1].csv",
		// "{draft}.txt"). When a pattern matched nothing, try it as a literal path,
		// as DuckDB's local filesystem does -- otherwise such a file could never be
		// read by its own name. Costs one stat, only on an empty match.
		// Only for names that could exist: SharePoint forbids '*' and '?', so a
		// pattern containing them (e.g. core's synthesized "<path>/**/*.csv"
		// probe after a literal miss) is never stat-ed -- Graph rejects such a
		// path with 400 "potentially dangerous Request.Path value".
		bool could_exist = true;
		for (const auto &segment : uri.segments) {
			could_exist = could_exist && ForbiddenNameChar(segment) == '\0';
		}
		if (result.empty() && could_exist && HasGlobMetacharacters(uri.RootRelativePath())) {
			auto meta = client.StatByPath(uri.RootRelativePath());
			if (meta.found && !meta.is_folder) {
				emit(uri.RootRelativePath());
			}
		}
		return result;
	});
}

void SharepointFileSystem::AbortFileWrite(FileHandle &handle) {
	handle.Cast<SharepointFileHandle>().CancelWrite();
}

void SharepointFileSystem::FileSync(FileHandle &handle) {
	// Nothing to flush before Close(): full chunks already went up as they
	// filled, and the partial one cannot (every non-final chunk must be a
	// 320-KiB multiple, and the file is published only by the commit in
	// Close()). Present so write_blob's handle->Sync() is a no-op rather than
	// unsupported.
}

void SharepointFileSystem::Seek(FileHandle &handle, idx_t location) {
	auto &h = handle.Cast<SharepointFileHandle>();
	if (h.is_write && location != h.position) {
		// A write handle is a stream: seeking elsewhere would make the next
		// Write a positional one, which Graph cannot do. Refuse, and never
		// publish this file.
		h.write_failed = true;
		throw IOException("sharepoint: cannot write at a byte offset -- Graph replaces whole files. Write "
		                  "sequentially (the file is streamed in chunks and published on close).");
	}
	h.position = location;
}

idx_t SharepointFileSystem::SeekPosition(FileHandle &handle) {
	return handle.Cast<SharepointFileHandle>().position;
}

void SharepointFileSystem::Truncate(FileHandle &handle, int64_t new_size) {
	throw IOException("sharepoint: cannot truncate in place -- Graph replaces whole files");
}

bool SharepointFileSystem::Trim(FileHandle &handle, idx_t offset_bytes, idx_t length_bytes) {
	return false; // no hole-punching on Graph
}

} // namespace sharepoint
} // namespace duckdb
