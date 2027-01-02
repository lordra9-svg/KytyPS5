#include "kernel/fileSystem.h"

#include "common/archive.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/platform/sysFileIO.h"
#include "common/logging/log.h"
#include "common/renameRecovery.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "kernel/descriptors.h"
#include "kernel/memory.h"
#include "libs/errno.h"
#include "libs/libs.h"
#include "libs/network.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cctype>
#include <climits>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <vector>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h> // IWYU pragma: keep
// common/file.h declares members with these names and removes the aliases before doing so;
// including windows.h afterwards would put them back.
#ifdef CreateDirectory
#undef CreateDirectory
#endif
#ifdef DeleteFile
#undef DeleteFile
#endif
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace Libs::LibKernel::FileSystem {

LIB_NAME("libkernel", "libkernel");

using Descriptors::DESCRIPTOR_MIN;
using Common::IsRenameMetaName;
using Common::IsRenameNoReplaceTempName;
using Common::IsRenameRecoveryName;
using Common::IsRenameTempName;
using Common::kRenameBackupMagic;
using Common::kRenamePointerMagic;
using Common::ParseRenamePointer;
using Common::ParseRenameRecoveryMetadata;
using Common::RenamePointer;
using Common::RenameRecoveryRecord;
using Common::RenameRecoveryState;
constexpr uint64_t DIR_BLOCK_SIZE = 512;
static std::mutex  g_file_mutation_mutex;

enum class SpecialFile {
	None,
	Random,
};

enum class RecoveryPathAuthorization {
	Denied,
	Allowed,
	Unknown,
};

static std::filesystem::path ResolveCanonicalHostPath(const std::filesystem::path& path);
static std::filesystem::path StripTrailingSeparators(std::filesystem::path path);
static std::filesystem::path AbsoluteCanonicalHostPath(const std::filesystem::path& path);

// Directories confirmed clean by read-only lookup scans since the last mount change. The map
// is guarded by g_file_mutation_mutex; each entry records the mount generation it was cached
// in so mount changes clear stale entries on next access.
static std::unordered_map<std::string, uint64_t> g_clean_recovery_directories;
static std::atomic<uint64_t>                     g_mount_change_generation {0};
static uint64_t                                  g_recovery_cache_generation = 0;

static void PruneRenameRecoveryCacheGeneration() {
	const auto generation = g_mount_change_generation.load(std::memory_order_acquire);
	if (g_recovery_cache_generation != generation) {
		g_clean_recovery_directories.clear();
		g_recovery_cache_generation = generation;
	}
}

static std::string RenameRecoveryDirectoryCacheKey(const std::filesystem::path& directory) {
	const auto canonical = StripTrailingSeparators(AbsoluteCanonicalHostPath(directory));
	if (canonical.empty()) {
		return {};
	}
	sys_file_identity_t identity {};
	if (!SysFileGetIdentity(canonical, identity)) {
		return {};
	}
	// Include the directory identity so a removed and recreated directory path is not treated
	// as the previously cached clean directory.
	return Common::PathToString(canonical) + "\n" + std::to_string(identity.device) + ":" +
	       std::to_string(identity.inode);
}

// Drop a directory from the read-only lookup scan cache. Callers hold g_file_mutation_mutex.
static void InvalidateRenameRecoveryDirectory(const std::filesystem::path& directory) {
	if (directory.empty()) {
		return;
	}
	PruneRenameRecoveryCacheGeneration();
	const auto key = RenameRecoveryDirectoryCacheKey(directory);
	if (!key.empty()) {
		g_clean_recovery_directories.erase(key);
	}
}

class MountPoints {
public:
	struct MountPair {
		std::filesystem::path dir;
		std::filesystem::path canonical_dir;
		std::string           point;
		std::shared_ptr<Common::ArchiveReader> archive;
		bool                                   read_only;
		uint64_t                               id;
	};

	MountPoints() { EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread()); }
	virtual ~MountPoints() = default;

	KYTY_CLASS_NO_COPY(MountPoints);

	void Mount(const std::filesystem::path& folder, const std::string& point, bool read_only);
	void Umount(const std::string& folder_or_point);

	[[nodiscard]] std::filesystem::path ResolvePath(
	    std::string_view mounted_name, bool* read_only = nullptr,
	    bool allow_missing_directory = false, std::filesystem::path* mount_root = nullptr,
	    bool follow_final_symlink = true, uint64_t* mount_id = nullptr,
	    std::shared_ptr<Common::ArchiveReader>* archive_reader = nullptr);
	// Allowed only when the most specific (longest canonical mount root) mount containing
	// path, across every mount including read-only and archive mounts, is writable and
	// non-archive. Unknown when path or a mount root cannot be canonicalized.
	[[nodiscard]] RecoveryPathAuthorization IsRecoveryPathWritable(
	    const std::filesystem::path& path);
	// Most specific (longest mount.dir) writable non-archive mount root lexically containing
	// path, or empty when the governing mount is read-only, archive-backed or absent.
	[[nodiscard]] std::filesystem::path FindWritableMountRoot(
	    const std::filesystem::path& path);
	// For a guest path whose governing (longest matching point, across every mount including
	// read-only and archive mounts) guest mount is writable and non-archive, return the mount
	// root and the deepest existing host directory along the guest path (never outside that
	// mount). Returns false when the governing mount is read-only, archive-backed or absent.
	[[nodiscard]] bool FindWritableMountForGuestPath(std::string_view mounted_name,
	                                                 std::filesystem::path& mount_root,
	                                                 std::filesystem::path& existing_dir);
	[[nodiscard]] bool                  IsMountPoint(const std::string& point);
	[[nodiscard]] std::shared_ptr<Common::ArchiveReader> GetArchiveReader(
	    const std::filesystem::path& host_path);

private:
	struct ResolvePathTrace {
		bool                  valid = true;
		const MountPair*      mount = nullptr;
		std::filesystem::path deepest_existing_dir;
	};

	std::filesystem::path ResolvePathInternal(
	    std::string_view mounted_name, bool* read_only, bool allow_missing_directory,
	    std::filesystem::path* mount_root, bool follow_final_symlink, uint64_t* mount_id,
	    std::shared_ptr<Common::ArchiveReader>* archive_reader, ResolvePathTrace* trace);

	std::vector<MountPair> m_mount_pairs;
	Common::Mutex          m_mutex;
	uint64_t               m_next_mount_id = 1;
};

struct File {
	Common::File                        f;
	std::unique_ptr<sys_file_t, void (*)(sys_file_t*)> pinned {nullptr, SysFileClose};
	std::string                         name;
	std::filesystem::path               real_name;
	std::atomic_bool                    opened;
	std::atomic_bool                    directory;
	std::atomic_bool                    readable;
	std::atomic_bool                    writable;
	std::atomic_bool                    append;
	std::atomic_bool                    sync_writes;
	std::atomic_bool                    close_on_exec;
	SpecialFile                         special;
	Common::Mutex                       mutex;
	std::vector<uint8_t>                dirents;
	uint64_t                            dents_offset;
};

class FileDescriptors {
public:
	FileDescriptors() { EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread()); }
	virtual ~FileDescriptors() = default;

	KYTY_CLASS_NO_COPY(FileDescriptors);

	int   CreateDescriptor();
	void  DeleteDescriptor(int d);
	File* GetFile(int d);
	File* GetFile(const std::filesystem::path& real_name);
	void  CloseAll();

private:
	std::vector<File*> m_files;
	Common::Mutex      m_mutex;
};

static MountPoints*     g_mount_points = nullptr;
static FileDescriptors* g_files        = nullptr;

static bool IsRandomDevice(const std::string& path) {
	return path == "/dev/random" || path == "/dev/urandom";
}

static void FillRandomBuffer(void* buf, size_t nbytes) {
	auto*              out = reinterpret_cast<uint8_t*>(buf);
	std::random_device random;

	for (size_t i = 0; i < nbytes; i++) {
		out[i] = static_cast<uint8_t>(random());
	}
}

// Without times (directories, devices) the current time is reported.
static void SetStatTimes(FileStat* stat, std::optional<Common::File::Times> times) {
	if (!times) {
		const int64_t now =
		    std::chrono::nanoseconds(std::chrono::system_clock::now().time_since_epoch()).count();
		times = {now, now};
	}
	constexpr int64_t NANOS_PER_SEC = 1000000000;
	// Truncating division rounds negative values toward zero, so normalize the remainder.
	const auto split = [](int64_t nanos) {
		auto seconds     = nanos / NANOS_PER_SEC;
		auto nanoseconds = nanos % NANOS_PER_SEC;
		if (nanoseconds < 0) {
			--seconds;
			nanoseconds += NANOS_PER_SEC;
		}
		return KernelTimespec {seconds, nanoseconds};
	};
	stat->st_atim     = split(times->access_ns);
	stat->st_mtim     = split(times->write_ns);
	stat->st_ctim     = stat->st_atim;
	stat->st_birthtim = stat->st_mtim;
}

// Directories report a 64 KiB st_blksize; games size one whole-directory getdents from it.
static void SetStatSize(FileStat* stat, uint64_t size, bool directory) {
	stat->st_size    = static_cast<int64_t>(size);
	stat->st_blksize = directory ? 0x10000 : 512;
	stat->st_blocks  = static_cast<int64_t>((size + 511) / 512);
}

static uint64_t AlignDown(uint64_t value, uint64_t alignment) {
	return (alignment != 0 ? value & ~(alignment - 1) : value);
}

static uint64_t AlignUp(uint64_t value, uint64_t alignment) {
	return (alignment != 0 ? (value + alignment - 1) & ~(alignment - 1) : value);
}

static std::vector<uint8_t> PackDirents(const std::vector<Common::File::DirEntry>& entries) {
	std::vector<uint8_t> dirents;
	uint64_t             offset             = 0;
	uint64_t             last_reclen_offset = 0;
	for (const auto& entry: entries) {
		const auto& name = entry.name;
		EXIT_NOT_IMPLEMENTED(name.size() > 255);
		const auto reclen = AlignUp(8 + name.size() + 1, 4);
		if (offset + reclen > dirents.size()) {
			if (!dirents.empty()) {
				auto* last_reclen =
				    reinterpret_cast<uint16_t*>(dirents.data() + last_reclen_offset);
				*last_reclen += static_cast<uint16_t>(dirents.size() - offset);
			}
			offset = dirents.size();
			dirents.resize(offset + DIR_BLOCK_SIZE);
		}
		*reinterpret_cast<uint32_t*>(dirents.data() + offset) =
		    static_cast<uint32_t>(std::hash<std::string_view> {}(name));
		*reinterpret_cast<uint16_t*>(dirents.data() + offset + 4) = static_cast<uint16_t>(reclen);
		dirents[offset + 6]                                       = entry.is_file ? 8 : 4;
		dirents[offset + 7] = static_cast<uint8_t>(name.size());
		memcpy(dirents.data() + offset + 8, name.c_str(), name.size() + 1);
		last_reclen_offset = offset + 4;
		offset += reclen;
	}
	if (!dirents.empty()) {
		auto* last_reclen = reinterpret_cast<uint16_t*>(dirents.data() + last_reclen_offset);
		*last_reclen += static_cast<uint16_t>(dirents.size() - offset);
	}
	return dirents;
}

static uint64_t ReadDirectory(File* file, void* buf, uint64_t count) {
	const auto remaining =
	    file->dents_offset < file->dirents.size() ? file->dirents.size() - file->dents_offset : 0;
	const auto bytes = std::min(count, remaining);
	if (bytes != 0) {
		Memory::InvalidateMemory(reinterpret_cast<uint64_t>(buf), bytes);
		memcpy(buf, file->dirents.data() + file->dents_offset, bytes);
		file->dents_offset += bytes;
	}
	return bytes;
}

static int PosixToKernel(int posix_errno) {
	return KERNEL_ERROR_UNKNOWN + posix_errno;
}

int FileDescriptors::CreateDescriptor() {
	Common::LockGuard lock(m_mutex);

	auto* file        = new File {};
	file->opened      = false;
	file->directory   = false;
	file->readable    = false;
	file->writable    = false;
	file->append      = false;
	file->sync_writes = false;
	file->special     = SpecialFile::None;

	const int  d     = Descriptors::Allocate();
	const auto index = static_cast<size_t>(d - DESCRIPTOR_MIN);
	if (index >= m_files.size()) {
		m_files.resize(index + 1);
	}
	m_files[index] = file;
	return d;
}

void FileDescriptors::DeleteDescriptor(int d) {
	Common::LockGuard lock(m_mutex);

	auto index = static_cast<size_t>(d - DESCRIPTOR_MIN);

	EXIT_IF(index >= m_files.size());
	EXIT_IF(m_files[index] == nullptr);
	EXIT_IF(m_files[index]->opened);

#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
	// Close host files opened before a failed descriptor setup.
	m_files[index]->f.Close();
#endif

	delete m_files[index];
	m_files[index] = nullptr;
	Descriptors::Release(d);
}

File* FileDescriptors::GetFile(int d) {
	Common::LockGuard lock(m_mutex);

	auto index = static_cast<size_t>(d - DESCRIPTOR_MIN);

	if (index >= m_files.size()) {
		return nullptr;
	}

	return m_files[index];
}

File* FileDescriptors::GetFile(const std::filesystem::path& real_name) {
	Common::LockGuard lock(m_mutex);

	for (auto* f: m_files) {
		if (f != nullptr && f->real_name == real_name) {
			return f;
		}
	}

	return nullptr;
}

void FileDescriptors::CloseAll() {
	Common::LockGuard lock(m_mutex);

	for (auto& f: m_files) {
		if (f != nullptr) {
			if (f->opened) {
				f->f.Close();
			}
			delete f;
			f = nullptr;
		}
	}
}

void MountPoints::Mount(const std::filesystem::path& folder, const std::string& point,
                        bool read_only) {
	Common::LockGuard lock(m_mutex);
	g_mount_change_generation.fetch_add(1, std::memory_order_acq_rel);

	auto point_str  = Common::FixDirectorySlash(point);

	Umount(point_str);

	MountPair p;
	p.dir           = folder;
	p.canonical_dir = StripTrailingSeparators(ResolveCanonicalHostPath(folder));
	p.point         = point_str;
	p.archive   = Common::OpenArchive(folder);
	p.read_only = read_only || Common::IsArchivePath(folder);
	p.id        = m_next_mount_id++;

	m_mount_pairs.push_back(std::move(p));
}

void MountPoints::Umount(const std::string& folder_or_point) {
	Common::LockGuard lock(m_mutex);
	g_mount_change_generation.fetch_add(1, std::memory_order_acq_rel);

	auto folder_or_point_str = Common::FixDirectorySlash(folder_or_point);

	const auto it = std::find_if(
	    m_mount_pairs.begin(), m_mount_pairs.end(), [&folder_or_point_str](const MountPair& p) {
		    return Common::FixDirectorySlash(Common::PathToGenericString(p.dir)) == folder_or_point_str ||
		           p.point == folder_or_point_str;
	    });
	if (it != m_mount_pairs.end()) {
		m_mount_pairs.erase(it);
	}
}

// Guests join mount points and names with extra slashes (e.g. "/addcont0//file"). Resolve
// dot segments in the guest namespace so parent traversal cannot cross a mount boundary.
static std::string NormalizeGuestPath(std::string_view mounted_name) {
	const std::string normalized = Common::FixFilenameSlash(mounted_name);
	const bool        absolute   = !normalized.empty() && normalized[0] == '/';
	const bool        trailing   = !normalized.empty() && normalized.back() == '/';
	std::vector<std::string_view> components;
	components.reserve(normalized.size() / 2u + 1u);
	for (size_t pos = 0; pos < normalized.size();) {
		while (pos < normalized.size() && normalized[pos] == '/') {
			++pos;
		}
		const size_t start = pos;
		while (pos < normalized.size() && normalized[pos] != '/') {
			++pos;
		}
		if (start == pos) {
			break;
		}
		const std::string_view component(normalized.data() + start, pos - start);
		if (component == ".") {
			continue;
		}
		if (component == "..") {
			if (!components.empty()) {
				components.pop_back();
			}
			continue;
		}
		components.push_back(component);
	}
	std::string result;
	if (absolute) {
		result.push_back('/');
	}
	for (size_t i = 0; i < components.size(); ++i) {
		if (i != 0) {
			result.push_back('/');
		}
		result.append(components[i]);
	}
	if (result.empty() && absolute) {
		result = "/";
	} else if (trailing && !result.empty() && result.back() != '/') {
		result.push_back('/');
	}
	return result;
}

bool MountPoints::IsMountPoint(const std::string& point) {
	Common::LockGuard lock(m_mutex);

	return std::ranges::any_of(m_mount_pairs,
	                           [&point](const MountPair& p) { return p.point == point; });
}

#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
// Resolve guest paths case-insensitively on case-sensitive hosts.
static std::filesystem::path ResolvePathIgnoringCase(const std::filesystem::path& path) {
	std::error_code ec;
	if (std::filesystem::exists(path, ec)) {
		return path;
	}

	// Preserve unmatched components for the caller's ENOENT path.
	std::filesystem::path resolved =
	    path.has_root_path() ? path.root_path() : std::filesystem::path(".");
	bool matched = true;

	for (const auto& component: path.relative_path()) {
		if (component.empty()) {
			continue;
		}

		auto candidate = resolved / component;
		if (!matched || std::filesystem::exists(candidate, ec)) {
			resolved = std::move(candidate);
			continue;
		}

		bool found = false;
		for (std::filesystem::directory_iterator entry(resolved, ec), end; entry != end;
		     entry.increment(ec)) {
			if (ec) {
				break;
			}
			if (Common::EqualNoCase(entry->path().filename().string(), component.string())) {
				resolved = entry->path();
				found    = true;
				break;
			}
		}

		if (!found) {
			resolved = std::move(candidate);
			matched  = false;
		}
	}

	return resolved;
}
#else
static bool HasWindowsForbiddenFilenameCharacter(const std::string& relative_path) {
	return relative_path.find_first_of("<>:\"|?*") != std::string::npos;
}
#endif

// POSIX requires the target named by a trailing separator, "/." or "/.." to be a directory.
static bool GuestPathRequiresDirectory(std::string_view mounted_name) {
	const std::string raw = Common::FixFilenameSlash(mounted_name);
	if (raw.empty()) {
		return false;
	}
	if (raw.back() == '/') {
		return true;
	}
	const auto             slash = raw.rfind('/');
	const std::string_view last =
	    slash == std::string::npos ? std::string_view(raw) : std::string_view(raw).substr(slash + 1);
	return last == "." || last == "..";
}

static bool GuestPathEndsWithSeparatorAndNamedTarget(std::string_view mounted_name) {
	const std::string raw = Common::FixFilenameSlash(mounted_name);
	if (raw.empty() || raw.back() != '/') {
		return false;
	}
	const auto end = raw.find_last_not_of('/');
	if (end == std::string::npos) {
		return false;
	}
	const auto             start = raw.rfind('/', end);
	const std::string_view last =
	    start == std::string::npos ? std::string_view(raw).substr(0, end + 1)
	                               : std::string_view(raw).substr(start + 1, end - start);
	return last != "." && last != "..";
}

// A symlink target cannot cancel a missing component with "..": native lookup fails at the
// missing component before applying the parent traversal. Validate each ".." against the real
// directory state of the components seen so far.
static bool ValidateSymlinkTargetComponents(const std::filesystem::path& combined) {
	const auto            root_name = combined.root_name();
	const auto            root_dir  = combined.root_directory();
	std::filesystem::path current;
	for (const auto& component: combined) {
		if (!root_name.empty() && component == root_name) {
			current = component;
			continue;
		}
		if (!root_dir.empty() && component == root_dir) {
			current = combined.root_path();
			continue;
		}
		if (component == ".") {
			continue;
		}
		if (component == "..") {
			std::error_code canonical_error;
			const auto      canonical =
			    std::filesystem::weakly_canonical(current, canonical_error);
			std::error_code directory_error;
			if (canonical_error ||
			    !std::filesystem::is_directory(canonical, directory_error) ||
			    directory_error) {
				return false;
			}
			current = canonical.parent_path();
			continue;
		}
		current /= component;
	}
	return true;
}

static std::filesystem::path ResolveCanonicalHostPath(const std::filesystem::path& path) {
	constexpr int   kMaxSymlinkDepth = 40;
	std::error_code error;
	auto            current = path;
	int             depth   = 0;
	for (; depth < kMaxSymlinkDepth; ++depth) {
		std::error_code    status_error;
		const auto         status = std::filesystem::symlink_status(current, status_error);
		if (status_error) {
			if (status_error == std::errc::no_such_file_or_directory ||
			    status_error == std::errc::not_a_directory) {
				break;
			}
			return {};
		}
		if (!std::filesystem::is_symlink(status)) {
			break;
		}
		const auto target = std::filesystem::read_symlink(current, status_error);
		if (status_error) {
			return {};
		}
		std::filesystem::path combined;
		if (target.is_relative()) {
			auto            parent = current.parent_path();
			std::error_code parent_error;
			if (parent.empty()) {
				parent = std::filesystem::path(".");
			}
			const auto resolved_parent =
			    std::filesystem::weakly_canonical(parent, parent_error);
			combined = (parent_error ? parent : resolved_parent) / target;
		} else {
			combined = target;
		}
		if (!ValidateSymlinkTargetComponents(combined)) {
			return {};
		}
		current = combined;
	}
	if (depth == kMaxSymlinkDepth) {
		return {};
	}
	auto canonical = std::filesystem::weakly_canonical(current, error);
	if (error) {
		return {};
	}
	return canonical;
}

static std::atomic<uint64_t>      g_rename_transaction_counter {0};

static uint64_t NextRenameTransactionId() {
	static const auto seed =
	    static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
	auto id = seed ^ (g_rename_transaction_counter.fetch_add(1, std::memory_order_relaxed) *
	                  0x9e3779b97f4a7c15ull);
	return id == 0 ? 1 : id;
}

static bool ReadRenameRecoveryFile(const std::filesystem::path& path, std::string& contents) {
	contents.clear();
	std::error_code status_error;
	if (!std::filesystem::is_regular_file(path, status_error) || status_error) {
		return false;
	}
	Common::File file;
	if (!file.Open(path, Common::File::Mode::Read)) {
		return false;
	}
	const auto size = file.Size();
	if (size > Common::kRenameRecoveryMaxSize) {
		file.Close();
		return false;
	}
	contents.resize(static_cast<size_t>(size));
	uint32_t bytes_read = 0;
	file.Read(contents.data(), static_cast<uint32_t>(size), &bytes_read);
	file.Close();
	if (bytes_read != size) {
		contents.clear();
		return false;
	}
	return true;
}

enum class PathEntryState { Absent, Present, Unknown };

static PathEntryState QueryPathEntry(const std::filesystem::path& path) {
	std::error_code error;
	const auto      status = std::filesystem::symlink_status(path, error);
	if (error) {
		if (error == std::errc::no_such_file_or_directory ||
		    error == std::errc::not_a_directory) {
			return PathEntryState::Absent;
		}
		return PathEntryState::Unknown;
	}
	return status.type() == std::filesystem::file_type::not_found ? PathEntryState::Absent
	                                                              : PathEntryState::Present;
}

static bool PathEntryExists(const std::filesystem::path& path) {
	return QueryPathEntry(path) == PathEntryState::Present;
}

static std::string SerializeRenameRecoveryMetadata(std::string_view destination_name,
                                                   std::string_view source_path,
                                                   RenameRecoveryState state,
                                                   bool source_identity_known,
                                                   const sys_file_identity_t& source_identity,
                                                   bool backup_identity_known,
                                                   const sys_file_identity_t& backup_identity,
                                                   uint64_t transaction_id,
                                                   std::string_view backup_claim = {},
                                                   bool dir_identity_known = false,
                                                   const sys_file_identity_t& dir_identity = {}) {
	std::string out(kRenameBackupMagic);
	switch (state) {
		case RenameRecoveryState::Staged: out += "state=staged\n"; break;
		case RenameRecoveryState::Installing: out += "state=installing\n"; break;
		case RenameRecoveryState::Installed: out += "state=installed\n"; break;
		case RenameRecoveryState::Committed: out += "state=committed\n"; break;
		case RenameRecoveryState::RollingBack: out += "state=rolling_back\n"; break;
	}
	out += "transaction=" + std::to_string(transaction_id) + "\n";
	out += source_identity_known ? "source_identity=1\n" : "source_identity=0\n";
	out += "source_device=" + std::to_string(source_identity.device) + "\n";
	out += "source_inode=" + std::to_string(source_identity.inode) + "\n";
	out += backup_identity_known ? "backup_identity=1\n" : "backup_identity=0\n";
	out += "backup_device=" + std::to_string(backup_identity.device) + "\n";
	out += "backup_inode=" + std::to_string(backup_identity.inode) + "\n";
	// The metadata directory identity is optional: legacy records omit it, so a record whose
	// directory identity could not be captured keeps the strict pre-existing device checks.
	if (dir_identity_known) {
		out += "dir_identity=1\n";
		out += "dir_device=" + std::to_string(dir_identity.device) + "\n";
		out += "dir_inode=" + std::to_string(dir_identity.inode) + "\n";
	}
	if (!backup_claim.empty()) {
		out += "backup_claim=";
		out.append(backup_claim);
		out += "\n";
	}
	out += "destination_length=" + std::to_string(destination_name.size()) + "\n";
	out += "source_length=" + std::to_string(source_path.size()) + "\n";
	out.append(destination_name);
	out.append(source_path);
	return out;
}

struct RenameDirSync {
	sys_dir_sync_t* from = nullptr;
	sys_dir_sync_t* to   = nullptr;
	~RenameDirSync() {
		if (from != nullptr) {
			SysFileCloseDirSync(from);
		}
		if (to != nullptr) {
			SysFileCloseDirSync(to);
		}
	}
};

static bool WriteRenameRecoveryMetadata(const std::filesystem::path& meta_path,
                                        const std::string&           contents,
                                        sys_dir_sync_t&              dir_sync) {
	InvalidateRenameRecoveryDirectory(meta_path.parent_path());
	for (uint64_t attempt = 0; attempt < 1024; ++attempt) {
		const auto temp_path = Common::PathFromUtf8(Common::PathToString(meta_path) +
		                                            ".tmp-" + std::to_string(attempt));
		if (PathEntryExists(temp_path)) {
			continue;
		}
		auto* meta_file = SysFileCreateExclusive(temp_path);
		if (meta_file == nullptr) {
			if (PathEntryExists(temp_path)) {
				continue;
			}
			return false;
		}
		uint32_t bytes_written = 0;
		SysFileWrite(contents.data(), static_cast<uint32_t>(contents.size()), *meta_file,
		             &bytes_written);
		const bool flushed = bytes_written == contents.size() && SysFileFlush(*meta_file);
		SysFileClose(meta_file);
		if (!flushed) {
			Common::File::DeleteFile(temp_path);
			return false;
		}
		if (!Common::File::RenameFileReplace(temp_path, meta_path)) {
			Common::File::DeleteFile(temp_path);
			return false;
		}
		return SysFileSyncDir(dir_sync);
	}
	return false;
}

static std::string SerializeRenamePointer(uint64_t transaction_id, std::string_view target_meta) {
	return std::string(kRenamePointerMagic) + std::to_string(transaction_id) + "\n" +
	       std::string(target_meta);
}

static bool IsRenameRecoveryArtifact(const std::filesystem::path& directory,
                                     std::string_view             name) {
	if (!IsRenameRecoveryName(name)) {
		return false;
	}
	constexpr std::string_view suffix = ".meta";
	std::filesystem::path      meta_path;
	if (IsRenameMetaName(name)) {
		meta_path = directory / std::string(name);
	} else {
		meta_path = directory / (std::string(name) + std::string(suffix));
	}
	std::string contents;
	if (!ReadRenameRecoveryFile(meta_path, contents)) {
		return false;
	}
	if (ParseRenamePointer(contents)) {
		return true;
	}
	return ParseRenameRecoveryMetadata(contents).has_value();
}

static bool IsRenameRecoveryArtifactPath(const std::filesystem::path& path) {
	const auto name = Common::PathToString(path.filename());
	return IsRenameRecoveryName(name) &&
	       IsRenameRecoveryArtifact(path.parent_path(), name);
}

static std::filesystem::path StripTrailingSeparators(std::filesystem::path path);
static bool IsHostPathLexicallyWithin(const std::filesystem::path& path,
                                      const std::filesystem::path& root);
static bool SameHostPath(const std::filesystem::path& a, const std::filesystem::path& b);

static bool SyncRenameDirectory(const std::filesystem::path& directory) {
	auto* dir_sync = SysFileOpenDirSync(directory);
	if (dir_sync == nullptr) {
		return false;
	}
	const bool synced = SysFileSyncDir(*dir_sync);
	SysFileCloseDirSync(dir_sync);
	return synced;
}

static void HideRenameRecoveryEntries(const std::filesystem::path&         directory,
                                      std::vector<Common::File::DirEntry>& entries) {
	std::erase_if(entries, [&directory](const auto& entry) {
		return IsRenameTempName(entry.name) ||
		       IsRenameRecoveryArtifact(directory, entry.name);
	});
}

enum class RenameBackupClaimResult { Claimed, Mismatch, Failed };

using RenameClaimRecorder = std::function<bool(std::string_view claim_name)>;

// Compare two entry identities. An unstable host filesystem (for example FAT/exFAT on
// Windows) may change the file ID across a rename, so a same-device mismatch is accepted only
// when the caller explicitly allows it for an entry it just moved. Recovery reconciliation
// always stays strict so a crash-replayed decision never acts on an unstable ID.
static bool SameRenameIdentity(const sys_file_identity_t& a, const sys_file_identity_t& b,
                               bool allow_unstable) {
	if (a.device == b.device && a.inode == b.inode) {
		return true;
	}
	return allow_unstable && a.device == b.device && (!a.stable || !b.stable);
}

