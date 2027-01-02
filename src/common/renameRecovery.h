#ifndef KYTY_COMMON_RENAME_RECOVERY_H_
#define KYTY_COMMON_RENAME_RECOVERY_H_

#include "common/platform/sysFileIO.h"
#include "common/stringUtils.h"

#include <charconv>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace Common {

inline constexpr std::string_view kRenameBackupMagic    = "kyty-rename-v2\n";
inline constexpr std::string_view kRenamePointerMagic   = "kyty-rename-pointer-v1\n";
inline constexpr std::string_view kRenameRecoveryPrefix = ".kyty-rename-";
inline constexpr uint64_t         kRenameRecoveryMaxSize = 128u * 1024u;

inline bool IsRenameRecoveryName(std::string_view name) {
	if (name.size() < kRenameRecoveryPrefix.size()) {
		return false;
	}
	for (size_t i = 0; i < kRenameRecoveryPrefix.size(); ++i) {
		if (std::tolower(static_cast<unsigned char>(name[i])) != kRenameRecoveryPrefix[i]) {
			return false;
		}
	}
	return true;
}

inline bool IsRenameTempName(std::string_view name) {
	if (!IsRenameRecoveryName(name)) {
		return false;
	}
	const auto lower = ToLower(name);
	return lower.find(".meta.tmp-") != std::string::npos;
}

inline constexpr std::string_view kRenameNoReplaceTempPrefix =
    ".kyty-rename-noreplace-";
inline constexpr std::string_view kRenameNoReplaceTempSuffix = ".meta.tmp-fallback";
// Sidecar binding file written next to a private no-replace fallback temp name. Its contents
// are the absolute host path of the destination the temp entry was detached from, so a crash
// can still locate and verify the destination link when it lives in another directory.
inline constexpr std::string_view kRenameNoReplaceTempBindingSuffix = ".dest";

// Private temp name used by the link-then-rename no-replace fallback while it detaches the
// source name: ".kyty-rename-noreplace-<32 hex>.meta.tmp-fallback". It is also a regular
// recovery temp name (hidden from guests and skipped by artifact rules) and is only matched
// here so recovery can reconcile a crash artifact created by the fallback itself.
inline bool IsRenameNoReplaceTempName(std::string_view name) {
	if (!IsRenameTempName(name)) {
		return false;
	}
	const auto lower = ToLower(name);
	if (!lower.starts_with(kRenameNoReplaceTempPrefix) ||
	    !lower.ends_with(kRenameNoReplaceTempSuffix)) {
		return false;
	}
	const auto hex_size =
	    lower.size() - kRenameNoReplaceTempPrefix.size() - kRenameNoReplaceTempSuffix.size();
	if (hex_size != 32) {
		return false;
	}
	for (size_t i = kRenameNoReplaceTempPrefix.size();
	     i < kRenameNoReplaceTempPrefix.size() + hex_size; ++i) {
		const auto c = lower[i];
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
			return false;
		}
	}
	return true;
}

// True when name is exactly a valid no-replace fallback temp name followed by the binding
// suffix. The binding file is also a regular recovery temp name (it contains ".meta.tmp-"),
// so guests cannot see it and generic artifact rules skip it, but it is not a temp entry
// itself and never matches IsRenameNoReplaceTempName.
inline bool IsRenameNoReplaceTempBindingName(std::string_view name) {
	if (!name.ends_with(kRenameNoReplaceTempBindingSuffix)) {
		return false;
	}
	return IsRenameNoReplaceTempName(
	    name.substr(0, name.size() - kRenameNoReplaceTempBindingSuffix.size()));
}

inline std::filesystem::path RenameNoReplaceTempBindingPath(
    const std::filesystem::path& temp_path) {
	return std::filesystem::path(temp_path.native() +
	                             std::filesystem::path(kRenameNoReplaceTempBindingSuffix).native());
}

// A binding file stores the absolute host destination path as plain UTF-8 text (no trailing
// NUL). Bound the size so a foreign oversized file is never read into memory unboundedly.
inline constexpr uint64_t kRenameNoReplaceTempBindingMaxSize = 4096;

