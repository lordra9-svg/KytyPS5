#include "common/common.h"

#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
// #error "KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS"
#else

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // IWYU pragma: keep

#include "common/platform/sysFileIO.h"
#include "common/stringUtils.h"

#include <cstring>
#include <vector>


// NOLINTNEXTLINE(readability-identifier-naming)
struct sys_file_t {
	HANDLE handle;
};

// NOLINTNEXTLINE(readability-identifier-naming)
struct sys_dir_sync_t {
	HANDLE handle;
	bool   optional;
	bool   enumerable;
};

// IWYU pragma: no_include <fileapi.h>
// IWYU pragma: no_include <handleapi.h>
// IWYU pragma: no_include <minwinbase.h>
// IWYU pragma: no_include <minwindef.h>
// IWYU pragma: no_include <winbase.h>

constexpr DWORD FILE_SHARE_POSIX = static_cast<DWORD>(FILE_SHARE_READ) |
                                   static_cast<DWORD>(FILE_SHARE_WRITE) |
                                   static_cast<DWORD>(FILE_SHARE_DELETE);
constexpr DWORD READ_WRITE_DELETE = static_cast<DWORD>(GENERIC_READ) |
                                    static_cast<DWORD>(GENERIC_WRITE) | static_cast<DWORD>(DELETE);

static bool ProbeDirEnumerable(const std::filesystem::path& path) {
	HANDLE handle = CreateFileW(path.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_POSIX, nullptr,
	                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return false;
	}
	CloseHandle(handle);
	return true;
}

void SysFileRead(void* data, uint32_t size, sys_file_t& f, uint32_t* bytes_read) {
	DWORD r = 0;
	ReadFile(f.handle, data, size, &r, nullptr);
	if (bytes_read != nullptr) {
		*bytes_read = r;
	}
}

void SysFileWrite(const void* data, uint32_t size, sys_file_t& f, uint32_t* bytes_written) {
	DWORD w = 0;
	WriteFile(f.handle, data, size, &w, nullptr);
	if (bytes_written != nullptr) {
		*bytes_written = w;
	}
}

static sys_file_t* OpenHostFile(const std::filesystem::path& file_name, DWORD access,
                                DWORD disposition) {
	HANDLE handle = CreateFileW(file_name.c_str(), access, FILE_SHARE_POSIX, nullptr, disposition,
	                            FILE_ATTRIBUTE_NORMAL, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return nullptr;
	}
	return new sys_file_t {handle};
}

sys_file_t* SysFileCreate(const std::filesystem::path& file_name) {
	return OpenHostFile(file_name, READ_WRITE_DELETE, CREATE_ALWAYS);
}

sys_file_t* SysFileCreateExclusive(const std::filesystem::path& file_name) {
	HANDLE handle = CreateFileW(file_name.c_str(), GENERIC_WRITE, FILE_SHARE_POSIX, nullptr,
	                            CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return nullptr;
	}
	return new sys_file_t {handle};
}

sys_file_t* SysFileOpenR(const std::filesystem::path& file_name) {
	return OpenHostFile(file_name, GENERIC_READ, OPEN_EXISTING);
}

sys_file_t* SysFileOpenW(const std::filesystem::path& file_name) {
	return OpenHostFile(file_name, static_cast<DWORD>(GENERIC_WRITE) | static_cast<DWORD>(DELETE),
	                    OPEN_EXISTING);
}

sys_file_t* SysFileOpenRw(const std::filesystem::path& file_name) {
	return OpenHostFile(file_name, READ_WRITE_DELETE, OPEN_EXISTING);
}

sys_file_t* SysFileOpenDir(const std::filesystem::path& file_name) {
	// A backup-semantics handle opens a directory and queries its times through the handle,
	// not the pathname. Request only listing and attribute rights so an ACL that denies
	// GENERIC_READ's extra rights does not hide a readable directory.
	HANDLE handle = CreateFileW(file_name.c_str(),
	                            FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_POSIX,
	                            nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return nullptr;
	}
	BY_HANDLE_FILE_INFORMATION info {};
	if (!GetFileInformationByHandle(handle, &info) ||
	    (info.dwFileAttributes & static_cast<DWORD>(FILE_ATTRIBUTE_DIRECTORY)) == 0u) {
		CloseHandle(handle);
		return nullptr;
	}
	return new sys_file_t {handle};
}

