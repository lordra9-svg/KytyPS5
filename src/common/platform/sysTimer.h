#ifndef KYTY_COMMON_PLATFORM_SYSTIMER_H_
#define KYTY_COMMON_PLATFORM_SYSTIMER_H_

#include "common/common.h"

#include <algorithm>
#include <cstdint>
#include <ctime>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h>
#endif

struct SysFileTimeStruct {
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	FILETIME time;
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
	// Nanoseconds preserve sub-second file timestamps.
	time_t time;
	long   nanos;
#endif
	bool is_invalid;
};

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS

// FILETIME counts 100 ns units from 1601-01-01.
inline int64_t SysFileTimeToNs(const SysFileTimeStruct& f) {
	const auto units =
	    static_cast<int64_t>((uint64_t {f.time.dwHighDateTime} << 32u) | f.time.dwLowDateTime);
	// Clamp times outside 1677-2262 instead of overflowing.
	return std::clamp<int64_t>(units - 116444736000000000, INT64_MIN / 100, INT64_MAX / 100) * 100;
}

#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX

inline int64_t SysFileTimeToNs(const SysFileTimeStruct& f) {
#if defined(__SIZEOF_INT128__)
	const __int128 value =
	    static_cast<__int128>(f.time) * 1000000000 + static_cast<__int128>(f.nanos);
	if (value < INT64_MIN) {
		return INT64_MIN;
	}
	if (value > INT64_MAX) {
		return INT64_MAX;
	}
	return static_cast<int64_t>(value);
#else
	const int64_t seconds = static_cast<int64_t>(f.time);
	if (seconds > INT64_MAX / 1000000000 || seconds < INT64_MIN / 1000000000) {
		return seconds > 0 ? INT64_MAX : INT64_MIN;
	}
	return seconds * 1000000000 + f.nanos;
#endif
}

#endif

#endif /* KYTY_COMMON_PLATFORM_SYSTIMER_H_ */
