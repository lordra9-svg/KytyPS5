#ifndef KYTY_COMMON_PLATFORM_SYSFILEIO_H_
#define KYTY_COMMON_PLATFORM_SYSFILEIO_H_

#include "common/common.h"
#include "common/platform/sysTimer.h"

#include <filesystem>
#include <string>
#include <vector>

// The native file representation is private to the platform implementation.
struct sys_file_t; // NOLINT(readability-identifier-naming)

// NOLINTNEXTLINE(readability-identifier-naming)
struct sys_file_identity_t {
	uint64_t device = 0;
	uint64_t inode  = 0;
	// False when the host filesystem may change the queried ID across a rename (for example
	// FAT/exFAT on Windows). Live operations may accept a same-device mismatch only when
	// explicitly allowed; recovery reconciliation stays strict.
	bool stable = true;
};

// NOLINTNEXTLINE(readability-identifier-naming)
struct sys_dir_entry_t {
	std::string name;
	bool        is_file;
};

void        SysFileRead(void* data, uint32_t size, sys_file_t& f,
                        uint32_t* bytes_read = nullptr); // NOLINT(google-runtime-references)
void        SysFileWrite(const void* data, uint32_t size, sys_file_t& f,
                         uint32_t* bytes_written = nullptr); // NOLINT(google-runtime-references)
// The open functions return nullptr on failure.
sys_file_t* SysFileCreate(const std::filesystem::path& file_name);
sys_file_t* SysFileCreateExclusive(const std::filesystem::path& file_name);
sys_file_t* SysFileOpenR(const std::filesystem::path& file_name);
sys_file_t* SysFileOpenW(const std::filesystem::path& file_name);
sys_file_t* SysFileOpenRw(const std::filesystem::path& file_name);
sys_file_t* SysFileOpenDir(const std::filesystem::path& file_name);
// Opens a handle pinned to an existing entry without following a final symbolic link.
sys_file_t* SysFileOpenNoFollow(const std::filesystem::path& path);
void        SysFileClose(sys_file_t* f);
uint64_t    SysFileSize(sys_file_t& f);                    // NOLINT(google-runtime-references)
bool        SysFileSeek(sys_file_t& f, uint64_t offset);   // NOLINT(google-runtime-references)
uint64_t    SysFileTell(sys_file_t& f);                    // NOLINT(google-runtime-references)
bool        SysFileTruncate(sys_file_t& f, uint64_t size); // NOLINT(google-runtime-references)
bool        SysFileUnlink(sys_file_t&                  f,
                          const std::filesystem::path& name); // NOLINT(google-runtime-references)
// Delete or rename the entry a pinned handle refers to. Linux has no unlink/rename-by-fd,
// so these return false there and callers use verified name operations with the pinned
// handle identity checked immediately before acting.
bool        SysFileUnlinkHandle(sys_file_t& f); // NOLINT(google-runtime-references)
bool        SysFileRenameHandleNoReplace(sys_file_t&                  f,
                                         const std::filesystem::path& dst); // NOLINT(google-runtime-references)
bool        SysFileGetInfo(const std::filesystem::path& name, bool* is_file, uint64_t* size);
bool        SysFileGetIdentity(const std::filesystem::path& name, sys_file_identity_t& out);
bool        SysFileGetEntryIdentity(const std::filesystem::path& name, sys_file_identity_t& out);
bool        SysFileGetIdentity(sys_file_t& f, sys_file_identity_t& out);
bool        SysFileCreateDirectory(const std::filesystem::path& path);
bool        SysFileDeleteFile(const std::filesystem::path& name);
bool        SysFileFlush(sys_file_t& f); // NOLINT(google-runtime-references)
SysFileTimeStruct SysFileGetLastWriteTimeUtc(const std::filesystem::path& name);
// NOLINTNEXTLINE(google-runtime-references)
void SysFileGetLastAccessAndWriteTimeUtc(const std::filesystem::path& name, SysFileTimeStruct& a,
                                         SysFileTimeStruct& w);
// NOLINTNEXTLINE(google-runtime-references)
void SysFileGetLastAccessAndWriteTimeUtc(sys_file_t& f, SysFileTimeStruct& a, SysFileTimeStruct& w);
// NOLINTNEXTLINE(google-runtime-references)
bool SysFileGetDents(const std::filesystem::path& path, std::vector<sys_dir_entry_t>& out);
// NOLINTNEXTLINE(google-runtime-references)
bool SysFileGetDents(sys_file_t& f, std::vector<sys_dir_entry_t>& out);
bool SysFileRenameFile(const std::filesystem::path& src, const std::filesystem::path& dst);
bool SysFileRenameNoReplace(const std::filesystem::path& src, const std::filesystem::path& dst,
                            bool* atomic_primitive_unsupported = nullptr);
bool SysFileRenameReplace(const std::filesystem::path& src, const std::filesystem::path& dst);
// Test-only fault injection for the no-replace rename path; 0 disables a fault.
void SysFileInjectRenameNoReplaceFaultForTests(int native_error, int link_error);
struct sys_dir_sync_t; // NOLINT(readability-identifier-naming)
sys_dir_sync_t* SysFileOpenDirSync(const std::filesystem::path& path);
sys_dir_sync_t* SysFileOpenDirSyncOptional(const std::filesystem::path& path);
bool            SysFileDirSyncEnumerable(const sys_dir_sync_t& sync);
bool            SysFileSyncDir(sys_dir_sync_t& sync); // NOLINT(google-runtime-references)
void            SysFileCloseDirSync(sys_dir_sync_t* sync);

#endif /* KYTY_COMMON_PLATFORM_SYSFILEIO_H_ */