// A pinned no-follow handle to an entry in the rename recovery namespace. Terminal operations
// verify this handle still identifies the recorded entry before acting on any name.
struct PinnedRenameEntry {
	sys_file_t* handle = nullptr;
	PinnedRenameEntry() = default;
	PinnedRenameEntry(const PinnedRenameEntry&)            = delete;
	PinnedRenameEntry& operator=(const PinnedRenameEntry&) = delete;
	~PinnedRenameEntry() {
		if (handle != nullptr) {
			SysFileClose(handle);
		}
	}
	[[nodiscard]] bool Matches(const sys_file_identity_t& expected,
	                           bool                       allow_unstable_identity = false) const {
		sys_file_identity_t pinned {};
		return handle != nullptr && SysFileGetIdentity(*handle, pinned) &&
		       SameRenameIdentity(pinned, expected, allow_unstable_identity);
	}
};

using RenameBackupIsolator = std::function<RenameBackupClaimResult(
    std::filesystem::path& claimed_path, PinnedRenameEntry& pinned)>;

static std::string RenameRandomSuffix() {
	// Claim names must be unpredictable: a writer that can guess the hidden name after the
	// post-move identity check could substitute the entry before a name-based terminal
	// operation. Mix 64 bits of host entropy per candidate; the attempt counter keeps
	// candidates distinct within the bounded retry loop.
	std::random_device random;
	const auto         high = static_cast<uint64_t>(random());
	const auto         low  = static_cast<uint64_t>(random());
	const uint64_t     value = (high << 32u) ^ low;
	char               buffer[32] {};
	std::snprintf(buffer, sizeof(buffer), "%016" PRIx64, value);
	return buffer;
}

// Open a no-follow handle pinned to path and confirm it identifies expected_identity.
static bool OpenPinnedRenameEntry(const std::filesystem::path& path,
                                  const sys_file_identity_t&  expected_identity,
                                  PinnedRenameEntry&          pinned,
                                  bool allow_unstable_identity = false) {
	pinned.handle = SysFileOpenNoFollow(path);
	if (pinned.handle == nullptr) {
		return false;
	}
	if (!pinned.Matches(expected_identity, allow_unstable_identity)) {
		SysFileClose(pinned.handle);
		pinned.handle = nullptr;
		return false;
	}
	return true;
}

// Confirm the pinned handle still owns expected_identity and the claimed name still resolves
// to that same entry, immediately before a name-based terminal operation.
static bool PinnedEntryStillAtPath(const PinnedRenameEntry&   pinned,
                                   const std::filesystem::path& path,
                                   const sys_file_identity_t&   expected_identity,
                                   bool allow_unstable_identity = false) {
	if (!pinned.Matches(expected_identity, allow_unstable_identity)) {
		return false;
	}
	sys_file_identity_t entry_identity {};
	return SysFileGetEntryIdentity(path, entry_identity) &&
	       SameRenameIdentity(entry_identity, expected_identity, allow_unstable_identity);
}

// Remove one verified owned link at path while leaving any other hard link to the same object
// intact. The pinned no-follow handle and the pathname must both still identify
// expected_identity immediately before removal so a foreign substitute is never deleted.
static bool RemovePinnedOwnedEntry(const std::filesystem::path& path,
                                   const sys_file_identity_t& expected_identity,
                                   const PinnedRenameEntry&   pinned,
                                   bool allow_unstable_identity = false) {
	if (!PinnedEntryStillAtPath(pinned, path, expected_identity, allow_unstable_identity)) {
		LOGF("\tRenameRecovery: owned entry %s changed before removal\n",
		     Common::PathToString(path).c_str());
		return false;
	}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	// Windows deletes through the pinned handle itself, so a name substitution after the
	// check cannot redirect the deletion to another entry.
	const bool removed = SysFileUnlinkHandle(*pinned.handle);
#else
	// Linux has no unlink-by-fd; the pinned no-follow handle identity is verified immediately
	// before removing the name.
	std::error_code remove_error;
	const bool      removed = std::filesystem::remove(path, remove_error);
#endif
	if (!removed) {
		LOGF("\tRenameRecovery: failed to remove owned entry %s\n",
		     Common::PathToString(path).c_str());
		return false;
	}
	if (PathEntryExists(path)) {
		// A concurrent writer placed a new entry at the removed name; preserve it and report
		// that cleanup was not confirmed.
		LOGF("\tRenameRecovery: foreign entry occupies %s after removal\n",
		     Common::PathToString(path).c_str());
		return false;
	}
	return true;
}

// Create the destination binding sidecar for a private no-replace temp name. The binding
// records the absolute host destination path so recovery can verify and sync the destination
// link even when it lives in another directory. The name is created exclusively so a foreign
// entry is never replaced; the created file's identity is returned for strict cleanup.
static std::filesystem::path ResolveRenameTempBindingDestination(
    const std::filesystem::path& destination) {
	return Common::ResolveRenameBindingDestination(destination);
}

static bool WriteRenameTempBinding(const std::filesystem::path& binding_path,
                                   const std::filesystem::path& destination,
                                   sys_file_identity_t&         binding_identity) {
	InvalidateRenameRecoveryDirectory(binding_path.parent_path());
	const auto resolved_destination = ResolveRenameTempBindingDestination(destination);
	if (resolved_destination.empty()) {
		return false;
	}
	const auto contents = Common::PathToString(resolved_destination);
	if (!Common::IsValidRenameNoReplaceTempBindingDestination(contents)) {
		return false;
	}
	auto* file = SysFileCreateExclusive(binding_path);
	if (file == nullptr) {
		return false;
	}
	bool     ok      = SysFileGetIdentity(*file, binding_identity);
	uint32_t written = 0;
	if (ok) {
		SysFileWrite(contents.data(), static_cast<uint32_t>(contents.size()), *file, &written);
		ok = written == contents.size() && SysFileFlush(*file);
	}
	SysFileClose(file);
	if (!ok) {
		PinnedRenameEntry pinned;
		if (OpenPinnedRenameEntry(binding_path, binding_identity, pinned)) {
			RemovePinnedOwnedEntry(binding_path, binding_identity, pinned);
		}
		return false;
	}
	return true;
}

// Remove the destination binding sidecar only when it still identifies the regular file this
// process created, so a foreign replacement at the name is never deleted.
static bool RemoveRenameTempBinding(const std::filesystem::path& binding_path,
                                    const sys_file_identity_t&   binding_identity) {
	if (binding_path.empty()) {
		// The binding is optional when its destination could not be resolved to an absolute
		// path; there is nothing to remove.
		return true;
	}
	InvalidateRenameRecoveryDirectory(binding_path.parent_path());
	PinnedRenameEntry pinned;
	return OpenPinnedRenameEntry(binding_path, binding_identity, pinned) &&
	       RemovePinnedOwnedEntry(binding_path, binding_identity, pinned);
}

// Read a bounded destination binding sidecar only when the name is a regular file (never a
// symbolic link). Returns false when missing, unreadable, oversized or not a regular file.
static bool ReadRenameTempBinding(const std::filesystem::path& binding_path,
                                  std::string&                 contents,
                                  sys_file_identity_t&         binding_identity) {
	contents.clear();
	std::error_code status_error;
	const auto      status = std::filesystem::symlink_status(binding_path, status_error);
	if (status_error || !std::filesystem::is_regular_file(status) ||
	    !SysFileGetEntryIdentity(binding_path, binding_identity)) {
		return false;
	}
	Common::File file;
	if (!file.Open(binding_path, Common::File::Mode::Read)) {
		return false;
	}
	const auto size = file.Size();
	if (size == 0 || size > Common::kRenameNoReplaceTempBindingMaxSize) {
		file.Close();
		return false;
	}
	contents.resize(static_cast<size_t>(size));
	uint32_t bytes_read = 0;
	file.Read(contents.data(), static_cast<uint32_t>(size), &bytes_read);
	file.Close();
	if (bytes_read != size) {
		contents.clear();
		return false;
	}
	sys_file_identity_t after {};
	if (!SysFileGetEntryIdentity(binding_path, after) ||
	    !SameRenameIdentity(after, binding_identity, false)) {
		contents.clear();
		return false;
	}
	return true;
}

// Unpredictable 128-bit hex suffix for detaching an interrupted source name. The temp name
// has the fixed no-replace fallback shape so a crash artifact is reconciled by recovery.
static std::string RenameSourceDetachRandomHex() {
	std::random_device random;
	const auto         high_a = static_cast<uint64_t>(random());
	const auto         high_b = static_cast<uint64_t>(random());
	const auto         low_a  = static_cast<uint64_t>(random());
	const auto         low_b  = static_cast<uint64_t>(random());
	const uint64_t     high   = (high_a << 32u) ^ high_b;
	const uint64_t     low    = (low_a << 32u) ^ low_b;
	char               buffer[33] {};
	std::snprintf(buffer, sizeof(buffer), "%016" PRIx64 "%016" PRIx64, high, low);
	return buffer;
}

// Retire retained no-replace fallback artifacts in directory while preserving an excluded
// caller-owned temp (and its binding). When excluded_temp is empty every fallback artifact is
// reconciled.
static void ReconcileRenameNoReplaceFallbackArtifacts(const std::filesystem::path& directory,
                                                      const std::filesystem::path& excluded_temp = {});

// True when directory holds any no-replace fallback temp or binding artifact other than the
// caller's own detached candidate and its binding. A failed enumeration is treated as present
// so the caller preserves its recovery evidence instead of assuming the directory is clean.
static bool RenameNoReplaceFallbackArtifactsPresent(const std::filesystem::path& directory,
                                                    const std::filesystem::path& candidate) {
	const auto      candidate_binding = Common::RenameNoReplaceTempBindingPath(candidate);
	std::error_code iterator_error;
	std::filesystem::directory_iterator iterator(directory, iterator_error);
	if (iterator_error) {
		return true;
	}
	for (; iterator != std::filesystem::directory_iterator();
	     iterator.increment(iterator_error)) {
		if (iterator_error) {
			return true;
		}
		const auto path = iterator->path();
		if (SameHostPath(path, candidate) || SameHostPath(path, candidate_binding)) {
			continue;
		}
		const auto name = Common::PathToString(path.filename());
		if (IsRenameNoReplaceTempName(name) ||
		    Common::IsRenameNoReplaceTempBindingName(name)) {
			return true;
		}
	}
	if (iterator_error) {
		return true;
	}
	return false;
}

// Atomically move an interrupted source name to a fresh unguessable private temp name in the
// same directory, so a concurrent writer that replaces the source name can never redirect a
// later removal onto its entry. The move uses SysFileRenameNoReplace on every platform so a
// competing entry created at the candidate name after the absence check is never overwritten.
// A destination binding sidecar is created before the move so recovery can locate and verify
// the destination link even when it lives in another directory; the sidecar is returned for
// cleanup.
static bool DetachRenameSourceEntry(const std::filesystem::path& source_path,
                                    const std::filesystem::path& destination_path,
                                    std::filesystem::path&       detached_path,
                                    std::filesystem::path&       binding_path,
                                    sys_file_identity_t&         binding_identity) {
	detached_path.clear();
	binding_path.clear();
	binding_identity = {};
	// A destination whose absolute conversion fails skips the optional binding without
	// aborting the detach; absolute destination paths behave exactly as before.
	const auto            binding_destination = ResolveRenameTempBindingDestination(destination_path);
	const bool            binding_expected    = !binding_destination.empty();
	const auto directory = source_path.parent_path();
	InvalidateRenameRecoveryDirectory(directory);
	for (uint64_t attempt = 0; attempt < 1024; ++attempt) {
		const auto candidate =
		    directory /
		    (std::string(Common::kRenameNoReplaceTempPrefix) + RenameSourceDetachRandomHex() +
		     std::string(Common::kRenameNoReplaceTempSuffix));
		const auto candidate_binding = Common::RenameNoReplaceTempBindingPath(candidate);
		if (QueryPathEntry(candidate) != PathEntryState::Absent ||
		    (binding_expected &&
		     QueryPathEntry(candidate_binding) != PathEntryState::Absent)) {
			continue;
		}
		if (binding_expected &&
		    !WriteRenameTempBinding(candidate_binding, binding_destination, binding_identity)) {
			// The binding could not be written; do not move the source without it.
			return false;
		}
		if (binding_expected && !SyncRenameDirectory(directory)) {
			// The binding entry must be durable before the source name moves.
			RemoveRenameTempBinding(candidate_binding, binding_identity);
			return false;
		}
		if (!SysFileRenameNoReplace(source_path, candidate)) {
			// A link fallback can leave an internal temp (and possibly candidate itself) when
			// it fails; remove the candidate binding only when the candidate name is confirmed
			// absent so a retained temp is never stranded without its recovery binding.
			if (binding_expected && QueryPathEntry(candidate) == PathEntryState::Absent) {
				RemoveRenameTempBinding(candidate_binding, binding_identity);
			}
			return false;
		}
		// A link fallback can report success while retaining an internal temp bound to
		// candidate; retire it now while candidate still exists. The caller-owned candidate
		// and its binding are excluded from this targeted cleanup.
		ReconcileRenameNoReplaceFallbackArtifacts(directory, candidate);
		if (RenameNoReplaceFallbackArtifactsPresent(directory, candidate)) {
			// Fallback artifacts remain (for example a preserved replacement temp). Do not
			// report a detached path; keep the candidate binding so a later scan can finish.
			return false;
		}
		detached_path    = candidate;
		binding_path     = candidate_binding;
		return true;
	}
	return false;
}

// Move a backup entry to a fresh hidden name in the same directory without replacing any
// existing entry, then verify that the moved entry still owns the recorded backup identity.
// The chosen hidden name is durably recorded in the recovery metadata before the move so a
// crash after the move can still find the backup. On success a no-follow handle pinned to the
// claimed entry is returned so terminal operations can verify the object, not just the name.
// On mismatch, failure, or an unconfirmed identity the entry is put back at backup_path when
// possible so the recovery record keeps referring to the same namespace entry.
static RenameBackupClaimResult ClaimRenameBackup(const std::filesystem::path& backup_path,
                                                 std::string_view             claim_base_name,
                                                 bool                         backup_identity_known,
                                                 const sys_file_identity_t&   expected_identity,
                                                 const RenameClaimRecorder&   record_claim,
                                                 std::filesystem::path&       claimed_path,
                                                 PinnedRenameEntry&           pinned,
                                                 bool allow_unstable_identity = false) {
	claimed_path.clear();
	const auto directory = backup_path.parent_path();
	for (uint64_t attempt = 0; attempt < 1024; ++attempt) {
		const auto candidate = directory /
		                       (std::string(claim_base_name) + ".meta.tmp-retire-" +
		                        RenameRandomSuffix() + "-" + std::to_string(attempt));
		if (PathEntryExists(candidate)) {
			continue;
		}
		if (!record_claim(Common::PathToString(candidate.filename()))) {
			LOGF("\tRenameRecovery: failed to record backup claim for %s\n",
			     Common::PathToString(backup_path).c_str());
			return RenameBackupClaimResult::Failed;
		}
		if (!Common::File::RenameFileNoReplace(backup_path, candidate)) {
			if (PathEntryExists(candidate) && PathEntryExists(backup_path)) {
				// A link fallback can leave both the candidate and the canonical backup
				// present after the claim name was recorded. Selecting another candidate
				// would overwrite that claim and strand this hidden link as an untracked
				// entry; keep the recorded claim and fail so recovery replays from it.
				LOGF("\tRenameRecovery: partial backup claim for %s left %s and %s; "
				     "retaining recorded claim\n",
				     Common::PathToString(backup_path).c_str(),
				     Common::PathToString(candidate).c_str(),
				     Common::PathToString(backup_path).c_str());
				return RenameBackupClaimResult::Failed;
			}
			LOGF("\tRenameRecovery: failed to isolate backup %s\n",
			     Common::PathToString(backup_path).c_str());
			return RenameBackupClaimResult::Failed;
		}
		// A link-fallback claim move can retain a private temp (and its binding to the claim)
		// even though it reported success; retire it now while the claim still names its
		// other link, so deleting the claim later cannot leave an unresolved sole-link temp.
		// The helper never touches recovery metadata or pointers.
		ReconcileRenameNoReplaceFallbackArtifacts(directory);
		claimed_path = candidate;
		break;
	}
	if (claimed_path.empty()) {
		LOGF("\tRenameRecovery: no available hidden name for backup %s\n",
		     Common::PathToString(backup_path).c_str());
		return RenameBackupClaimResult::Failed;
	}
	sys_file_identity_t moved_identity {};
	const bool          moved_known = SysFileGetEntryIdentity(claimed_path, moved_identity);
	const bool          identity_matches =
	    backup_identity_known && moved_known &&
	    SameRenameIdentity(moved_identity, expected_identity, allow_unstable_identity);
	if (identity_matches) {
		if (OpenPinnedRenameEntry(claimed_path, expected_identity, pinned,
		                          allow_unstable_identity)) {
			return RenameBackupClaimResult::Claimed;
		}
		// The moved entry matched by name but a no-follow handle could not confirm the same
		// object; do not authorize terminal operations on it. Put it back when possible and
		// retain the recovery metadata.
		LOGF("\tRenameRecovery: unable to pin claimed backup %s; restoring name\n",
		     Common::PathToString(claimed_path).c_str());
		if (Common::File::RenameFileNoReplace(claimed_path, backup_path)) {
			claimed_path.clear();
		} else {
			LOGF("\tRenameRecovery: failed to restore backup name; left %s hidden\n",
			     Common::PathToString(claimed_path).c_str());
		}
		return RenameBackupClaimResult::Failed;
	}
	if (!backup_identity_known || !moved_known) {
		LOGF("\tRenameRecovery: backup identity for %s is unconfirmed; restoring name\n",
		     Common::PathToString(backup_path).c_str());
	} else {
		LOGF("\tRenameRecovery: backup %s identity changed; restoring name\n",
		     Common::PathToString(backup_path).c_str());
	}
	if (Common::File::RenameFileNoReplace(claimed_path, backup_path)) {
		claimed_path.clear();
	} else {
		LOGF("\tRenameRecovery: failed to restore backup name; left %s hidden\n",
		     Common::PathToString(claimed_path).c_str());
	}
	return RenameBackupClaimResult::Mismatch;
}

// Return a claimed entry to its canonical backup name only when the pinned handle still owns
// the recorded identity; a foreign substitute at the claimed name is left untouched.
static void RestoreClaimedBackupName(const std::filesystem::path& claimed_path,
                                     const std::filesystem::path& backup_path,
                                     const PinnedRenameEntry&     pinned,
                                     const sys_file_identity_t&   expected_identity,
                                     bool allow_unstable_identity = false) {
	if (!PinnedEntryStillAtPath(pinned, claimed_path, expected_identity,
	                            allow_unstable_identity)) {
		LOGF("\tRenameRecovery: claimed backup %s changed; retaining it hidden\n",
		     Common::PathToString(claimed_path).c_str());
		return;
	}
	if (!Common::File::RenameFileNoReplace(claimed_path, backup_path)) {
		LOGF("\tRenameRecovery: failed to restore backup name; left %s hidden\n",
		     Common::PathToString(claimed_path).c_str());
	}
}

// Move a verified claimed entry to destination without replacing an existing entry and check
// the resulting destination identity. Distinguish an identity query failure from a confirmed
// mismatch: a failed query does not prove another writer replaced the entry, so nothing is
// hidden or deleted and the owned entry is preserved at the recorded claim name when possible.
// A confirmed mismatch belongs to another writer; that foreign destination is left in place
// (never hidden, deleted or overwritten) and the metadata stays for a later authorized replay.
static bool MovePinnedEntryNoReplace(const std::filesystem::path& claimed_path,
                                     const std::filesystem::path& destination,
                                     const sys_file_identity_t&   expected_identity,
                                     const PinnedRenameEntry&     pinned,
                                     bool allow_unstable_identity = false) {
	if (!PinnedEntryStillAtPath(pinned, claimed_path, expected_identity,
	                            allow_unstable_identity)) {
		LOGF("\tRenameRecovery: claimed backup %s changed before restore\n",
		     Common::PathToString(claimed_path).c_str());
		return false;
	}
	if (!Common::File::RenameFileNoReplace(claimed_path, destination)) {
		LOGF("\tRenameRecovery: failed to restore backup to %s\n",
		     Common::PathToString(destination).c_str());
		return false;
	}
	sys_file_identity_t destination_identity {};
	const bool          destination_known =
	    SysFileGetEntryIdentity(destination, destination_identity);
	if (!destination_known) {
		// An unconfirmed destination does not prove a foreign substitute: the moved entry may
		// still be ours. Never quarantine or delete it; return the owned entry to its recorded
		// claim name so the recovery record keeps referring to a recoverable location. If that
		// move fails (for example a foreign entry now occupies the claim), leave the destination
		// in place and retain the metadata.
		LOGF("\tRenameRecovery: restored destination %s identity unconfirmed; restoring "
		     "claim name\n",
		     Common::PathToString(destination).c_str());
		if (PathEntryExists(claimed_path) ||
		    !Common::File::RenameFileNoReplace(destination, claimed_path)) {
			LOGF("\tRenameRecovery: cannot restore claim name %s; leaving destination in "
			     "place with metadata retained\n",
			     Common::PathToString(claimed_path).c_str());
		}
		return false;
	}
	if (SameRenameIdentity(destination_identity, expected_identity, allow_unstable_identity)) {
		return true;
	}
	// The destination holds a different entry: another writer's legitimate successor. Leave
	// it untouched and retain the recovery metadata so the state stays discoverable and
	// replayable; never move, hide or delete the other writer's entry.
	LOGF("\tRenameRecovery: destination %s holds a foreign successor; leaving it in place "
	     "and retaining metadata\n",
	     Common::PathToString(destination).c_str());
	return false;
}

// Delete a backup only after isolating it under a pinned hidden name and confirming that the
// handle and name still identify the recorded entry. A substituted or unconfirmed entry is
// restored to backup_path and preserved.
static bool RetireOwnedBackup(const std::filesystem::path& backup_path,
                              const sys_file_identity_t&   expected_identity,
                              const RenameBackupIsolator&  isolate_backup,
                              bool allow_unstable_identity = false) {
	std::filesystem::path claimed_path;
	PinnedRenameEntry     pinned;
	if (isolate_backup(claimed_path, pinned) != RenameBackupClaimResult::Claimed) {
		return false;
	}
	const auto base_name = Common::PathToString(backup_path.filename());
	if (!PinnedEntryStillAtPath(pinned, claimed_path, expected_identity,
	                            allow_unstable_identity)) {
		LOGF("\tRenameRecovery: claimed backup %s changed before retirement\n",
		     Common::PathToString(claimed_path).c_str());
		return false;
	}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	// Windows deletes through the pinned handle itself, so a name substitution after the
	// check cannot redirect the deletion to another entry.
	const bool removed = SysFileUnlinkHandle(*pinned.handle);
#else
	// Linux has no unlink-by-fd (unlinkat with AT_EMPTY_PATH returns EINVAL), so the pinned
	// no-follow handle identity is verified immediately before removing the name; the
	// randomized unpredictable claim name keeps the remaining name window unguessable.
	std::error_code remove_error;
	const bool      removed = std::filesystem::remove(claimed_path, remove_error);
#endif
	if (!removed) {
		LOGF("\tRenameRecovery: failed to remove retired backup %s\n",
		     Common::PathToString(claimed_path).c_str());
		RestoreClaimedBackupName(claimed_path, backup_path, pinned, expected_identity,
		                         allow_unstable_identity);
		return false;
	}
	if (PathEntryExists(claimed_path)) {
		// A concurrent writer placed a new entry at the retired name; preserve it and retain
		// metadata rather than reporting a clean retirement.
		LOGF("\tRenameRecovery: foreign entry occupies retired name %s; retaining metadata\n",
		     Common::PathToString(claimed_path).c_str());
		return false;
	}
	(void)base_name;
	return true;
}

// Restore a backup into a vacant destination only after confirming that the pinned claimed
// entry still owns the recorded identity. Failures put the entry back at backup_path when
// possible and retain the recovery metadata; a foreign destination entry is left in place.
static bool RestoreOwnedBackup(const std::filesystem::path& backup_path,
                               const std::filesystem::path& destination,
                               const sys_file_identity_t&   expected_identity,
                               const RenameBackupIsolator&  isolate_backup,
                               bool allow_unstable_identity = false) {
	std::filesystem::path claimed_path;
	PinnedRenameEntry     pinned;
	if (isolate_backup(claimed_path, pinned) != RenameBackupClaimResult::Claimed) {
		return false;
	}
	if (!MovePinnedEntryNoReplace(claimed_path, destination, expected_identity, pinned,
	                              allow_unstable_identity)) {
		if (PinnedEntryStillAtPath(pinned, claimed_path, expected_identity,
		                           allow_unstable_identity)) {
			RestoreClaimedBackupName(claimed_path, backup_path, pinned, expected_identity,
			                         allow_unstable_identity);
		}
		return false;
	}
	return true;
}

struct UnresolvedRenameRecovery {
	std::filesystem::path meta_path;
	std::filesystem::path destination_name;
	std::filesystem::path source_path;
};

// Inspect one recovery metadata file without modifying, deleting or synchronizing anything.
// Used when the directory's governing mount is denied (read-only or archive-backed): a
// writable alias may still expose the directory, so pending recovery evidence must block
// affected mutations even though this path cannot replay it.
static void InspectRenameRecoveryFileReadOnly(
    const std::filesystem::path&           meta_path,
    int                                    depth,
    std::vector<UnresolvedRenameRecovery>& unresolved) {
	if (QueryPathEntry(meta_path) == PathEntryState::Absent) {
		return;
	}
	std::string contents;
	if (!ReadRenameRecoveryFile(meta_path, contents)) {
		unresolved.push_back({meta_path, {}, {}});
		return;
	}
	if (const auto record = ParseRenameRecoveryMetadata(contents)) {
		unresolved.push_back({meta_path, record->destination_name, record->source_path});
		return;
	}
	if (const auto pointer = ParseRenamePointer(contents)) {
		const auto pointer_name = Common::PathToString(pointer->target_meta.filename());
		if (depth < 2 && IsRenameMetaName(pointer_name) &&
		    IsRenameRecoveryName(pointer_name) && pointer->target_meta != meta_path) {
			std::string target_contents;
			const bool  target_readable =
			    ReadRenameRecoveryFile(pointer->target_meta, target_contents);
			bool transaction_matches = false;
			if (target_readable) {
				const auto target_record = ParseRenameRecoveryMetadata(target_contents);
				transaction_matches =
				    target_record && target_record->has_transaction &&
				    target_record->transaction_id == pointer->transaction_id;
			}
			if (transaction_matches) {
				InspectRenameRecoveryFileReadOnly(pointer->target_meta, depth + 1, unresolved);
				if (QueryPathEntry(pointer->target_meta) == PathEntryState::Unknown) {
					unresolved.push_back({meta_path, {}, {}});
				}
			} else {
				const auto target_state = QueryPathEntry(pointer->target_meta);
				if (target_readable) {
					if (target_state == PathEntryState::Unknown) {
						unresolved.push_back({meta_path, {}, {}});
					}
				} else if (target_state != PathEntryState::Absent) {
					unresolved.push_back({meta_path, {}, {}});
				}
			}
		}
		return;
	}
	if (!contents.starts_with(Common::kRenameBackupMagic) &&
	    !contents.starts_with(Common::kRenamePointerMagic)) {
		// Ordinary file contents at a recovery-looking name are not evidence: writable
		// replay ignores them too. Only corrupt contents carrying a recovery-format header
		// retain the conservative directory-wide blocker.
		return;
	}
	unresolved.push_back({meta_path, {}, {}});
}

