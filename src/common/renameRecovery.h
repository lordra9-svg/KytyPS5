#ifndef KYTY_COMMON_RENAME_RECOVERY_H_
#define KYTY_COMMON_RENAME_RECOVERY_H_

#include "common/stringUtils.h"

#include <cctype>
#include <string_view>

namespace Common {

inline constexpr std::string_view kRenameBackupMagic    = "kyty-rename-v2\n";
inline constexpr std::string_view kRenamePointerMagic   = "kyty-rename-pointer-v1\n";
inline constexpr std::string_view kRenameRecoveryPrefix = ".kyty-rename-";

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

inline bool IsRenameMetaName(std::string_view name) {
	return ToLower(name).ends_with(".meta");
}

} // namespace Common

#endif /* KYTY_COMMON_RENAME_RECOVERY_H_ */
