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
	bool                  has_transaction       = false;
	uint64_t              transaction_id        = 0;
	sys_file_identity_t   source_identity {};
	sys_file_identity_t   backup_identity {};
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
		} else if (line.starts_with("backup_claim=")) {
			const auto value = line.substr(13);
			if (value.empty() || value == "." || value == ".." ||
			    value.find_first_of("/\\") != std::string_view::npos ||
			    !IsRenameRecoveryName(value) || !IsRenameTempName(value)) {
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
	const auto remaining = contents.size() - pos;
	if (!have_destination_length || !have_source_length || destination_length == 0 ||
	    source_length == 0 || destination_length > remaining ||
	    source_length != remaining - destination_length) {
		return {};
	}
	const auto destination_name = contents.substr(pos, destination_length);
	if (destination_name.find_first_of("/\\") != std::string_view::npos ||
	    destination_name == "." || destination_name == "..") {
		return {};
	}
	const auto source_name = contents.substr(pos + destination_length, source_length);
	record.destination_name = PathFromUtf8(destination_name);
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
	if (target.empty()) {
		return {};
	}
	return RenamePointer {transaction_id, PathFromUtf8(target)};
}

} // namespace Common

#endif /* KYTY_COMMON_RENAME_RECOVERY_H_ */