// Reconcile one recovery metadata file and append any record that could not reach a terminal
// state (metadata removed) to unresolved with the destination and source it still affects.
static void ReconcileRenameRecoveryFileInternal(
    const std::filesystem::path&           meta_path,
    int                                    depth,
    std::vector<UnresolvedRenameRecovery>& unresolved) {
	const auto directory = meta_path.parent_path();
	InvalidateRenameRecoveryDirectory(directory);
	if (g_mount_points == nullptr ||
	    g_mount_points->IsRecoveryPathWritable(directory) !=
	        RecoveryPathAuthorization::Allowed) {
		InspectRenameRecoveryFileReadOnly(meta_path, depth, unresolved);
		return;
	}
	std::string contents;
	if (!ReadRenameRecoveryFile(meta_path, contents)) {
		if (QueryPathEntry(meta_path) != PathEntryState::Absent) {
			// An unreadable or malformed record may still hide the only evidence for its
			// destination; report it without destination specificity.
			unresolved.push_back({meta_path, {}, {}});
		}
		return;
	}
	if (const auto pointer = ParseRenamePointer(contents)) {
		const auto pointer_name = Common::PathToString(pointer->target_meta.filename());
		bool       pointer_removed = false;
		bool       pointer_reported = false;
		if (depth < 2 && IsRenameMetaName(pointer_name) &&
		    IsRenameRecoveryName(pointer_name) && pointer->target_meta != meta_path) {
			std::string target_contents;
			const bool  target_readable =
			    ReadRenameRecoveryFile(pointer->target_meta, target_contents);
			bool transaction_matches = false;
			if (target_readable) {
				const auto target_record = ParseRenameRecoveryMetadata(target_contents);
				transaction_matches =
				    target_record && target_record->has_transaction &&
				    target_record->transaction_id == pointer->transaction_id;
			}
			if (transaction_matches) {
				ReconcileRenameRecoveryFileInternal(pointer->target_meta, depth + 1,
				                                    unresolved);
				const auto target_state = QueryPathEntry(pointer->target_meta);
				if (target_state == PathEntryState::Absent) {
					std::error_code remove_error;
					pointer_removed = std::filesystem::remove(meta_path, remove_error);
				} else if (target_state == PathEntryState::Unknown) {
					// A failed lookup of the target record must not drop this pointer:
					// retain it and block mutations of the directory it still affects.
					unresolved.push_back({meta_path, {}, {}});
					pointer_reported = true;
				}
			} else {
				const auto target_state = QueryPathEntry(pointer->target_meta);
				if (target_state == PathEntryState::Absent) {
					std::error_code remove_error;
					pointer_removed = std::filesystem::remove(meta_path, remove_error);
				} else if (!target_readable) {
					// The target record exists but could not be read, so its contents and
					// transaction cannot be checked. Retain the pointer and block mutations
					// of the directory it still affects instead of silently dropping it.
					unresolved.push_back({meta_path, {}, {}});
					pointer_reported = true;
				} else if (target_state == PathEntryState::Unknown) {
					// Keep the pointer and report it explicitly: the final fallback below
					// parses pointer format as recovery metadata, which rejects it.
					unresolved.push_back({meta_path, {}, {}});
					pointer_reported = true;
				}
			}
		} else {
			std::error_code remove_error;
			pointer_removed = std::filesystem::remove(meta_path, remove_error);
		}
		if (!pointer_removed) {
			const auto meta_state = QueryPathEntry(meta_path);
			if (!pointer_reported &&
			    (meta_state == PathEntryState::Unknown ||
			     meta_state == PathEntryState::Present)) {
				// Keep reporting a pointer whose target record could not be completed so
				// mutations cannot hide the destination it still affects.
				if (const auto unresolved_record = ParseRenameRecoveryMetadata(contents)) {
					unresolved.push_back({meta_path, unresolved_record->destination_name,
					                      unresolved_record->source_path});
				} else if (meta_state == PathEntryState::Unknown) {
					// A pointer whose own status cannot be confirmed must still block
					// mutations; its format cannot be parsed as a recovery record.
					unresolved.push_back({meta_path, {}, {}});
				}
			}
		}
		return;
	}
	const auto record = ParseRenameRecoveryMetadata(contents);
	if (!record) {
		if (contents.starts_with(Common::kRenameBackupMagic) ||
		    contents.starts_with(Common::kRenamePointerMagic)) {
			// A record carrying a recovery header that fails to parse (including invalid
			// UTF-8 paths) is still unresolved evidence and must block mutations.
			unresolved.push_back({meta_path, {}, {}});
		}
		return;
	}
	const auto meta_name = Common::PathToString(meta_path.filename());
	constexpr std::string_view suffix = ".meta";
	if (!IsRenameMetaName(meta_name)) {
		return;
	}
	const auto backup_name = meta_name.substr(0, meta_name.size() - suffix.size());
	const auto backup_path = directory / backup_name;
	const auto destination = directory / record->destination_name;
	const auto source_directory = record->source_path.parent_path();
	InvalidateRenameRecoveryDirectory(source_directory);
	const bool cross_directory =
	    StripTrailingSeparators(source_directory) != StripTrailingSeparators(directory);
	const auto sync_recovery_directories = [&]() {
		return SyncRenameDirectory(directory) &&
		       (!cross_directory || SyncRenameDirectory(source_directory));
	};
	const auto sync_rollback_directories = [&]() {
		// A rollback moves the installed file back to source_path, so make the source
		// directory durable before the destination directory that gets the old backup.
		return (!cross_directory || SyncRenameDirectory(source_directory)) &&
		       SyncRenameDirectory(directory);
	};
	const auto forward_cleanup_allowed = [&]() {
		return !cross_directory ||
		       g_mount_points->IsRecoveryPathWritable(source_directory) ==
		           RecoveryPathAuthorization::Allowed;
	};
	// The host st_dev values recorded in a recovery record can change across a reboot or
	// remount (for example btrfs anonymous devices or block device renumbering). Records now
	// store the identity of the metadata directory itself; when that directory still has the
	// recorded inode but its device changed, every recorded identity that lived on the old
	// directory device is translated to the current directory device before comparison.
	// Entries recorded on a different filesystem (device != recorded directory device) are
	// never translated, and legacy records without directory identity stay strict.
	sys_file_identity_t effective_source_identity = record->source_identity;
	sys_file_identity_t effective_backup_identity = record->backup_identity;
	if (record->dir_identity_known) {
		sys_file_identity_t current_dir_identity {};
		if (SysFileGetIdentity(directory, current_dir_identity) &&
		    current_dir_identity.inode == record->dir_identity.inode &&
		    current_dir_identity.device != record->dir_identity.device) {
			const auto translate_device = [&](sys_file_identity_t& identity) {
				if (identity.device == record->dir_identity.device) {
					identity.device = current_dir_identity.device;
				}
			};
			translate_device(effective_source_identity);
			translate_device(effective_backup_identity);
		}
	}
	const auto destination_matches_source = [&]() {
		if (!record->source_identity_known) {
			return false;
		}
		sys_file_identity_t destination_identity {};
		return SysFileGetEntryIdentity(destination, destination_identity) &&
		       destination_identity.device == effective_source_identity.device &&
		       destination_identity.inode == effective_source_identity.inode;
	};
	const std::filesystem::path claim_path =
	    record->backup_claim_path.empty() ? std::filesystem::path {}
	                                      : directory / record->backup_claim_path;
	const auto entry_matches_record = [&](const std::filesystem::path& path) {
		if (!record->backup_identity_known) {
			// A record without a confirmed backup identity cannot prove ownership of any
			// backup name; leave the entries and metadata untouched.
			return false;
		}
		sys_file_identity_t backup_identity {};
		return SysFileGetEntryIdentity(path, backup_identity) &&
		       backup_identity.device == effective_backup_identity.device &&
		       backup_identity.inode == effective_backup_identity.inode;
	};
	const auto report_unresolved = [&]() {
		if (QueryPathEntry(meta_path) != PathEntryState::Absent) {
			unresolved.push_back(
			    {meta_path, record->destination_name, record->source_path});
		}
	};
	const auto backup_lookup = QueryPathEntry(backup_path);
	const auto claim_lookup =
	    claim_path.empty() ? PathEntryState::Absent : QueryPathEntry(claim_path);
	if (backup_lookup == PathEntryState::Unknown ||
	    claim_lookup == PathEntryState::Unknown) {
		// A failed lookup of either backup location must not be mistaken for a confirmed
		// absent backup: removing the metadata would leave the original contents under a
		// hidden claim with no recovery record. Retain the metadata and report unresolved.
		report_unresolved();
		return;
	}
	std::filesystem::path effective_backup_path = backup_path;
	if (!claim_path.empty() && entry_matches_record(backup_path) &&
	    entry_matches_record(claim_path)) {
		// An interrupted claim move on the link fallback can leave both the canonical backup
		// name and its recorded claim name pointing at the same owned inode. Keep the recorded
		// claim as the surviving backup location and retire only the verified duplicate
		// canonical link, so recovery does not leave an unrecorded link orphaned.
		PinnedRenameEntry pinned_duplicate;
		if (!OpenPinnedRenameEntry(backup_path, effective_backup_identity, pinned_duplicate) ||
		    !RemovePinnedOwnedEntry(backup_path, effective_backup_identity, pinned_duplicate) ||
		    !SyncRenameDirectory(directory)) {
			report_unresolved();
			return;
		}
		effective_backup_path = claim_path;
	} else if (entry_matches_record(backup_path)) {
		effective_backup_path = backup_path;
	} else if (!claim_path.empty() && entry_matches_record(claim_path)) {
		// The recorded claim holds the owned backup even if a foreign entry now occupies the
		// canonical backup name; act on the claim and leave the canonical entry unchanged.
		effective_backup_path = claim_path;
	} else if (backup_lookup == PathEntryState::Absent && !claim_path.empty() &&
	           claim_lookup == PathEntryState::Present) {
		effective_backup_path = claim_path;
	}
	const auto backup_matches_record = [&]() {
		return entry_matches_record(effective_backup_path);
	};
	if (effective_backup_path != backup_path && !backup_matches_record()) {
		// The entry recorded at the hidden claim name does not hold the recorded backup
		// identity (or its identity is unconfirmed). Put it back under the canonical backup
		// name when possible and retain the metadata; never delete a mismatched entry.
		LOGF("\tRenameRecovery: recorded backup claim %s identity mismatch; restoring name\n",
		     Common::PathToString(effective_backup_path).c_str());
		if (!Common::File::RenameFileNoReplace(effective_backup_path, backup_path)) {
			LOGF("\tRenameRecovery: failed to restore claimed backup name; retaining %s\n",
			     Common::PathToString(effective_backup_path).c_str());
			report_unresolved();
			return;
		}
		effective_backup_path = backup_path;
		SyncRenameDirectory(directory);
	}
	const auto record_claim = [&](std::string_view claim_name) {
		// Rewriting the record keeps the directory identity current so a device translated
		// on this replay stays consistent for a later replay after another remount.
		sys_file_identity_t current_dir_identity {};
		const bool current_dir_identity_known =
		    SysFileGetIdentity(directory, current_dir_identity);
		const std::string claim_metadata = SerializeRenameRecoveryMetadata(
		    Common::PathToString(record->destination_name),
		    Common::PathToString(record->source_path), record->state,
		    record->source_identity_known, effective_source_identity,
		    record->backup_identity_known, effective_backup_identity, record->transaction_id,
		    claim_name, current_dir_identity_known, current_dir_identity);
		if (!ParseRenameRecoveryMetadata(claim_metadata).has_value()) {
			return false;
		}
		auto* claim_dir_sync = SysFileOpenDirSync(directory);
		if (claim_dir_sync == nullptr) {
			return false;
		}
		const bool written =
		    WriteRenameRecoveryMetadata(meta_path, claim_metadata, *claim_dir_sync);
		SysFileCloseDirSync(claim_dir_sync);
		return written;
	};
	const auto isolate_backup = [&](std::filesystem::path& claimed_path,
	                                PinnedRenameEntry& pinned) {
		if (effective_backup_path != backup_path) {
			// The backup is already isolated at the recorded claim name. Retire any retained
			// fallback temp whose binding still points at the claim while the claim exists so
			// removing the claim later cannot leave a sole-link temp with an absent binding.
			ReconcileRenameNoReplaceFallbackArtifacts(directory);
			// Pin a no-follow handle and verify it still owns the recorded identity without
			// moving it or rewriting the claim location.
			if (!OpenPinnedRenameEntry(effective_backup_path, effective_backup_identity,
			                           pinned)) {
				return RenameBackupClaimResult::Mismatch;
			}
			claimed_path = effective_backup_path;
			return RenameBackupClaimResult::Claimed;
		}
		return ClaimRenameBackup(effective_backup_path, backup_name,
		                         record->backup_identity_known, effective_backup_identity,
		                         record_claim, claimed_path, pinned);
	};
	const bool dest_exists = QueryPathEntry(destination) == PathEntryState::Present;
	const bool forward_state =
	    record->state == RenameRecoveryState::Committed ||
	    record->state == RenameRecoveryState::Installed ||
	    (dest_exists && destination_matches_source());
	const auto backup_state = QueryPathEntry(effective_backup_path);
	if (backup_state == PathEntryState::Unknown) {
		// A failed lookup must not be mistaken for a confirmed absent backup: removing the
		// metadata would discard the only record that can restore the verified backup.
		report_unresolved();
		return;
	}
	if (backup_state == PathEntryState::Absent) {
		const bool rolling_back          = record->state == RenameRecoveryState::RollingBack;
		const bool check_forward_source  = cross_directory && forward_state;
		const bool restored_state        = record->state == RenameRecoveryState::Staged ||
		                                   record->state == RenameRecoveryState::Installing;
		if (rolling_back || check_forward_source) {
			if ((check_forward_source && !forward_cleanup_allowed()) ||
			    !(rolling_back ? sync_rollback_directories() : sync_recovery_directories())) {
				report_unresolved();
				return;
			}
		} else if (restored_state && !sync_recovery_directories()) {
			// A previous pass restored the destination backup but could not confirm its
			// directory sync before retaining this record. Retry the sync instead of
			// retiring the record with the restoration durability still unconfirmed.
			report_unresolved();
			return;
		}
		std::error_code remove_error;
		std::filesystem::remove(meta_path, remove_error);
		report_unresolved();
		return;
	}
	const auto remove_backup_and_meta = [&]() {
		if (!backup_matches_record()) {
			// Another writer replaced the backup entry (or the record has no confirmed backup
			// identity); leave the backup and record in place instead of retiring them.
			report_unresolved();
			return;
		}
		// Confirm both parent directories are durable before retiring the backup so a later
		// replay never sees an unconfirmed cross-directory forward move without a restore point.
		if (!forward_cleanup_allowed()) {
			report_unresolved();
			return;
		}
		if (!sync_recovery_directories()) {
			report_unresolved();
			return;
		}
		if (!RetireOwnedBackup(effective_backup_path, effective_backup_identity,
		                       isolate_backup)) {
			report_unresolved();
			return;
		}
		if (!SyncRenameDirectory(directory)) {
			report_unresolved();
			return;
		}
		std::error_code remove_error;
		std::filesystem::remove(meta_path, remove_error);
		report_unresolved();
	};
	const auto cancel_duplicate_old_destination = [&](bool sync_source_directories) {
		if (!backup_matches_record()) {
			report_unresolved();
			return;
		}
		if (sync_source_directories) {
			if (!forward_cleanup_allowed() || !sync_rollback_directories()) {
				report_unresolved();
				return;
			}
		} else if (!SyncRenameDirectory(directory)) {
			report_unresolved();
			return;
		}
		if (!RetireOwnedBackup(effective_backup_path, effective_backup_identity,
		                       isolate_backup) ||
		    !SyncRenameDirectory(directory)) {
			report_unresolved();
			return;
		}
		std::error_code remove_error;
		std::filesystem::remove(meta_path, remove_error);
		report_unresolved();
	};
	if (record->state == RenameRecoveryState::Committed ||
	    record->state == RenameRecoveryState::Installed) {
		// Once the source move was attempted and installed, the old destination must never be
		// restored. If the installed destination was retired, discard the stale backup too.
		remove_backup_and_meta();
		return;
	}
	if (record->state == RenameRecoveryState::RollingBack) {
		if (!backup_matches_record()) {
			report_unresolved();
			return;
		}
		if (!dest_exists) {
			// Make the returned source name durable before restoring the old destination
			// backup; a crash between directory syncs must not lose the moved file.
			if (!SyncRenameDirectory(source_directory)) {
				report_unresolved();
				return;
			}
			if (RestoreOwnedBackup(effective_backup_path, destination,
			                       effective_backup_identity, isolate_backup) &&
			    sync_rollback_directories()) {
				std::error_code remove_error;
				std::filesystem::remove(meta_path, remove_error);
			}
			report_unresolved();
			return;
		}
		if (!destination_matches_source()) {
			if (backup_matches_record() && entry_matches_record(destination)) {
				// An interrupted no-replace rollback restore can leave the destination name
				// and the owned backup name both pointing at the recorded old destination
				// inode after the source was returned. Retire only the owned duplicate backup
				// link; the destination and source stay untouched.
				cancel_duplicate_old_destination(true);
				return;
			}
			// A different entry now occupies the destination; leave the backup and recovery
			// metadata in place instead of overwriting it.
			report_unresolved();
			return;
		}
		if (g_mount_points->IsRecoveryPathWritable(source_directory) !=
		    RecoveryPathAuthorization::Allowed) {
			// Rollback replay must not create an entry in a source directory that is no longer
			// writable through an authorized mount; retain the backup and metadata for a later
			// authorized replay.
			report_unresolved();
			return;
		}
		sys_file_identity_t source_entry_identity {};
		const bool          source_holds_recorded_identity =
		    record->source_identity_known &&
		    StripTrailingSeparators(record->source_path) !=
		        StripTrailingSeparators(destination) &&
		    SysFileGetEntryIdentity(record->source_path, source_entry_identity) &&
		    source_entry_identity.device == effective_source_identity.device &&
		    source_entry_identity.inode == effective_source_identity.inode;
		if (source_holds_recorded_identity) {
			// A no-replace rollback move on the link fallback can stop after linking the
			// destination name while source_path still holds the source inode. The source name
			// may come from an unsynced link; make it durable before removing the duplicate
			// destination link so a crash cannot leave the inode with no durable name. Remove
			// only the verified duplicate destination link, then restore the old destination
			// backup.
			if (!SyncRenameDirectory(source_directory)) {
				report_unresolved();
				return;
			}
			std::filesystem::path claimed_backup;
			PinnedRenameEntry     pinned_backup;
			if (isolate_backup(claimed_backup, pinned_backup) !=
			    RenameBackupClaimResult::Claimed) {
				report_unresolved();
				return;
			}
			PinnedRenameEntry pinned_destination;
			const bool        duplicate_removed =
			    OpenPinnedRenameEntry(destination, effective_source_identity,
			                          pinned_destination) &&
			    RemovePinnedOwnedEntry(destination, effective_source_identity,
			                           pinned_destination);
			if (!duplicate_removed) {
				if (PinnedEntryStillAtPath(pinned_backup, claimed_backup,
				                           effective_backup_identity)) {
					RestoreClaimedBackupName(claimed_backup, backup_path, pinned_backup,
					                         effective_backup_identity);
				}
				report_unresolved();
				return;
			}
			if (!MovePinnedEntryNoReplace(claimed_backup, destination,
			                              effective_backup_identity, pinned_backup)) {
				if (PinnedEntryStillAtPath(pinned_backup, claimed_backup,
				                           effective_backup_identity)) {
					RestoreClaimedBackupName(claimed_backup, backup_path, pinned_backup,
					                         effective_backup_identity);
				}
				report_unresolved();
				return;
			}
			if (sync_rollback_directories()) {
				std::error_code remove_error;
				std::filesystem::remove(meta_path, remove_error);
			}
			report_unresolved();
			return;
		}
		std::filesystem::path claimed_backup;
		PinnedRenameEntry     pinned_backup;
		if (isolate_backup(claimed_backup, pinned_backup) !=
		    RenameBackupClaimResult::Claimed) {
			report_unresolved();
			return;
		}
		sys_file_identity_t destination_identity {};
		const bool          destination_identity_known =
		    SysFileGetEntryIdentity(destination, destination_identity);
		if (!Common::File::RenameFileNoReplace(destination, record->source_path)) {
			RestoreClaimedBackupName(claimed_backup, backup_path, pinned_backup,
			                         effective_backup_identity);
			report_unresolved();
			return;
		}
		if (destination_identity_known) {
			sys_file_identity_t moved_source_identity {};
			if (!SysFileGetEntryIdentity(record->source_path, moved_source_identity) ||
			    moved_source_identity.device != destination_identity.device ||
			    moved_source_identity.inode != destination_identity.inode) {
				// The destination entry changed before it could be returned to the source.
				// Keep the pinned backup and its metadata for a later replay instead of
				// restoring over or deleting an unrelated entry.
				LOGF("\tRenameRecovery: destination identity changed before rollback "
				     "restore\n");
				report_unresolved();
				return;
			}
		}
		if (!SyncRenameDirectory(source_directory)) {
			RestoreClaimedBackupName(claimed_backup, backup_path, pinned_backup,
			                         effective_backup_identity);
			report_unresolved();
			return;
		}
		if (!MovePinnedEntryNoReplace(claimed_backup, destination, effective_backup_identity,
		                              pinned_backup)) {
			if (PinnedEntryStillAtPath(pinned_backup, claimed_backup,
			                           effective_backup_identity)) {
				RestoreClaimedBackupName(claimed_backup, backup_path, pinned_backup,
				                         effective_backup_identity);
			}
			report_unresolved();
			return;
		}
		if (sync_rollback_directories()) {
			std::error_code remove_error;
			std::filesystem::remove(meta_path, remove_error);
		}
		report_unresolved();
		return;
	}
	if (record->state == RenameRecoveryState::Installing) {
		if (!backup_matches_record()) {
			report_unresolved();
			return;
		}
		if (dest_exists) {
			if (destination_matches_source()) {
				// A no-replace install on the link-then-unlink fallback can stop after the
				// destination link exists while source_path still names the recorded source
				// inode. Finish that interrupted source move before retiring the record so the
				// duplicate source name is removed only when it still holds the recorded source
				// identity; a foreign or absent source name is left untouched.
				const bool source_path_differs =
				    StripTrailingSeparators(record->source_path) !=
				    StripTrailingSeparators(destination);
				if (record->source_identity_known && source_path_differs) {
					sys_file_identity_t source_entry_identity {};
					if (SysFileGetEntryIdentity(record->source_path, source_entry_identity)) {
						const bool source_holds_recorded_identity =
						    source_entry_identity.device == effective_source_identity.device &&
						    source_entry_identity.inode == effective_source_identity.inode;
						if (source_holds_recorded_identity) {
							if (g_mount_points->IsRecoveryPathWritable(source_directory) !=
							    RecoveryPathAuthorization::Allowed) {
								// Source replay must not remove an entry from a directory that
								// is no longer writable through an authorized mount; retain the
								// recovery record for a later authorized replay.
								report_unresolved();
								return;
							}
							// Detach the source name to a private temp name before checking or
							// deleting it: a check-then-pathname-remove pair would delete a
							// foreign entry that a concurrent writer renamed onto the source
							// name. The detach records a destination binding sidecar so recovery
							// can verify the destination link even when it lives in another
							// directory.
							std::filesystem::path detached_source;
							std::filesystem::path detached_binding;
							sys_file_identity_t   detached_binding_identity {};
							if (!DetachRenameSourceEntry(record->source_path, destination,
							                             detached_source, detached_binding,
							                             detached_binding_identity)) {
								report_unresolved();
								return;
							}
							sys_file_identity_t detached_identity {};
							if (!SysFileGetEntryIdentity(detached_source, detached_identity)) {
								// The detached entry cannot be classified; never delete it and
								// keep the destination binding with it at the private temp name
								// for a later replay.
								report_unresolved();
								return;
							}
							if (SameRenameIdentity(detached_identity,
							                       effective_source_identity, false)) {
								// The detached entry is the duplicate source link. Confirm the
								// destination directory first: POSIX directory sync does not
								// order across directories, so the destination entry must be
								// durable before the source name is removed.
								if (!SyncRenameDirectory(directory)) {
									report_unresolved();
									return;
								}
								PinnedRenameEntry pinned_source;
								if (!OpenPinnedRenameEntry(detached_source,
								                           effective_source_identity,
								                           pinned_source) ||
								    !RemovePinnedOwnedEntry(detached_source,
								                            effective_source_identity,
								                            pinned_source) ||
								    !SyncRenameDirectory(source_directory) ||
								    !RemoveRenameTempBinding(detached_binding,
								                             detached_binding_identity) ||
								    !SyncRenameDirectory(source_directory)) {
									report_unresolved();
									return;
								}
							} else {
								// A different entry replaced the source name and was detached.
								// Never delete it: restore it to the source name with an atomic
								// no-replace move. If the source name was recreated concurrently,
								// keep the replacement at the private temp name with its binding
								// and retain the record.
								if (!Common::File::RenameFileNoReplace(detached_source,
								                                       record->source_path) ||
								    !RemoveRenameTempBinding(detached_binding,
								                             detached_binding_identity) ||
								    !SyncRenameDirectory(source_directory)) {
									report_unresolved();
									return;
								}
							}
						}
						// A foreign source entry is left untouched and the record can retire.
					} else if (QueryPathEntry(record->source_path) != PathEntryState::Absent) {
						// The source identity query failed but the source name is present or
						// cannot be confirmed absent: retain the backup and metadata for a later
						// retry instead of discarding evidence for a possible duplicate link.
						report_unresolved();
						return;
					}
					// A confirmed absent source name lets the record retire.
				}
				remove_backup_and_meta();
			} else if (entry_matches_record(destination)) {
				// An interrupted no-replace install restore can leave the destination name
				// and the owned backup name both pointing at the recorded old destination
				// inode. Retire only the owned duplicate backup link; the destination and
				// source stay untouched.
				cancel_duplicate_old_destination(false);
			} else {
				report_unresolved();
			}
			return;
		}
		// Installing means the source move was never confirmed. Restore the old destination
		// backup even when the source is also absent, instead of leaving the old destination
		// hidden with no owner to restore it.
		if (RestoreOwnedBackup(effective_backup_path, destination,
		                       effective_backup_identity, isolate_backup) &&
		    SyncRenameDirectory(directory)) {
			std::error_code remove_error;
			std::filesystem::remove(meta_path, remove_error);
		}
		report_unresolved();
		return;
	}
	if (dest_exists) {
		if (destination_matches_source()) {
			remove_backup_and_meta();
		} else if (backup_matches_record() && entry_matches_record(destination)) {
			// A no-replace staging move that fell back to link-then-unlink can stop between
			// the two calls, leaving the destination name and the owned backup name both
			// pointing at the recorded old destination inode while the source never moved.
			cancel_duplicate_old_destination(false);
		} else {
			report_unresolved();
		}
		return;
	}
	if (!backup_matches_record()) {
		report_unresolved();
		return;
	}
	// The destination is absent, so restore the staged backup even if an authorized host-side
	// operation moved or removed the source before replay. Otherwise the previous destination
	// would remain hidden indefinitely.
	if (RestoreOwnedBackup(effective_backup_path, destination, effective_backup_identity,
	                       isolate_backup) &&
	    SyncRenameDirectory(directory)) {
		std::error_code remove_error;
		std::filesystem::remove(meta_path, remove_error);
	}
	report_unresolved();
}

struct ReconcileRenameBackupsResult {
	std::vector<UnresolvedRenameRecovery> unresolved;
	bool                                  scan_failed = false;
};

// Read the link count and type of a host entry without following a final symbolic link.
static bool RenameRecoveryEntryLinkCount(const std::filesystem::path& path, uint64_t& link_count,
                                         bool& is_directory) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	std::error_code error;
	const auto      status = std::filesystem::symlink_status(path, error);
	if (error) {
		return false;
	}
	is_directory = std::filesystem::is_directory(status);
	const auto count = std::filesystem::hard_link_count(path, error);
	if (error) {
		return false;
	}
	link_count = count;
	return true;
#else
	struct stat info {};
	if (lstat(path.c_str(), &info) != 0) {
		return false;
	}
	is_directory = S_ISDIR(info.st_mode);
	link_count   = static_cast<uint64_t>(info.st_nlink);
	return true;
#endif
}

// True when directory holds another entry (excluding path itself) that still shares the
// identity of the private temp name. A temp name does not record where its other hard link
// lives, so only a link found in the same directory guarantees that one directory sync after
// unlinking the temp covers both names. A failed scan is reported as no match so nothing is
// deleted.
static bool RenameRecoveryHasSameDirectoryLink(const std::filesystem::path& directory,
                                               const std::filesystem::path& path,
                                               const sys_file_identity_t&   expected_identity) {
	std::error_code                iterator_error;
	std::filesystem::directory_iterator iterator(directory, iterator_error);
	if (iterator_error) {
		return false;
	}
	const auto temp_name = path.filename();
	for (; iterator != std::filesystem::directory_iterator();
	     iterator.increment(iterator_error)) {
		if (iterator_error) {
			return false;
		}
		if (iterator->path().filename() == temp_name) {
			continue;
		}
		sys_file_identity_t entry_identity {};
		if (SysFileGetEntryIdentity(iterator->path(), entry_identity) &&
		    SameRenameIdentity(entry_identity, expected_identity, false)) {
			return true;
		}
	}
	return false;
}

// Retire any other private no-replace temp entries in directory that still name the verified
// duplicate identity (for example the unpublished capture name left by the two-name atomic
// detach when a crash happened after the source name moved). The bound destination and the
// caller-owned exclusion are never removed, the bound destination is re-verified before every
// removal, and only an entry whose identity matches and whose link count is at least two is
// removed; a foreign or unconfirmed entry is never touched.
static bool RetireRenameNoReplaceDuplicateTemps(
    const std::filesystem::path& directory, const std::filesystem::path& bound,
    const std::filesystem::path& excluded, const std::filesystem::path& caller_excluded,
    const sys_file_identity_t& identity, RecoveryPathAuthorization authorization) {
	if (authorization != RecoveryPathAuthorization::Allowed) {
		return false;
	}
	InvalidateRenameRecoveryDirectory(directory);
	std::error_code                iterator_error;
	std::filesystem::directory_iterator iterator(directory, iterator_error);
	if (iterator_error) {
		return false;
	}
	bool ok = true;
	for (; iterator != std::filesystem::directory_iterator();
	     iterator.increment(iterator_error)) {
		if (iterator_error) {
			return false;
		}
		const auto entry_path = iterator->path();
		if (SameHostPath(entry_path, bound) || SameHostPath(entry_path, excluded) ||
		    (!caller_excluded.empty() &&
		     SameHostPath(entry_path, caller_excluded))) {
			continue;
		}
		if (!IsRenameNoReplaceTempName(Common::PathToString(entry_path.filename()))) {
			continue;
		}
		uint64_t            link_count   = 0;
		bool                is_directory = false;
		sys_file_identity_t entry_identity {};
		if (!RenameRecoveryEntryLinkCount(entry_path, link_count, is_directory)) {
			// The entry state cannot be queried; keep the bound temp so a later scan can
			// classify this duplicate instead of retiring the bound link while it remains.
			ok = false;
			continue;
		}
		if (is_directory || link_count < 2) {
			// Confirmed directory or single link: not a retirable duplicate.
			continue;
		}
		if (!SysFileGetEntryIdentity(entry_path, entry_identity)) {
			// The entry identity cannot be queried; keep the bound temp for a later scan.
			ok = false;
			continue;
		}
		if (!SameRenameIdentity(entry_identity, identity, false)) {
			// Confirmed foreign entry: never remove it.
			continue;
		}
		sys_file_identity_t bound_identity {};
		if (!SysFileGetEntryIdentity(bound, bound_identity) ||
		    !SameRenameIdentity(bound_identity, identity, false)) {
			ok = false;
			break;
		}
		PinnedRenameEntry pinned;
		if (!OpenPinnedRenameEntry(entry_path, identity, pinned)) {
			ok = false;
			continue;
		}
		uint64_t verified_link_count   = 0;
		bool     verified_is_directory = false;
		if (!RenameRecoveryEntryLinkCount(entry_path, verified_link_count,
		                                  verified_is_directory) ||
		    verified_is_directory || verified_link_count < 2 ||
		    !RemovePinnedOwnedEntry(entry_path, identity, pinned) ||
		    !SyncRenameDirectory(directory)) {
			ok = false;
			continue;
		}
	}
	if (iterator_error) {
		return false;
	}
	return ok;
}