// Strict UTF-8 validation used before converting recovery-controlled bytes with PathFromUtf8,
// which can throw on Windows for invalid UTF-8 while exceptions are disabled. Rejects overlong
// encodings, UTF-16 surrogates, code points above U+10FFFF and truncated sequences.
inline bool IsValidUtf8(std::string_view text) {
	const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
	const auto  size  = text.size();
	for (size_t i = 0; i < size;) {
		const unsigned char first = bytes[i];
		if (first < 0x80u) {
			++i;
			continue;
		}
		size_t   length     = 0;
		uint32_t code_point = 0;
		uint32_t minimum    = 0;
		if (first >= 0xC2u && first <= 0xDFu) {
			length     = 2;
			code_point = first & 0x1Fu;
			minimum    = 0x80u;
		} else if (first >= 0xE0u && first <= 0xEFu) {
			length     = 3;
			code_point = first & 0x0Fu;
			minimum    = 0x800u;
		} else if (first >= 0xF0u && first <= 0xF4u) {
			length     = 4;
			code_point = first & 0x07u;
			minimum    = 0x10000u;
		} else {
			return false;
		}
		if (size - i < length) {
			return false;
		}
		for (size_t j = 1; j < length; ++j) {
			const unsigned char next = bytes[i + j];
			if ((next & 0xC0u) != 0x80u) {
				return false;
			}
			code_point = (code_point << 6u) | (next & 0x3Fu);
		}
		if (code_point < minimum || code_point > 0x10FFFFu ||
		    (code_point >= 0xD800u && code_point <= 0xDFFFu)) {
			return false;
		}
		i += length;
	}
	return true;
}

inline bool IsValidRenameNoReplaceTempBindingDestination(std::string_view contents) {
	if (contents.empty() || contents.size() > kRenameNoReplaceTempBindingMaxSize ||
	    contents.find('\0') != std::string_view::npos || !IsValidUtf8(contents)) {
		return false;
	}
	// Invalid UTF-8 is rejected before conversion; for valid UTF-8, PathFromUtf8 and
	// lexically_normal are non-throwing and an invalid binding is rejected by the
	// absolute/normalized comparison rather than by exceptions.
	const auto path = PathFromUtf8(contents);
	return path.is_absolute() && PathToString(path) == PathToString(path.lexically_normal());
}

// Make destination a normalized absolute host path for a binding sidecar without following a
// final symbolic link: the parent directory is canonicalized (resolving relative spellings and
// parent symlinks) and the final name is appended unchanged, so the recorded target keeps its
// semantics. Trailing separators are stripped. Returns an empty path when the destination
// cannot be normalized or the result would not be a valid binding destination, so the caller
// skips the optional binding instead of aborting the fallback.
inline std::filesystem::path ResolveRenameBindingDestination(
    const std::filesystem::path& destination) {
	std::filesystem::path stripped = destination;
	while (stripped.filename().empty() && stripped.has_parent_path() &&
	       stripped != stripped.root_path()) {
		stripped = stripped.parent_path();
	}
	const auto name = stripped.filename();
	if (stripped.empty() || name.empty() || name == "." || name == "..") {
		return {};
	}
	auto            parent = stripped.parent_path();
	std::error_code error;
	if (parent.empty()) {
		parent = std::filesystem::path(".");
	}
	if (!parent.is_absolute()) {
		parent = std::filesystem::absolute(parent, error);
		if (error) {
			return {};
		}
	}
	parent = std::filesystem::weakly_canonical(parent, error);
	if (error || parent.empty() || !parent.is_absolute()) {
		return {};
	}
	const auto resolved = parent / name;
	if (!IsValidRenameNoReplaceTempBindingDestination(PathToString(resolved))) {
		return {};
	}
	return resolved;
}

inline bool IsRenameMetaName(std::string_view name) {
	return ToLower(name).ends_with(".meta");
}