sys_file_t* SysFileOpenNoFollow(const std::filesystem::path& path) {
	// FILE_FLAG_OPEN_REPARSE_POINT opens a symbolic link itself rather than its target;
	// FILE_FLAG_BACKUP_SEMANTICS also opens directories.
	// DELETE access is requested so the same pinned handle can be renamed or deleted.
	HANDLE handle = CreateFileW(path.c_str(),
	                            FILE_READ_ATTRIBUTES | static_cast<DWORD>(DELETE),
	                            FILE_SHARE_POSIX, nullptr, OPEN_EXISTING,
	                            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS,
	                            nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return nullptr;
	}
	return new sys_file_t {handle};
}

void SysFileClose(sys_file_t* f) {
	CloseHandle(f->handle);
	delete f;
}

uint64_t SysFileSize(sys_file_t& f) {
	LARGE_INTEGER s;
	GetFileSizeEx(f.handle, &s);
	return s.QuadPart;
}

// FAT/exFAT may change the file index reported by GetFileInformationByHandle across a
// rename, so identity comparisons on those filesystems cannot be strict. If the volume
// query fails, keep the conservative stable=true behavior.
static bool HandleHasStableIdentity(HANDLE handle) {
	WCHAR fs_name[64] {};
	if (GetVolumeInformationByHandleW(handle, nullptr, 0, nullptr, nullptr, nullptr, fs_name,
	                                  64) == 0) {
		return true;
	}
	if (lstrcmpiW(fs_name, L"FAT") == 0 || lstrcmpiW(fs_name, L"FAT32") == 0 ||
	    lstrcmpiW(fs_name, L"EXFAT") == 0) {
		return false;
	}
	return true;
}

bool SysFileGetIdentity(const std::filesystem::path& path, sys_file_identity_t& out) {
	HANDLE handle = CreateFileW(path.c_str(), 0, FILE_SHARE_POSIX, nullptr, OPEN_EXISTING,
	                            FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return false;
	}
	BY_HANDLE_FILE_INFORMATION info {};
	const bool ok = GetFileInformationByHandle(handle, &info) != 0;
	const bool stable = HandleHasStableIdentity(handle);
	CloseHandle(handle);
	if (!ok) {
		return false;
	}
	out.device = info.dwVolumeSerialNumber;
	out.inode  = (static_cast<uint64_t>(info.nFileIndexHigh) << 32u) | info.nFileIndexLow;
	out.stable = stable;
	return true;
}

bool SysFileGetEntryIdentity(const std::filesystem::path& path, sys_file_identity_t& out) {
	HANDLE handle = CreateFileW(path.c_str(), 0, FILE_SHARE_POSIX, nullptr, OPEN_EXISTING,
	                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
	                            nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return false;
	}
	BY_HANDLE_FILE_INFORMATION info {};
	const bool ok = GetFileInformationByHandle(handle, &info) != 0;
	const bool stable = HandleHasStableIdentity(handle);
	CloseHandle(handle);
	if (!ok) {
		return false;
	}
	out.device = info.dwVolumeSerialNumber;
	out.inode  = (static_cast<uint64_t>(info.nFileIndexHigh) << 32u) | info.nFileIndexLow;
	out.stable = stable;
	return true;
}

bool SysFileGetIdentity(sys_file_t& f, sys_file_identity_t& out) {
	BY_HANDLE_FILE_INFORMATION info {};
	if (GetFileInformationByHandle(f.handle, &info) == 0) {
		return false;
	}
	out.device = info.dwVolumeSerialNumber;
	out.inode  = (static_cast<uint64_t>(info.nFileIndexHigh) << 32u) | info.nFileIndexLow;
	out.stable = HandleHasStableIdentity(f.handle);
	return true;
}

bool SysFileGetInfo(const std::filesystem::path& name, bool* is_file, uint64_t* size) {
	const bool directory_path = !name.empty() && !name.has_filename() && name != name.root_path();
	WIN32_FILE_ATTRIBUTE_DATA info {};
	if (GetFileAttributesExW(directory_path ? name.parent_path().c_str() : name.c_str(),
	                         GetFileExInfoStandard, &info) == 0) {
		return false;
	}
	const bool file = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
	if (directory_path && file) {
		return false;
	}
	*is_file = file;
	*size = *is_file ? ((static_cast<uint64_t>(info.nFileSizeHigh) << 32u) | info.nFileSizeLow) : 0;
	return true;
}

bool SysFileTruncate(sys_file_t& f, uint64_t size) {
	LARGE_INTEGER s {};
	LARGE_INTEGER r {};
	s.QuadPart = 0;
	SetFilePointerEx(f.handle, s, &r, FILE_CURRENT);
	s.QuadPart = static_cast<LONGLONG>(size);
	const bool ok =
	    (SetFilePointerEx(f.handle, s, nullptr, FILE_BEGIN) != 0 && SetEndOfFile(f.handle) != 0);
	SetFilePointerEx(f.handle, r, nullptr, FILE_BEGIN);
	return ok;
}

