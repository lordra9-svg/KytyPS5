#include "common/common.h"

#if KYTY_PLATFORM != KYTY_PLATFORM_LINUX
// #error "KYTY_PLATFORM != KYTY_PLATFORM_LINUX"
#else

#include "common/platform/sysFileIO.h"
#include "common/renameRecovery.h"

#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <random>
#include <sys/stat.h>
#if defined(__APPLE__)
#include <stdio.h>
#include <strings.h>
#include <sys/mount.h>
#else
#include <sys/syscall.h>
#include <sys/vfs.h>
#endif
#include <string>
#include <system_error>
#include <unistd.h>

#ifndef MSDOS_SUPER_MAGIC
#define MSDOS_SUPER_MAGIC 0x4d44
#endif
#ifndef EXFAT_SUPER_MAGIC
#define EXFAT_SUPER_MAGIC 0x2011BAB0
#endif

#if defined(__APPLE__)
#ifndef SYNC_VOLUME_FULLSYNC
#define SYNC_VOLUME_FULLSYNC 0x01
#endif
#ifndef SYNC_VOLUME_WAIT
#define SYNC_VOLUME_WAIT 0x02
#endif
extern "C" int sync_volume_np(const char* path, int flags);
#endif

// NOLINTNEXTLINE(readability-identifier-naming)
struct sys_file_t {
	FILE* f;
	// A pinned no-follow handle is an O_PATH descriptor, which fopen/fdopen cannot wrap.
	int pinned_fd;
};

// NOLINTNEXTLINE(readability-identifier-naming)
struct sys_dir_sync_t {
	int         fd;
	bool        sync_filesystem;
	std::string sync_path;
	bool        optional;
};

// Darwin uses BSD timestamp member names.
#if defined(__APPLE__)
#define KYTY_STAT_ATIME_NS(st) ((st).st_atimespec.tv_nsec)
#define KYTY_STAT_MTIME_NS(st) ((st).st_mtimespec.tv_nsec)
#else
#define KYTY_STAT_ATIME_NS(st) ((st).st_atim.tv_nsec)
#define KYTY_STAT_MTIME_NS(st) ((st).st_mtim.tv_nsec)
#endif

static std::filesystem::path get_internal_name(const std::filesystem::path& name) {
	return name.empty() || name.is_absolute() ? name : (std::filesystem::path(".") / name);
}

void SysFileRead(void* data, uint32_t size, sys_file_t& f, uint32_t* bytes_read) {
	size_t r = fread(data, 1, size, f.f);
	if (bytes_read != nullptr) {
		*bytes_read = r;
	}
}

void SysFileWrite(const void* data, uint32_t size, sys_file_t& f, uint32_t* bytes_written) {
	size_t w = fwrite(data, 1, size, f.f);
	if (bytes_written != nullptr) {
		*bytes_written = w;
	}
}

static sys_file_t* OpenHostFile(const std::filesystem::path& file_name, const char* mode) {
	FILE* f = fopen(get_internal_name(file_name).c_str(), mode);
	if (f == nullptr) {
		return nullptr;
	}
	// Independent handles must observe writes and truncation immediately.
	setvbuf(f, nullptr, _IONBF, 0);
	return new sys_file_t {f, -1};
}

sys_file_t* SysFileCreate(const std::filesystem::path& file_name) {
	auto* ret = OpenHostFile(file_name, "w+");
	if (ret == nullptr) {
		printf("can't create file: %s\n", file_name.c_str());
	}
	return ret;
}