static bool RetireRenameNoReplaceTempWithStaleBinding(
    const std::filesystem::path& path, const std::filesystem::path& binding_path,
    const sys_file_identity_t& binding_identity);

// Reconcile a private temp entry left by the link-then-rename no-replace fallback. A crash can
// leave the entry the fallback detached from the source name. When the entry still has another
// hard link (typically the destination names the same contents) the hidden duplicate can be
// retired after identity verification. A sole-link entry may be the only remaining name for a
// concurrent replacement or a pending artifact, so it is preserved and reported unresolved to
// block mutations of the directory instead of silently losing it. Denied directories never
// delete anything.
static void ReconcileRenameNoReplaceTempEntry(
    const std::filesystem::path& path, RecoveryPathAuthorization authorization,
    std::vector<UnresolvedRenameRecovery>& unresolved,
    const std::filesystem::path& excluded = {}) {
	if (QueryPathEntry(path) == PathEntryState::Absent) {
		return;
	}
	InvalidateRenameRecoveryDirectory(path.parent_path());
	const auto binding_path  = Common::RenameNoReplaceTempBindingPath(path);
	const auto binding_state = QueryPathEntry(binding_path);
	if (binding_state == PathEntryState::Unknown) {
		unresolved.push_back({path, {}, {}});
		return;
	}
	if (binding_state == PathEntryState::Present) {
		// The fallback recorded the destination the temp was detached from in a sidecar
		// binding, so the other hard link can live in another directory. Verify that
		// destination strictly owns the temp's identity, make the destination durable first,
		// then retire only the verified duplicate temp and its binding. Any unknown or
		// mismatched state preserves both entries and blocks mutations.
		if (authorization != RecoveryPathAuthorization::Allowed) {
			unresolved.push_back({path, {}, {}});
			return;
		}
		std::string         binding_contents;
		sys_file_identity_t binding_identity {};
		if (!ReadRenameTempBinding(binding_path, binding_contents, binding_identity) ||
		    !Common::IsValidRenameNoReplaceTempBindingDestination(binding_contents)) {
			unresolved.push_back({path, {}, {}});
			return;
		}
		const auto bound        = Common::PathFromUtf8(binding_contents);
		const auto bound_parent = bound.parent_path();
		InvalidateRenameRecoveryDirectory(bound_parent);
		const auto temp_name    = Common::PathToString(path.filename());
		if (bound_parent.empty() ||
		    (SameHostPath(bound_parent, path.parent_path()) &&
		     Common::PathToString(bound.filename()) == temp_name) ||
		    g_mount_points->IsRecoveryPathWritable(bound_parent) !=
		        RecoveryPathAuthorization::Allowed) {
			// A binding to the temp itself, or to a destination directory that is no longer
			// writable through an authorized mount, is never acted on.
			unresolved.push_back({path, {}, {}});
			return;
		}
		uint64_t            link_count   = 0;
		bool                is_directory = false;
		sys_file_identity_t identity {};
		sys_file_identity_t bound_identity {};
		if (!RenameRecoveryEntryLinkCount(path, link_count, is_directory) || is_directory ||
		    link_count < 2 || !SysFileGetEntryIdentity(path, identity) ||
		    !SysFileGetEntryIdentity(bound, bound_identity) ||
		    !SameRenameIdentity(bound_identity, identity, false)) {
			// The bound destination is missing, cannot be read, or no longer identifies the
			// temp entry. A restored replacement can still be reachable at a same-directory
			// source name with this stale binding; retire the duplicate only under that proof.
			if (RetireRenameNoReplaceTempWithStaleBinding(path, binding_path,
			                                              binding_identity)) {
				return;
			}
			// Otherwise preserve the temp and binding instead of retiring them.
			unresolved.push_back({path, {}, {}});
			return;
		}
		PinnedRenameEntry pinned;
		if (!OpenPinnedRenameEntry(path, identity, pinned)) {
			unresolved.push_back({path, {}, {}});
			return;
		}
		uint64_t verified_link_count = 0;
		bool     verified_directory  = false;
		if (!RenameRecoveryEntryLinkCount(path, verified_link_count, verified_directory) ||
		    verified_directory || verified_link_count < 2 ||
		    !SysFileGetEntryIdentity(bound, bound_identity) ||
		    !SameRenameIdentity(bound_identity, identity, false)) {
			// Re-check the link count and bound destination identity under the pinned
			// identity so a concurrent change cannot make this the last remaining link.
			unresolved.push_back({path, {}, {}});
			return;
		}
		if (!SyncRenameDirectory(bound_parent)) {
			unresolved.push_back({path, {}, {}});
			return;
		}
		// Retire other same-directory duplicates while the bound temp and its binding still
		// exist: a duplicate capture can then be confirmed through the bound temp link, and a
		// failed cleanup keeps both entries associated for a later scan.
		if (!RetireRenameNoReplaceDuplicateTemps(path.parent_path(), bound, path, excluded,
		                                         identity, authorization)) {
			// Another same-directory duplicate could not be confirmed or retired; keep the
			// bound temp and its binding for a later scan and block mutations.
			unresolved.push_back({path, {}, {}});
			return;
		}
		if (!RemovePinnedOwnedEntry(path, identity, pinned) ||
		    !SyncRenameDirectory(path.parent_path()) ||
		    !RemoveRenameTempBinding(binding_path, binding_identity) ||
		    !SyncRenameDirectory(path.parent_path())) {
			unresolved.push_back({path, {}, {}});
		}
		return;
	}
	uint64_t link_count   = 0;
	bool     is_directory = false;
	if (!RenameRecoveryEntryLinkCount(path, link_count, is_directory)) {
		unresolved.push_back({path, {}, {}});
		return;
	}
	if (is_directory || link_count < 2 ||
	    authorization != RecoveryPathAuthorization::Allowed) {
		// A directory replacement, a sole remaining name, or a directory this path may not
		// modify is never removed; block mutations until an authorized replay reconciles it.
		unresolved.push_back({path, {}, {}});
		return;
	}
	sys_file_identity_t identity {};
	if (!SysFileGetEntryIdentity(path, identity)) {
		unresolved.push_back({path, {}, {}});
		return;
	}
	PinnedRenameEntry pinned;
	if (!OpenPinnedRenameEntry(path, identity, pinned)) {
		unresolved.push_back({path, {}, {}});
		return;
	}
	uint64_t verified_link_count = 0;
	bool     verified_directory  = false;
	if (!RenameRecoveryEntryLinkCount(path, verified_link_count, verified_directory) ||
	    verified_directory || verified_link_count < 2) {
		// Re-check the link count under the pinned identity so a concurrent unlink of the
		// other name cannot make this the last remaining link before removal.
		unresolved.push_back({path, {}, {}});
		return;
	}
	if (!RenameRecoveryHasSameDirectoryLink(path.parent_path(), path, identity)) {
		// The other hard link is outside this directory (or cannot be confirmed in it), so a
		// single directory sync here would not make the other name durable. Preserve the temp
		// entry and block mutations instead of deleting it.
		unresolved.push_back({path, {}, {}});
		return;
	}
	if (!RemovePinnedOwnedEntry(path, identity, pinned) || !SyncRenameDirectory(path.parent_path())) {
		unresolved.push_back({path, {}, {}});
	}
}

// Retire a no-replace fallback temp whose valid binding is stale (the bound destination no
// longer names the temp or is missing) when the temp's other hard link is the restored source
// name in the same directory. A crash between restoring the replacement at the source name and
// rewriting the binding leaves exactly this shape. Any failure or unconfirmed same-directory
// link preserves the temp and binding. Caller holds the mutation lock and has already
// verified the binding is readable and valid.
static bool RetireRenameNoReplaceTempWithStaleBinding(
    const std::filesystem::path& path, const std::filesystem::path& binding_path,
    const sys_file_identity_t& binding_identity) {
	uint64_t            link_count   = 0;
	bool                is_directory = false;
	sys_file_identity_t identity {};
	if (!RenameRecoveryEntryLinkCount(path, link_count, is_directory) || is_directory ||
	    link_count < 2 || !SysFileGetEntryIdentity(path, identity)) {
		return false;
	}
	PinnedRenameEntry pinned;
	if (!OpenPinnedRenameEntry(path, identity, pinned)) {
		return false;
	}
	uint64_t verified_link_count = 0;
	bool     verified_directory  = false;
	if (!RenameRecoveryEntryLinkCount(path, verified_link_count, verified_directory) ||
	    verified_directory || verified_link_count < 2 ||
	    !RenameRecoveryHasSameDirectoryLink(path.parent_path(), path, identity)) {
		return false;
	}
	PinnedRenameEntry binding_pinned;
	if (!OpenPinnedRenameEntry(binding_path, binding_identity, binding_pinned) ||
	    !SyncRenameDirectory(path.parent_path()) ||
	    !RemovePinnedOwnedEntry(path, identity, pinned) ||
	    !SyncRenameDirectory(path.parent_path()) ||
	    !RemovePinnedOwnedEntry(binding_path, binding_identity, binding_pinned) ||
	    !SyncRenameDirectory(path.parent_path())) {
		return false;
	}
	return true;
}

// Reconcile a destination binding sidecar whose private temp name is already gone (a crash
// between removing the temp and removing its binding, or a failed binding removal). The temp
// cannot be used to verify the binding's identity any more, so the conservative rule is:
// remove the binding only when it is a regular, bounded, stable non-symlink file whose contents
// are a valid normalized absolute destination, that destination's parent is on an authorized
// writable mount, and the destination state can be queried (present or absent). A valid binding
// whose destination is unusable or outside an authorized mount, or whose state is unknown, is
// preserved without blocking unrelated mutations (the temp is gone, so no content is at risk).
// A file with invalid or foreign contents is not authenticated as ours and is left untouched
// (like any other unauthenticated hidden temp name), and Denied directories are never modified.
static void ReconcileRenameNoReplaceTempBindingEntry(
    const std::filesystem::path& path, RecoveryPathAuthorization authorization,
    std::vector<UnresolvedRenameRecovery>& unresolved) {
	if (authorization != RecoveryPathAuthorization::Allowed) {
		return;
	}
	InvalidateRenameRecoveryDirectory(path.parent_path());
	std::string         binding_contents;
	sys_file_identity_t binding_identity {};
	if (!ReadRenameTempBinding(path, binding_contents, binding_identity) ||
	    !Common::IsValidRenameNoReplaceTempBindingDestination(binding_contents)) {
		return;
	}
	const auto bound        = Common::PathFromUtf8(binding_contents);
	const auto bound_parent = bound.parent_path();
	InvalidateRenameRecoveryDirectory(bound_parent);
	const auto temp_path    = Common::PathFromUtf8(Common::PathToString(path).substr(
	    0, Common::PathToString(path).size() -
	           Common::kRenameNoReplaceTempBindingSuffix.size()));
	if (bound_parent.empty() || SameHostPath(bound, path) || SameHostPath(bound, temp_path) ||
	    g_mount_points->IsRecoveryPathWritable(bound_parent) !=
	        RecoveryPathAuthorization::Allowed ||
	    QueryPathEntry(bound) == PathEntryState::Unknown) {
		return;
	}
	// Make any earlier unsynced temp unlink durable before its binding is removed, so a crash
	// cannot leave neither the temp nor the binding. A failed sync keeps the binding.
	if (!SyncRenameDirectory(path.parent_path())) {
		unresolved.push_back({path, {}, {}});
		return;
	}
	PinnedRenameEntry pinned;
	if (!OpenPinnedRenameEntry(path, binding_identity, pinned) ||
	    !RemovePinnedOwnedEntry(path, binding_identity, pinned) ||
	    !SyncRenameDirectory(path.parent_path())) {
		unresolved.push_back({path, {}, {}});
	}
}

// Retire only retained no-replace fallback artifacts (private temp names and orphan bindings
// whose temp is confirmed absent) in directory. Unlike a full recovery scan this never
// replays recovery metadata or pointer records, so a caller that still owns its rename
// transaction record can finish durable cleanup of a retained fallback temp without replaying
// its own record. A non-empty excluded_temp names a caller-owned temp (and its binding) that
// must not be reconciled. Failures are left for the next scan and never become a mutation
// blocker; an unauthorized directory or a failed enumeration is skipped quietly.
static void ReconcileRenameNoReplaceFallbackArtifacts(const std::filesystem::path& directory,
                                                      const std::filesystem::path& excluded_temp) {
	if (g_mount_points == nullptr || directory.empty()) {
		return;
	}
	InvalidateRenameRecoveryDirectory(directory);
	const auto authorization = g_mount_points->IsRecoveryPathWritable(directory);
	if (authorization != RecoveryPathAuthorization::Allowed) {
		return;
	}
	std::error_code                iterator_error;
	std::filesystem::directory_iterator iterator(directory, iterator_error);
	if (iterator_error) {
		return;
	}
	std::vector<UnresolvedRenameRecovery> ignored;
	for (; iterator != std::filesystem::directory_iterator();
	     iterator.increment(iterator_error)) {
		if (iterator_error) {
			break;
		}
		const auto name = Common::PathToString(iterator->path().filename());
		if (IsRenameNoReplaceTempName(name)) {
			if (!excluded_temp.empty() &&
			    SameHostPath(iterator->path(), excluded_temp)) {
				continue;
			}
			ReconcileRenameNoReplaceTempEntry(iterator->path(), authorization, ignored,
			                                  excluded_temp);
			continue;
		}
		if (Common::IsRenameNoReplaceTempBindingName(name)) {
			const auto temp_name =
			    name.substr(0, name.size() - Common::kRenameNoReplaceTempBindingSuffix.size());
			if (QueryPathEntry(directory / temp_name) == PathEntryState::Absent) {
				ReconcileRenameNoReplaceTempBindingEntry(iterator->path(), authorization,
				                                         ignored);
			}
		}
	}
	if (iterator_error) {
		return;
	}
}

// Reconcile every recovery metadata file in directory (caller holds g_file_mutation_mutex or
// is otherwise serialized) and return the records that could not reach a terminal state. A
// failed directory scan must not look like an empty directory: scan_failed reports that the
// directory could not be enumerated completely.
static ReconcileRenameBackupsResult ReconcileRenameBackupsCollect(
    const std::filesystem::path& directory) {
	ReconcileRenameBackupsResult result;
	if (g_mount_points == nullptr) {
		result.scan_failed = true;
		InvalidateRenameRecoveryDirectory(directory);
		return result;
	}
	const auto authorization = g_mount_points->IsRecoveryPathWritable(directory);
	if (authorization == RecoveryPathAuthorization::Unknown) {
		result.scan_failed = true;
		InvalidateRenameRecoveryDirectory(directory);
		return result;
	}
	const auto directory_state = QueryPathEntry(directory);
	if (directory_state == PathEntryState::Unknown) {
		result.scan_failed = true;
		InvalidateRenameRecoveryDirectory(directory);
		return result;
	}
	if (directory_state == PathEntryState::Absent) {
		// A missing directory cannot contain recovery records; callers such as rename
		// create missing destination parents after this scan. Existing unreadable
		// directories still fail the scan below.
		return result;
	}
	std::error_code                iterator_error;
	std::filesystem::directory_iterator iterator(directory, iterator_error);
	if (iterator_error) {
		result.scan_failed = true;
		InvalidateRenameRecoveryDirectory(directory);
		return result;
	}
	for (; iterator != std::filesystem::directory_iterator();
	     iterator.increment(iterator_error)) {
		if (iterator_error) {
			result.scan_failed = true;
			break;
		}
		const auto name = Common::PathToString(iterator->path().filename());
		if (IsRenameNoReplaceTempName(name)) {
			// Private fallback temp names are only created by the no-replace fallback, which
			// never creates a replace-capable placeholder at this name. Reconcile the crash
			// artifact: retire only a verified duplicate link, preserve a sole remaining link.
			ReconcileRenameNoReplaceTempEntry(iterator->path(), authorization,
			                                  result.unresolved);
			continue;
		}
		if (Common::IsRenameNoReplaceTempBindingName(name)) {
			// A binding sidecar is handled by the temp branch while its temp still exists;
			// only a binding whose temp is confirmed absent is reconciled on its own here.
			// A present temp already processes its binding; an unknown temp state leaves the
			// binding untouched for the temp branch to block on.
			const auto temp_name =
			    name.substr(0, name.size() - Common::kRenameNoReplaceTempBindingSuffix.size());
			if (QueryPathEntry(directory / temp_name) == PathEntryState::Absent) {
				ReconcileRenameNoReplaceTempBindingEntry(iterator->path(), authorization,
				                                         result.unresolved);
			}
			continue;
		}
		if (IsRenameTempName(name)) {
			// Temporary-looking names are hidden from guests, but their contents are not
			// authenticated, so never delete pre-existing backing entries by name alone.
			continue;
		}
		if (!IsRenameRecoveryName(name) || !IsRenameMetaName(name)) {
			continue;
		}
		if (authorization == RecoveryPathAuthorization::Denied) {
			InspectRenameRecoveryFileReadOnly(iterator->path(), 0, result.unresolved);
		} else {
			ReconcileRenameRecoveryFileInternal(iterator->path(), 0, result.unresolved);
		}
	}
	if (iterator_error) {
		result.scan_failed = true;
	}
	if (result.scan_failed || !result.unresolved.empty()) {
		InvalidateRenameRecoveryDirectory(directory);
	}
	return result;
}

static void ReconcileRenameBackups(const std::filesystem::path& directory) {
	(void)ReconcileRenameBackupsCollect(directory);
}

static bool SameHostPath(const std::filesystem::path& a, const std::filesystem::path& b) {
	const auto left  = Common::PathToString(StripTrailingSeparators(a));
	const auto right = Common::PathToString(StripTrailingSeparators(b));
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	return Common::EqualNoCase(left, right);
#else
	return left == right;
#endif
}

// Convert a host path to an absolute path with the existing prefix canonicalized (resolving
// symlinks in parent components) while missing tail components stay lexical, so relative
// mount roots (including ".") and paths share one namespace for containment checks. Only
// directories (a mount root and a mutation parent) are passed here, so a pending destination
// entry is never followed.
static std::filesystem::path AbsoluteCanonicalHostPath(const std::filesystem::path& path) {
	if (path.empty()) {
		return {};
	}
	std::error_code error;
	auto            result = path.is_absolute() ? path : std::filesystem::absolute(path, error);
	if (error || result.empty()) {
		return {};
	}
	result = std::filesystem::weakly_canonical(result, error);
	if (error || result.empty()) {
		return {};
	}
	return result;
}

// Reconcile every existing ancestor directory of path inside mount_root (from mount_root down
// to the parent) and collect the records that remain unresolved. Callers hold
// g_file_mutation_mutex; this helper never locks. Missing or non-directory ancestors are
// skipped like ReconcileRenameBackupAncestorsLocked, and canonical containment keeps the scan
// inside the governing mount. An ancestor whose state cannot be determined marks the scan
// failed so callers refuse the mutation instead of treating it as empty.
static ReconcileRenameBackupsResult ReconcileRenameBackupAncestorsCollectLocked(
    const std::filesystem::path& path, const std::filesystem::path& mount_root) {
	ReconcileRenameBackupsResult result;
	if (path.empty() || mount_root.empty() || g_mount_points == nullptr) {
		return result;
	}
	const auto root   = StripTrailingSeparators(AbsoluteCanonicalHostPath(mount_root));
	const auto parent = StripTrailingSeparators(AbsoluteCanonicalHostPath(path.parent_path()));
	if (root.empty() || parent.empty()) {
		result.scan_failed = true;
		return result;
	}
	if (!IsHostPathLexicallyWithin(parent, root)) {
		return result;
	}
	std::vector<std::filesystem::path> directories;
	for (auto current = parent;;) {
		directories.push_back(current);
		if (SameHostPath(current, root) || !current.has_parent_path()) {
			break;
		}
		const auto next = current.parent_path();
		if (next == current) {
			break;
		}
		current = next;
	}
	std::reverse(directories.begin(), directories.end());
	for (const auto& directory: directories) {
		const auto state = QueryPathEntry(directory);
		if (state == PathEntryState::Absent) {
			continue;
		}
		if (state == PathEntryState::Unknown) {
			result.scan_failed = true;
			continue;
		}
		std::error_code error;
		if (!std::filesystem::is_directory(directory, error)) {
			if (error && error != std::errc::not_a_directory) {
				result.scan_failed = true;
			}
			continue;
		}
		auto scan = ReconcileRenameBackupsCollect(directory);
		result.scan_failed = result.scan_failed || scan.scan_failed;
		result.unresolved.insert(result.unresolved.end(), scan.unresolved.begin(),
		                         scan.unresolved.end());
	}
	return result;
}

// Reconcile pending ancestor directories of a host path inside its writable mount (mount root
// down to the parent) so a staged directory symlink that temporarily hid a descendant is
// restored before the descendant is resolved again. Never scans outside mount_root. Directories
// already reconciled in this pass (recorded in visited) are skipped so shared ancestors are
// enumerated only once.
static void ReconcileRenameBackupAncestorsLocked(
    const std::filesystem::path& path, const std::filesystem::path& mount_root,
    std::vector<std::filesystem::path>* visited) {
	if (path.empty() || mount_root.empty() || g_mount_points == nullptr) {
		return;
	}
	const auto root   = StripTrailingSeparators(AbsoluteCanonicalHostPath(mount_root));
	const auto parent = StripTrailingSeparators(AbsoluteCanonicalHostPath(path.parent_path()));
	if (root.empty() || parent.empty() || !IsHostPathLexicallyWithin(parent, root)) {
		return;
	}
	std::vector<std::filesystem::path> directories;
	for (auto current = parent;;) {
		directories.push_back(current);
		if (SameHostPath(current, root) || !current.has_parent_path()) {
			break;
		}
		const auto next = current.parent_path();
		if (next == current) {
			break;
		}
		current = next;
	}
	std::reverse(directories.begin(), directories.end());
	for (const auto& directory: directories) {
		if (visited != nullptr &&
		    std::ranges::any_of(*visited, [&directory](const auto& seen) {
			    return SameHostPath(seen, directory);
		    })) {
			continue;
		}
		std::error_code error;
		if (!std::filesystem::is_directory(directory, error) || error) {
			continue;
		}
		if (visited != nullptr) {
			visited->push_back(directory);
		}
		PruneRenameRecoveryCacheGeneration();
		const auto cache_key = RenameRecoveryDirectoryCacheKey(directory);
		if (!cache_key.empty() && g_clean_recovery_directories.contains(cache_key)) {
			continue;
		}
		auto scan = ReconcileRenameBackupsCollect(directory);
		if (!cache_key.empty()) {
			if (!scan.scan_failed && scan.unresolved.empty()) {
				g_clean_recovery_directories.insert_or_assign(cache_key,
				                                              g_recovery_cache_generation);
			} else {
				g_clean_recovery_directories.erase(cache_key);
			}
		}
	}
}