enum class RenameRecoveryState { Staged, Installing, Installed, Committed, RollingBack };

struct RenameRecoveryRecord {
	std::filesystem::path destination_name;
	std::filesystem::path source_path;
	std::filesystem::path backup_claim_path;
	RenameRecoveryState   state                 = RenameRecoveryState::Staged;
	bool                  source_identity_known = false;
	bool                  backup_identity_known = false;
	// Optional identity of the metadata directory that owns this record. When known, a replay
	// can translate recorded device numbers that equal the recorded directory device to the
	// current directory device (host st_dev may change across reboot or remount) while still
	// requiring exact inode equality and rejecting entries from other filesystems.
	bool                  dir_identity_known = false;
	bool                  has_transaction    = false;
	uint64_t              transaction_id     = 0;
	sys_file_identity_t   source_identity {};
	sys_file_identity_t   backup_identity {};
	sys_file_identity_t   dir_identity {};
};

inline std::optional<RenameRecoveryRecord> ParseRenameRecoveryMetadata(
    std::string_view contents) {
	if (!contents.starts_with(kRenameBackupMagic)) {
		return {};
	}
	const auto parse_u64 = [](std::string_view text, auto& value) {
		const auto* first  = text.data();
		const auto* last   = first + text.size();
		const auto  result = std::from_chars(first, last, value);
		return result.ec == std::errc() && result.ptr == last;
	};
	RenameRecoveryRecord record;
	size_t               destination_length      = 0;
	size_t               source_length           = 0;
	bool                 have_destination_length = false;
	bool                 have_source_length      = false;
	bool                 have_dir_identity       = false;
	bool                 have_dir_device         = false;
	bool                 have_dir_inode          = false;
	size_t               pos = kRenameBackupMagic.size();
	while (pos < contents.size()) {
		const auto line_end = contents.find('\n', pos);
		if (line_end == std::string_view::npos) {
			return {};
		}
		const auto line = contents.substr(pos, line_end - pos);
		pos             = line_end + 1;
		if (line == "state=staged") {
			record.state = RenameRecoveryState::Staged;
		} else if (line == "state=installing") {
			record.state = RenameRecoveryState::Installing;
		} else if (line == "state=installed") {
			record.state = RenameRecoveryState::Installed;
		} else if (line == "state=committed") {
			record.state = RenameRecoveryState::Committed;
		} else if (line == "state=rolling_back") {
			record.state = RenameRecoveryState::RollingBack;
		} else if (line.starts_with("transaction=")) {
			if (!parse_u64(line.substr(12), record.transaction_id)) {
				return {};
			}
			record.has_transaction = true;
		} else if (line.starts_with("source_identity=")) {
			const auto value = line.substr(16);
			if (value != "0" && value != "1") {
				return {};
			}
			record.source_identity_known = value == "1";
		} else if (line.starts_with("source_device=")) {
			if (!parse_u64(line.substr(14), record.source_identity.device)) {
				return {};
			}
		} else if (line.starts_with("source_inode=")) {
			if (!parse_u64(line.substr(13), record.source_identity.inode)) {
				return {};
			}
		} else if (line.starts_with("backup_identity=")) {
			const auto value = line.substr(16);
			if (value != "0" && value != "1") {
				return {};
			}
			record.backup_identity_known = value == "1";
		} else if (line.starts_with("backup_device=")) {
			if (!parse_u64(line.substr(14), record.backup_identity.device)) {
				return {};
			}
		} else if (line.starts_with("backup_inode=")) {
			if (!parse_u64(line.substr(13), record.backup_identity.inode)) {
				return {};
			}
		} else if (line.starts_with("dir_identity=")) {
			const auto value = line.substr(13);
			if (value != "0" && value != "1") {
				return {};
			}
			record.dir_identity_known = value == "1";
			have_dir_identity         = true;
		} else if (line.starts_with("dir_device=")) {
			if (!parse_u64(line.substr(11), record.dir_identity.device)) {
				return {};
			}
			have_dir_device = true;
		} else if (line.starts_with("dir_inode=")) {
			if (!parse_u64(line.substr(10), record.dir_identity.inode)) {
				return {};
			}
			have_dir_inode = true;
		} else if (line.starts_with("backup_claim=")) {
			const auto value = line.substr(13);
			if (value.empty() || value == "." || value == ".." ||
			    value.find('\0') != std::string_view::npos ||
			    value.find_first_of("/\\") != std::string_view::npos ||
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
			    value.find(':') != std::string_view::npos ||
#endif
			    !IsRenameRecoveryName(value) || !IsRenameTempName(value) ||
			    !IsValidUtf8(value)) {
				return {};
			}
			record.backup_claim_path = PathFromUtf8(value);
		} else if (line.starts_with("destination_length=")) {
			if (!parse_u64(line.substr(19), destination_length)) {
				return {};
			}
			have_destination_length = true;
		} else if (line.starts_with("source_length=")) {
			if (!parse_u64(line.substr(14), source_length)) {
				return {};
			}
			have_source_length = true;
		} else {
			return {};
		}
		if (have_destination_length && have_source_length) {
			break;
		}
	}
	const auto have_any_dir_identity = have_dir_identity || have_dir_device || have_dir_inode;
	if (have_any_dir_identity && (!have_dir_identity || !have_dir_device || !have_dir_inode)) {
		// The optional directory identity is emitted as one complete group. A partial group
		// is malformed rather than silently ignored, so a truncated record cannot replay with
		// unverified device translation.
		return {};
	}
	if (!record.dir_identity_known) {
		record.dir_identity.device = 0;
		record.dir_identity.inode  = 0;
	}
	const auto remaining = contents.size() - pos;
	if (!have_destination_length || !have_source_length || destination_length == 0 ||
	    source_length == 0 || destination_length > remaining ||
	    source_length != remaining - destination_length) {
		return {};
	}
	const auto destination_name = contents.substr(pos, destination_length);
	if (destination_name.find('\0') != std::string_view::npos ||
	    destination_name.find_first_of("/\\") != std::string_view::npos ||
	    destination_name == "." || destination_name == "..") {
		return {};
	}
	const auto source_name = contents.substr(pos + destination_length, source_length);
	if (source_name.find('\0') != std::string_view::npos ||
	    !IsValidUtf8(destination_name) || !IsValidUtf8(source_name)) {
		return {};
	}
	const auto parsed_destination = PathFromUtf8(destination_name);
	if (parsed_destination.has_root_name() || parsed_destination.has_root_directory() ||
	    parsed_destination.has_parent_path() ||
	    parsed_destination.filename() != parsed_destination) {
		return {};
	}
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (destination_name.find(':') != std::string_view::npos) {
		return {};
	}
#endif
	record.destination_name = parsed_destination;
	record.source_path      = PathFromUtf8(source_name);
	return record;
}

struct RenamePointer {
	uint64_t              transaction_id = 0;
	std::filesystem::path target_meta;
};

inline std::optional<RenamePointer> ParseRenamePointer(std::string_view contents) {
	if (!contents.starts_with(kRenamePointerMagic)) {
		return {};
	}
	const auto rest     = contents.substr(kRenamePointerMagic.size());
	const auto line_end = rest.find('\n');
	if (line_end == std::string_view::npos) {
		return {};
	}
	uint64_t   transaction_id = 0;
	const auto id_text        = rest.substr(0, line_end);
	const auto result =
	    std::from_chars(id_text.data(), id_text.data() + id_text.size(), transaction_id);
	if (result.ec != std::errc() || result.ptr != id_text.data() + id_text.size()) {
		return {};
	}
	const auto target = rest.substr(line_end + 1);
	if (target.empty() || target.find('\0') != std::string_view::npos ||
	    !IsValidUtf8(target)) {
		return {};
	}
	return RenamePointer {transaction_id, PathFromUtf8(target)};
}

} // namespace Common

#endif /* KYTY_COMMON_RENAME_RECOVERY_H_ */