sys_file_t* SysFileCreateExclusive(const std::filesystem::path& file_name) {
	auto real_name = get_internal_name(file_name);
	int  fd = open(real_name.string().c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
	if (fd < 0) {
		return nullptr;
	}
	FILE* f = fdopen(fd, "w");
	if (f == nullptr) {
		unlink(real_name.string().c_str());
		close(fd);
		return nullptr;
	}
	setvbuf(f, nullptr, _IONBF, 0);
	return new sys_file_t {f, -1};
}

sys_file_t* SysFileOpenR(const std::filesystem::path& file_name) {
	return OpenHostFile(file_name, "r");
}

sys_file_t* SysFileOpenW(const std::filesystem::path& file_name) {
	return OpenHostFile(file_name, "r+");
}

sys_file_t* SysFileOpenRw(const std::filesystem::path& file_name) {
	return OpenHostFile(file_name, "r+");
}

sys_file_t* SysFileOpenDir(const std::filesystem::path& file_name) {
	// O_DIRECTORY keeps a regular file from being taken as the directory handle, and the open
	// descriptor keeps the timestamps readable after the pathname is replaced.
	int fd = open(get_internal_name(file_name).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		return nullptr;
	}
	FILE* f = fdopen(fd, "r");
	if (f == nullptr) {
		close(fd);
		return nullptr;
	}
	return new sys_file_t {f, -1};
}

sys_file_t* SysFileOpenNoFollow(const std::filesystem::path& path) {
	// Pin the directory entry itself without following a final symbolic link or requiring read
	// permission. The descriptor cannot be wrapped by fdopen, so it is kept directly and only
	// handle identity/close operations use it.
	const auto name = get_internal_name(path);
#if defined(__linux__)
	// O_PATH opens the directory entry itself and permits regular files, symbolic links and
	// directories without following a final symlink or needing read permission.
	const int fd = open(name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
#elif defined(__APPLE__)
	// macOS has no O_PATH. O_EVTONLY opens the entry for monitoring without requiring read
	// permission; O_SYMLINK opens the final symbolic link itself instead of its target. A
	// non-throwing lstat decides which one is needed. This branch is not validated on the
	// Linux build host.
	struct stat link_info {};
	const bool  is_link = lstat(name.c_str(), &link_info) == 0 && S_ISLNK(link_info.st_mode);
	const int   flags   = is_link ? (O_SYMLINK | O_CLOEXEC) : (O_EVTONLY | O_NOFOLLOW | O_CLOEXEC);
	const int   fd      = open(name.c_str(), flags);
#else
	// Unsupported host without O_PATH or O_EVTONLY: refuse to follow a final symbolic link and
	// require read permission as a conservative fallback.
	const int fd = open(name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
#endif
	if (fd < 0) {
		return nullptr;
	}
	return new sys_file_t {nullptr, fd};
}

void SysFileClose(sys_file_t* f) {
	if (f->pinned_fd >= 0) {
		close(f->pinned_fd);
	} else if (f->f != nullptr) {
		fclose(f->f);
	}
	delete f;
}

uint64_t SysFileSize(sys_file_t& f) {
	// Preserve sizes above 4 GiB.
	const off_t pos = ftello(f.f);
	if (pos < 0) {
		return 0;
	}
	if (fseeko(f.f, 0, SEEK_END) != 0) {
		return 0;
	}
	const off_t size = ftello(f.f);
	fseeko(f.f, pos, SEEK_SET);
	return (size < 0 ? 0 : static_cast<uint64_t>(size));
}

// FAT/exFAT inode numbers are assigned at inode build time on Linux (and file IDs may change
// across a rename on Windows), so staging cannot record stable identities there. If the
// filesystem query fails, keep the conservative stable=true behavior.
#if defined(__linux__)
static bool IsUnstableIdentityFilesystemType(uint64_t type) {
	return type == static_cast<uint64_t>(MSDOS_SUPER_MAGIC) ||
	       type == static_cast<uint64_t>(EXFAT_SUPER_MAGIC);
}
#endif

#if defined(__APPLE__)
static bool IsUnstableIdentityFilesystemName(const char* name) {
	return name != nullptr &&
	       (strcasecmp(name, "msdos") == 0 || strcasecmp(name, "exfat") == 0 ||
	        strcasecmp(name, "fat") == 0);
}
#endif

static bool PathHasUnstableIdentityFilesystem(const std::string& path) {
#if defined(__linux__) || defined(__APPLE__)
	struct statfs info {};
	if (statfs(path.c_str(), &info) != 0) {
		return false;
	}
#if defined(__linux__)
	return IsUnstableIdentityFilesystemType(static_cast<uint64_t>(info.f_type));
#else
	return IsUnstableIdentityFilesystemName(info.f_fstypename);
#endif
#else
	(void)path;
	return false;
#endif
}

static bool FdHasUnstableIdentityFilesystem(int fd) {
#if defined(__linux__) || defined(__APPLE__)
	struct statfs info {};
	if (fstatfs(fd, &info) != 0) {
		return false;
	}
#if defined(__linux__)
	return IsUnstableIdentityFilesystemType(static_cast<uint64_t>(info.f_type));
#else
	return IsUnstableIdentityFilesystemName(info.f_fstypename);
#endif
#else
	(void)fd;
	return false;
#endif
}

bool SysFileGetIdentity(const std::filesystem::path& path, sys_file_identity_t& out) {
	const auto real_name = get_internal_name(path).string();
	struct stat s {};
	if (0 != stat(real_name.c_str(), &s)) {
		return false;
	}
	out.device = static_cast<uint64_t>(s.st_dev);
	out.inode  = static_cast<uint64_t>(s.st_ino);
	out.stable = !PathHasUnstableIdentityFilesystem(real_name);
	return true;
}

bool SysFileGetEntryIdentity(const std::filesystem::path& path, sys_file_identity_t& out) {
	const auto real_name = get_internal_name(path).string();
	struct stat s {};
	if (0 != lstat(real_name.c_str(), &s)) {
		return false;
	}
	out.device = static_cast<uint64_t>(s.st_dev);
	out.inode  = static_cast<uint64_t>(s.st_ino);
	out.stable = !PathHasUnstableIdentityFilesystem(real_name);
	return true;
}

static int sys_file_fd(const sys_file_t& f) {
	return f.pinned_fd >= 0 ? f.pinned_fd : fileno(f.f);
}

bool SysFileGetIdentity(sys_file_t& f, sys_file_identity_t& out) {
	struct stat s {};
	if (0 != fstat(sys_file_fd(f), &s)) {
		return false;
	}
	out.device = static_cast<uint64_t>(s.st_dev);
	out.inode  = static_cast<uint64_t>(s.st_ino);
	out.stable = !FdHasUnstableIdentityFilesystem(sys_file_fd(f));
	return true;
}

bool SysFileGetInfo(const std::filesystem::path& name, bool* is_file, uint64_t* size) {
	const auto  path = get_internal_name(name);
	struct stat info {};
	if (stat(path.c_str(), &info) != 0) {
		return false;
	}
	*is_file = !S_ISDIR(info.st_mode);
	*size    = *is_file ? static_cast<uint64_t>(info.st_size) : 0;
	return true;
}

bool SysFileTruncate(sys_file_t& f, uint64_t size) {
	// Flush before resizing and restore the caller's position.
	const auto position = ftell(f.f);
	fflush(f.f);
	const bool ok = (ftruncate(fileno(f.f), static_cast<off_t>(size)) == 0);
	if (position >= 0) {
		fseek(f.f, position, SEEK_SET);
	}
	return ok;
}

bool SysFileUnlink(sys_file_t& /*f*/, const std::filesystem::path& name) {
	return SysFileDeleteFile(name);
}

bool SysFileUnlinkHandle(sys_file_t& /*f*/) {
	// Linux has no unlink-by-fd (unlinkat with AT_EMPTY_PATH returns EINVAL), even for
	// O_PATH descriptors. Callers must verify the pinned handle identity and then act on a
	// freshly checked pathname.
	return false;
}

bool SysFileRenameHandleNoReplace(sys_file_t& /*f*/, const std::filesystem::path& /*dst*/) {
	// Linux has no rename-by-fd and renameat2 rejects /proc/self/fd paths as sources.
	return false;
}

bool SysFileSeek(sys_file_t& f, uint64_t offset) {
	return fseek(f.f, static_cast<int64_t>(offset), SEEK_SET) == 0;
}

uint64_t SysFileTell(sys_file_t& f) {
	return ftell(f.f);
}

bool SysFileCreateDirectory(const std::filesystem::path& path) {
	auto real_name     = get_internal_name(path);
	auto real_name_str = real_name.string();

	mode_t m = S_IRWXU | S_IRWXG | S_IRWXO; // NOLINT

	int r = mkdir(real_name_str.c_str(), m);

	if (r != 0) {
		int e = errno;
		if (e == EEXIST) {
			printf("mkdir(%s, %" PRIx32 ") failed: The named file exists\n", real_name_str.c_str(),
			       static_cast<uint32_t>(m));
		} else {
			printf("mkdir(%s, %" PRIx32 ") failed: %d\n", real_name_str.c_str(),
			       static_cast<uint32_t>(m), e);
			return false;
		}
	}

	return true;
}

bool SysFileDeleteFile(const std::filesystem::path& name) {
	auto real_name     = get_internal_name(name);
	auto real_name_str = real_name.string();

	return 0 == unlink(real_name_str.c_str());
}

bool SysFileFlush(sys_file_t& f) {
	return fflush(f.f) == 0 && fsync(fileno(f.f)) == 0;
}

SysFileTimeStruct SysFileGetLastWriteTimeUtc(const std::filesystem::path& name) {
	SysFileTimeStruct r {};

	auto real_name     = get_internal_name(name);
	auto real_name_str = real_name.string();

	struct stat s {};

	if (0 != stat(real_name_str.c_str(), &s)) {
		r.is_invalid = true;
	} else {
		r.is_invalid = false;
		r.time       = s.st_mtime;
		r.nanos      = KYTY_STAT_MTIME_NS(s);
	}

	return r;
}

void SysFileGetLastAccessAndWriteTimeUtc(const std::filesystem::path& name, SysFileTimeStruct& a,
                                         SysFileTimeStruct& w) {
	auto real_name     = get_internal_name(name);
	auto real_name_str = real_name.string();

	struct stat s {};

	if (0 != stat(real_name_str.c_str(), &s)) {
		a.is_invalid = true;
		w.is_invalid = true;
	} else {
		a.is_invalid = false;
		w.is_invalid = false;
		a.time       = s.st_atime;
		a.nanos      = KYTY_STAT_ATIME_NS(s);
		w.time       = s.st_mtime;
		w.nanos      = KYTY_STAT_MTIME_NS(s);
	}
}

void SysFileGetLastAccessAndWriteTimeUtc(sys_file_t& f, SysFileTimeStruct& a,
                                         SysFileTimeStruct& w) {
	struct stat s {};

	const bool ok = (0 == fstat(fileno(f.f), &s));

	a.is_invalid = w.is_invalid = !ok;

	if (ok) {
		a.time  = s.st_atime;
		a.nanos = KYTY_STAT_ATIME_NS(s);
		w.time  = s.st_mtime;
		w.nanos = KYTY_STAT_MTIME_NS(s);
	}
}

// Keep "." and ".." to match FindFirstFileW.
bool SysFileGetDents(const std::filesystem::path& path, std::vector<sys_dir_entry_t>& out) {
	auto real_path = get_internal_name(path);
	auto real_name = real_path.string();

	int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
#ifdef O_NOATIME
	flags |= O_NOATIME;
#endif
	int fd = open(real_name.c_str(), flags);
#ifdef O_NOATIME
	if (fd < 0 && errno == EPERM) {
		fd = open(real_name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	}
#endif
	if (fd < 0) {
		return false;
	}
	DIR* dir = fdopendir(fd);
	if (dir == nullptr) {
		close(fd);
		return false;
	}

	bool ok = true;
	for (;;) {
		errno = 0;
		const dirent* entry = readdir(dir);
		if (entry == nullptr) {
			// Only the readdir that ends the stream decides the status; a failed
			// metadata lookup for a single entry must not fail the listing.
			ok = errno == 0;
			break;
		}
		sys_dir_entry_t r {};

		r.name = entry->d_name;

		if (entry->d_type == DT_UNKNOWN) {
			// Some filesystems do not populate d_type.
			struct stat s {};
			r.is_file = 0 == lstat((real_path / r.name).string().c_str(), &s) && S_ISREG(s.st_mode);
		} else {
			r.is_file = entry->d_type != DT_DIR;
		}

		out.push_back(r);
	}

	closedir(dir);
	return ok;
}

// Enumerate the directory the open descriptor already refers to, so a pathname that was
// replaced after the open does not change the listing.
bool SysFileGetDents(sys_file_t& f, std::vector<sys_dir_entry_t>& out) {
	const int fd = dup(fileno(f.f));
	if (fd < 0) {
		return false;
	}
	if (lseek(fd, 0, SEEK_SET) < 0) {
		close(fd);
		return false;
	}
	DIR* dir = fdopendir(fd);
	if (dir == nullptr) {
		close(fd);
		return false;
	}
	bool ok = true;
	for (;;) {
		errno = 0;
		const dirent* entry = readdir(dir);
		if (entry == nullptr) {
			// Only the readdir that ends the stream decides the status; a failed
			// metadata lookup for a single entry must not fail the listing.
			ok = errno == 0;
			break;
		}
		sys_dir_entry_t r {};
		r.name = entry->d_name;
		if (entry->d_type == DT_UNKNOWN) {
			struct stat s {};
			r.is_file = 0 == fstatat(dirfd(dir), r.name.c_str(), &s, AT_SYMLINK_NOFOLLOW) && S_ISREG(s.st_mode);
		} else {
			r.is_file = entry->d_type != DT_DIR;
		}
		out.push_back(r);
	}
	closedir(dir);
	return ok;
}

bool SysFileRenameFile(const std::filesystem::path& src, const std::filesystem::path& dst) {
	auto real_src = get_internal_name(src);
	auto real_dst = get_internal_name(dst);

	// Match MoveFileW: fail when the destination exists.
	std::error_code error;
	if (std::filesystem::exists(real_dst, error)) {
		return false;
	}

	return 0 == rename(real_src.string().c_str(), real_dst.string().c_str());
}

static sys_dir_sync_t* OpenDirSync(const std::filesystem::path& path) {
	auto real_path = get_internal_name(path);
	int  fd = open(real_path.string().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd >= 0) {
		return new sys_dir_sync_t {fd, false, {}, false};
	}
	if (errno != EACCES && errno != EPERM) {
		return nullptr;
	}
#if defined(__APPLE__)
	// A caller can rename in a directory without read permission. sync_volume_np reports
	// volume writeback errors for the filesystem containing the path without requiring a
	// readable directory handle or listing the directory.
	return new sys_dir_sync_t {-1, true, real_path.string(), false};
#else
	// A caller can rename in a directory without read permission. Open an unnamed file in that
	// directory so syncfs can report filesystem writeback errors without requiring a readable
	// directory handle or listing the directory.
#if defined(O_TMPFILE)
	int dir_fd = open(real_path.string().c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (dir_fd >= 0) {
		int tmp_fd = openat(dir_fd, ".", O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
		close(dir_fd);
		if (tmp_fd >= 0) {
			return new sys_dir_sync_t {tmp_fd, true, {}, false};
		}
	}
#endif
	// If the filesystem cannot create an unnamed file, use any readable ancestor directory on
	// the same filesystem as the syncfs target. Resolve a relative path to absolute first so
	// the ancestor walk can reach readable absolute ancestors instead of stopping at ".".
	std::error_code absolute_error;
	const auto      absolute_path = real_path.is_absolute()
	                                    ? real_path
	                                    : std::filesystem::absolute(real_path, absolute_error);
	if (absolute_error) {
		return nullptr;
	}
	struct stat target_stat {};
	if (stat(absolute_path.string().c_str(), &target_stat) == 0) {
		for (auto ancestor = absolute_path.parent_path(); !ancestor.empty();) {
			int ancestor_fd =
			    open(ancestor.string().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
			if (ancestor_fd >= 0) {
				struct stat ancestor_stat {};
				const bool  same_filesystem =
				    fstat(ancestor_fd, &ancestor_stat) == 0 &&
				    ancestor_stat.st_dev == target_stat.st_dev;
				if (same_filesystem) {
					return new sys_dir_sync_t {ancestor_fd, true, {}, false};
				}
				close(ancestor_fd);
			} else if (errno != EACCES && errno != EPERM) {
				break;
			}
			const auto parent = ancestor.parent_path();
			if (parent == ancestor) {
				break;
			}
			ancestor = parent;
		}
	}
	return nullptr;
#endif
}

sys_dir_sync_t* SysFileOpenDirSync(const std::filesystem::path& path) {
	return OpenDirSync(path);
}

sys_dir_sync_t* SysFileOpenDirSyncOptional(const std::filesystem::path& path) {
	auto* sync = OpenDirSync(path);
	if (sync != nullptr) {
		sync->optional = true;
	}
	return sync;
}

bool SysFileDirSyncEnumerable(const sys_dir_sync_t& sync) {
	return sync.fd >= 0 && !sync.sync_filesystem;
}

static bool IsDirSyncUnsupportedError(int error) {
	return error == EINVAL || error == ENOTSUP || error == EOPNOTSUPP || error == ENOSYS;
}

bool SysFileSyncDir(sys_dir_sync_t& sync) {
	if (sync.sync_filesystem) {
#if defined(__APPLE__)
		int result = sync_volume_np(sync.sync_path.c_str(),
		                            SYNC_VOLUME_FULLSYNC | SYNC_VOLUME_WAIT);
		if (result == -1) {
			result = errno;
		}
		if (result == EINVAL || result == ENOTSUP || result == ENOTTY) {
			result = sync_volume_np(sync.sync_path.c_str(), SYNC_VOLUME_WAIT);
			if (result == -1) {
				result = errno;
			}
		}
		if (result == 0) {
			return true;
		}
		return sync.optional && IsDirSyncUnsupportedError(result);
#elif defined(SYS_syncfs)
		if (sync.fd < 0) {
			return false;
		}
		if (syscall(SYS_syncfs, sync.fd) == 0) {
			return true;
		}
		const int error = errno;
		return sync.optional && IsDirSyncUnsupportedError(error);
#else
		return false;
#endif
	}
	if (sync.fd < 0) {
		return false;
	}
	if (fsync(sync.fd) == 0) {
		return true;
	}
	const int error = errno;
	return sync.optional && IsDirSyncUnsupportedError(error);
}

void SysFileCloseDirSync(sys_dir_sync_t* sync) {
	if (sync->fd >= 0) {
		close(sync->fd);
	}
	delete sync;
}

bool SysFileRenameReplace(const std::filesystem::path& src, const std::filesystem::path& dst) {
	auto real_src = get_internal_name(src);
	auto real_dst = get_internal_name(dst);
	return 0 == rename(real_src.string().c_str(), real_dst.string().c_str());
}

static bool IsRenameNoReplaceUnsupportedError(int error) {
	if (error == EINVAL || error == ENOSYS || error == ENOTSUP || error == EOPNOTSUPP) {
		return true;
	}
#ifdef ENOTSUPP
	if (error == ENOTSUPP) {
		return true;
	}
#endif
	return false;
}

static std::atomic<int> g_rename_no_replace_native_fault {0};
static std::atomic<int> g_rename_no_replace_link_fault {0};

void SysFileInjectRenameNoReplaceFaultForTests(int native_error, int link_error) {
	g_rename_no_replace_native_fault.store(native_error, std::memory_order_relaxed);
	g_rename_no_replace_link_fault.store(link_error, std::memory_order_relaxed);
}

static bool IsLinkUnsupportedError(int error) {
	return error == EOPNOTSUPP || error == ENOTSUP || error == EINVAL || error == ENOSYS ||
	       error == EPERM;
}

// Compare two entry identities strictly. The fallback never accepts an unstable host ID.
static bool RenameFallbackSameIdentity(const sys_file_identity_t& a, const sys_file_identity_t& b) {
	return a.device == b.device && a.inode == b.inode;
}

// Distinguish a confirmed absent source name (ENOENT/ENOTDIR) from an unreadable or otherwise
// unknown state. A failed lookup (for example EACCES after search permission is revoked) must
// never be mistaken for "the source is gone or different", which would report success while
// leaving both names behind.
enum class RenameFallbackPathState { Absent, Present, Unknown };

static RenameFallbackPathState QueryRenameFallbackPathState(const std::filesystem::path& path,
                                                            sys_file_identity_t&         identity) {
	struct stat info {};
	if (lstat(path.c_str(), &info) == 0) {
		identity.device = static_cast<uint64_t>(info.st_dev);
		identity.inode  = static_cast<uint64_t>(info.st_ino);
		identity.stable = true;
		return RenameFallbackPathState::Present;
	}
	if (errno == ENOENT || errno == ENOTDIR) {
		return RenameFallbackPathState::Absent;
	}
	return RenameFallbackPathState::Unknown;
}

static std::string RenameFallbackRandomHex() {
	// 128 bits of host entropy so no other writer can guess the private temp name.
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

// Open a no-follow handle at path and confirm it identifies expected identity.
static sys_file_t* OpenRenameFallbackPinned(const std::filesystem::path& path,
                                            const sys_file_identity_t&  expected) {
	sys_file_t* handle = SysFileOpenNoFollow(path);
	if (handle == nullptr) {
		return nullptr;
	}
	sys_file_identity_t pinned {};
	if (!SysFileGetIdentity(*handle, pinned) || !RenameFallbackSameIdentity(pinned, expected)) {
		SysFileClose(handle);
		return nullptr;
	}
	return handle;
}

// Remove the private fallback temp name only after both the pinned handle and the pathname
// identify expected immediately before the unlink, so a foreign substitute is never deleted.
static bool RemoveRenameFallbackTemp(const std::filesystem::path& temp_path,
                                     const sys_file_identity_t&  expected) {
	sys_file_t* handle = OpenRenameFallbackPinned(temp_path, expected);
	if (handle == nullptr) {
		return false;
	}
	sys_file_identity_t entry {};
	const bool          still_ours =
	    SysFileGetEntryIdentity(temp_path, entry) && RenameFallbackSameIdentity(entry, expected);
	const bool          removed = still_ours && unlink(temp_path.c_str()) == 0;
	SysFileClose(handle);
	return removed;
}

// Make the destination parent directory durable before the duplicate temp link is retired.
// Without this sync a crash that persists the temp removal but not the destination link would
// leave the inode with no durable name. Returns false when the directory cannot be opened or
// synced; the caller then preserves the temp (and its binding) for recovery.
static bool SyncRenameFallbackDirectory(const std::filesystem::path& directory) {
	const std::filesystem::path real_dir =
	    directory.empty() ? std::filesystem::path(".") : directory;
	auto* dir_sync = SysFileOpenDirSync(real_dir);
	if (dir_sync == nullptr) {
		return false;
	}
	const bool synced = SysFileSyncDir(*dir_sync);
	SysFileCloseDirSync(dir_sync);
	return synced;
}

// Remove the destination binding sidecar only when it still identifies the regular file this
// fallback created, so a foreign replacement at the name is never deleted.
static void RemoveRenameFallbackBinding(const std::filesystem::path& binding_path,
                                        const sys_file_identity_t&  expected) {
	if (binding_path.empty()) {
		return;
	}
	struct stat info {};
	if (lstat(binding_path.c_str(), &info) != 0 || !S_ISREG(info.st_mode)) {
		return;
	}
	sys_file_t* handle = OpenRenameFallbackPinned(binding_path, expected);
	if (handle == nullptr) {
		return;
	}
	sys_file_identity_t entry {};
	if (SysFileGetEntryIdentity(binding_path, entry) &&
	    RenameFallbackSameIdentity(entry, expected)) {
		unlink(binding_path.c_str());
	}
	SysFileClose(handle);
}

// Resolve a host destination path for the binding contents as a normalized absolute path whose
// final component is not followed (so a destination symlink keeps its semantics). On failure
// the returned path is empty and the caller skips the binding instead of aborting the fallback.
static std::filesystem::path ResolveRenameFallbackBindingDestination(
    const std::filesystem::path& destination) {
	return Common::ResolveRenameBindingDestination(destination);
}

// Create the sidecar binding file next to a chosen private temp name. It records the absolute
// host destination path (plain UTF-8, bounded) so recovery can locate and verify the other
// hard link even when it lives in another directory. Refuses to replace an existing entry and
// flushes before the temp rename so a crash after the detach still finds the binding.
static bool WriteRenameFallbackBinding(const std::filesystem::path& binding_path,
                                       const std::filesystem::path& destination,
                                       sys_file_identity_t&         binding_identity) {
	const auto resolved_destination = ResolveRenameFallbackBindingDestination(destination);
	if (resolved_destination.empty()) {
		return false;
	}
	const auto contents = Common::PathToString(resolved_destination);
	if (!Common::IsValidRenameNoReplaceTempBindingDestination(contents)) {
		return false;
	}
	const int fd = open(binding_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0) {
		return false;
	}
	struct stat info {};
	if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
		close(fd);
		unlink(binding_path.c_str());
		return false;
	}
	binding_identity.device = static_cast<uint64_t>(info.st_dev);
	binding_identity.inode  = static_cast<uint64_t>(info.st_ino);
	binding_identity.stable = true;
	size_t offset           = 0;
	bool   ok               = true;
	while (offset < contents.size()) {
		const ssize_t written = write(fd, contents.data() + offset, contents.size() - offset);
		if (written < 0) {
			if (errno == EINTR) {
				continue;
			}
			ok = false;
			break;
		}
		offset += static_cast<size_t>(written);
	}
	if (ok && fsync(fd) != 0) {
		ok = false;
	}
	if (close(fd) != 0) {
		ok = false;
	}
	if (!ok) {
		RemoveRenameFallbackBinding(binding_path, binding_identity);
		return false;
	}
	return true;
}

// Fallback used when the host filesystem does not support an atomic no-replace rename
// primitive. It still preserves the no-overwrite guarantee.
//
// The destination link is created first with linkat(..., 0), then an unguessable bound temp
// name is reserved with linkat and the source name is detached with one atomic rename into a
// second unpublished random capture name in the same directory. The capture is classified by
// identity: the original is a duplicate of the bound temp and is removed, while a concurrent
// replacement captured instead is restored to the source name with an atomic no-replace link
// and the original stays at the destination. On crash the recovery scan finds the temp names:
// a temp created before its binding has link_count >= 2 with a same-directory link and is
// retired by the no-binding branch; a temp with a binding is verified against the bound
// destination and retired together with any other same-directory temp entry of that verified
// identity; a temp left after the source detach is a normal duplicate and is retired. A
// sole-link temp entry is preserved and reported unresolved so it is never silently lost.
static bool RenameNoReplaceFallback(const std::filesystem::path& real_src,
                                    const std::filesystem::path& real_dst,
                                    bool* atomic_primitive_unsupported) {
	struct stat src_info {};
	if (lstat(real_src.c_str(), &src_info) != 0) {
		return false;
	}
	if (S_ISDIR(src_info.st_mode)) {
		// No atomic no-replace directory rename is available here. Creating a placeholder
		// and then calling replace-capable rename() would let another writer remove the
		// placeholder and substitute its own empty directory that rename() then replaces.
		// Refuse the directory move without creating anything, reporting that no atomic
		// no-replace primitive exists for a directory on this host.
		if (atomic_primitive_unsupported != nullptr) {
			*atomic_primitive_unsupported = true;
		}
		return false;
	}
	// Identity of the entry we link. A destination that does not carry this identity was
	// substituted by another writer after linkat and never proves our move succeeded.
	sys_file_identity_t src_identity {};
	src_identity.device = static_cast<uint64_t>(src_info.st_dev);
	src_identity.inode  = static_cast<uint64_t>(src_info.st_ino);
	src_identity.stable = true;
	// Non-directory (regular file or symlink): linkat with flags 0 creates the destination
	// atomically and fails EEXIST if occupied; it does not dereference a source symlink.
	// If the filesystem does not support hard links (linkat fails with an unsupported error)
	// there is no atomic no-replace primitive available and the caller may use a checked
	// replace path; the fallback itself fails without clobbering anything.
	const int link_fault = g_rename_no_replace_link_fault.load(std::memory_order_relaxed);
	int       link_result = 0;
	if (link_fault != 0) {
		errno       = link_fault;
		link_result = -1;
	} else {
		link_result = linkat(AT_FDCWD, real_src.c_str(), AT_FDCWD, real_dst.c_str(), 0);
	}
	if (link_result != 0) {
		const int link_error = errno;
		if (IsLinkUnsupportedError(link_error) && atomic_primitive_unsupported != nullptr) {
			*atomic_primitive_unsupported = true;
		}
		return false;
	}
	// Pin the destination entry created by linkat. Without a pinned identity the destination
	// link cannot be classified safely, so fall back to comparing the two names by lstat.
	sys_file_t* dst_handle = SysFileOpenNoFollow(real_dst);
	sys_file_identity_t dst_identity {};
	if (dst_handle == nullptr || !SysFileGetIdentity(*dst_handle, dst_identity)) {
		if (dst_handle != nullptr) {
			SysFileClose(dst_handle);
		}
		sys_file_identity_t src_after {};
		sys_file_identity_t dst_after {};
		const auto          src_state = QueryRenameFallbackPathState(real_src, src_after);
		const auto          dst_state = QueryRenameFallbackPathState(real_dst, dst_after);
		if (src_state == RenameFallbackPathState::Unknown) {
			// The source state cannot be confirmed (for example EACCES): remove nothing,
			// leave both names in place and report failure for recovery to classify.
			return false;
		}
		if (dst_state == RenameFallbackPathState::Present &&
		    !RenameFallbackSameIdentity(dst_after, src_identity)) {
			// The destination no longer identifies the entry we linked, so it was replaced
			// by another writer: never treat that substitute as proof of a completed move
			// and never remove it. Preserve both entries and report failure.
			return false;
		}
		if (dst_state == RenameFallbackPathState::Present &&
		    src_state == RenameFallbackPathState::Present &&
		    RenameFallbackSameIdentity(src_after, dst_after)) {
			// Both names still identify the same inode: the destination link is our duplicate,
			// so remove it to leave the source as the only name and report failure. Never
			// remove the source name here.
			unlink(real_dst.c_str());
			return false;
		}
		if (dst_state == RenameFallbackPathState::Present &&
		    (src_state == RenameFallbackPathState::Absent ||
		     !RenameFallbackSameIdentity(src_after, dst_after))) {
			// The pin failed but the destination identifies our linked inode and the source
			// name is confirmed gone or now names a different entry: the original content is
			// at the destination and any replacement stays at the source, so both files
			// remain reachable by name and the move succeeded.
			return true;
		}
		// The destination identity cannot be confirmed at all (for example the destination
		// name changed after linkat): remove nothing so no foreign entry is deleted, leave
		// both names in place and report failure for recovery to classify.
		return false;
	}
	if (!RenameFallbackSameIdentity(dst_identity, src_identity)) {
		// The pinned destination identifies a substitute rather than the entry we linked:
		// preserve both entries (remove nothing) and report failure instead of reporting a
		// completed move that left the source in place.
		SysFileClose(dst_handle);
		return false;
	}
	const auto close_dst = [&]() {
		if (dst_handle != nullptr) {
			SysFileClose(dst_handle);
			dst_handle = nullptr;
		}
	};
	// The source name already names a different entry (or is gone): the original is safe at
	// the destination and nothing else needs to be detached.
	sys_file_identity_t current_source {};
	const auto          current_source_state =
	    QueryRenameFallbackPathState(real_src, current_source);
	if (current_source_state == RenameFallbackPathState::Unknown) {
		// An unreadable source is not a confirmed absence or replacement: report failure so
		// recovery can classify it instead of reporting a successful move.
		close_dst();
		return false;
	}
	if (current_source_state == RenameFallbackPathState::Absent ||
	    !RenameFallbackSameIdentity(current_source, dst_identity)) {
		close_dst();
		return true;
	}
	// Reserve an unguessable bound temp name with linkat (EEXIST if another writer created it
	// after the absence check; it does not dereference a source symlink), then detach the
	// source name with one atomic rename into a second, unpublished random capture name in the
	// same directory. The rename moves whatever the source name currently holds, so a writer
	// that replaces the source after the identity check can no longer have its entry deleted:
	// the capture is classified by identity and a replacement is restored to the source name.
	// A sidecar binding recording the destination path is made durable before the detach so a
	// crash can still find and verify the destination link even when it lives in another
	// directory. A destination whose absolute conversion fails skips the sidecar binding
	// without aborting the fallback; absolute destination paths behave exactly as before.
	const auto            binding_destination = ResolveRenameFallbackBindingDestination(real_dst);
	const bool            binding_expected    = !binding_destination.empty();
	std::filesystem::path temp_path;
	std::filesystem::path binding_path;
	sys_file_identity_t   binding_identity {};
	bool                  binding_created = false;
	bool                  moved_to_temp   = false;
	const auto            cleanup_failed_attempt = [&](const std::filesystem::path& candidate) {
		if (binding_created) {
			RemoveRenameFallbackBinding(binding_path, binding_identity);
			binding_path.clear();
			binding_identity = {};
			binding_created  = false;
		}
		// Remove only our own candidate link; RemoveRenameFallbackTemp verifies it still
		// holds src_identity so a foreign substitute is never deleted.
		RemoveRenameFallbackTemp(candidate, src_identity);
	};
	for (uint64_t attempt = 0; attempt < 1024; ++attempt) {
		const auto candidate =
		    real_src.parent_path() /
		    (std::string(Common::kRenameNoReplaceTempPrefix) + RenameFallbackRandomHex() +
		     std::string(Common::kRenameNoReplaceTempSuffix));
		const auto candidate_binding = Common::RenameNoReplaceTempBindingPath(candidate);
		struct stat existing {};
		if (lstat(candidate.c_str(), &existing) == 0) {
			continue;
		}
		if (errno != ENOENT) {
			break;
		}
		if (binding_expected) {
			struct stat binding_existing {};
			if (lstat(candidate_binding.c_str(), &binding_existing) == 0) {
				continue;
			}
			if (errno != ENOENT) {
				break;
			}
		}
		if (linkat(AT_FDCWD, real_src.c_str(), AT_FDCWD, candidate.c_str(), 0) != 0) {
			if (errno == EEXIST) {
				continue;
			}
			break;
		}
		sys_file_identity_t linked_identity {};
		if (!SysFileGetEntryIdentity(candidate, linked_identity) ||
		    !RenameFallbackSameIdentity(linked_identity, src_identity)) {
			// The candidate does not identify the linked source entry (or cannot be
			// queried): remove only a candidate that still holds src_identity.
			RemoveRenameFallbackTemp(candidate, src_identity);
			break;
		}
		if (binding_expected) {
			if (!WriteRenameFallbackBinding(candidate_binding, binding_destination,
			                                binding_identity)) {
				RemoveRenameFallbackTemp(candidate, src_identity);
				break;
			}
			binding_path    = candidate_binding;
			binding_created = true;
			if (!SyncRenameFallbackDirectory(real_src.parent_path())) {
				// The binding entry must be durable before the source name is detached.
				cleanup_failed_attempt(candidate);
				break;
			}
		}
		// Atomically move whatever the source name currently holds into an unpublished
		// random capture name in the same directory. One rename removes the source name and
		// captures the entry that was there (the original A or a concurrent replacement B),
		// so a check-then-unlink race cannot delete B. The capture name is never published in
		// a binding, so a competing writer cannot predict it.
		std::filesystem::path capture_path;
		int                   capture_error = 0;
		for (uint64_t capture_attempt = 0; capture_attempt < 1024; ++capture_attempt) {
			const auto capture_candidate =
			    real_src.parent_path() /
			    (std::string(Common::kRenameNoReplaceTempPrefix) + RenameFallbackRandomHex() +
			     std::string(Common::kRenameNoReplaceTempSuffix));
			struct stat capture_existing {};
			if (lstat(capture_candidate.c_str(), &capture_existing) == 0) {
				continue;
			}
			if (errno != ENOENT) {
				capture_error = errno;
				break;
			}
			if (rename(real_src.string().c_str(), capture_candidate.string().c_str()) != 0) {
				capture_error = errno;
				break;
			}
			capture_path = capture_candidate;
			break;
		}
		if (capture_path.empty()) {
			if (capture_error == ENOENT || capture_error == ENOTDIR) {
				// The source name is already gone; the original is at the destination and the
				// bound candidate link is its duplicate.
				temp_path     = candidate;
				moved_to_temp = true;
				break;
			}
			// The source could not be detached (for example it is unreadable or the capture
			// name could not be created): clean up only our verified entries and let the
			// failure path re-check the source state.
			cleanup_failed_attempt(candidate);
			break;
		}
		sys_file_identity_t capture_identity {};
		if (!SysFileGetEntryIdentity(capture_path, capture_identity)) {
			// The captured entry cannot be classified. Never delete capture, candidate or the
			// binding; leave them for recovery to classify and report failure.
			printf("rename fallback: capture identity unknown; left %s for recovery\n",
			       capture_path.string().c_str());
			close_dst();
			return false;
		}
		struct stat capture_info {};
		if (lstat(capture_path.c_str(), &capture_info) != 0) {
			// The captured entry state cannot be confirmed. Preserve capture, candidate and
			// binding for recovery and report failure.
			printf("rename fallback: capture state unknown; left %s for recovery\n",
			       capture_path.string().c_str());
			close_dst();
			return false;
		}
		if (S_ISDIR(capture_info.st_mode)) {
			// A directory replacement cannot be hard-linked back, and this host has no atomic
			// no-replace directory move. Restore the captured directory with rename() only
			// after lstat confirms the source name is absent; a source name present at the
			// check is never overwritten, though a writer that recreates it in the
			// check-to-rename window can still be replaced. When the source name is present
			// or the rename fails, preserve the captured directory at its private name with
			// the candidate binding and report failure instead of claiming success.
			struct stat source_present {};
			if (lstat(real_src.c_str(), &source_present) == 0 || errno != ENOENT) {
				printf("rename fallback: source name present; left captured directory %s "
				       "for recovery\n",
				       capture_path.string().c_str());
				close_dst();
				return false;
			}
			if (rename(capture_path.string().c_str(), real_src.string().c_str()) != 0) {
				printf("rename fallback: failed to restore captured directory %s\n",
				       capture_path.string().c_str());
				close_dst();
				return false;
			}
			// The replacement directory is back at the source name; the original (A) at the
			// bound candidate is a duplicate of the destination and the classification below
			// retires it.
			temp_path     = candidate;
			moved_to_temp = true;
			break;
		}
		if (RenameFallbackSameIdentity(capture_identity, src_identity)) {
			// The source name still held the original (A); capture is another duplicate link.
			// Remove it only after identity verification. If removal fails, keep the bound
			// candidate and its binding so recovery retires the capture duplicate first
			// through its same-directory link to candidate and then the bound candidate.
			if (!RemoveRenameFallbackTemp(capture_path, src_identity)) {
				printf("rename fallback: left duplicate capture %s for recovery\n",
				       capture_path.string().c_str());
				close_dst();
				return true;
			}
			temp_path     = candidate;
			moved_to_temp = true;
			break;
		}
		// The source name was replaced by another entry (B) after linkat and that entry was
		// captured. Restore B to the source name with an atomic no-replace link; the original
		// (A) stays at the destination.
		if (linkat(AT_FDCWD, capture_path.c_str(), AT_FDCWD, real_src.c_str(), 0) == 0) {
			// B is reachable at the source name again. Make the restored source durable before
			// removing the duplicate capture name; a crash persisting the unlink but not the
			// new link would otherwise leave B with no name. If the sync fails, keep capture for
			// recovery: it shares a same-directory link with the restored source, so recovery's
			// no-binding branch can retire it later.
			if (!SyncRenameFallbackDirectory(real_src.parent_path())) {
				printf("rename fallback: source directory sync failed; left restored capture %s "
				       "for recovery\n",
				       capture_path.string().c_str());
			} else if (!RemoveRenameFallbackTemp(capture_path, capture_identity)) {
				printf("rename fallback: left restored capture %s for recovery\n",
				       capture_path.string().c_str());
			}
			temp_path     = candidate;
			moved_to_temp = true;
			break;
		}
		// The source name was recreated concurrently (or B cannot be linked back). Preserve
		// capture (it holds B) and keep the candidate binding, then classify capture through
		// the mismatch/preserve handling below without letting it delete B.
		binding_created = false;
		temp_path       = capture_path;
		moved_to_temp   = true;
		break;
	}
	if (!moved_to_temp) {
		// The source name could not be moved to a private temp name. Re-check what the source
		// names now: if it is gone or names a different entry, the original is still reachable
		// at the destination and the replacement (if any) stays at the source name.
		sys_file_identity_t source_after {};
		const auto          source_after_state =
		    QueryRenameFallbackPathState(real_src, source_after);
		if (source_after_state == RenameFallbackPathState::Unknown) {
			// The source state cannot be confirmed: unlink nothing and report failure.
			close_dst();
			return false;
		}
		if (source_after_state == RenameFallbackPathState::Absent ||
		    !RenameFallbackSameIdentity(source_after, dst_identity)) {
			close_dst();
			return true;
		}
		// The source still names the inode linked at the destination, so our destination link
		// is a duplicate. Roll it back only after the pinned handle and the pathname both still
		// identify our linked inode; a foreign substitute at the destination is left untouched.
		sys_file_identity_t pinned_now {};
		sys_file_identity_t entry_now {};
		const bool          dst_still_ours =
		    SysFileGetIdentity(*dst_handle, pinned_now) &&
		    RenameFallbackSameIdentity(pinned_now, dst_identity) &&
		    SysFileGetEntryIdentity(real_dst, entry_now) &&
		    RenameFallbackSameIdentity(entry_now, dst_identity);
		if (dst_still_ours) {
			if (unlink(real_dst.c_str()) != 0) {
				printf("rename fallback: failed to remove duplicate destination %s\n",
				       real_dst.string().c_str());
			}
		}
		close_dst();
		return false;
	}
	// Classify what the source name actually held when it was detached.
	sys_file_identity_t temp_identity {};
	const bool          temp_identity_known =
	    SysFileGetEntryIdentity(temp_path, temp_identity);
	if (!temp_identity_known) {
		// The moved entry cannot be classified. Never delete it; the original remains at the
		// destination and the private temp name is left for recovery.
		close_dst();
		return false;
	}
	if (RenameFallbackSameIdentity(temp_identity, dst_identity)) {
		// The original moved to the destination; the private temp name is its duplicate.
		// Remove it only after verifying it still identifies the same inode. If that fails,
		// the original is still safely at the destination and recovery retires the duplicate
		// with the binding still in place.
		if (!SyncRenameFallbackDirectory(real_dst.parent_path())) {
			// The destination link is not durable yet: never retire the duplicate temp (or
			// its binding) before the destination can survive a crash. Leave both for
			// recovery; the destination link still exists in the namespace.
			printf("rename fallback: destination directory sync failed; left duplicate temp %s "
			       "for recovery\n",
			       temp_path.string().c_str());
		} else if (!RemoveRenameFallbackTemp(temp_path, dst_identity)) {
			printf("rename fallback: left duplicate temp %s for recovery\n",
			       temp_path.string().c_str());
		} else if (binding_created) {
			if (SyncRenameFallbackDirectory(real_src.parent_path())) {
				RemoveRenameFallbackBinding(binding_path, binding_identity);
			} else {
				printf("rename fallback: temp directory sync failed; kept binding %s "
				       "for recovery\n",
				       binding_path.string().c_str());
			}
		}
		close_dst();
		return true;
	}
	// Mismatch: the source name was replaced after linkat, so the replacement was moved to the
	// private temp name while the original stays at the destination. Never delete the
	// destination; restore the replacement to the source name with an atomic no-replace link.
	sys_file_identity_t source_check {};
	const bool          temp_still_matches =
	    SysFileGetEntryIdentity(temp_path, source_check) &&
	    RenameFallbackSameIdentity(source_check, temp_identity);
	if (temp_still_matches &&
	    linkat(AT_FDCWD, temp_path.c_str(), AT_FDCWD, real_src.c_str(), 0) == 0) {
		// The replacement is reachable at the source name again. Its other hard link is now
		// the restored source name in the temp's own directory, not the destination, so the
		// binding must be re-pointed at the restored source before the duplicate temp can be
		// retired; otherwise a surviving temp would still name the destination inode and
		// replay could not resolve it. Remove the stale binding (verified by identity) and
		// create the new one exclusively so the contents are never a partial overwrite.
		bool binding_ready = true;
		if (binding_created) {
			RemoveRenameFallbackBinding(binding_path, binding_identity);
			binding_created  = false;
			binding_identity = {};
			struct stat stale_binding {};
			const bool  stale_gone = lstat(binding_path.c_str(), &stale_binding) != 0 &&
			                         errno == ENOENT;
			binding_ready =
			    stale_gone && WriteRenameFallbackBinding(binding_path, real_src,
			                                             binding_identity);
			if (binding_ready) {
				binding_created = true;
			} else {
				// Preserve the temp with no binding (or with the unremoved stale binding,
				// which replay resolves through the confirmed same-directory link) instead
				// of acting on an unverified sidecar name.
				binding_path.clear();
				binding_identity = {};
			}
		}
		if (!binding_ready) {
			printf("rename fallback: left replacement temp %s for recovery\n",
			       temp_path.string().c_str());
		} else {
			// Make the restored source durable before retiring the private temp duplicate,
			// and confirm the source name still identifies the replacement first. The temp
			// and the restored source live in the same directory, so one sync covers both.
			const bool restored_source_intact =
			    SysFileGetEntryIdentity(real_src, source_check) &&
			    RenameFallbackSameIdentity(source_check, temp_identity);
			if (!restored_source_intact ||
			    !SyncRenameFallbackDirectory(real_src.parent_path())) {
				printf("rename fallback: left replacement temp %s for recovery\n",
				       temp_path.string().c_str());
			} else if (!RemoveRenameFallbackTemp(temp_path, temp_identity)) {
				printf("rename fallback: left replacement temp %s for recovery\n",
				       temp_path.string().c_str());
			} else if (binding_created &&
			           !SyncRenameFallbackDirectory(real_src.parent_path())) {
				printf("rename fallback: temp directory sync failed; kept binding %s "
				       "for recovery\n",
				       binding_path.string().c_str());
			} else {
				if (binding_created) {
					RemoveRenameFallbackBinding(binding_path, binding_identity);
				}
				// Make the temp and binding removals durable.
				SyncRenameFallbackDirectory(real_src.parent_path());
			}
		}
	} else {
		// The source name was recreated concurrently or the replacement cannot be linked back
		// (for example it is a directory). Preserve the replacement at the private temp name
		// and the original at the destination: both files stay reachable by name. Keep the
		// binding; the temp is not a duplicate of the destination and recovery preserves it.
		printf("rename fallback: replacement left at %s\n", temp_path.string().c_str());
	}
	close_dst();
	// The original source inode is at the destination and its source name is detached; the
	// concurrent replacement is preserved at the source name or at the private temp name.
	return true;
}

bool SysFileRenameNoReplace(const std::filesystem::path& src, const std::filesystem::path& dst,
                            bool* atomic_primitive_unsupported) {
	if (atomic_primitive_unsupported != nullptr) {
		*atomic_primitive_unsupported = false;
	}
	auto real_src = get_internal_name(src);
	auto real_dst = get_internal_name(dst);
	const int native_fault = g_rename_no_replace_native_fault.load(std::memory_order_relaxed);
#if defined(__APPLE__)
	if (native_fault != 0) {
		errno = native_fault;
	} else if (renamex_np(real_src.string().c_str(), real_dst.string().c_str(), RENAME_EXCL) == 0) {
		return true;
	}
	if (!IsRenameNoReplaceUnsupportedError(errno)) {
		return false;
	}
	return RenameNoReplaceFallback(real_src, real_dst, atomic_primitive_unsupported);
#elif defined(SYS_renameat2)
	if (native_fault != 0) {
		errno = native_fault;
	} else if (syscall(SYS_renameat2, AT_FDCWD, real_src.string().c_str(), AT_FDCWD,
	                   real_dst.string().c_str(), 1u) == 0) {
		return true;
	}
	if (!IsRenameNoReplaceUnsupportedError(errno)) {
		return false;
	}
	return RenameNoReplaceFallback(real_src, real_dst, atomic_primitive_unsupported);
#else
	(void)native_fault;
	return RenameNoReplaceFallback(real_src, real_dst, atomic_primitive_unsupported);
#endif
}

#endif