static void ReconcileRenameBackupsForPath(const std::filesystem::path& path) {
	if (path.empty() || g_mount_points == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> mutation_lock(g_file_mutation_mutex);
	const auto mount_root = g_mount_points->FindWritableMountRoot(path);
	if (mount_root.empty()) {
		return;
	}
	ReconcileRenameBackupAncestorsLocked(path, mount_root, nullptr);
}

// True when an unresolved recovery record still affects target (its destination entry, its
// source path, or a source inside a directory being moved). Mutations of such a target are
// refused so the record's evidence is not lost. The destination is resolved against the
// directory owning the record's metadata, not the directory being scanned: a source-directory
// pointer can append a record whose destination lives in another directory.
static bool UnresolvedRecoveryAffectsTarget(
    const std::vector<UnresolvedRenameRecovery>& unresolved,
    const std::filesystem::path&                 directory, const std::filesystem::path& target) {
	if (target.empty() || unresolved.empty()) {
		return false;
	}
	const auto normalized_target = Common::ResolveRenameBindingDestination(target);
	if (normalized_target.empty()) {
		return true;
	}
	for (const auto& record: unresolved) {
		if (record.destination_name.empty() && record.source_path.empty()) {
			// The record's target could not be read; treat the whole directory as affected.
			return true;
		}
		if (!record.destination_name.empty()) {
			const auto record_directory =
			    record.meta_path.empty() ? directory : record.meta_path.parent_path();
			const auto destination = Common::ResolveRenameBindingDestination(
			    record_directory / record.destination_name);
			if (destination.empty()) {
				return true;
			}
			// A mutation beneath the unresolved destination could create or replace entries
			// inside it before the record restores the staged entry, so descendants count too.
			if (SameHostPath(destination, normalized_target) ||
			    IsHostPathLexicallyWithin(normalized_target, destination)) {
				return true;
			}
		}
		if (!record.source_path.empty()) {
			const auto source =
			    Common::ResolveRenameBindingDestination(record.source_path);
			if (source.empty()) {
				return true;
			}
			if (SameHostPath(source, normalized_target) ||
			    IsHostPathLexicallyWithin(source, normalized_target) ||
			    IsHostPathLexicallyWithin(normalized_target, source)) {
				// A mutation beneath the unresolved source could create a directory at the
				// source path before the record restores its rollback, so descendants count too.
				return true;
			}
		}
	}
	return false;
}

static void ReconcileRenameBackupsForDirectory(const std::filesystem::path& directory) {
	if (directory.empty() || g_mount_points == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> mutation_lock(g_file_mutation_mutex);
	PruneRenameRecoveryCacheGeneration();
	const auto cache_key = RenameRecoveryDirectoryCacheKey(directory);
	if (!cache_key.empty() && g_clean_recovery_directories.contains(cache_key)) {
		return;
	}
	auto scan = ReconcileRenameBackupsCollect(directory);
	if (!cache_key.empty()) {
		if (!scan.scan_failed && scan.unresolved.empty()) {
			g_clean_recovery_directories.insert_or_assign(cache_key,
			                                              g_recovery_cache_generation);
		} else {
			g_clean_recovery_directories.erase(cache_key);
		}
	}
}

// Reconcile pending recovery records in the existing ancestor directories of a guest path
// inside the selected writable non-archive mount, then reconcile the parent of the resolved
// host path. Used after a strict resolution failed or an ancestor directory symlink was
// staged away, so a descendant lookup can recover the staged ancestor before resolving again.
// Never scans outside the selected mount.
static void ReconcileRenameBackupsForGuestPath(std::string_view mounted_name,
                                               const std::filesystem::path& resolved_host) {
	if (g_mount_points == nullptr) {
		return;
	}
	std::lock_guard<std::mutex> mutation_lock(g_file_mutation_mutex);
	std::filesystem::path       mount_root;
	std::filesystem::path       existing_dir;
	if (!g_mount_points->FindWritableMountForGuestPath(mounted_name, mount_root, existing_dir)) {
		// Read-only or archive mounts never reconcile (their recovery stays for an authorized
		// writable mount), and nothing outside the selected mount is ever scanned.
		return;
	}
	// On a failed resolution the guest path can name a directory itself whose staged directory
	// symlink record lives there (for example ".../alias/."), which the ancestor walk never
	// reaches because it starts at path.parent_path(). Scan the resolved directory only in that
	// fallback: a successful lookup must not enumerate the resolved directory itself, or every
	// stat/open would update its access time. Both scans stay within the selected mount root
	// and shared ancestors are enumerated once per pass through the visited set.
	std::vector<std::filesystem::path> reconciled;
	if (resolved_host.empty() && IsHostPathLexicallyWithin(existing_dir, mount_root)) {
		std::error_code existing_error;
		if (std::filesystem::is_directory(existing_dir, existing_error) && !existing_error) {
			reconciled.push_back(existing_dir);
			ReconcileRenameBackups(existing_dir);
		}
	}
	ReconcileRenameBackupAncestorsLocked(existing_dir, mount_root, &reconciled);
	if (!resolved_host.empty() && IsHostPathLexicallyWithin(resolved_host, mount_root)) {
		ReconcileRenameBackupAncestorsLocked(resolved_host, mount_root, &reconciled);
	}
}

static std::filesystem::path StripTrailingSeparators(std::filesystem::path path) {
	while (path.filename().empty() && path.has_parent_path() && path != path.root_path()) {
		path = path.parent_path();
	}
	return path;
}

// Compare path components lexically so archive member suffixes are not canonicalized.
static bool IsHostPathLexicallyWithin(const std::filesystem::path& path,
                                      const std::filesystem::path& root) {
	const auto normalized_root = StripTrailingSeparators(root);
	const auto normalized_path = StripTrailingSeparators(path);
	if (normalized_root.empty() || normalized_path.empty()) {
		return false;
	}
	auto root_it = normalized_root.begin();
	auto path_it = normalized_path.begin();
	for (; root_it != normalized_root.end(); ++root_it, ++path_it) {
		if (path_it == normalized_path.end()) {
			return false;
		}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		if (!Common::EqualNoCase(Common::PathToString(*root_it),
		                         Common::PathToString(*path_it))) {
			return false;
		}
#else
		if (*root_it != *path_it) {
			return false;
		}
#endif
	}
	return true;
}

// Compare two already-canonicalized (trailing-separator-stripped) host paths.
static bool IsCanonicalHostPathWithinMount(const std::filesystem::path& canonical_target,
                                           const std::filesystem::path& canonical_mount) {
	if (canonical_mount.empty() || canonical_target.empty()) {
		return false;
	}
	auto mount_it  = canonical_mount.begin();
	auto target_it = canonical_target.begin();
	for (; mount_it != canonical_mount.end(); ++mount_it, ++target_it) {
		if (target_it == canonical_target.end()) {
			return false;
		}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		if (!Common::EqualNoCase(Common::PathToString(*mount_it),
		                         Common::PathToString(*target_it))) {
			return false;
		}
#else
		if (*mount_it != *target_it) {
			return false;
		}
#endif
	}
	return true;
}

// Reject host symlinks whose targets escape the mounted directory.
static bool IsHostPathWithinMount(const std::filesystem::path& path,
                                  const std::filesystem::path& mount) {
	const auto canonical_mount  = StripTrailingSeparators(ResolveCanonicalHostPath(mount));
	const auto canonical_target = StripTrailingSeparators(ResolveCanonicalHostPath(path));
	return IsCanonicalHostPathWithinMount(canonical_target, canonical_mount);
}

#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
static std::filesystem::path GetDescriptorHostPath(int fd) {
#if defined(__APPLE__)
	char buffer[4096] {};
	if (::fcntl(fd, F_GETPATH, buffer) < 0) {
		return {};
	}
	return std::filesystem::path(buffer);
#else
	char link_path[64] {};
	std::snprintf(link_path, sizeof(link_path), "/proc/self/fd/%d", fd);
	std::vector<char> buffer(4096);
	const auto        length = ::readlink(link_path, buffer.data(), buffer.size() - 1);
	if (length <= 0) {
		if (length == 0) {
			errno = ENOENT;
		}
		return {};
	}
	return std::filesystem::path(std::string(buffer.data(), static_cast<size_t>(length)));
#endif
}
#endif

static std::filesystem::path ResolveHostComponentPath(const std::filesystem::path& path) {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	return path;
#else
	return ResolvePathIgnoringCase(path);
#endif
}

std::shared_ptr<Common::ArchiveReader> MountPoints::GetArchiveReader(
    const std::filesystem::path& host_path) {
	Common::LockGuard lock(m_mutex);
	const MountPair* best = nullptr;
	for (const auto& mount: m_mount_pairs) {
		if (mount.archive == nullptr || !Common::IsArchivePath(mount.dir)) {
			continue;
		}
		if (!IsHostPathLexicallyWithin(host_path, mount.dir)) {
			continue;
		}
		if (best == nullptr ||
		    StripTrailingSeparators(mount.dir).native().size() >
		        StripTrailingSeparators(best->dir).native().size()) {
			best = &mount;
		}
	}
	return best != nullptr ? best->archive : nullptr;
}

std::filesystem::path MountPoints::ResolvePath(std::string_view mounted_name, bool* read_only,
                                                   bool allow_missing_directory,
                                                   std::filesystem::path* mount_root,
                                                   bool follow_final_symlink, uint64_t* mount_id,
                                                   std::shared_ptr<Common::ArchiveReader>* archive_reader) {
	Common::LockGuard lock(m_mutex);
	return ResolvePathInternal(mounted_name, read_only, allow_missing_directory, mount_root,
	                           follow_final_symlink, mount_id, archive_reader, nullptr);
}

std::filesystem::path MountPoints::ResolvePathInternal(
    std::string_view mounted_name, bool* read_only, bool allow_missing_directory,
    std::filesystem::path* mount_root, bool follow_final_symlink, uint64_t* mount_id,
    std::shared_ptr<Common::ArchiveReader>* archive_reader, ResolvePathTrace* trace) {
	if (trace != nullptr) {
		*trace = ResolvePathTrace {};
	}
	const auto abort_walk = [trace]() -> std::filesystem::path {
		if (trace != nullptr) {
			trace->valid = false;
		}
		return {};
	};
	if (mount_id != nullptr) {
		*mount_id = 0;
	}
	if (archive_reader != nullptr) {
		archive_reader->reset();
	}

	const std::string             raw = Common::FixFilenameSlash(mounted_name);
	if (raw.empty() || raw[0] != '/') {
		return abort_walk();
	}
	std::vector<std::string_view> raw_components;
	for (size_t pos = 0; pos < raw.size();) {
		while (pos < raw.size() && raw[pos] == '/') {
			++pos;
		}
		const size_t start = pos;
		while (pos < raw.size() && raw[pos] != '/') {
			++pos;
		}
		if (start == pos) {
			break;
		}
		raw_components.emplace_back(raw.data() + start, pos - start);
	}

	const auto mount_components = [](const std::string& point) {
		std::vector<std::string_view> result;
		for (size_t pos = 0; pos < point.size();) {
			while (pos < point.size() && point[pos] == '/') {
				++pos;
			}
			const size_t start = pos;
			while (pos < point.size() && point[pos] != '/') {
				++pos;
			}
			if (start == pos) {
				break;
			}
			result.emplace_back(point.data() + start, pos - start);
		}
		return result;
	};
	const auto components_match = [](const std::vector<std::string_view>& point_parts,
	                                 const std::vector<std::string>& parts) {
		if (point_parts.size() != parts.size()) {
			return false;
		}
		for (size_t i = 0; i < parts.size(); ++i) {
			if (point_parts[i] != parts[i]) {
				return false;
			}
		}
		return true;
	};
	const auto components_prefix = [](const std::vector<std::string_view>& point_parts,
	                                  const std::vector<std::string>& parts) {
		if (point_parts.size() < parts.size()) {
			return false;
		}
		for (size_t i = 0; i < parts.size(); ++i) {
			if (point_parts[i] != parts[i]) {
				return false;
			}
		}
		return true;
	};
	const auto find_mount = [this, &mount_components, &components_match](
	                            const std::vector<std::string>& guest_parts) -> const MountPair* {
		for (const auto& mount: m_mount_pairs) {
			if (components_match(mount_components(mount.point), guest_parts)) {
				return &mount;
			}
		}
		return nullptr;
	};
	const auto guest_path_is_prefix_of_mount = [this, &mount_components, &components_prefix](
	                                               const std::vector<std::string>& guest_parts) {
		return std::ranges::any_of(m_mount_pairs, [&](const MountPair& mount) {
			return components_prefix(mount_components(mount.point), guest_parts);
		});
	};

	struct SavedContext {
		const MountPair*         mount = nullptr;
		std::vector<std::string> virtual_prefix;
		std::filesystem::path    host;
		bool                     via_symlink        = false;
		bool                     in_virtual_archive = false;
		std::vector<std::string> guest_components;
	};
	std::vector<SavedContext> enclosing_stack;
	const MountPair*          root_mount = nullptr;
	for (const auto& mount: m_mount_pairs) {
		if (mount.point == "/") {
			root_mount = &mount;
			break;
		}
	}
	const MountPair*         current_mount = root_mount;
	std::filesystem::path    current_host =
	    root_mount != nullptr ? root_mount->dir : std::filesystem::path {};
	std::vector<std::string> virtual_prefix;
	std::vector<std::string> guest_components;
	bool                     via_symlink        = false;
	bool                     in_virtual_archive = false;
	const bool               directory_qualified = GuestPathRequiresDirectory(mounted_name);

	for (size_t i = 0; i < raw_components.size();) {
		const auto component = raw_components[i];
		if (component == ".") {
			++i;
			continue;
		}
		if (component == "..") {
			if (current_mount == nullptr) {
				if (!virtual_prefix.empty()) {
					virtual_prefix.pop_back();
				}
				guest_components = virtual_prefix;
				++i;
				continue;
			}
			const auto info =
			    Common::IsArchivePath(current_mount->dir) && current_mount->archive != nullptr
			        ? Common::GetArchiveInfo(current_mount->archive, current_host)
			        : Common::File::GetInfo(current_host);
			if (!info) {
				// A missing component before ".." fails resolution, but the walk still knows
				// its governing mount and deepest existing directory, so a staged ancestor
				// directory symlink can be replayed before the caller retries.
				if (trace != nullptr && current_mount != nullptr) {
					trace->mount = current_mount;
					trace->deepest_existing_dir = [&]() -> std::filesystem::path {
						const auto root = StripTrailingSeparators(current_mount->dir);
						if (!root.empty() && !Common::IsArchivePath(current_mount->dir)) {
							auto current = StripTrailingSeparators(current_host);
							while (!current.empty() &&
							       IsHostPathLexicallyWithin(current, root)) {
								std::error_code directory_error;
								if (std::filesystem::is_directory(current, directory_error) &&
								    !directory_error) {
									return current;
								}
								if (SameHostPath(current, root) ||
								    !current.has_parent_path()) {
									break;
								}
								const auto parent = current.parent_path();
								if (parent == current) {
									break;
								}
								current = parent;
							}
						}
						return {};
					}();
				}
				return {};
			}
			if (info->is_file) {
				return abort_walk();
			}
			bool at_mount_root = false;
			if (in_virtual_archive || Common::IsArchivePath(current_mount->dir)) {
				// Virtual archive paths keep their literal spelling; compare them lexically
				// instead of canonicalizing through unrelated native entries.
				at_mount_root =
				    StripTrailingSeparators(current_host.lexically_normal()) ==
				    StripTrailingSeparators(current_mount->dir.lexically_normal());
			} else {
				const auto canonical_current = ResolveCanonicalHostPath(current_host);
				const auto canonical_root    = ResolveCanonicalHostPath(current_mount->dir);
				at_mount_root =
				    !canonical_current.empty() && canonical_current == canonical_root;
			}
			if (at_mount_root) {
				if (enclosing_stack.empty()) {
					if (current_mount != root_mount || root_mount == nullptr) {
						return abort_walk();
					}
				} else {
					auto saved = std::move(enclosing_stack.back());
					enclosing_stack.pop_back();
					current_mount       = saved.mount;
					current_host        = std::move(saved.host);
					virtual_prefix      = std::move(saved.virtual_prefix);
					via_symlink         = saved.via_symlink;
					in_virtual_archive  = saved.in_virtual_archive;
					guest_components    = std::move(saved.guest_components);
				}
			} else {
				const auto parent = current_host.parent_path();
				const bool virtual_archive =
				    in_virtual_archive || Common::IsArchivePath(current_mount->dir);
				// A virtual archive path is not a real host path: canonicalizing it would
				// follow an unrelated native directory or symlink spelled like the archive
				// marker. Keep it lexical inside the mount and retain archive containment
				// until traversal leaves the archive.
				const bool parent_contained =
				    virtual_archive ? IsHostPathLexicallyWithin(parent, current_mount->dir)
				                    : IsHostPathWithinMount(parent, current_mount->dir);
				if (parent.empty() || !parent_contained) {
					return abort_walk();
				}
				current_host = parent;
				in_virtual_archive = Common::IsArchivePath(current_host);
				if (!guest_components.empty()) {
					guest_components.pop_back();
				}
			}
			++i;
			continue;
		}
		if (IsRenameRecoveryName(component) && !in_virtual_archive &&
		    !(current_mount != nullptr && Common::IsArchivePath(current_mount->dir))) {
			if (IsRenameTempName(component) || current_mount == nullptr ||
			    IsRenameRecoveryArtifact(current_host, component) ||
			    !PathEntryExists(current_host / Common::PathFromUtf8(std::string(component)))) {
				return abort_walk();
			}
		}

		if (current_mount == nullptr) {
			std::vector<std::string> candidate = virtual_prefix;
			candidate.emplace_back(component);
			if (const auto* mount = find_mount(candidate); mount != nullptr) {
				enclosing_stack.push_back({nullptr, virtual_prefix, {}, via_symlink,
				                           in_virtual_archive, guest_components});
				current_mount      = mount;
				current_host       = mount->dir;
				via_symlink        = false;
				in_virtual_archive = false;
				virtual_prefix.clear();
				guest_components = std::move(candidate);
				++i;
			} else if (root_mount != nullptr) {
				enclosing_stack.push_back({nullptr, virtual_prefix, {}, via_symlink,
				                           in_virtual_archive, guest_components});
				current_mount      = root_mount;
				current_host       = root_mount->dir;
				via_symlink        = false;
				in_virtual_archive = false;
				virtual_prefix.clear();
			} else if (guest_path_is_prefix_of_mount(candidate)) {
				virtual_prefix = candidate;
				guest_components = std::move(candidate);
				++i;
			} else {
				return abort_walk();
			}
			continue;
		}

		std::string guest_point = "/";
		for (const auto& guest_component: guest_components) {
			guest_point += guest_component;
			guest_point.push_back('/');
		}
		guest_point.append(component);
		guest_point.push_back('/');
		const MountPair* nested_mount = nullptr;
		for (const auto& mount: m_mount_pairs) {
			if (mount.point == guest_point) {
				nested_mount = &mount;
				break;
			}
		}
		if (nested_mount != nullptr && !via_symlink) {
			enclosing_stack.push_back({current_mount, {}, current_host, via_symlink,
			                           in_virtual_archive, guest_components});
			current_mount      = nested_mount;
			current_host       = nested_mount->dir;
			via_symlink        = false;
			in_virtual_archive = false;
			guest_components.emplace_back(component);
			++i;
			continue;
		}

		if (Common::IsArchivePath(current_mount->dir)) {
			current_host /= Common::PathFromUtf8(std::string(component));
			guest_components.emplace_back(component);
			++i;
			continue;
		}
		if (in_virtual_archive) {
			current_host /= Common::PathFromUtf8(std::string(component));
			guest_components.emplace_back(component);
			++i;
			continue;
		}

		bool has_following_component = false;
		for (size_t j = i + 1; j < raw_components.size(); ++j) {
			if (raw_components[j] != ".") {
				has_following_component = true;
				break;
			}
		}
		const auto candidate = current_host / Common::PathFromUtf8(std::string(component));
		if (!Common::IsArchivePath(current_mount->dir) &&
		    Common::IsArchivePath(Common::PathFromUtf8(std::string(component)))) {
			const auto archive_host = Common::GetArchiveHostPath(
			    Common::PathFromUtf8(std::string(component)));
			const auto resolved_archive =
			    ResolveHostComponentPath(current_host / archive_host);
			const auto canonical_archive = ResolveCanonicalHostPath(resolved_archive);
			if (canonical_archive.empty() ||
			    !IsHostPathWithinMount(canonical_archive, current_mount->dir)) {
				return abort_walk();
			}
			// Keep the archive-marker component virtual and literal. Following a native symlink
			// named "game.zar!" would redirect later members to unrelated native I/O.
			current_host = candidate;
			in_virtual_archive = true;
			guest_components.emplace_back(component);
			++i;
			continue;
		}
		const auto resolved = ResolveHostComponentPath(candidate);
		if (!in_virtual_archive && !Common::IsArchivePath(current_mount->dir) &&
		    IsRenameRecoveryArtifactPath(resolved)) {
			return abort_walk();
		}
		std::error_code error;
		const auto      status = std::filesystem::symlink_status(resolved, error);
		if (!error && std::filesystem::is_symlink(status)) {
			if (follow_final_symlink || has_following_component) {
				const auto target = ResolveCanonicalHostPath(resolved);
				if (target.empty() || !IsHostPathWithinMount(target, current_mount->dir)) {
					return abort_walk();
				}
				const auto canonical_root = ResolveCanonicalHostPath(current_mount->dir);
				if (canonical_root.empty()) {
					return abort_walk();
				}
				const auto target_relative = target.lexically_relative(canonical_root);
				if (target_relative.empty()) {
					return abort_walk();
				}
				const auto target_path = target_relative == "."
				                             ? current_mount->dir
				                             : current_mount->dir / target_relative;
				if (!in_virtual_archive && IsRenameRecoveryArtifactPath(target_path)) {
					return abort_walk();
				}
				current_host = target_path;
				via_symlink = true;
			} else {
				if (directory_qualified && !allow_missing_directory) {
					return abort_walk();
				}
				current_host = resolved;
			}
		} else {
			current_host = resolved;
		}
		guest_components.emplace_back(component);
		++i;
	}

	if (current_mount == nullptr) {
		return abort_walk();
	}

	if (trace != nullptr) {
		trace->mount = current_mount;
		trace->deepest_existing_dir = [&]() -> std::filesystem::path {
			const auto root = StripTrailingSeparators(current_mount->dir);
			if (!root.empty() && !Common::IsArchivePath(current_mount->dir)) {
				auto current = StripTrailingSeparators(current_host);
				while (!current.empty() && IsHostPathLexicallyWithin(current, root)) {
					std::error_code directory_error;
					if (std::filesystem::is_directory(current, directory_error) &&
					    !directory_error) {
						return current;
					}
					if (SameHostPath(current, root) || !current.has_parent_path()) {
						break;
					}
					const auto parent = current.parent_path();
					if (parent == current) {
						break;
					}
					current = parent;
				}
			}
			return {};
		}();
	}

	const auto& p = *current_mount;
	if (read_only != nullptr) {
		*read_only = p.read_only;
	}
	if (mount_root != nullptr) {
		*mount_root = p.dir;
	}
	if (mount_id != nullptr) {
		*mount_id = p.id;
	}
	if (archive_reader != nullptr) {
		*archive_reader =
		    p.archive != nullptr && Common::IsArchivePath(p.dir) ? p.archive : nullptr;
	}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	{
		const auto rel_path = Common::PathToGenericString(current_host.lexically_relative(p.dir));
		if (HasWindowsForbiddenFilenameCharacter(rel_path)) {
			::printf("FileSystem: Windows-incompatible guest filename: %.*s\n",
			         static_cast<int>(mounted_name.size()), mounted_name.data());
		}
	}
#endif
	const bool requires_directory = GuestPathRequiresDirectory(mounted_name);
	const bool allow_missing_target =
	    allow_missing_directory && GuestPathEndsWithSeparatorAndNamedTarget(mounted_name);
	if (requires_directory) {
		const auto info = Common::IsArchivePath(p.dir) && p.archive != nullptr
		                      ? Common::GetArchiveInfo(p.archive, current_host)
		                      : Common::File::GetInfo(current_host);
		if (!info) {
			if (!allow_missing_target) {
				return {};
			}
		} else if (info->is_file && !allow_missing_directory) {
			return {};
		}
	}
	if (!Common::IsArchivePath(p.dir)) {
		const auto containment_path = Common::IsArchivePath(current_host)
		                                  ? Common::GetArchiveHostPath(current_host)
		                                  : current_host;
		if (follow_final_symlink) {
			if (!IsHostPathWithinMount(containment_path, p.dir)) {
				return {};
			}
		} else if (!IsHostPathWithinMount(containment_path, p.dir) &&
		           !IsHostPathWithinMount(containment_path.parent_path(), p.dir)) {
			return {};
		}
	}
	return current_host;
}

std::filesystem::path MountPoints::FindWritableMountRoot(
    const std::filesystem::path& path) {
	Common::LockGuard lock(m_mutex);
	// Containment here is lexical (unlike IsRecoveryPathWritable), so every candidate mount.dir
	// is a raw component prefix of path and a nested mount always has a longer raw spelling than
	// the outer mount containing it. Ranking by raw size therefore matches lexical nesting, and
	// callers that walk ancestors from the returned root compare raw spellings the same way.
	const MountPair* best = nullptr;
	for (const auto& mount: m_mount_pairs) {
		if (!IsHostPathLexicallyWithin(path, mount.dir)) {
			continue;
		}
		if (best == nullptr ||
		    StripTrailingSeparators(mount.dir).native().size() >
		        StripTrailingSeparators(best->dir).native().size()) {
			best = &mount;
		}
	}
	if (best == nullptr || Common::IsArchivePath(best->dir) || best->read_only) {
		// The most specific mount containing path governs it. A writable outer mount never
		// authorizes recovery beneath a read-only or archive-backed nested mount.
		return {};
	}
	return best->dir;
}

bool MountPoints::FindWritableMountForGuestPath(std::string_view mounted_name,
                                                std::filesystem::path& mount_root,
                                                std::filesystem::path& existing_dir) {
	mount_root.clear();
	existing_dir.clear();
	Common::LockGuard lock(m_mutex);
	// Share ResolvePath's symlink-aware component walk (including component-wise
	// case-insensitive host resolution through ResolveHostComponentPath) so the recovery
	// fallback selects the same governing mount for the raw guest path. A structural
	// resolution failure (for example an escaping symlink or parent traversal across a
	// mount boundary) returns false instead of guessing a mount.
	ResolvePathTrace trace;
	bool read_only = false;
	uint64_t mount_id = 0;
	std::shared_ptr<Common::ArchiveReader> archive_reader;
	(void)ResolvePathInternal(mounted_name, &read_only, true, nullptr, true, &mount_id,
	                          &archive_reader, &trace);
	if (!trace.valid || trace.mount == nullptr) {
		return false;
	}
	const auto& governing = *trace.mount;
	// Filter read-only and archive-backed mounts only after selecting the governing mount:
	// a writable outer mount never authorizes recovery beneath a nested read-only mount.
	if (Common::IsArchivePath(governing.dir) || governing.read_only) {
		return false;
	}
	const auto root = StripTrailingSeparators(governing.dir);
	std::error_code root_error;
	if (root.empty() || !std::filesystem::is_directory(root, root_error) || root_error) {
		return false;
	}
	mount_root = governing.dir;
	existing_dir = trace.deepest_existing_dir.empty() ? root : trace.deepest_existing_dir;
	return true;
}

RecoveryPathAuthorization MountPoints::IsRecoveryPathWritable(
    const std::filesystem::path& path) {
	Common::LockGuard lock(m_mutex);
	// Rank and compare mounts by their canonical root: both sides are canonicalized once, so
	// the raw mount spelling (for example a longer symlink alias to the same backing
	// directory) must not decide which mount governs path. Snapshot each containing mount's
	// canonical root and containment once so a host writer retargeting a mount symlink cannot
	// make the ranking pass and the governance pass observe different filesystem states.
	if (path.empty()) {
		// An empty path names no directory (for example the parent of an unmapped host
		// path); it cannot be governed by a mount, matching the pre-tri-state answer.
		return RecoveryPathAuthorization::Denied;
	}
	const auto canonical_path = StripTrailingSeparators(ResolveCanonicalHostPath(path));
	if (canonical_path.empty()) {
		return RecoveryPathAuthorization::Unknown;
	}
	struct ContainingMount {
		const MountPair*      mount;
		std::filesystem::path canonical_root;
	};
	std::vector<ContainingMount> containing;
	std::filesystem::path        best_root;
	bool                         mount_lookup_unknown = false;
	for (const auto& mount: m_mount_pairs) {
		auto root = StripTrailingSeparators(ResolveCanonicalHostPath(mount.dir));
		const bool root_unavailable = root.empty();
		if (root_unavailable) {
			// An unavailable mount root (for example its host parent lost search permission)
			// must not block unrelated paths. Fall back to the canonical root recorded at mount
			// time and only report Unknown when that root could govern path. If no root was
			// recorded, containment cannot be ruled out conservatively.
			root = StripTrailingSeparators(mount.canonical_dir);
			if (root.empty()) {
				mount_lookup_unknown = true;
				continue;
			}
		}
		if (!IsCanonicalHostPathWithinMount(canonical_path, root)) {
			continue;
		}
		if (root_unavailable) {
			// This unavailable mount could govern path; do not guess its authorization.
			mount_lookup_unknown = true;
			continue;
		}
		if (best_root.empty() || root.native().size() > best_root.native().size()) {
			best_root = root;
		}
		containing.push_back({&mount, root});
	}
	if (mount_lookup_unknown) {
		return RecoveryPathAuthorization::Unknown;
	}
	if (best_root.empty()) {
		return RecoveryPathAuthorization::Denied;
	}
	// Only the governing (most specific) mount decides: a writable outer mount never
	// authorizes recovery beneath a read-only or archive-backed nested mount. Mounts that
	// resolve to the same canonical backing directory (for example a writable alias of a
	// read-only folder) share governance and remain writable for host-path replay; guest-path
	// replay still selects one mount.
	for (const auto& entry: containing) {
		if (!SameHostPath(entry.canonical_root, best_root)) {
			continue;
		}
		if (!Common::IsArchivePath(entry.mount->dir) && !entry.mount->read_only) {
			return RecoveryPathAuthorization::Allowed;
		}
	}
	return RecoveryPathAuthorization::Denied;
}

void Initialize() {
	g_mount_points = new MountPoints;
	g_files        = new FileDescriptors;
}

void EmergencyShutdown() {
	if (g_files != nullptr) {
		g_files->CloseAll();
	}
}

void Shutdown() {
	EmergencyShutdown();
	delete g_files;
	delete g_mount_points;
	g_files        = nullptr;
	g_mount_points = nullptr;
}

void Mount(const std::filesystem::path& folder, const std::string& point, bool read_only) {

	g_mount_points->Mount(folder, point, read_only);
}

void Umount(const std::string& folder_or_point) {

	g_mount_points->Umount(folder_or_point);
}

std::filesystem::path GetRealFilename(const std::string& mounted_file_name) {

	return g_mount_points->ResolvePath(mounted_file_name);
}

bool IsOpenDescriptor(int d) {
	const auto* file = g_files->GetFile(d);
	return file != nullptr && file->opened;
}

static std::optional<Common::File::Info> GetResolvedInfo(
    const std::filesystem::path& real_name,
    const std::shared_ptr<Common::ArchiveReader>& archive_reader = nullptr) {
	if (archive_reader != nullptr) {
		return Common::GetArchiveInfo(archive_reader, real_name);
	}
	return Common::File::GetInfo(real_name);
}

static bool CheckUnresolvedRecoveryForMutation(
    const ReconcileRenameBackupsResult& scan, const std::filesystem::path& directory,
    const std::filesystem::path& host_target);

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
int KYTY_SYSV_ABI KernelOpen(const char* path, int flags, uint16_t mode) {
	PRINT_NAME();

	if (path == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	auto flags_u = static_cast<uint32_t>(flags);

	LOGF("\t path = %s\n"
	     "\t flags = %08" PRIx32 "\n"
	     "\t mode = %04" PRIx16 "\n",
	     path, flags_u, mode);

	bool append    = (flags_u & 0x0008u) != 0;
	bool fsync     = (flags_u & 0x0080u) != 0;
	bool sync      = (flags_u & 0x0080u) != 0;
	bool creat     = (flags_u & 0x0200u) != 0;
	bool trunc     = (flags_u & 0x0400u) != 0;
	bool excl      = (flags_u & 0x0800u) != 0;
	bool dsync     = (flags_u & 0x1000u) != 0;
	bool direct    = (flags_u & 0x00010000u) != 0;
	bool directory = (flags_u & 0x00020000u) != 0;

	if (direct) {
		LOGF("\t O_DIRECT ignored on host file backend\n");
	}

	flags_u &= 0x3u;

	Common::File::Mode rw_mode = Common::File::Mode::Read;

	switch (flags_u) {
		case 0: rw_mode = Common::File::Mode::Read; break;
		case 1: rw_mode = Common::File::Mode::Write; break;
		case 2: rw_mode = Common::File::Mode::ReadWrite; break;
		default: EXIT("invalid flag_u: %u\n", flags_u);
	}

	EXIT_NOT_IMPLEMENTED(directory && rw_mode != Common::File::Mode::Read);
	EXIT_NOT_IMPLEMENTED(directory && (trunc || creat));

	int   descriptor = g_files->CreateDescriptor();
	auto* file       = g_files->GetFile(descriptor);

	EXIT_IF(file == nullptr || file->opened || file->directory);

	file->name          = path;
	file->readable      = rw_mode != Common::File::Mode::Write;
	file->writable      = rw_mode != Common::File::Mode::Read;
	file->append        = append;
	file->sync_writes   = fsync || sync || dsync;
	file->close_on_exec = (static_cast<uint32_t>(flags) & 0x00100000u) != 0;

	if (!directory && IsRandomDevice(file->name)) {
		file->real_name = file->name;
		file->special   = SpecialFile::Random;
		file->opened    = true;

		LOGF_COLOR(Log::Color::Green, "\tOpen device: %s, [ok]\n",
		           Common::PathToString(file->real_name).c_str());

		return descriptor;
	}

	bool     read_only = false;
	uint64_t mount_id  = 0;
	std::filesystem::path                  mount_root;
	std::shared_ptr<Common::ArchiveReader> archive_reader;
	file->real_name = g_mount_points->ResolvePath(file->name, &read_only, true, &mount_root,
	                                              true, &mount_id, &archive_reader);
	if (file->real_name.empty()) {
		// A staged directory symlink in an ancestor directory can hide a descendant until the
		// pending recovery record is replayed. Reconcile ancestors within the selected
		// writable mount and resolve the descendant again.
		ReconcileRenameBackupsForGuestPath(file->name, {});
		file->real_name = g_mount_points->ResolvePath(file->name, &read_only, true, &mount_root,
		                                              true, &mount_id, &archive_reader);
	}
	if (file->real_name.empty()) {
		g_files->DeleteDescriptor(descriptor);
		return KERNEL_ERROR_ENOENT;
	}
	if (!read_only && !Common::IsArchivePath(file->real_name)) {
		ReconcileRenameBackupsForGuestPath(file->name, file->real_name);
	}
	{
		bool     resolved_read_only = false;
		uint64_t resolved_mount_id  = 0;
		std::filesystem::path      resolved_mount_root;
		std::shared_ptr<Common::ArchiveReader> resolved_archive_reader;
		auto     resolved_real_name =
		    g_mount_points->ResolvePath(file->name, &resolved_read_only, false,
		                                &resolved_mount_root, true, &resolved_mount_id,
		                                &resolved_archive_reader);
		if (resolved_real_name.empty() || resolved_mount_id != mount_id ||
		    resolved_mount_root.empty()) {
			g_files->DeleteDescriptor(descriptor);
			return KERNEL_ERROR_ENOENT;
		}
		file->real_name = std::move(resolved_real_name);
		mount_root      = std::move(resolved_mount_root);
		read_only       = resolved_read_only;
		archive_reader  = std::move(resolved_archive_reader);
	}

	const auto info = archive_reader != nullptr
	                      ? Common::GetArchiveInfo(archive_reader, file->real_name)
	                      : Common::File::GetInfo(file->real_name);
	const bool dir_exist = info && !info->is_file;
	const bool file_exist = info && info->is_file;

	// A missing path opened without O_CREAT is ENOENT
	if (!creat && !dir_exist && !file_exist) {
		g_files->DeleteDescriptor(descriptor);
		return KERNEL_ERROR_ENOENT;
	}

	if (excl && creat && info) {
		g_files->DeleteDescriptor(descriptor);
		return KERNEL_ERROR_EEXIST;
	}

	// Only O_CREAT of a missing path writes.
	if (read_only && (rw_mode != Common::File::Mode::Read || trunc || !info)) {
		g_files->DeleteDescriptor(descriptor);
		return KERNEL_ERROR_EROFS;
	}

	if (trunc && rw_mode == Common::File::Mode::Read) {
		g_files->DeleteDescriptor(descriptor);
		return KERNEL_ERROR_EACCES;
	}

	if (directory || dir_exist) {
		if (!dir_exist) {
			g_files->DeleteDescriptor(descriptor);
			return KERNEL_ERROR_ENOTDIR;
		}

		EXIT_NOT_IMPLEMENTED(rw_mode != Common::File::Mode::Read);

		if (!read_only && !Common::IsArchivePath(file->real_name)) {
			ReconcileRenameBackupsForDirectory(file->real_name);
		}

		// Keep the opened directory so the cached entries and fstat describe this directory even
		// if the path is removed and recreated.
		const bool opened_directory =
		    archive_reader != nullptr
		        ? file->f.OpenDirectory(archive_reader, file->real_name)
		        : file->f.OpenDirectory(file->real_name);
		if (!opened_directory) {
			g_files->DeleteDescriptor(descriptor);
			return KERNEL_ERROR_EACCES;
		}
		std::optional<std::vector<Common::File::DirEntry>> entries;
		if (file->f.IsInvalid()) {
			entries = archive_reader != nullptr
			              ? Common::GetArchiveDirEntries(archive_reader, file->real_name)
			              : Common::File::GetDirEntries(file->real_name);
		} else {
			entries = file->f.GetDirEntries();
		}
		if (!entries) {
			file->f.Close();
			g_files->DeleteDescriptor(descriptor);
			return KERNEL_ERROR_EIO;
		}
		if (!Common::IsArchivePath(file->real_name)) {
			HideRenameRecoveryEntries(file->real_name, *entries);
		}
		file->dirents      = PackDirents(*entries);
		file->dents_offset = 0;
		file->directory    = true;

		LOGF_COLOR(Log::Color::Green, "\tOpen dir: %s, entries = %" PRIu32 ", [ok]\n",
		           Common::PathToString(file->real_name).c_str(),
		           static_cast<uint32_t>(entries->size()));

		for (const auto& f: *entries) {
			LOGF("\t\t%s %s\n", f.is_file ? "[file]" : "[dir ]", f.name.c_str());
		}
	} else {
		bool result = false;

		bool creates = creat && (!file_exist || trunc);
		bool truncates_existing = trunc && rw_mode != Common::File::Mode::Read;
		const bool guarded_mutation =
		    !read_only && !Common::IsArchivePath(file->real_name) &&
		    (creates || truncates_existing);
		std::unique_lock<std::mutex> mutation_lock(g_file_mutation_mutex,
		                                           std::defer_lock);
		if (guarded_mutation) {
			mutation_lock.lock();
			// Reconcile ancestors and refuse mutations blocked by unresolved recovery
			// evidence, then refresh the resolved target under the held lock. A recovery
			// replay can restore an entry that changes the existence, type or truncation
			// decision, so the action must be computed from the refreshed target instead of
			// the pre-lock classification.
			bool ready = false;
			for (int attempt = 0; attempt < 3 && !ready; ++attempt) {
				const auto recovery_scan = ReconcileRenameBackupAncestorsCollectLocked(
				    file->real_name, mount_root);
				if (!CheckUnresolvedRecoveryForMutation(
				        recovery_scan, file->real_name.parent_path(), file->real_name)) {
					g_files->DeleteDescriptor(descriptor);
					return KERNEL_ERROR_EIO;
				}
				bool     refreshed_read_only = false;
				uint64_t refreshed_mount_id  = 0;
				std::filesystem::path refreshed_mount_root;
				std::shared_ptr<Common::ArchiveReader> refreshed_archive_reader;
				auto refreshed_name =
				    g_mount_points->ResolvePath(file->name, &refreshed_read_only, false,
				                                &refreshed_mount_root, true,
				                                &refreshed_mount_id,
				                                &refreshed_archive_reader);
				if (refreshed_name.empty() || refreshed_mount_id != mount_id ||
				    refreshed_mount_root.empty()) {
					g_files->DeleteDescriptor(descriptor);
					return KERNEL_ERROR_ENOENT;
				}
				const bool target_changed =
				    !SameHostPath(refreshed_name, file->real_name) ||
				    !SameHostPath(refreshed_mount_root, mount_root);
				file->real_name = std::move(refreshed_name);
				mount_root      = std::move(refreshed_mount_root);
				read_only       = refreshed_read_only;
				archive_reader  = std::move(refreshed_archive_reader);
				const auto refreshed_info =
				    archive_reader != nullptr
				        ? Common::GetArchiveInfo(archive_reader, file->real_name)
				        : Common::File::GetInfo(file->real_name);
				const bool refreshed_dir  = refreshed_info && !refreshed_info->is_file;
				const bool refreshed_file = refreshed_info && refreshed_info->is_file;
				if (!creat && !refreshed_dir && !refreshed_file) {
					g_files->DeleteDescriptor(descriptor);
					return KERNEL_ERROR_ENOENT;
				}
				if (excl && creat && refreshed_info) {
					g_files->DeleteDescriptor(descriptor);
					return KERNEL_ERROR_EEXIST;
				}
				if (read_only &&
				    (rw_mode != Common::File::Mode::Read || trunc || !refreshed_info)) {
					g_files->DeleteDescriptor(descriptor);
					return KERNEL_ERROR_EROFS;
				}
				if (trunc && rw_mode == Common::File::Mode::Read) {
					g_files->DeleteDescriptor(descriptor);
					return KERNEL_ERROR_EACCES;
				}
				if (refreshed_dir) {
					// The initial permissive lookup saw a non-directory (or a missing
					// entry), but the target now names a directory. Never create or truncate
					// over it; report the type mismatch like a directory open would.
					g_files->DeleteDescriptor(descriptor);
					return KERNEL_ERROR_EISDIR;
				}
				creates = creat && (!refreshed_file || trunc);
				truncates_existing = trunc && rw_mode != Common::File::Mode::Read;
				if (!target_changed) {
					ready = true;
				}
			}
			if (!ready) {
				g_files->DeleteDescriptor(descriptor);
				return KERNEL_ERROR_EIO;
			}
		}

		if (creates) {
			Common::File::CreateDirectories(file->real_name.parent_path());
			result = file->f.Create(file->real_name);

			LOGF_COLOR(result ? Log::Color::Green : Log::Color::Red, "\tCreate: %s, %s\n",
			           Common::PathToString(file->real_name).c_str(), result ? "[ok]" : "[fail]");
		} else {
			result = archive_reader != nullptr
			             ? file->f.Open(archive_reader, file->real_name, rw_mode)
			             : file->f.Open(file->real_name, rw_mode);

			LOGF_COLOR(result ? Log::Color::Green : Log::Color::Red, "\tOpen: %s, %s\n",
			           Common::PathToString(file->real_name).c_str(), result ? "[ok]" : "[fail]");
		}

		if (result && trunc) {
			result = file->f.Truncate(0);
		}

		if (result && append) {
			file->f.Seek(file->f.Size());
		}

		if (!result || file->f.IsInvalid()) {
			g_files->DeleteDescriptor(descriptor);
			return KERNEL_ERROR_EACCES;
		}
	}

	file->opened = true;
	return descriptor;
}

int KYTY_SYSV_ABI KernelClose(int d) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EPERM;
	}

	if (::Libs::Network::Net::IsSocket(d)) {
		const auto result = ::Libs::Network::Net::SocketClose(d);
		return (result == OK ? OK : PosixToKernel(::Libs::Network::NetToPosix(result)));
	}

	auto* file = g_files->GetFile(d);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	EXIT_IF(!file->opened);

	if (file->special == SpecialFile::None) {
		file->f.Close();
	}

	file->opened = false;

	LOGF("\tClose: %s\n", Common::PathToString(file->real_name).c_str());

	g_files->DeleteDescriptor(d);

	return OK;
}

int KYTY_SYSV_ABI KernelFcntl(int d, int command, int arg) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	auto* file = g_files->GetFile(d);
	if (file == nullptr || !file->opened) {
		return KERNEL_ERROR_EBADF;
	}

	switch (command) {
		case 1: return file->close_on_exec.load(std::memory_order_relaxed); // F_GETFD
		case 2: // F_SETFD, FD_CLOEXEC
			file->close_on_exec.store((arg & 1) != 0, std::memory_order_relaxed);
			return OK;
		default: return KERNEL_ERROR_EINVAL;
	}
}

