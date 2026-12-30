#include "common/common.h"

#if KYTY_PLATFORM != KYTY_PLATFORM_LINUX
// #error "KYTY_PLATFORM != KYTY_PLATFORM_LINUX"
#else

#include "common/platform/sysFileIO.h"

#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#if defined(__APPLE__)
#include <stdio.h>
#else
#include <sys/syscall.h>
#endif
#include <string>
#include <system_error>
#include <unistd.h>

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

bool SysFileGetIdentity(const std::filesystem::path& path, sys_file_identity_t& out) {
	const auto real_name = get_internal_name(path).string();
	struct stat s {};
	if (0 != stat(real_name.c_str(), &s)) {
		return false;
	}
	out.device = static_cast<uint64_t>(s.st_dev);
	out.inode  = static_cast<uint64_t>(s.st_ino);
	out.stable = true;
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
	out.stable = true;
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
	out.stable = true;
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
		return new sys_dir_sync_t {fd, false, {}};
	}
	if (errno != EACCES && errno != EPERM) {
		return nullptr;
	}
#if defined(__APPLE__)
	// A caller can rename in a directory without read permission. sync_volume_np reports
	// volume writeback errors for the filesystem containing the path without requiring a
	// readable directory handle or listing the directory.
	return new sys_dir_sync_t {-1, true, real_path.string()};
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
			return new sys_dir_sync_t {tmp_fd, true, {}};
		}
	}
#endif
	// If the filesystem cannot create an unnamed file, use any readable ancestor directory on
	// the same filesystem as the syncfs target.
	struct stat target_stat {};
	if (stat(real_path.string().c_str(), &target_stat) == 0) {
		for (auto ancestor = real_path.parent_path(); !ancestor.empty();) {
			int ancestor_fd =
			    open(ancestor.string().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
			if (ancestor_fd >= 0) {
				struct stat ancestor_stat {};
				const bool  same_filesystem =
				    fstat(ancestor_fd, &ancestor_stat) == 0 &&
				    ancestor_stat.st_dev == target_stat.st_dev;
				if (same_filesystem) {
					return new sys_dir_sync_t {ancestor_fd, true, {}};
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
	return OpenDirSync(path);
}

bool SysFileDirSyncEnumerable(const sys_dir_sync_t& sync) {
	return sync.fd >= 0 && !sync.sync_filesystem;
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
		return result == 0;
#elif defined(SYS_syncfs)
		return sync.fd >= 0 && syscall(SYS_syncfs, sync.fd) == 0;
#else
		return false;
#endif
	}
	return sync.fd >= 0 && fsync(sync.fd) == 0;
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

// Fallback used when the host filesystem does not support an atomic no-replace rename
// primitive. It still preserves the no-overwrite guarantee.
static bool RenameNoReplaceFallback(const std::filesystem::path& real_src,
                                    const std::filesystem::path& real_dst) {
	struct stat src_info {};
	if (lstat(real_src.c_str(), &src_info) != 0) {
		return false;
	}
	if (S_ISDIR(src_info.st_mode)) {
		// A destination lexically inside the source directory can never be a valid
		// no-replace target; rename would fail and the placeholder would only add noise.
		const auto src_norm = real_src.lexically_normal();
		const auto dst_norm = real_dst.lexically_normal();
		auto       s_it     = src_norm.begin();
		auto       d_it     = dst_norm.begin();
		while (s_it != src_norm.end() && d_it != dst_norm.end() && *s_it == *d_it) {
			++s_it;
			++d_it;
		}
		if (s_it == src_norm.end() && d_it != dst_norm.end()) {
			return false;
		}
		// Create an exclusive empty placeholder at dst. If dst is occupied mkdir fails
		// EEXIST and nothing is replaced. Rename then atomically replaces only our empty
		// placeholder: over a non-empty directory it fails ENOTEMPTY and over a
		// non-directory it fails ENOTDIR, so no other entry's data can be clobbered.
		if (mkdir(real_dst.c_str(), 0) != 0) {
			return false;
		}
		struct stat placeholder {};
		if (lstat(real_dst.c_str(), &placeholder) != 0) {
			return false;
		}
		if (rename(real_src.c_str(), real_dst.c_str()) == 0) {
			return true;
		}
		// Only remove the placeholder we created, never a substituted entry.
		struct stat current {};
		if (lstat(real_dst.c_str(), &current) == 0 &&
		    current.st_dev == placeholder.st_dev && current.st_ino == placeholder.st_ino) {
			rmdir(real_dst.c_str());
		}
		return false;
	}
	// Non-directory (regular file or symlink): linkat with flags 0 creates the destination
	// atomically and fails EEXIST if occupied; it does not dereference a source symlink.
	// If the filesystem does not support hard links (linkat fails) there is no atomic
	// no-replace primitive available and the rename fails without clobbering anything.
	if (linkat(AT_FDCWD, real_src.c_str(), AT_FDCWD, real_dst.c_str(), 0) != 0) {
		return false;
	}
	if (unlink(real_src.c_str()) != 0) {
		// Roll back the link so the source remains the only name.
		unlink(real_dst.c_str());
		return false;
	}
	return true;
}

bool SysFileRenameNoReplace(const std::filesystem::path& src, const std::filesystem::path& dst) {
	auto real_src = get_internal_name(src);
	auto real_dst = get_internal_name(dst);
#if defined(__APPLE__)
	if (renamex_np(real_src.string().c_str(), real_dst.string().c_str(), RENAME_EXCL) == 0) {
		return true;
	}
	if (!IsRenameNoReplaceUnsupportedError(errno)) {
		return false;
	}
	return RenameNoReplaceFallback(real_src, real_dst);
#elif defined(SYS_renameat2)
	if (syscall(SYS_renameat2, AT_FDCWD, real_src.string().c_str(), AT_FDCWD,
	            real_dst.string().c_str(), 1u) == 0) {
		return true;
	}
	if (!IsRenameNoReplaceUnsupportedError(errno)) {
		return false;
	}
	return RenameNoReplaceFallback(real_src, real_dst);
#else
	return RenameNoReplaceFallback(real_src, real_dst);
#endif
}

#endif
