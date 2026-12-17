/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <algorithm>
#include <cstdint>

namespace Storage {

inline constexpr auto kDownloadPartSize = 128 * 1024;
inline constexpr auto kMaxDownloadRequest = 1024 * 1024;
inline constexpr auto kMaxBulkDownloadWindow = 8 * kMaxDownloadRequest;
inline constexpr auto kMaxDownloadBaselineMs = 3000;
inline constexpr auto kSlowDownloadRequestMs = 2000;
inline constexpr auto kMinBulkDownloadSize = 4 * kMaxDownloadRequest;
inline constexpr auto kPartsPerRequest = kMaxDownloadRequest
	/ kDownloadPartSize;
inline constexpr auto kDownloadWindowParts = 12 * kPartsPerRequest;

struct DownloadRequest {
	std::int64_t offset = 0;
	int limit = kDownloadPartSize;
};

[[nodiscard]] constexpr bool ValidDownloadPart(
		std::int64_t offset,
		std::int64_t length,
		std::int64_t size) {
	return offset >= 0
		&& !(offset % kDownloadPartSize)
		&& length > 0
		&& length <= size - offset
		&& (!(length % kDownloadPartSize) || length == size - offset);
}

// getFile ranges must fit within a single aligned MiB.
[[nodiscard]] constexpr int DownloadRequestSize(
		std::int64_t offset,
		std::int64_t available,
		int budget) {
	auto result = kDownloadPartSize;
	while (result < kMaxDownloadRequest
		&& 2 * result <= available
		&& 2 * result <= budget
		&& !(offset % (2 * result))) {
		result *= 2;
	}
	return result;
}

[[nodiscard]] constexpr int BulkDownloadLimit(int window) {
	return (window <= kMaxDownloadRequest)
		? kMaxDownloadRequest / 4
		: (window < 6 * kMaxDownloadRequest)
		? kMaxDownloadRequest / 2
		: kMaxDownloadRequest;
}

[[nodiscard]] constexpr std::int64_t AdjustedDownloadDuration(
		std::int64_t elapsedMs,
		std::int64_t fastestMs) {
	constexpr auto kLatencyThresholdMs = 750;
	return elapsedMs - std::max<std::int64_t>(
		0,
		fastestMs - kLatencyThresholdMs);
}

[[nodiscard]] constexpr int NextDownloadWindow(
		int window,
		int requested,
		std::int64_t elapsedMs) {
	constexpr auto kFastRequestMs = 1200;
	if (elapsedMs >= kSlowDownloadRequestMs) {
		const auto unit = (window >= 2 * kMaxDownloadRequest)
			? kMaxDownloadRequest
			: kDownloadPartSize;
		return std::max(2 * kDownloadPartSize, window / (2 * unit) * unit);
	} else if (requested == window && elapsedMs < kFastRequestMs) {
		return std::min({
			window * 2,
			window + kMaxDownloadRequest,
			kMaxBulkDownloadWindow,
		});
	}
	return window;
}

} // namespace Storage