int64_t KYTY_SYSV_ABI KernelRead(int d, void* buf, size_t nbytes) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EPERM;
	}

	if (buf == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (::Libs::Network::Net::IsSocket(d)) {
		const auto result = ::Libs::Network::Net::Recv(d, buf, nbytes, 0);
		return (result >= 0 ? result : PosixToKernel(*Posix::GetErrorAddr()));
	}

	auto* file = g_files->GetFile(d);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	EXIT_IF(!file->opened);

	if (nbytes > INT_MAX) {
		return KERNEL_ERROR_EINVAL;
	}
	if (file->directory) {
		Common::LockGuard lock(file->mutex);
		const auto        bytes = ReadDirectory(file, buf, nbytes);
		LOGF("\tRead %" PRIu64 " directory bytes from: %s\n", bytes,
		     Common::PathToString(file->real_name).c_str());
		return static_cast<int64_t>(bytes);
	}

	if (file->special == SpecialFile::Random) {
		FillRandomBuffer(buf, nbytes);

		LOGF("\tRead %" PRIu64 " random bytes from: %s\n", static_cast<uint64_t>(nbytes),
		     Common::PathToString(file->real_name).c_str());

		return static_cast<int64_t>(nbytes);
	}

	file->mutex.Lock();

	bool       is_invalid = file->f.IsInvalid();
	const auto pos        = file->f.Tell();
	const auto file_size  = file->f.Size();
	const auto remaining  = pos < file_size ? file_size - pos : 0;
	Memory::InvalidateMemory(reinterpret_cast<uint64_t>(buf),
	                         std::min<uint64_t>(nbytes, remaining));
	uint32_t bytes_read = 0;
	file->f.Read(buf, static_cast<uint32_t>(nbytes), &bytes_read);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileReadBytes, bytes_read);

	file->mutex.Unlock();

	if (is_invalid) {
		LOGF("\tfile is invalid\n");
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tRead %u bytes from: %s\n", bytes_read, Common::PathToString(file->real_name).c_str());

	return bytes_read;
}

int64_t KYTY_SYSV_ABI KernelWrite(int d, const void* buf, size_t nbytes) {
	PRINT_NAME();

	if (buf == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (d == 1 || d == 2) {
		auto*      out      = (d == 1 ? stdout : stderr);
		const auto written  = std::fwrite(buf, 1, nbytes, out);
		const auto flush_ok = std::fflush(out) == 0;

		if (written != nbytes || !flush_ok) {
			return KERNEL_ERROR_EIO;
		}

		return static_cast<int64_t>(written);
	}

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	if (::Libs::Network::Net::IsSocket(d)) {
		const auto result = ::Libs::Network::Net::Send(d, buf, nbytes, 0);
		return (result >= 0 ? result : PosixToKernel(*Posix::GetErrorAddr()));
	}

	auto* file = g_files->GetFile(d);

	if (file == nullptr || !file->opened || !file->writable) {
		return KERNEL_ERROR_EBADF;
	}

	EXIT_NOT_IMPLEMENTED(file->directory);
	EXIT_NOT_IMPLEMENTED(file->special != SpecialFile::None);

	EXIT_IF(!file->opened);

	EXIT_NOT_IMPLEMENTED(nbytes > UINT_MAX);

	file->mutex.Lock();

	bool     is_invalid    = file->f.IsInvalid();
	uint32_t bytes_written = 0;
	if (file->append) {
		file->f.Seek(file->f.Size());
	}
	file->f.Write(buf, static_cast<uint32_t>(nbytes), &bytes_written);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileWriteBytes, bytes_written);
	if (file->sync_writes) {
		file->f.Flush();
	}

	file->mutex.Unlock();

	if (is_invalid) {
		LOGF("\tfile is invalid\n");
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tWrite %u bytes to: %s\n", bytes_written, Common::PathToString(file->real_name).c_str());

	return bytes_written;
}

int64_t KYTY_SYSV_ABI KernelPread(int d, void* buf, size_t nbytes, int64_t offset) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EPERM;
	}

	if (buf == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (offset < 0) {
		return KERNEL_ERROR_EINVAL;
	}

	auto* file = g_files->GetFile(d);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	EXIT_NOT_IMPLEMENTED(file->directory);

	EXIT_IF(!file->opened);

	EXIT_NOT_IMPLEMENTED(nbytes > UINT_MAX);

	if (file->special == SpecialFile::Random) {
		FillRandomBuffer(buf, nbytes);

		LOGF("\tRead %" PRIu64 " random bytes (pos = %" PRId64 ") from: %s\n",
		     static_cast<uint64_t>(nbytes), offset, Common::PathToString(file->real_name).c_str());

		return static_cast<int64_t>(nbytes);
	}

	file->mutex.Lock();

	bool       is_invalid = file->f.IsInvalid();
	auto       pos        = file->f.Tell();
	const auto file_size  = file->f.Size();
	const auto remaining =
	    static_cast<uint64_t>(offset) < file_size ? file_size - static_cast<uint64_t>(offset) : 0;
	Memory::InvalidateMemory(reinterpret_cast<uint64_t>(buf),
	                         std::min<uint64_t>(nbytes, remaining));
	uint32_t bytes_read = 0;
	file->f.Seek(offset);
	file->f.Read(buf, static_cast<uint32_t>(nbytes), &bytes_read);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileReadBytes, bytes_read);
	file->f.Seek(pos);

	file->mutex.Unlock();

	if (is_invalid) {
		LOGF("\tfile is invalid\n");
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tRead %u bytes (pos = %" PRId64 ") from: %s\n", bytes_read, offset,
	     Common::PathToString(file->real_name).c_str());

	return bytes_read;
}

static int ValidateIovecs(const KernelIovec* iov, int iovcnt, int64_t offset,
                          std::vector<KernelIovec>* buffers, size_t* total) {
	constexpr int MaxIov = 1024;
	if (iovcnt < 0 || iovcnt > MaxIov || offset < 0) {
		return KERNEL_ERROR_EINVAL;
	}
	if (iov == nullptr && iovcnt != 0) {
		return KERNEL_ERROR_EFAULT;
	}

	if (iovcnt != 0) {
		buffers->assign(iov, iov + iovcnt);
	}
	*total = 0;
	for (const auto& buffer: *buffers) {
		if (buffer.iov_len > INT_MAX - *total) {
			return KERNEL_ERROR_EINVAL;
		}
		if (buffer.iov_base == nullptr && buffer.iov_len != 0) {
			return KERNEL_ERROR_EFAULT;
		}
		*total += buffer.iov_len;
	}
	return OK;
}

int64_t KYTY_SYSV_ABI KernelPreadv(int d, const KernelIovec* iov, int iovcnt, int64_t offset) {
	PRINT_NAME();

	std::vector<KernelIovec> buffers;
	size_t                   total = 0;
	const int                error = ValidateIovecs(iov, iovcnt, offset, &buffers, &total);
	if (error != OK) {
		return error;
	}

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}
	if (::Libs::Network::Net::IsSocket(d)) {
		return KERNEL_ERROR_ESPIPE;
	}
	auto* file = g_files->GetFile(d);
	if (file == nullptr || !file->opened || !file->readable) {
		return KERNEL_ERROR_EBADF;
	}

	Common::LockGuard lock(file->mutex);
	if (file->directory) {
		return KERNEL_ERROR_EISDIR;
	}
	if (total == 0) {
		return 0;
	}
	if (file->special == SpecialFile::Random) {
		for (const auto& buffer: buffers) {
			if (buffer.iov_len != 0) {
				Memory::InvalidateMemory(reinterpret_cast<uint64_t>(buffer.iov_base),
				                         buffer.iov_len);
				FillRandomBuffer(buffer.iov_base, buffer.iov_len);
			}
		}
		return static_cast<int64_t>(total);
	}
	if (file->f.IsInvalid()) {
		return KERNEL_ERROR_EIO;
	}

	const auto position  = file->f.Tell();
	const auto file_size = file->f.Size();
	if (!file->f.Seek(static_cast<uint64_t>(offset))) {
		return KERNEL_ERROR_EIO;
	}
	auto    remaining  = static_cast<uint64_t>(offset) < file_size ? file_size - offset : 0;
	int64_t bytes_read = 0;
	for (const auto& buffer: buffers) {
		if (remaining == 0) {
			break;
		}
		if (buffer.iov_len == 0) {
			continue;
		}
		const auto count = static_cast<uint32_t>(std::min<uint64_t>(buffer.iov_len, remaining));
		Memory::InvalidateMemory(reinterpret_cast<uint64_t>(buffer.iov_base), count);
		uint32_t bytes = 0;
		file->f.Read(buffer.iov_base, count, &bytes);
		Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileReadBytes, bytes);
		bytes_read += bytes;
		remaining -= bytes;
		if (bytes < count) {
			break;
		}
	}
	if (!file->f.Seek(position)) {
		return KERNEL_ERROR_EIO;
	}
	LOGF("\tReadv %" PRId64 " bytes (pos = %" PRId64 ", iovcnt = %d) from: %s\n", bytes_read,
	     offset, iovcnt, Common::PathToString(file->real_name).c_str());
	return bytes_read;
}

int64_t KYTY_SYSV_ABI KernelPwrite(int d, const void* buf, size_t nbytes, int64_t offset) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EPERM;
	}

	if (buf == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (offset < 0) {
		return KERNEL_ERROR_EINVAL;
	}

	auto* file = g_files->GetFile(d);

	if (file == nullptr || !file->opened || !file->writable) {
		return KERNEL_ERROR_EBADF;
	}

	EXIT_NOT_IMPLEMENTED(file->directory);
	EXIT_NOT_IMPLEMENTED(file->special != SpecialFile::None);

	EXIT_IF(!file->opened);

	EXIT_NOT_IMPLEMENTED(nbytes > UINT_MAX);

	file->mutex.Lock();

	bool     is_invalid    = file->f.IsInvalid();
	auto     pos           = file->f.Tell();
	uint32_t bytes_written = 0;
	file->f.Seek(file->append ? file->f.Size() : static_cast<uint64_t>(offset));
	file->f.Write(buf, static_cast<uint32_t>(nbytes), &bytes_written);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileWriteBytes, bytes_written);
	if (file->sync_writes) {
		file->f.Flush();
	}
	file->f.Seek(pos);

	file->mutex.Unlock();

	if (is_invalid) {
		LOGF("\tfile is invalid\n");
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tWrite %u bytes (pos = %" PRId64 ") to: %s\n", bytes_written, offset,
	     Common::PathToString(file->real_name).c_str());

	return bytes_written;
}

static int64_t Writev(int d, const KernelIovec* iov, int iovcnt, std::optional<int64_t> offset) {
	std::vector<KernelIovec> buffers;
	size_t                   total = 0;
	const int error = ValidateIovecs(iov, iovcnt, offset.value_or(0), &buffers, &total);
	if (error != OK) {
		return error;
	}

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}
	if (::Libs::Network::Net::IsSocket(d)) {
		return KERNEL_ERROR_ESPIPE;
	}
	auto* file = g_files->GetFile(d);
	if (file == nullptr || !file->opened || !file->writable) {
		return KERNEL_ERROR_EBADF;
	}
	Common::LockGuard lock(file->mutex);
	if (file->directory) {
		return KERNEL_ERROR_EISDIR;
	}
	if (file->special != SpecialFile::None) {
		return KERNEL_ERROR_EINVAL;
	}
	if (total == 0) {
		return 0;
	}
	if (file->f.IsInvalid()) {
		return KERNEL_ERROR_EIO;
	}

	const auto position = file->f.Tell();
	auto       target   = position;
	if (file->append) {
		target = file->f.Size();
	} else if (offset) {
		target = static_cast<uint64_t>(*offset);
	}
	if (target > static_cast<uint64_t>(INT64_MAX) - total) {
		return KERNEL_ERROR_EFBIG;
	}
	if ((offset || file->append) && !file->f.Seek(target)) {
		return KERNEL_ERROR_EIO;
	}

	int64_t bytes_written = 0;
	for (const auto& buffer: buffers) {
		if (buffer.iov_len == 0) {
			continue;
		}
		uint32_t bytes = 0;
		file->f.Write(buffer.iov_base, static_cast<uint32_t>(buffer.iov_len), &bytes);
		Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileWriteBytes, bytes);
		bytes_written += bytes;
		if (bytes < buffer.iov_len) {
			break;
		}
	}
	const bool flushed  = !file->sync_writes || file->f.Flush();
	const bool restored = !offset || file->f.Seek(position);
	if (!flushed || !restored) {
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tWritev %" PRId64 " bytes (pos = %" PRIu64 ", iovcnt = %d) to: %s\n", bytes_written,
	     target, iovcnt, Common::PathToString(file->real_name).c_str());
	return bytes_written;
}

int64_t KYTY_SYSV_ABI KernelWritev(int d, const KernelIovec* iov, int iovcnt) {
	PRINT_NAME();
	return Writev(d, iov, iovcnt, std::nullopt);
}

int64_t KYTY_SYSV_ABI KernelPwritev(int d, const KernelIovec* iov, int iovcnt, int64_t offset) {
	PRINT_NAME();
	return Writev(d, iov, iovcnt, offset);
}

int64_t KYTY_SYSV_ABI KernelLseek(int d, int64_t offset, int whence) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	auto* file = g_files->GetFile(d);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	EXIT_IF(!file->opened);

	if (file->special != SpecialFile::None) {
		return KERNEL_ERROR_ESPIPE;
	}

	Common::LockGuard lock(file->mutex);

	if (!file->directory && file->f.IsInvalid()) {
		LOGF("\tfile is invalid\n");
		return KERNEL_ERROR_EIO;
	}

	uint64_t base = 0;
	switch (whence) {
		case 0: break;
		case 1: base = file->directory ? file->dents_offset : file->f.Tell(); break;
		case 2: base = file->directory ? file->dirents.size() : file->f.Size(); break;
		default: return KERNEL_ERROR_EINVAL;
	}

	uint64_t position = 0;
	if (offset >= 0) {
		if (base > static_cast<uint64_t>(INT64_MAX - offset)) {
			return KERNEL_ERROR_EOVERFLOW;
		}
		position = base + static_cast<uint64_t>(offset);
	} else {
		const auto distance = uint64_t {0} - static_cast<uint64_t>(offset);
		if (base < distance) {
			return KERNEL_ERROR_EINVAL;
		}
		position = base - distance;
		if (position > INT64_MAX) {
			return KERNEL_ERROR_EOVERFLOW;
		}
	}

	if (file->directory) {
		file->dents_offset = position;
	} else {
		file->f.Seek(position);
		EXIT_IF(file->f.Tell() != position);
	}

	LOGF("\tLseek (pos = %" PRIu64 ") to: %s\n", position,
	     Common::PathToString(file->real_name).c_str());

	return static_cast<int64_t>(position);
}

static int StatHostPathInternal(const std::filesystem::path& real_file_name, FileStat* sb,
                                const std::shared_ptr<Common::ArchiveReader>& archive_reader) {
	const auto info = archive_reader != nullptr
	                      ? Common::GetArchiveInfo(archive_reader, real_file_name)
	                      : Common::File::GetInfo(real_file_name);
	if (!info) {
		LOGF("\t file not found\n");
		return KERNEL_ERROR_ENOENT;
	}

	const bool is_dir = !info->is_file;

	FileStat stat {};
	stat.st_mode = 0000777u | (is_dir ? 0040000u : 0100000u);
	// Reading a directory can update its access time, so query the times before enumerating.
	const auto     times = archive_reader != nullptr
	                           ? Common::GetArchiveReaderTimes(archive_reader)
	                           : Common::File::GetTimes(real_file_name);
	uint64_t       size  = info->size;
	if (is_dir) {
		auto entries = archive_reader != nullptr
		                   ? Common::GetArchiveDirEntries(archive_reader, real_file_name)
		                   : Common::File::GetDirEntries(real_file_name);
		if (!entries) {
			return KERNEL_ERROR_EIO;
		}
		if (!Common::IsArchivePath(real_file_name)) {
			HideRenameRecoveryEntries(real_file_name, *entries);
		}
		size = PackDirents(*entries).size();
	}
	SetStatSize(&stat, size, is_dir);
	SetStatTimes(&stat, times);
	*sb = stat;

	return OK;
}

int StatHostPath(const std::filesystem::path& real_file_name, FileStat* sb) {
	const auto archive_reader = g_mount_points != nullptr
	                                ? g_mount_points->GetArchiveReader(real_file_name)
	                                : nullptr;
	return StatHostPathInternal(real_file_name, sb, archive_reader);
}

// Reconcile recovery records that can affect a guest path, including pending ancestor
// directories inside the selected writable mount. Re-resolves permissively when the strict
// lookup failed so a stage-hidden ancestor symlink can be recovered, then resolves strictly.
struct ReconcileGuestPathResult {
	std::filesystem::path real_name;
	bool                  read_only       = false;
	uint64_t              mount_id        = 0;
	std::shared_ptr<Common::ArchiveReader> archive_reader;
	bool                  resolved        = false;
};

static ReconcileGuestPathResult ReconcileRenameBackupsForGuestTarget(
    const char* path, bool allow_missing_directory = true) {
	ReconcileGuestPathResult result;
	if (path == nullptr || g_mount_points == nullptr) {
		return result;
	}
	bool                  read_only = false;
	uint64_t              mount_id  = 0;
	std::shared_ptr<Common::ArchiveReader> archive_reader;
	auto real_name = g_mount_points->ResolvePath(path, &read_only, allow_missing_directory, nullptr,
	                                             true, &mount_id, &archive_reader);
	if (real_name.empty()) {
		ReconcileRenameBackupsForGuestPath(path, {});
		real_name = g_mount_points->ResolvePath(path, &read_only, allow_missing_directory, nullptr,
		                                        true, &mount_id, &archive_reader);
	}
	if (!real_name.empty() && !read_only && !Common::IsArchivePath(real_name)) {
		ReconcileRenameBackupsForGuestPath(path, real_name);
	}
	// Strict re-resolution; read-only/archive qualification is the caller's responsibility.
	bool     resolved_read_only = false;
	uint64_t resolved_mount_id  = 0;
	std::shared_ptr<Common::ArchiveReader> resolved_archive_reader;
	auto resolved_real_name = g_mount_points->ResolvePath(
	    path, &resolved_read_only, false, nullptr, true, &resolved_mount_id,
	    &resolved_archive_reader);
	if (!real_name.empty() && !resolved_real_name.empty() &&
	    resolved_mount_id == mount_id) {
		result.real_name      = std::move(resolved_real_name);
		result.read_only      = resolved_read_only;
		result.mount_id       = resolved_mount_id;
		result.archive_reader = std::move(resolved_archive_reader);
		result.resolved       = true;
	}
	return result;
}

// Enforce that a target path is not blocked by unresolved recovery evidence that would be
// lost if the mutation removed or moved it. Returns false (and reports EIO) when blocked or
// when the recovery scan itself failed, since hidden evidence may exist.
static bool CheckUnresolvedRecoveryForMutation(
    const ReconcileRenameBackupsResult& scan,
    const std::filesystem::path&        directory,
    const std::filesystem::path&        host_target) {
	if (scan.scan_failed) {
		LOGF("\tRenameRecovery: refusing mutation of %s because recovery scan failed\n",
		     Common::PathToString(host_target).c_str());
		return false;
	}
	if (host_target.empty()) {
		return true;
	}
	if (UnresolvedRecoveryAffectsTarget(scan.unresolved, directory, host_target)) {
		LOGF("\tRenameRecovery: refusing mutation of %s while recovery evidence remains\n",
		     Common::PathToString(host_target).c_str());
		return false;
	}
	return true;
}

int KYTY_SYSV_ABI KernelStat(const char* path, FileStat* sb) {
	PRINT_NAME();

	if (path == nullptr || sb == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	LOGF("\t KernelStat: %s\n", path);

	// The guest root holds only mount points unless a root mount is configured.
	if (std::strcmp(path, "/") == 0) {
		std::shared_ptr<Common::ArchiveReader> root_archive_reader;
		const auto real_root = g_mount_points->ResolvePath(
		    path, nullptr, false, nullptr, true, nullptr, &root_archive_reader);
		if (real_root.empty()) {
			*sb = {.st_mode = 0040777u};
			return OK;
		}
		return StatHostPathInternal(real_root, sb, root_archive_reader);
	}

	const auto resolved = ReconcileRenameBackupsForGuestTarget(path);
	return StatHostPathInternal(resolved.resolved ? resolved.real_name : std::filesystem::path {},
	                            sb, resolved.archive_reader);
}

int KYTY_SYSV_ABI KernelFstat(int d, FileStat* sb) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EPERM;
	}

	if (sb == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	auto* file = g_files->GetFile(d);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	EXIT_IF(!file->opened);

	LOGF("\tKernelFstat: %s\n", Common::PathToString(file->real_name).c_str());

	FileStat stat {};
	stat.st_mode = 0000777u | (file->directory ? 0040000u : 0100000u);

	std::optional<Common::File::Times> times;

	if (file->special != SpecialFile::None) {
		stat.st_mode = 0020644u;
		SetStatSize(&stat, 0, false);
	} else if (!file->directory) {
		file->mutex.Lock();

		bool is_invalid = file->f.IsInvalid();
		auto size       = file->f.Size();
		times           = file->f.GetTimes();

		file->mutex.Unlock();

		if (is_invalid) {
			LOGF("\tfile is invalid\n");
			return KERNEL_ERROR_EIO;
		}

		SetStatSize(&stat, size, false);
	} else {
		file->mutex.Lock();
		times = file->f.GetTimes();
		if (!times) {
			times = Common::File::GetTimes(file->real_name);
		}
		file->mutex.Unlock();

		SetStatSize(&stat, file->dirents.size(), true);
	}

	SetStatTimes(&stat, times);
	*sb = stat;

	return OK;
}

