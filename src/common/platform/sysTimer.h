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
	constexpr uint64_t NanosPerSecond = 1000000000ull;
	const auto         seconds        = static_cast<int64_t>(f.time);
	const auto         nanos          = static_cast<uint64_t>(f.nanos);
	if (seconds >= 0) {
		const auto limit = static_cast<uint64_t>(INT64_MAX) - nanos;
		if (static_cast<uint64_t>(seconds) > limit / NanosPerSecond) {
			return INT64_MAX;
		}
		return static_cast<int64_t>(static_cast<uint64_t>(seconds) * NanosPerSecond + nanos);
	}
	const auto magnitude = uint64_t {0} - static_cast<uint64_t>(seconds);
	const auto limit     = (uint64_t {1} << 63u) + nanos;
	if (magnitude > limit / NanosPerSecond) {
		return INT64_MIN;
	}
	const auto amount = magnitude * NanosPerSecond - nanos;
	if (amount == (uint64_t {1} << 63u)) {
		return INT64_MIN;
	}
	return -static_cast<int64_t>(amount);
}

#endif

#endif /* KYTY_COMMON_PLATFORM_SYSTIMER_H_ */