bool SysFileUnlink(sys_file_t& f, const std::filesystem::path& name) {
	FILE_DISPOSITION_INFO info {};
	info.DeleteFile = TRUE;
	if (SetFileInformationByHandle(f.handle, FileDispositionInfo, &info, sizeof(info)) != 0) {
		return true;
	}

	return SysFileDeleteFile(name);
}

bool SysFileUnlinkHandle(sys_file_t& f) {
	FILE_DISPOSITION_INFO info {};
	info.DeleteFile = TRUE;
	return SetFileInformationByHandle(f.handle, FileDispositionInfo, &info, sizeof(info)) != 0;
}

bool SysFileRenameHandleNoReplace(sys_file_t& f, const std::filesystem::path& dst) {
	if (dst.empty()) {
		return false;
	}
	auto dst_wide = dst.wstring();
	if (GetFileAttributesW(dst_wide.c_str()) != INVALID_FILE_ATTRIBUTES) {
		return false;
	}
	std::vector<char> buffer(sizeof(FILE_RENAME_INFO) + (dst_wide.size() + 1) * sizeof(WCHAR));
	auto* const       info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
	info->ReplaceIfExists  = FALSE;
	info->RootDirectory   = nullptr;
	info->FileNameLength  = static_cast<DWORD>(dst_wide.size() * sizeof(WCHAR));
	std::memcpy(info->FileName, dst_wide.c_str(), (dst_wide.size() + 1) * sizeof(WCHAR));
	return SetFileInformationByHandle(f.handle, FileRenameInfo, info,
	                                  static_cast<DWORD>(buffer.size())) != 0;
}

bool SysFileSeek(sys_file_t& f, uint64_t offset) {
	LARGE_INTEGER s;
	s.QuadPart = static_cast<LONGLONG>(offset);
	return SetFilePointerEx(f.handle, s, nullptr, FILE_BEGIN) != 0;
}

uint64_t SysFileTell(sys_file_t& f) {
	LARGE_INTEGER s {};
	LARGE_INTEGER r {};
	s.QuadPart = 0;
	SetFilePointerEx(f.handle, s, &r, FILE_CURRENT);
	return r.QuadPart;
}

bool SysFileCreateDirectory(const std::filesystem::path& path) {
	auto wide = path.wstring();
	return CreateDirectoryW(wide.c_str(), nullptr) != 0;
}

bool SysFileDeleteFile(const std::filesystem::path& name) {
	auto wide = name.wstring();
	return DeleteFileW(wide.c_str()) != 0;
}

bool SysFileFlush(sys_file_t& f) {
	return FlushFileBuffers(f.handle) != 0;
}

SysFileTimeStruct SysFileGetLastWriteTimeUtc(const std::filesystem::path& name) {
	SysFileTimeStruct a {};
	SysFileTimeStruct w {};
	SysFileGetLastAccessAndWriteTimeUtc(name, a, w);
	return w;
}

void SysFileGetLastAccessAndWriteTimeUtc(const std::filesystem::path& name, SysFileTimeStruct& a,
                                         SysFileTimeStruct& w) {
	// A backup-semantics handle follows symbolic links (GetFileAttributesExW would report the
	// link itself) and can also open directories, whose timestamps the guest reads too.
	const HANDLE handle = CreateFileW(name.c_str(), GENERIC_READ, FILE_SHARE_POSIX, nullptr,
	                                  OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		a.is_invalid = w.is_invalid = true;
		return;
	}
	a.is_invalid = w.is_invalid = (GetFileTime(handle, nullptr, &a.time, &w.time) == 0);
	CloseHandle(handle);
}

void SysFileGetLastAccessAndWriteTimeUtc(sys_file_t& f, SysFileTimeStruct& a,
                                         SysFileTimeStruct& w) {
	a.is_invalid = w.is_invalid = (GetFileTime(f.handle, nullptr, &a.time, &w.time) == 0);
}

bool SysFileGetDents(const std::filesystem::path& path, std::vector<sys_dir_entry_t>& out) {
	const auto pattern = path / L"*";

	WIN32_FIND_DATAW data {};
	HANDLE           h = FindFirstFileW(pattern.c_str(), &data);

	if (h == INVALID_HANDLE_VALUE) {
		if (GetLastError() != ERROR_FILE_NOT_FOUND) {
			return false;
		}
		// ERROR_FILE_NOT_FOUND can also mean an existing directory has no entries.
		std::error_code error;
		return std::filesystem::is_directory(path, error) && !error;
	}

	do {
		std::filesystem::path file_name(data.cFileName);

		sys_dir_entry_t r {};

		r.is_file = ((data.dwFileAttributes & static_cast<DWORD>(FILE_ATTRIBUTE_DIRECTORY)) == 0u);
		r.name    = Common::PathToString(file_name);

		out.push_back(std::move(r));

	} while (FindNextFileW(h, &data) != 0);
	const bool ok = GetLastError() == ERROR_NO_MORE_FILES;

	FindClose(h);
	return ok;
}