int KYTY_SYSV_ABI KernelTruncate(const char* path, int64_t length) {
	PRINT_NAME();
	if (path == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}
	if (path[0] != '/' || length < 0) {
		return KERNEL_ERROR_EINVAL;
	}
	size_t component_length = 0;
	for (size_t i = 0; path[i] != '\0'; ++i) {
		if (i >= 1023) {
			return KERNEL_ERROR_ENAMETOOLONG;
		}
		if (path[i] == '/') {
			component_length = 0;
		} else if (++component_length > 255) {
			return KERNEL_ERROR_ENAMETOOLONG;
		}
	}
	if (IsRandomDevice(path)) {
		return OK;
	}
	// Permissive first pass (allow_missing_directory=true) resolves a directory-qualified
	// path whose staged directory symlink was hidden by an interrupted overwrite, reconcile
	// only writable non-archive paths, then resolve strictly so directory qualification and
	// read-only/archive rejection are still enforced.
	bool     read_only = false;
	uint64_t mount_id  = 0;
	std::shared_ptr<Common::ArchiveReader> archive_reader;
	auto     real_name = g_mount_points->ResolvePath(path, &read_only, true, nullptr, true,
	                                                 &mount_id, &archive_reader);
	if (real_name.empty()) {
		ReconcileRenameBackupsForGuestPath(path, {});
		real_name = g_mount_points->ResolvePath(path, &read_only, true, nullptr, true, &mount_id,
		                                        &archive_reader);
	}
	if (real_name.empty()) {
		return KERNEL_ERROR_ENOENT;
	}
	const auto reject_archive_target = [&]() -> std::optional<int> {
		if (!read_only && !Common::IsArchivePath(real_name)) {
			return std::nullopt;
		}
		const auto info = GetResolvedInfo(real_name, archive_reader);
		if (!info) {
			return KERNEL_ERROR_ENOENT;
		}
		return info->is_file ? KERNEL_ERROR_EROFS : KERNEL_ERROR_EISDIR;
	};
	if (!read_only && !Common::IsArchivePath(real_name)) {
		ReconcileRenameBackupsForGuestPath(path, real_name);
	}
	bool     resolved_read_only = false;
	uint64_t resolved_mount_id  = 0;
	std::shared_ptr<Common::ArchiveReader> resolved_archive_reader;
	real_name = g_mount_points->ResolvePath(path, &resolved_read_only, false, nullptr, true,
	                                        &resolved_mount_id, &resolved_archive_reader);
	if (real_name.empty() || resolved_mount_id != mount_id) {
		return KERNEL_ERROR_ENOENT;
	}
	read_only = resolved_read_only;
	archive_reader = std::move(resolved_archive_reader);
	if (const auto rejected = reject_archive_target()) {
		return *rejected;
	}

	std::error_code error;
	const auto      status = std::filesystem::status(real_name, error);
	if (!error) {
		if (!std::filesystem::exists(status)) {
			return KERNEL_ERROR_ENOENT;
		}
		if (std::filesystem::is_directory(status)) {
			return KERNEL_ERROR_EISDIR;
		}
		if (std::filesystem::is_regular_file(status)) {
			std::filesystem::resize_file(real_name, static_cast<uint64_t>(length), error);
		}
	}
	if (error) {
		switch (static_cast<std::errc>(error.default_error_condition().value())) {
			case std::errc::no_such_file_or_directory: return KERNEL_ERROR_ENOENT;
			case std::errc::not_a_directory: return KERNEL_ERROR_ENOTDIR;
			case std::errc::filename_too_long: return KERNEL_ERROR_ENAMETOOLONG;
			case std::errc::permission_denied: return KERNEL_ERROR_EACCES;
			case std::errc::read_only_file_system: return KERNEL_ERROR_EROFS;
			case std::errc::file_too_large: return KERNEL_ERROR_EFBIG;
			case std::errc::invalid_argument: return KERNEL_ERROR_EINVAL;
			case std::errc::no_space_on_device: return KERNEL_ERROR_ENOSPC;
			default: return KERNEL_ERROR_EIO;
		}
	}
	LOGF("\tTruncate (size = %" PRId64 ") file: %s\n", length,
	     Common::PathToString(real_name).c_str());
	return OK;
}

int KYTY_SYSV_ABI KernelFtruncate(int d, int64_t length) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	if (length < 0) {
		return KERNEL_ERROR_EINVAL;
	}

	if (::Libs::Network::Net::IsSocket(d)) {
		return KERNEL_ERROR_EINVAL;
	}

	auto* file = g_files->GetFile(d);

	if (file == nullptr || !file->opened) {
		return KERNEL_ERROR_EBADF;
	}

	if (!file->writable) {
		return KERNEL_ERROR_EBADF;
	}

	if (file->directory || file->special != SpecialFile::None) {
		return KERNEL_ERROR_EINVAL;
	}

	Common::LockGuard lock(file->mutex);

	if (file->f.IsInvalid() || !file->f.Truncate(static_cast<uint64_t>(length))) {
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tFtruncate (size = %" PRId64 ") file: %s\n", length,
	     Common::PathToString(file->real_name).c_str());

	return OK;
}

int KYTY_SYSV_ABI KernelFsync(int d) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	auto* file = g_files->GetFile(d);
	if (file == nullptr || !file->opened) {
		return KERNEL_ERROR_EBADF;
	}

	// Directories, devices and read-only descriptors have no written data to flush
	if (!file->writable || file->special != SpecialFile::None) {
		return OK;
	}

	Common::LockGuard lock(file->mutex);
	if (!file->f.Flush()) {
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tFsync: %s\n", Common::PathToString(file->real_name).c_str());
	return OK;
}

static ReconcileRenameBackupsResult CollectRenameRecoveryForMutation(
    const std::filesystem::path& target, const std::filesystem::path& mount_root) {
	if (!target.empty() && !mount_root.empty()) {
		return ReconcileRenameBackupAncestorsCollectLocked(target, mount_root);
	}
	return ReconcileRenameBackupsCollect(target.parent_path());
}

int KYTY_SYSV_ABI KernelUnlink(const char* path) {
	PRINT_NAME();

	if (path == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	bool                  read_only = false;
	std::filesystem::path mount_root;
	std::shared_ptr<Common::ArchiveReader> archive_reader;
	auto                  real_file_name = g_mount_points->ResolvePath(
	    path, &read_only, false, &mount_root, false, nullptr, &archive_reader);
	if (read_only || Common::IsArchivePath(real_file_name)) {
		return KERNEL_ERROR_EROFS;
	}

	std::lock_guard<std::mutex> mutation_lock(g_file_mutation_mutex);
	// Reconcile ancestors under the held lock and refresh the resolution if a staged ancestor
	// directory symlink replay changed it; at most three scans before giving up. Also refuse to
	// remove a target whose unresolved recovery record would lose its completion evidence.
	bool resolved_ready = false;
	for (int attempt = 0; attempt < 3 && !resolved_ready; ++attempt) {
		const auto recovery_scan = CollectRenameRecoveryForMutation(real_file_name, mount_root);
		if (!CheckUnresolvedRecoveryForMutation(recovery_scan, real_file_name.parent_path(),
		                                        real_file_name)) {
			return KERNEL_ERROR_EIO;
		}
		bool                  refreshed_read_only = false;
		std::filesystem::path refreshed_mount_root;
		std::shared_ptr<Common::ArchiveReader> refreshed_archive_reader;
		auto refreshed_name = g_mount_points->ResolvePath(
		    path, &refreshed_read_only, false, &refreshed_mount_root, false, nullptr,
		    &refreshed_archive_reader);
		if (refreshed_read_only || Common::IsArchivePath(refreshed_name)) {
			return KERNEL_ERROR_EROFS;
		}
		const bool resolution_changed = !SameHostPath(refreshed_name, real_file_name) ||
		                                !SameHostPath(refreshed_mount_root, mount_root);
		real_file_name = std::move(refreshed_name);
		mount_root     = std::move(refreshed_mount_root);
		read_only      = refreshed_read_only;
		archive_reader = std::move(refreshed_archive_reader);
		if (!resolution_changed) {
			resolved_ready = true;
		}
	}
	if (!resolved_ready) {
		return KERNEL_ERROR_EIO;
	}

	const bool      is_mount_root =
	    !mount_root.empty() &&
	    StripTrailingSeparators(real_file_name) == StripTrailingSeparators(mount_root);
	std::error_code link_error;
	const auto      link_status = std::filesystem::symlink_status(real_file_name, link_error);
	const bool      is_link =
	    !is_mount_root && !link_error && std::filesystem::is_symlink(link_status);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (is_link) {
		const DWORD attributes = ::GetFileAttributesW(real_file_name.wstring().c_str());
		if (attributes != INVALID_FILE_ATTRIBUTES &&
		    (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
			return KERNEL_ERROR_EPERM;
		}
	}
#endif

	const auto info = GetResolvedInfo(real_file_name, archive_reader);
	if (!info && !is_link) {
		return KERNEL_ERROR_ENOENT;
	}

	if (info && !info->is_file && !is_link) {
		return KERNEL_ERROR_EPERM;
	}

	auto* open_file = g_files->GetFile(real_file_name);
	bool  ok        = (open_file != nullptr && open_file->opened && !open_file->directory
	                       ? open_file->f.Unlink()
	                       : Common::File::DeleteFile(real_file_name));

	if (!ok) {
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tKernelUnlink: %s\n", path);

	return OK;
}

int KYTY_SYSV_ABI KernelRename(const char* from, const char* to) {
	PRINT_NAME();

	if (from == nullptr || to == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	bool                  from_read_only = false;
	bool                  to_read_only   = false;
	std::filesystem::path from_root;
	std::filesystem::path to_root;
	auto real_from =
	    g_mount_points->ResolvePath(from, &from_read_only, false, &from_root, false);
	auto real_to =
	    g_mount_points->ResolvePath(to, &to_read_only, false, &to_root, false);
	if (from_read_only || to_read_only || Common::IsArchivePath(real_from) ||
	    Common::IsArchivePath(real_to)) {
		return KERNEL_ERROR_EROFS;
	}
	auto normalized_from = StripTrailingSeparators(real_from);
	auto normalized_to   = StripTrailingSeparators(real_to);
	if ((!real_from.empty() && normalized_from == StripTrailingSeparators(from_root)) ||
	    (!real_to.empty() && normalized_to == StripTrailingSeparators(to_root))) {
		return KERNEL_ERROR_EBUSY;
	}

	// Serialize guest filesystem mutations and destination backup through cleanup.
	std::lock_guard<std::mutex> mutation_lock(g_file_mutation_mutex);
	InvalidateRenameRecoveryDirectory(real_from.parent_path());
	InvalidateRenameRecoveryDirectory(real_to.parent_path());
	// Reconcile both governing mounts (all existing ancestors up to each mount root) and
	// refuse to move or overwrite a target whose unresolved recovery record could not reach a
	// terminal state: renaming the destination away or another entry onto it would destroy the
	// only completion evidence. A writable mount can replay a staged ancestor directory
	// symlink whose restoration changes how either guest path resolves, so refresh both
	// resolutions under the held lock and rescan when they moved. At most three scans run
	// before giving up rather than looping on livelocked recovery state.
	const auto collect_recovery = [](const std::filesystem::path& host,
	                                 const std::filesystem::path& root) {
		if (!host.empty() && !root.empty()) {
			return ReconcileRenameBackupAncestorsCollectLocked(host, root);
		}
		return ReconcileRenameBackupsCollect(host.parent_path());
	};
	bool resolved_ready = false;
	for (int attempt = 0; attempt < 3 && !resolved_ready; ++attempt) {
		const auto recovery_scan_from = collect_recovery(real_from, from_root);
		const auto recovery_scan_to   = collect_recovery(real_to, to_root);
		if (!CheckUnresolvedRecoveryForMutation(recovery_scan_from, real_from.parent_path(),
		                                        real_from) ||
		    !CheckUnresolvedRecoveryForMutation(recovery_scan_to, real_to.parent_path(),
		                                        real_to)) {
			return KERNEL_ERROR_EIO;
		}

		bool                  refreshed_from_read_only = false;
		bool                  refreshed_to_read_only   = false;
		std::filesystem::path refreshed_from_root;
		std::filesystem::path refreshed_to_root;
		auto refreshed_from = g_mount_points->ResolvePath(
		    from, &refreshed_from_read_only, false, &refreshed_from_root, false);
		auto refreshed_to = g_mount_points->ResolvePath(
		    to, &refreshed_to_read_only, false, &refreshed_to_root, false);
		if (refreshed_from_read_only || refreshed_to_read_only ||
		    Common::IsArchivePath(refreshed_from) || Common::IsArchivePath(refreshed_to)) {
			return KERNEL_ERROR_EROFS;
		}
		const auto refreshed_normalized_from = StripTrailingSeparators(refreshed_from);
		const auto refreshed_normalized_to   = StripTrailingSeparators(refreshed_to);
		if ((!refreshed_from.empty() &&
		     refreshed_normalized_from == StripTrailingSeparators(refreshed_from_root)) ||
		    (!refreshed_to.empty() &&
		     refreshed_normalized_to == StripTrailingSeparators(refreshed_to_root))) {
			return KERNEL_ERROR_EBUSY;
		}
		const bool resolution_changed =
		    !SameHostPath(refreshed_from, real_from) ||
		    !SameHostPath(refreshed_to, real_to) ||
		    !SameHostPath(refreshed_from_root, from_root) ||
		    !SameHostPath(refreshed_to_root, to_root);
		real_from      = std::move(refreshed_from);
		real_to        = std::move(refreshed_to);
		from_root      = std::move(refreshed_from_root);
		to_root        = std::move(refreshed_to_root);
		normalized_from = refreshed_normalized_from;
		normalized_to   = refreshed_normalized_to;
		if (!resolution_changed) {
			resolved_ready = true;
		}
	}
	if (!resolved_ready) {
		return KERNEL_ERROR_EIO;
	}

	std::error_code from_error;
	const bool      from_is_link =
	    !real_from.empty() &&
	    std::filesystem::is_symlink(std::filesystem::symlink_status(real_from, from_error));
	if (real_to.empty() || (!from_is_link && !Common::File::IsFileExisting(real_from))) {
		return KERNEL_ERROR_ENOENT;
	}

	std::error_code to_error;
	const auto      to_status    = std::filesystem::symlink_status(real_to, to_error);
	const bool      to_is_link   = !to_error && std::filesystem::is_symlink(to_status);
	const bool      to_is_regular =
	    !to_error && to_status.type() == std::filesystem::file_type::regular;
	std::error_code equivalent_error;
	const bool      same_file =
	    !from_is_link && !to_is_link &&
	    std::filesystem::equivalent(real_from, real_to, equivalent_error) && !equivalent_error;
	if (normalized_from == normalized_to || same_file) {
		return OK;
	}

	Common::File::CreateDirectories(real_to.parent_path());

	const bool needs_staging = to_is_link || to_is_regular;
	sys_file_identity_t destination_identity {};
	const bool          destination_identity_known =
	    needs_staging && SysFileGetEntryIdentity(real_to, destination_identity);

	RenameDirSync dir_sync;
	bool          staging_sync_required = needs_staging;
	if (needs_staging) {
		dir_sync.to = SysFileOpenDirSync(real_to.parent_path());
		if (dir_sync.to != nullptr) {
			dir_sync.from = SysFileOpenDirSync(real_from.parent_path());
		}
		const bool required_handles_missing =
		    dir_sync.to == nullptr || dir_sync.from == nullptr;
		// Some host filesystems accept the write-access directory open but reject the
		// required directory flush (for example FlushFileBuffers returning
		// ERROR_INVALID_FUNCTION). Probe both required handles before deciding to stage so a
		// recovery record is never created where its required synchronization cannot succeed.
		const bool required_flush_failed =
		    !required_handles_missing &&
		    (!SysFileSyncDir(*dir_sync.to) || !SysFileSyncDir(*dir_sync.from));
		if (required_handles_missing || required_flush_failed) {
			if (dir_sync.to != nullptr) {
				SysFileCloseDirSync(dir_sync.to);
				dir_sync.to = nullptr;
			}
			if (dir_sync.from != nullptr) {
				SysFileCloseDirSync(dir_sync.from);
				dir_sync.from = nullptr;
			}
			// A parent may deny write access (and therefore directory flushing) while still
			// permitting file creation and renaming, or may accept a write handle but reject
			// directory flushes. Retry with optional sync handles, which cannot guarantee
			// durability, and do not stage a recovery record that requires required
			// synchronization.
			dir_sync.to = SysFileOpenDirSyncOptional(real_to.parent_path());
			if (dir_sync.to != nullptr) {
				dir_sync.from = SysFileOpenDirSyncOptional(real_from.parent_path());
			}
			if (dir_sync.to == nullptr || dir_sync.from == nullptr) {
				return KERNEL_ERROR_EIO;
			}
			staging_sync_required = false;
		}
	} else {
		dir_sync.to = SysFileOpenDirSyncOptional(real_to.parent_path());
		if (dir_sync.to == nullptr) {
			return KERNEL_ERROR_EIO;
		}
		dir_sync.from = SysFileOpenDirSyncOptional(real_from.parent_path());
		if (dir_sync.from == nullptr) {
			return KERNEL_ERROR_EIO;
		}
	}
	sys_file_identity_t source_identity {};
	const bool          source_identity_known = SysFileGetEntryIdentity(real_from, source_identity);
	// A host filesystem may change a file ID across a rename (for example FAT/exFAT on
	// Windows). Staging records the pre-rename identities and replay checks them strictly, so
	// an unstable identity can never be recorded safely; bypass staging and replace the
	// destination atomically instead. Unknown stable identities still fail closed below.
	const bool unstable_source_identity = source_identity_known && !source_identity.stable;
	const bool unstable_destination_identity =
	    destination_identity_known && !destination_identity.stable;
	// Staging requires both parents to be enumerable and opened with the required sync handle
	// so a restart can find and reconcile the recovery record. When they are not, replace the
	// destination atomically instead of creating a hidden intermediate state that cannot be
	// recovered.
	bool can_stage = needs_staging && staging_sync_required &&
	                 !unstable_source_identity && !unstable_destination_identity &&
	                 SysFileDirSyncEnumerable(*dir_sync.to) &&
	                 SysFileDirSyncEnumerable(*dir_sync.from);
	bool replace_without_staging = needs_staging && !can_stage;

	if (can_stage && !source_identity_known) {
		return KERNEL_ERROR_EIO;
	}
	if (can_stage && !destination_identity_known) {
		return KERNEL_ERROR_EIO;
	}
	const auto absolute_source = Common::ResolveRenameBindingDestination(real_from);
	if (can_stage && absolute_source.empty()) {
		return KERNEL_ERROR_EIO;
	}
	const std::string source_path_string =
	    Common::PathToString(can_stage ? absolute_source : real_from);
	const bool        cross_directory =
	    StripTrailingSeparators(real_from.parent_path()) !=
	    StripTrailingSeparators(real_to.parent_path());
	const uint64_t transaction_id = NextRenameTransactionId();
	const auto     serialize_recovery_metadata = [&](std::string_view     destination_name,
	                                                 RenameRecoveryState state,
	                                                 std::string_view    backup_claim = {}) {
		// The recovery metadata lives in the destination directory; record that directory's
		// identity so a later replay can translate a changed host st_dev. Follow a symlink
		// mount root so the real metadata directory identity is recorded.
		sys_file_identity_t dir_identity {};
		const bool dir_identity_known =
		    SysFileGetIdentity(real_to.parent_path(), dir_identity);
		return SerializeRenameRecoveryMetadata(
		    destination_name, source_path_string, state, source_identity_known, source_identity,
		    destination_identity_known, destination_identity, transaction_id, backup_claim,
		    dir_identity_known, dir_identity);
	};

	std::filesystem::path backup;
	std::filesystem::path backup_meta;
	std::filesystem::path backup_pointer;
	bool                  backup_created  = false;
	bool                  pointer_created = false;
	// Retire the staging record only when the namespace proves no staged backup artifact
	// remains. A no-replace link fallback can create the backup link and still report failure
	// when the source state is unknown; deleting the record then would orphan the hidden
	// backup with no metadata for replay to classify. When backup is present (or its status
	// is unknown) the record and pointer are kept so recovery can resolve it.
	const auto cleanup_staging_record_unless_artifact = [&]() {
		if (QueryPathEntry(backup) != PathEntryState::Absent) {
			return;
		}
		Common::File::DeleteFile(backup_meta);
		if (pointer_created) {
			Common::File::DeleteFile(backup_pointer);
		}
	};
	const auto rename_no_replace_checked = [&](const std::filesystem::path& src,
	                                           const std::filesystem::path& dst) {
		bool unsupported = false;
		if (Common::File::RenameFileNoReplace(src, dst, &unsupported)) {
			return true;
		}
		if (!unsupported) {
			return false;
		}
		// This host supports neither a native no-replace rename nor hard links (for example
		// FAT/exFAT). Guest operations are serialized by g_file_mutation_mutex, so only a
		// concurrent host process can race this absence check before the plain rename.
		if (PathEntryExists(dst)) {
			return false;
		}
		return Common::File::RenameFileReplace(src, dst);
	};
	if (can_stage) {
		for (uint64_t attempt = 0;; ++attempt) {
			const auto candidate = real_to.parent_path() /
			                       (".kyty-rename-" + std::to_string(attempt));
			const auto candidate_meta =
			    real_to.parent_path() / (candidate.filename().string() + ".meta");
			if (!PathEntryExists(candidate) && !PathEntryExists(candidate_meta)) {
				backup      = candidate;
				backup_meta = candidate_meta;
				break;
			}
		}
		const std::string meta_contents = serialize_recovery_metadata(
		    Common::PathToString(real_to.filename()), RenameRecoveryState::Staged);
		if (!ParseRenameRecoveryMetadata(meta_contents).has_value() ||
		    !WriteRenameRecoveryMetadata(backup_meta, meta_contents, *dir_sync.to)) {
			return KERNEL_ERROR_EIO;
		}
		if (cross_directory) {
			for (uint64_t attempt = 0;; ++attempt) {
				backup_pointer = real_from.parent_path() /
				                 (".kyty-rename-src-" + std::to_string(attempt) + ".meta");
				if (!PathEntryExists(backup_pointer)) {
					break;
				}
			}
			const auto absolute_backup_meta =
			    Common::ResolveRenameBindingDestination(backup_meta);
			if (absolute_backup_meta.empty()) {
				Common::File::DeleteFile(backup_meta);
				return KERNEL_ERROR_EIO;
			}
			const std::string pointer_contents = SerializeRenamePointer(
			    transaction_id, Common::PathToString(absolute_backup_meta));
			if (!ParseRenamePointer(pointer_contents).has_value() ||
			    !WriteRenameRecoveryMetadata(backup_pointer, pointer_contents, *dir_sync.from)) {
				Common::File::DeleteFile(backup_meta);
				return KERNEL_ERROR_EIO;
			}
			pointer_created = true;
		}
		sys_file_identity_t current_destination_identity {};
		if (!SysFileGetEntryIdentity(real_to, current_destination_identity) ||
		    current_destination_identity.device != destination_identity.device ||
		    current_destination_identity.inode != destination_identity.inode) {
			// The destination changed after classification, so do not move an entry that was
			// not the captured destination into the backup.
			LOGF("\tKernelRename: refusing staged backup of changed destination\n");
			Common::File::DeleteFile(backup_meta);
			if (pointer_created) {
				Common::File::DeleteFile(backup_pointer);
			}
			return KERNEL_ERROR_EIO;
		}
		bool stage_unsupported = false;
		if (!Common::File::RenameFileNoReplace(real_to, backup, &stage_unsupported)) {
			cleanup_staging_record_unless_artifact();
			if (!stage_unsupported) {
				return KERNEL_ERROR_EIO;
			}
			// No atomic no-replace primitive is available for this entry (for example a
			// directory rename or a filesystem without hard links). Drop the staging record
			// with the backup confirmed absent and continue through the checked replace path
			// below without creating an Installing record.
			if (QueryPathEntry(backup) != PathEntryState::Absent) {
				return KERNEL_ERROR_EIO;
			}
			can_stage               = false;
			replace_without_staging = true;
		} else {
			sys_file_identity_t backup_identity {};
			if (!SysFileGetEntryIdentity(backup, backup_identity) ||
			    !SameRenameIdentity(backup_identity, destination_identity,
			                        /*allow_unstable_identity=*/true)) {
				if (Common::File::RenameFileNoReplace(backup, real_to) &&
				    SysFileSyncDir(*dir_sync.to)) {
					cleanup_staging_record_unless_artifact();
				}
				LOGF("\tKernelRename: moved backup identity does not match destination\n");
				return KERNEL_ERROR_EIO;
			}
			if (!SysFileSyncDir(*dir_sync.to)) {
				if (Common::File::RenameFileNoReplace(backup, real_to) &&
				    SysFileSyncDir(*dir_sync.to)) {
					cleanup_staging_record_unless_artifact();
				}
				return KERNEL_ERROR_EIO;
			}
			backup_created = true;
		}
	}
	if (backup_created) {
		const std::string installing_meta = serialize_recovery_metadata(
		    Common::PathToString(real_to.filename()), RenameRecoveryState::Installing);
		if (!ParseRenameRecoveryMetadata(installing_meta).has_value() ||
		    !WriteRenameRecoveryMetadata(backup_meta, installing_meta, *dir_sync.to)) {
			if (Common::File::RenameFileNoReplace(backup, real_to) &&
			    SysFileSyncDir(*dir_sync.to)) {
				cleanup_staging_record_unless_artifact();
			}
			return KERNEL_ERROR_EIO;
		}
	}

	bool renamed = false;
	if (replace_without_staging) {
		sys_file_identity_t current_destination_identity {};
		if (SysFileGetEntryIdentity(real_to, current_destination_identity)) {
			if (!destination_identity_known ||
			    current_destination_identity.device != destination_identity.device ||
			    current_destination_identity.inode != destination_identity.inode) {
				// The destination was replaced after classification, or its original identity
				// could not be captured, so overwriting it would discard an unbacked-up entry.
				LOGF("\tKernelRename: refusing unstaged replacement of changed destination\n");
				return KERNEL_ERROR_EIO;
			}
			renamed = Common::File::RenameFileReplace(real_from, real_to);
		} else if (!PathEntryExists(real_to)) {
			// The destination disappeared after classification. Use a no-replace move so a
			// successor created after this check is not displaced.
			renamed = rename_no_replace_checked(real_from, real_to);
		} else {
			LOGF("\tKernelRename: unable to identify unstaged destination\n");
			return KERNEL_ERROR_EIO;
		}
	} else {
		if (can_stage) {
			sys_file_identity_t current_source_identity {};
			if (!SysFileGetEntryIdentity(real_from, current_source_identity) ||
			    current_source_identity.device != source_identity.device ||
			    current_source_identity.inode != source_identity.inode) {
				LOGF("\tKernelRename: refusing staged rename of changed source\n");
				if (backup_created && Common::File::RenameFileNoReplace(backup, real_to) &&
				    SysFileSyncDir(*dir_sync.to)) {
					cleanup_staging_record_unless_artifact();
				}
				return KERNEL_ERROR_EIO;
			}
		}
		renamed = rename_no_replace_checked(real_from, real_to);
	}
	if (!renamed) {
		if (backup_created) {
			const bool backup_restored =
			    Common::File::RenameFileNoReplace(backup, real_to) &&
			    SysFileSyncDir(*dir_sync.to);
			// The staged backup move is attempted only to restore the destination. When the
			// restore fails the backup name (or its absence) decides whether the record is
			// still needed: a present backup keeps the installing record for replay, while a
			// confirmed absent backup proves no staged artifact remains.
			if (backup_restored) {
				cleanup_staging_record_unless_artifact();
			}
		}
		return KERNEL_ERROR_EIO;
	}
	if (backup_created) {
		sys_file_identity_t moved_identity {};
		if (!SysFileGetEntryIdentity(real_to, moved_identity) ||
		    !SameRenameIdentity(moved_identity, source_identity,
		                        /*allow_unstable_identity=*/true)) {
			// The destination identity is unconfirmed or occupied by another entry (for
			// example a successor written by another authorized writer). Never move the
			// current destination back to the source here; retain the destination, backup
			// and Installing recovery record so later reconciliation restores or cleans up
			// only what the record authorizes.
			LOGF("\tKernelRename: moved source identity does not match destination\n");
			return KERNEL_ERROR_EIO;
		}
	}
	if (backup_created) {
		const std::string installed_meta = serialize_recovery_metadata(
		    Common::PathToString(real_to.filename()), RenameRecoveryState::Installed);
		if (!ParseRenameRecoveryMetadata(installed_meta).has_value() ||
		    !WriteRenameRecoveryMetadata(backup_meta, installed_meta, *dir_sync.to)) {
			// The rename is already applied; the installing record still lets reconciliation
			// discard the stale backup once it sees the source at the destination.
			LOGF("\tKernelRename: failed to mark recovery record installed\n");
		}
	}
	// The destination directory holds the newly installed name, so make it durable before
	// the source directory removal; the source is synced only after the destination succeeds.
	bool to_synced   = SysFileSyncDir(*dir_sync.to);
	bool from_synced = to_synced && SysFileSyncDir(*dir_sync.from);
	if (!to_synced || !from_synced) {
		// Retry once before giving up on durability; transient flush failures may clear.
		if (!to_synced) {
			to_synced = SysFileSyncDir(*dir_sync.to);
		}
		if (to_synced && !from_synced) {
			from_synced = SysFileSyncDir(*dir_sync.from);
		}
	}
	if (from_synced && to_synced) {
		// The rename is durable and the caller still owns any recovery record of this
		// transaction. A link-fallback move can have retained its duplicate temp (and binding)
		// when a directory sync failed mid-move even though it reported success; finish that
		// targeted cleanup now so a completed rename does not leave the sole duplicate temp
		// behind. Only fallback artifacts are reconciled: a full scan could replay this
		// transaction's own cross-directory pointer before the Committed/cleanup steps below.
		ReconcileRenameNoReplaceFallbackArtifacts(real_from.parent_path());
	}
	if (!from_synced || !to_synced) {
		LOGF("\tKernelRename: failed to sync renamed directories\n");

		if (replace_without_staging) {
			// The unstaged replacement has already discarded the previous destination and has
			// no rollback record. Report the applied rename as successful instead of returning
			// an error the guest cannot recover from; durability remains unconfirmed.
			LOGF("\tKernelRename: atomic replacement remains applied; durability is "
			     "unconfirmed\n");
		} else {
			bool destination_matches_source = true;
			if (source_identity_known) {
				sys_file_identity_t destination_identity {};
				destination_matches_source =
				    SysFileGetEntryIdentity(real_to, destination_identity) &&
				    SameRenameIdentity(destination_identity, source_identity,
				                       /*allow_unstable_identity=*/true);
			}
			bool rollback_ready = destination_matches_source;
			if (rollback_ready && backup_created) {
				// Publish a rollback-capable state before moving the installed destination back, so
				// a crash mid-rollback can restore the previous destination instead of treating the
				// move as a retired successor and discarding the backup.
				const std::string rollback_meta = serialize_recovery_metadata(
				    Common::PathToString(real_to.filename()),
				    RenameRecoveryState::RollingBack);
				rollback_ready =
				    ParseRenameRecoveryMetadata(rollback_meta).has_value() &&
				    WriteRenameRecoveryMetadata(backup_meta, rollback_meta, *dir_sync.to);
				if (!rollback_ready) {
					LOGF("\tKernelRename: failed to publish rollback recovery state; "
					     "leaving installed destination in place\n");
				}
			}
			if (rollback_ready && Common::File::RenameFileNoReplace(real_to, real_from)) {
				bool restored = !backup_created;
				if (backup_created) {
					if (destination_identity_known) {
						const auto claim_base_name = Common::PathToString(backup.filename());
						const auto record_claim    = [&](std::string_view claim_name) {
							const std::string claimed_meta = serialize_recovery_metadata(
							    Common::PathToString(real_to.filename()),
							    RenameRecoveryState::RollingBack, claim_name);
							return ParseRenameRecoveryMetadata(claimed_meta).has_value() &&
							       WriteRenameRecoveryMetadata(backup_meta, claimed_meta,
							                                   *dir_sync.to);
						};
						std::filesystem::path claimed_backup;
						PinnedRenameEntry     pinned_backup;
						// Isolate the backup under a freshly recorded hidden claim name and
						// pin a no-follow handle that still owns the original destination
						// identity before exposing it at the destination. Every terminal step
						// re-checks the pinned object, not only the claim name.
						if (ClaimRenameBackup(backup, claim_base_name,
						                      destination_identity_known, destination_identity,
						                      record_claim, claimed_backup,
						                      pinned_backup,
						                      /*allow_unstable_identity=*/true) ==
						    RenameBackupClaimResult::Claimed) {
							if (MovePinnedEntryNoReplace(claimed_backup, real_to,
							                             destination_identity,
							                             pinned_backup,
							                             /*allow_unstable_identity=*/true)) {
								restored = true;
							} else {
								// A concurrent successor took the destination; leave the
								// owned backup for replay instead of replacing it.
								if (PinnedEntryStillAtPath(pinned_backup, claimed_backup,
								                           destination_identity,
								                           /*allow_unstable_identity=*/true)) {
									RestoreClaimedBackupName(claimed_backup, backup,
									                         pinned_backup,
									                         destination_identity,
									                         /*allow_unstable_identity=*/true);
								}
							}
						} else {
							LOGF("\tKernelRename: backup identity unconfirmed during live "
							     "rollback; leaving destination vacant for recovery\n");
						}
					} else {
						LOGF("\tKernelRename: backup identity unknown during live rollback; "
						     "leaving destination vacant for recovery\n");
					}
				}
				if (restored && SysFileSyncDir(*dir_sync.from) && SysFileSyncDir(*dir_sync.to)) {
					if (backup_created) {
						cleanup_staging_record_unless_artifact();
					}
				}
				// On restore/sync failure the recovery record is already rollback-capable, so
				// replay restores the old destination from the backup.
				return KERNEL_ERROR_EIO;
			}
			if (!destination_matches_source) {
				LOGF("\tKernelRename: skipped sync-error rollback because destination "
				     "identity changed\n");
			}
			bool source_at_destination = !PathEntryExists(real_from) && PathEntryExists(real_to);
			if (source_at_destination && source_identity_known) {
				sys_file_identity_t destination_identity {};
				source_at_destination =
				    SysFileGetEntryIdentity(real_to, destination_identity) &&
				    SameRenameIdentity(destination_identity, source_identity,
				                       /*allow_unstable_identity=*/true);
			}
			if (source_at_destination) {
				LOGF("\tKernelRename: rollback failed after sync error; rename remains applied but "
				     "durability is unconfirmed\n");
			}
			return KERNEL_ERROR_EIO;
		}
	}
	if (backup_created) {
		const std::string committed_meta = serialize_recovery_metadata(
		    Common::PathToString(real_to.filename()), RenameRecoveryState::Committed);
		// The namespace move and installed record are already durable; if the committed marker
		// cannot be published, reconciliation finishes cleanup from the installed record.
		if (ParseRenameRecoveryMetadata(committed_meta).has_value() &&
		    WriteRenameRecoveryMetadata(backup_meta, committed_meta, *dir_sync.to)) {
			const auto claim_base_name = Common::PathToString(backup.filename());
			const auto record_claim    = [&](std::string_view claim_name) {
				const std::string claimed_meta = serialize_recovery_metadata(
				    Common::PathToString(real_to.filename()),
				    RenameRecoveryState::Committed, claim_name);
				return ParseRenameRecoveryMetadata(claimed_meta).has_value() &&
				       WriteRenameRecoveryMetadata(backup_meta, claimed_meta, *dir_sync.to);
			};
			const auto isolate_backup = [&](std::filesystem::path& claimed_path,
			                                PinnedRenameEntry& pinned) {
				return ClaimRenameBackup(backup, claim_base_name, destination_identity_known,
				                         destination_identity, record_claim, claimed_path,
				                         pinned, /*allow_unstable_identity=*/true);
			};
			if (RetireOwnedBackup(backup, destination_identity, isolate_backup,
			                      /*allow_unstable_identity=*/true)) {
				// Make the claim removal durable before deleting the recovery record so a
				// retained record never refers to an absent claim and a removed record never
				// leaves an unreclaimable hidden claim behind.
				if (!SysFileSyncDir(*dir_sync.to)) {
					LOGF("\tKernelRename: retaining recovery record after claim sync "
					     "failure\n");
				} else {
					ReconcileRenameNoReplaceFallbackArtifacts(real_to.parent_path());
					std::error_code remove_error;
					std::filesystem::remove(backup_meta, remove_error);
					if (pointer_created) {
						std::filesystem::remove(backup_pointer, remove_error);
					}
				}
			} else {
				// The rename already succeeded. Keep any substituted or unconfirmed backup and
				// its committed recovery metadata/pointer for later authorized handling.
				LOGF("\tKernelRename: retaining backup %s and recovery record after cleanup "
				     "failure\n",
				     Common::PathToString(backup).c_str());
			}
		} else {
			LOGF("\tKernelRename: failed to mark recovery record committed\n");
		}
	}

	LOGF("\tKernelRename: %s -> %s\n", from, to);

	return OK;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
// FILETIME counts 100 ns intervals from 1601-01-01; the Unix epoch is 11644473600 s later.
// Values outside the 64-bit FILETIME range are rejected instead of wrapping.
static bool UnixTimevalToFileTime(const KernelTimeval& value, FILETIME& result) {
	constexpr int64_t  EpochDelta     = 11644473600ll;
	constexpr uint64_t TicksPerSecond = 10000000ull;
	const int64_t      seconds        = value.tv_sec;
	if (seconds < -EpochDelta || seconds > INT64_MAX - EpochDelta) return false;
	const auto     since_epoch = static_cast<uint64_t>(seconds + EpochDelta);
	const uint64_t sub_ticks   = static_cast<uint64_t>(value.tv_usec) * 10ull;
	if (since_epoch > (UINT64_MAX - sub_ticks) / TicksPerSecond) return false;
	const uint64_t ticks = since_epoch * TicksPerSecond + sub_ticks;
	// Some hosts read a zero FILETIME as "leave unchanged"; reject the exact 1601 epoch so a
	// successful call always stores the requested value.
	if (ticks == 0) return false;
	result               = {};
	result.dwLowDateTime  = static_cast<DWORD>(ticks);
	result.dwHighDateTime = static_cast<DWORD>(ticks >> 32u);
	return true;
}

static int WindowsErrorToErrno(DWORD error) {
	switch (error) {
		case ERROR_FILE_NOT_FOUND:
		case ERROR_PATH_NOT_FOUND: return ENOENT;
		case ERROR_ACCESS_DENIED:
		case ERROR_SHARING_VIOLATION: return EACCES;
		case ERROR_DIRECTORY: return ENOTDIR;
		case ERROR_WRITE_PROTECT: return EROFS;
		case ERROR_INVALID_NAME: return EINVAL;
		case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
		default: return EIO;
	}
}
#endif

// stat readback converts host seconds to nanoseconds in an int64_t, so a value beyond that range
// would come back wrapped. Reject it before either timestamp changes.
static bool UnixTimevalFitsNanoseconds(const KernelTimeval& value) {
	constexpr uint64_t NanosPerSecond = 1000000000ull;
	if (value.tv_usec < 0 || value.tv_usec >= 1000000) {
		return false;
	}
	const auto extra = static_cast<uint64_t>(value.tv_usec) * 1000ull;
	if (value.tv_sec >= 0) {
		const auto limit = static_cast<uint64_t>(INT64_MAX) - extra;
		return static_cast<uint64_t>(value.tv_sec) <= limit / NanosPerSecond;
	}
	const auto magnitude = uint64_t {0} - static_cast<uint64_t>(value.tv_sec);
	const auto limit     = (uint64_t {1} << 63u) + extra;
	return magnitude <= limit / NanosPerSecond;
}

int KYTY_SYSV_ABI KernelUtimes(const char* path, const KernelTimeval* times) {
	PRINT_NAME();

	// FreeBSD validates the microseconds before it resolves the path.
	if (times != nullptr && (times[0].tv_usec < 0 || times[0].tv_usec >= 1000000 ||
	                         times[1].tv_usec < 0 || times[1].tv_usec >= 1000000)) {
		return KERNEL_ERROR_EINVAL;
	}
	if (path == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}
	if (path[0] == '\0') {
		return KERNEL_ERROR_ENOENT;
	}
	size_t component_length = 0;
	for (size_t i = 0; path[i] != '\0'; ++i) {
		if (i >= 1023) {
			return KERNEL_ERROR_ENAMETOOLONG;
		}
		if (path[i] == '/' || path[i] == '\\') {
			component_length = 0;
		} else if (++component_length > 255) {
			return KERNEL_ERROR_ENAMETOOLONG;
		}
	}

	// Permissive first pass (allow_missing_directory=true) lets a directory-qualified path
	// reach recovery when an interrupted overwrite staged its directory symlink away;
	// reconcile only writable non-archive paths, then resolve strictly before updating.
	bool                  read_only = false;
	std::filesystem::path mount_root;
	uint64_t              mount_id = 0;
	std::shared_ptr<Common::ArchiveReader> archive_reader;
	auto                  real_name = g_mount_points->ResolvePath(
	    path, &read_only, true, &mount_root, true, &mount_id, &archive_reader);
	if (real_name.empty()) {
		ReconcileRenameBackupsForGuestPath(path, {});
		real_name = g_mount_points->ResolvePath(path, &read_only, true, &mount_root, true,
		                                        &mount_id, &archive_reader);
	}
	if (real_name.empty()) {
		return KERNEL_ERROR_ENOENT;
	}
	const auto reject_archive_target = [&]() -> std::optional<int> {
		if (!read_only && !Common::IsArchivePath(real_name)) {
			return std::nullopt;
		}
		return GetResolvedInfo(real_name, archive_reader) ? KERNEL_ERROR_EROFS
		                                                  : KERNEL_ERROR_ENOENT;
	};
	if (!read_only && !Common::IsArchivePath(real_name)) {
		ReconcileRenameBackupsForGuestPath(path, real_name);
	}
	bool                  resolved_read_only = false;
	std::filesystem::path resolved_mount_root;
	uint64_t              resolved_mount_id = 0;
	std::shared_ptr<Common::ArchiveReader> resolved_archive_reader;
	real_name = g_mount_points->ResolvePath(path, &resolved_read_only, false, &resolved_mount_root,
	                                        true, &resolved_mount_id, &resolved_archive_reader);
	if (real_name.empty() || resolved_mount_id != mount_id) {
		return KERNEL_ERROR_ENOENT;
	}
	read_only      = resolved_read_only;
	mount_root     = std::move(resolved_mount_root);
	archive_reader = std::move(resolved_archive_reader);
	if (const auto rejected = reject_archive_target()) {
		return *rejected;
	}
	if (times != nullptr &&
	    (!UnixTimevalFitsNanoseconds(times[0]) || !UnixTimevalFitsNanoseconds(times[1]))) {
		return KERNEL_ERROR_EOVERFLOW;
	}

	int result = 0;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	// _wutime carries whole seconds and cannot open directories. SetFileTime takes 100 ns
	// values and a directory handle, so it keeps tv_usec and accepts directories.
	FILETIME access {};
	FILETIME modified {};
	if (times != nullptr) {
		if (!UnixTimevalToFileTime(times[0], access) ||
		    !UnixTimevalToFileTime(times[1], modified)) {
			return KERNEL_ERROR_EOVERFLOW;
		}
	}
	const HANDLE handle = ::CreateFileW(real_name.wstring().c_str(), FILE_WRITE_ATTRIBUTES,
	                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
	                                    nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		errno  = WindowsErrorToErrno(::GetLastError());
		result = -1;
	} else {
		std::vector<wchar_t> final_buffer(32768);
		const auto           final_length = ::GetFinalPathNameByHandleW(
		    handle, final_buffer.data(), static_cast<DWORD>(final_buffer.size()),
		    FILE_NAME_NORMALIZED);
		if (final_length == 0 || final_length >= final_buffer.size()) {
			errno  = final_length == 0 ? WindowsErrorToErrno(::GetLastError()) : ENAMETOOLONG;
			result = -1;
		} else {
			std::wstring final_path(final_buffer.data(), final_length);
			if (final_path.starts_with(L"\\\\?\\UNC\\")) {
				final_path = L"\\\\" + final_path.substr(8);
			} else if (final_path.starts_with(L"\\\\?\\")) {
				final_path = final_path.substr(4);
			}
			if (!IsHostPathWithinMount(std::filesystem::path(final_path), mount_root)) {
				errno  = WindowsErrorToErrno(ERROR_FILE_NOT_FOUND);
				result = -1;
			} else {
				if (times == nullptr) {
					// A null pointer leaves a time unchanged, so pass the current time
					// explicitly.
					::GetSystemTimeAsFileTime(&access);
					modified = access;
				}
				if (!::SetFileTime(handle, nullptr, &access, &modified)) {
					errno  = WindowsErrorToErrno(::GetLastError());
					result = -1;
				}
			}
		}
		::CloseHandle(handle);
	}
#else
	// Keep the containment check and timestamp update bound to the same open object.
#if defined(__APPLE__)
	int fd = ::open(real_name.c_str(), O_WRONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0 && (errno == EACCES || errno == EISDIR || errno == EPERM)) {
		fd = ::open(real_name.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	}
	if (fd < 0 && errno == EACCES) {
		// Event-only descriptors do not require data access permission.
		fd = ::open(real_name.c_str(), O_EVTONLY | O_CLOEXEC);
	}
#else
	const int fd = ::open(real_name.c_str(), O_PATH | O_CLOEXEC);
#endif
	if (fd < 0) {
		result = -1;
	} else {
		const auto target_path = GetDescriptorHostPath(fd);
		if (target_path.empty()) {
			const int error = errno != 0 ? errno : ENOENT;
			::close(fd);
			errno  = error;
			result = -1;
		} else if (!IsHostPathWithinMount(target_path, mount_root)) {
			::close(fd);
			errno  = ENOENT;
			result = -1;
		} else {
			struct timespec        ts[2] {};
			const struct timespec* native_times = nullptr;
			if (times != nullptr) {
				ts[0] = {static_cast<time_t>(times[0].tv_sec),
				         static_cast<long>(times[0].tv_usec) * 1000L};
				ts[1] = {static_cast<time_t>(times[1].tv_sec),
				         static_cast<long>(times[1].tv_usec) * 1000L};
				native_times = ts;
			}
#if defined(__APPLE__)
			result = ::futimens(fd, native_times);
#else
			result = ::utimensat(fd, "", native_times, AT_EMPTY_PATH);
			if (result != 0 && (errno == EINVAL || errno == ENOSYS)) {
				// Linux kernels before 5.8 reject AT_EMPTY_PATH for utimensat. Address the
				// verified descriptor through procfs so the update still targets that object.
				char proc_path[64] {};
				std::snprintf(proc_path, sizeof(proc_path), "/proc/self/fd/%d", fd);
				result = ::utimensat(AT_FDCWD, proc_path, native_times, 0);
			}
#endif
			const int error = result != 0 ? errno : 0;
			::close(fd);
			if (result != 0) {
				errno = error;
			}
		}
	}
#endif
	if (result != 0) {
		switch (static_cast<std::errc>(
		    std::error_code(errno, std::generic_category()).default_error_condition().value())) {
			case std::errc::no_such_file_or_directory: return KERNEL_ERROR_ENOENT;
			case std::errc::not_a_directory: return KERNEL_ERROR_ENOTDIR;
			case std::errc::permission_denied: return KERNEL_ERROR_EACCES;
			case std::errc::operation_not_permitted: return KERNEL_ERROR_EPERM;
			case std::errc::read_only_file_system: return KERNEL_ERROR_EROFS;
			case std::errc::invalid_argument: return KERNEL_ERROR_EINVAL;
			case std::errc::filename_too_long: return KERNEL_ERROR_ENAMETOOLONG;
			default: return KERNEL_ERROR_EIO;
		}
	}

	LOGF("\tKernelUtimes: %s\n", Common::PathToString(real_name).c_str());

	return OK;
}

int KYTY_SYSV_ABI KernelGetdirentries(int fd, char* buf, int nbytes, int64_t* basep) {
	PRINT_NAME();

	if (fd < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	if (buf == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	auto* file = g_files->GetFile(fd);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	if (!file->directory || nbytes < static_cast<int>(DIR_BLOCK_SIZE)) {
		return KERNEL_ERROR_EINVAL;
	}

	EXIT_IF(!file->opened);
	Common::LockGuard lock(file->mutex);
	if (file->dents_offset > file->dirents.size() || file->dents_offset % DIR_BLOCK_SIZE != 0) {
		return KERNEL_ERROR_EINVAL;
	}

	LOGF("\t dir    = %s\n"
	     "\t nbytes = %d\n"
	     "\t offset = %" PRIu64 "\n",
	     Common::PathToString(file->real_name).c_str(), nbytes, file->dents_offset);

	if (basep != nullptr) {
		*basep = static_cast<int64_t>(file->dents_offset);
	}
	return static_cast<int>(
	    ReadDirectory(file, buf, AlignDown(static_cast<uint64_t>(nbytes), DIR_BLOCK_SIZE)));
}

int KYTY_SYSV_ABI KernelGetdents(int fd, char* buf, int nbytes) {
	PRINT_NAME();

	return KernelGetdirentries(fd, buf, nbytes, nullptr);
}

int KYTY_SYSV_ABI KernelMkdir(const char* path, uint16_t mode) {
	PRINT_NAME();

	if (path == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	if (std::strlen(path) > 255) {
		return KERNEL_ERROR_ENAMETOOLONG;
	}

	LOGF("\t path = %s\n"
	     "\t mode = %04" PRIx16 "\n",
	     path, mode);

	bool                  read_only = false;
	std::filesystem::path mount_root;
	std::shared_ptr<Common::ArchiveReader> archive_reader;
	auto real_name =
	    g_mount_points->ResolvePath(path, &read_only, true, &mount_root, false, nullptr,
	                                &archive_reader);
	if (real_name.empty()) {
		ReconcileRenameBackupsForGuestPath(path, {});
		real_name = g_mount_points->ResolvePath(path, &read_only, true, &mount_root, false,
		                                         nullptr, &archive_reader);
	}
	if (real_name.empty()) {
		return KERNEL_ERROR_ENOENT;
	}
	if (Common::IsArchivePath(real_name)) {
		if (GetResolvedInfo(real_name, archive_reader)) {
			return KERNEL_ERROR_EEXIST;
		}
		return KERNEL_ERROR_EROFS;
	}

	std::lock_guard<std::mutex> mutation_lock(g_file_mutation_mutex);
	if (!read_only) {
		bool resolved_ready = false;
		for (int attempt = 0; attempt < 3 && !resolved_ready; ++attempt) {
			const auto recovery_scan =
			    CollectRenameRecoveryForMutation(real_name, mount_root);
			if (!CheckUnresolvedRecoveryForMutation(recovery_scan, real_name.parent_path(),
			                                        real_name)) {
				return KERNEL_ERROR_EIO;
			}
			bool                  refreshed_read_only = false;
			std::filesystem::path refreshed_mount_root;
			std::shared_ptr<Common::ArchiveReader> refreshed_archive_reader;
			auto refreshed_name = g_mount_points->ResolvePath(
			    path, &refreshed_read_only, true, &refreshed_mount_root, false, nullptr,
			    &refreshed_archive_reader);
			if (refreshed_name.empty()) {
				return KERNEL_ERROR_ENOENT;
			}
			if (Common::IsArchivePath(refreshed_name)) {
				if (GetResolvedInfo(refreshed_name, refreshed_archive_reader)) {
					return KERNEL_ERROR_EEXIST;
				}
				return KERNEL_ERROR_EROFS;
			}
			const bool resolution_changed = !SameHostPath(refreshed_name, real_name) ||
			                                !SameHostPath(refreshed_mount_root, mount_root);
			real_name      = std::move(refreshed_name);
			mount_root     = std::move(refreshed_mount_root);
			read_only      = refreshed_read_only;
			archive_reader = std::move(refreshed_archive_reader);
			if (!resolution_changed) {
				resolved_ready = true;
			}
		}
		if (!resolved_ready) {
			return KERNEL_ERROR_EIO;
		}
	}

	std::error_code link_error;
	if (std::filesystem::is_symlink(std::filesystem::symlink_status(real_name, link_error))) {
		return KERNEL_ERROR_EEXIST;
	}

	if (GetResolvedInfo(real_name, archive_reader)) {
		return KERNEL_ERROR_EEXIST;
	}
	if (read_only) {
		return KERNEL_ERROR_EROFS;
	}

	return Common::File::CreateDirectory(real_name) ? OK : KERNEL_ERROR_EIO;
}

int KYTY_SYSV_ABI KernelRmdir(const char* path) {
	PRINT_NAME();

	if (path == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (std::strlen(path) > 255) {
		return KERNEL_ERROR_ENAMETOOLONG;
	}

	LOGF("\t path = %s\n", path);

	// Normalization removes "." and resolves "..", so check the raw terminal component.
	std::string raw = Common::FixFilenameSlash(path);
	while (raw.size() > 1 && raw.back() == '/') {
		raw.pop_back();
	}
	const auto             slash = raw.rfind('/');
	const std::string_view last  = slash == std::string::npos ? std::string_view(raw)
	                                                          : std::string_view(raw).substr(slash + 1);
	if (last == "." || last == "..") {
		return KERNEL_ERROR_EINVAL;
	}

	// Resolve before the mount-point busy check so a canceled missing component (for example
	// "/missing/../savedata0") reports ENOENT instead of EBUSY.
	bool       read_only = false;
	std::filesystem::path mount_root;
	std::shared_ptr<Common::ArchiveReader> archive_reader;
	auto real_name = g_mount_points->ResolvePath(path, &read_only, true, &mount_root,
	                                               false, nullptr, &archive_reader);
	if (real_name.empty()) {
		ReconcileRenameBackupsForGuestPath(path, {});
		real_name = g_mount_points->ResolvePath(path, &read_only, true, &mount_root, false,
		                                         nullptr, &archive_reader);
	}
	if (real_name.empty()) {
		return KERNEL_ERROR_ENOENT;
	}

	// The busy check uses the resolved mount root, not the lexical guest path: a symlink
	// followed by ".." can resolve inside an outer mount while the lexical spelling matches an
	// unrelated nested mount point. ResolvePath reported the final mount that governs
	// real_name, so real_name is a mount root exactly when it equals that mount's root.
	if (!mount_root.empty() && SameHostPath(real_name, mount_root)) {
		return KERNEL_ERROR_EBUSY;
	}

	if (read_only || Common::IsArchivePath(real_name)) {
		return KERNEL_ERROR_EROFS;
	}

	std::lock_guard<std::mutex> mutation_lock(g_file_mutation_mutex);
	// Reconcile ancestors under the held lock and refresh the resolution if a staged ancestor
	// directory symlink replay changed it; at most three scans before giving up. Also refuse to
	// remove a directory whose unresolved recovery record would lose its completion evidence
	// (for example a foreign Installing destination or a sole-link no-replace fallback temp
	// name inside it).
	bool resolved_ready = false;
	for (int attempt = 0; attempt < 3 && !resolved_ready; ++attempt) {
		const auto recovery_scan = CollectRenameRecoveryForMutation(real_name, mount_root);
		if (!CheckUnresolvedRecoveryForMutation(recovery_scan, real_name.parent_path(),
		                                        real_name)) {
			return KERNEL_ERROR_EIO;
		}
		bool                  refreshed_read_only = false;
		std::filesystem::path refreshed_mount_root;
		std::shared_ptr<Common::ArchiveReader> refreshed_archive_reader;
		auto refreshed_name = g_mount_points->ResolvePath(
		    path, &refreshed_read_only, false, &refreshed_mount_root, false, nullptr,
		    &refreshed_archive_reader);
		if (refreshed_name.empty()) {
			return KERNEL_ERROR_ENOENT;
		}
		if (!refreshed_mount_root.empty() &&
		    SameHostPath(refreshed_name, refreshed_mount_root)) {
			return KERNEL_ERROR_EBUSY;
		}
		if (refreshed_read_only || Common::IsArchivePath(refreshed_name)) {
			return KERNEL_ERROR_EROFS;
		}
		const bool resolution_changed = !SameHostPath(refreshed_name, real_name) ||
		                                !SameHostPath(refreshed_mount_root, mount_root);
		real_name      = std::move(refreshed_name);
		mount_root     = std::move(refreshed_mount_root);
		read_only      = refreshed_read_only;
		archive_reader = std::move(refreshed_archive_reader);
		if (!resolution_changed) {
			resolved_ready = true;
		}
	}
	if (!resolved_ready) {
		return KERNEL_ERROR_EIO;
	}

	std::error_code link_error;
	if (std::filesystem::is_symlink(std::filesystem::symlink_status(real_name, link_error))) {
		return KERNEL_ERROR_ENOTDIR;
	}

	const auto info = GetResolvedInfo(real_name, archive_reader);
	if (!info) {
		return KERNEL_ERROR_ENOENT;
	}

	if (info->is_file) {
		return KERNEL_ERROR_ENOTDIR;
	}

	const auto inner_recovery_scan = ReconcileRenameBackupsCollect(real_name);
	if (!CheckUnresolvedRecoveryForMutation(inner_recovery_scan, real_name, real_name)) {
		return KERNEL_ERROR_EIO;
	}

	std::error_code error;
	if (!std::filesystem::remove(real_name, error)) {
		return error == std::errc::directory_not_empty ? KERNEL_ERROR_ENOTEMPTY : KERNEL_ERROR_EIO;
	}

	return OK;
}

int KYTY_SYSV_ABI KernelCheckReachability(const char* path) {
	PRINT_NAME();

	if (path == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	if (std::strlen(path) > 255) {
		return KERNEL_ERROR_ENAMETOOLONG;
	}

	LOGF("\t KernelCheckReachability: %s\n", path);

	std::string mounted_path = std::string(path);

	if (IsRandomDevice(mounted_path)) {
		return OK;
	}

	// Permissive first pass (allow_missing_directory=true) recovers a directory-qualified
	// path whose staged directory symlink was hidden, reconcile only writable non-archive
	// host paths (including pending ancestors inside that mount), then always resolve
	// strictly outside the writable gate so read-only and archive qualification is kept.
	bool     read_only = false;
	uint64_t mount_id  = 0;
	std::shared_ptr<Common::ArchiveReader> archive_reader;
	auto     real_name = g_mount_points->ResolvePath(mounted_path, &read_only, true, nullptr,
	                                                 true, &mount_id, &archive_reader);
	if (real_name.empty()) {
		ReconcileRenameBackupsForGuestPath(mounted_path, {});
		real_name = g_mount_points->ResolvePath(mounted_path, &read_only, true, nullptr, true,
		                                        &mount_id, &archive_reader);
	}
	if (!real_name.empty() && !read_only && !Common::IsArchivePath(real_name)) {
		ReconcileRenameBackupsForGuestPath(mounted_path, real_name);
	}
	bool     resolved_read_only = false;
	uint64_t resolved_mount_id  = 0;
	std::shared_ptr<Common::ArchiveReader> resolved_archive_reader;
	auto     resolved_real_name =
	    g_mount_points->ResolvePath(mounted_path, &resolved_read_only, false, nullptr, true,
	                                &resolved_mount_id, &resolved_archive_reader);
	if (resolved_real_name.empty() || resolved_mount_id != mount_id) {
		real_name.clear();
		archive_reader.reset();
	} else {
		real_name = std::move(resolved_real_name);
		read_only = resolved_read_only;
		archive_reader = std::move(resolved_archive_reader);
	}

	return GetResolvedInfo(real_name, archive_reader) ? OK : KERNEL_ERROR_ENOENT;
}

} // namespace Libs::LibKernel::FileSystem