bool SysFileGetDents(sys_file_t& f, std::vector<sys_dir_entry_t>& out) {
	std::vector<std::uint8_t> buffer(64 * 1024);
	// Restart on the first request so repeated calls on the same handle begin at the start
	// of the directory; subsequent buffers continue the enumeration.
	FILE_INFO_BY_HANDLE_CLASS info_class = FileIdBothDirectoryRestartInfo;
	for (;;) {
		if (GetFileInformationByHandleEx(f.handle, info_class, buffer.data(),
		                                 static_cast<DWORD>(buffer.size())) == 0) {
			const DWORD error = GetLastError();
			return error == ERROR_NO_MORE_FILES || error == ERROR_FILE_NOT_FOUND;
		}
		info_class = FileIdBothDirectoryInfo;
		for (std::size_t offset = 0;;) {
			const auto* info = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(buffer.data() + offset);
			sys_dir_entry_t r {};
			r.is_file = (info->FileAttributes & static_cast<DWORD>(FILE_ATTRIBUTE_DIRECTORY)) == 0u;
			r.name = Common::PathToString(std::filesystem::path(
			    std::wstring(info->FileName, info->FileNameLength / sizeof(WCHAR))));
			out.push_back(std::move(r));
			if (info->NextEntryOffset == 0) {
				break;
			}
			offset += info->NextEntryOffset;
		}
	}
}

bool SysFileRenameFile(const std::filesystem::path& src, const std::filesystem::path& dst) {
	auto src_wide = src.wstring();
	auto dst_wide = dst.wstring();
	return MoveFileExW(src_wide.c_str(), dst_wide.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
}

bool SysFileRenameNoReplace(const std::filesystem::path& src, const std::filesystem::path& dst,
                            bool* atomic_primitive_unsupported) {
	if (atomic_primitive_unsupported != nullptr) {
		*atomic_primitive_unsupported = false;
	}
	return SysFileRenameFile(src, dst);
}

void SysFileInjectRenameNoReplaceFaultForTests(int /*native_error*/, int /*link_error*/) {}

bool SysFileRenameReplace(const std::filesystem::path& src, const std::filesystem::path& dst) {
	auto src_wide = src.wstring();
	auto dst_wide = dst.wstring();
	return MoveFileExW(src_wide.c_str(), dst_wide.c_str(),
	                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

sys_dir_sync_t* SysFileOpenDirSync(const std::filesystem::path& path) {
	HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_POSIX, nullptr,
	                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return nullptr;
	}
	return new sys_dir_sync_t {handle, false, ProbeDirEnumerable(path)};
}

sys_dir_sync_t* SysFileOpenDirSyncOptional(const std::filesystem::path& path) {
	HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_POSIX, nullptr,
	                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		const DWORD error = GetLastError();
		if (error == ERROR_ACCESS_DENIED) {
			// A caller may rename without permission to open the parent directory for write.
			// FlushFileBuffers requires that access, so treat synchronization as unsupported
			// instead of rejecting an otherwise permitted rename.
			return new sys_dir_sync_t {INVALID_HANDLE_VALUE, true, ProbeDirEnumerable(path)};
		}
		return nullptr;
	}
	return new sys_dir_sync_t {handle, true, ProbeDirEnumerable(path)};
}

bool SysFileDirSyncEnumerable(const sys_dir_sync_t& sync) {
	return sync.enumerable;
}

bool SysFileSyncDir(sys_dir_sync_t& sync) {
	if (sync.handle == INVALID_HANDLE_VALUE) {
		return true;
	}
	if (FlushFileBuffers(sync.handle) != 0) {
		return true;
	}
	const DWORD error = GetLastError();
	if (sync.optional && (error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED)) {
		// Some filesystems permit the move but do not implement flushing a directory handle.
		// Only optional synchronization may treat that as unsupported; required callers still
		// receive the failure.
		return true;
	}
	return false;
}

void SysFileCloseDirSync(sys_dir_sync_t* sync) {
	if (sync->handle != INVALID_HANDLE_VALUE) {
		CloseHandle(sync->handle);
	}
	delete sync;
}

#endif
