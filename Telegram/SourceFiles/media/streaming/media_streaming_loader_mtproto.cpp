/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "media/streaming/media_streaming_loader_mtproto.h"

#include "apiwrap.h"
#include "main/main_session.h"
#include "storage/streamed_file_downloader.h"
#include "storage/cache/storage_cache_types.h"

namespace Media {
namespace Streaming {
namespace {

constexpr auto kCheckStatsInterval = crl::time(1000);
constexpr auto kInitialStatsWait = 5 * crl::time(1000);

} // namespace

LoaderMtproto::LoaderMtproto(
	not_null<Storage::DownloadManagerMtproto*> owner,
	const StorageFileLocation &location,
	int64 size,
	Data::FileOrigin origin)
: DownloadMtprotoTask(owner, location, origin)
, _size(size)
, _api(&api().instance())
, _statsTimer([=] { checkStats(); }) {
}

Storage::Cache::Key LoaderMtproto::baseCacheKey() const {
	return v::get<StorageFileLocation>(
		location().data
	).bigFileBaseCacheKey();
}

int64 LoaderMtproto::size() const {
	return _size;
}

void LoaderMtproto::load(int64 offset) {
	crl::on_main(this, [=] {
		if (_downloader) {
			auto bytes = _downloader->readLoadedPart(offset);
			if (!bytes.isEmpty()) {
				cancelForOffset(offset);
				_parts.fire({ offset, std::move(bytes) });
				return;
			}
		}
		if (haveSentRequestForOffset(offset)) {
			return;
		}
		if (_requested.add(offset)) {
			if (useLargeRequests()) {
				scheduleRequests();
			} else {
				addToQueue(_priority);
			}
		}
	});
}

void LoaderMtproto::scheduleRequests() {
	if (_queueScheduled) {
		return;
	}
	_queueScheduled = true;
	crl::on_main(this, [=] {
		_queueScheduled = false;
		if (hasReadyRequest()) {
			addToQueue(_priority);
		}
	});
}

void LoaderMtproto::stop() {
	crl::on_main(this, [=] {
		cancelAllRequests();
		_requested.clear();
		_statsTimer.cancel();
		_stats.clear();
		_firstRequestStart = 0;
		removeFromQueue();
	});
}

void LoaderMtproto::tryRemoveFromQueue() {
	crl::on_main(this, [=] {
		if (_requested.empty() && !haveSentRequests()) {
			removeFromQueue();
		}
	});
}

void LoaderMtproto::cancel(int64 offset) {
	crl::on_main(this, [=] {
		cancelForOffset(offset);
	});
}

void LoaderMtproto::cancelForOffset(int64 offset) {
	if (haveSentRequestForOffset(offset)) {
		const auto request = cancelRequestForOffset(offset);
		const auto till = request.offset + request.limit;
		std::erase_if(_stats, [&](const StatsEntry &entry) {
			return !entry.end
				&& entry.offset >= request.offset
				&& entry.offset < till;
		});
		for (auto part = request.offset; part < till; part += kPartSize) {
			if (part != offset) {
				_requested.add(part);
			}
		}
		scheduleRequests();
	} else {
		_requested.remove(offset);
	}
}

void LoaderMtproto::attachDownloader(
		not_null<Storage::StreamedFileDownloader*> downloader) {
	_downloader = downloader;
}

void LoaderMtproto::clearAttachedDownloader() {
	_downloader = nullptr;
}

void LoaderMtproto::resetPriorities() {
	crl::on_main(this, [=] {
		_requested.resetPriorities();
	});
}

void LoaderMtproto::setPriority(int priority) {
	if (_priority == priority) {
		return;
	}
	if (!_priority && priority) {
		_requested.resetPriorities();
	}
	_priority = priority;
	if (haveSentRequests() || !_requested.empty()) {
		addToQueue(_priority);
	}
}

bool LoaderMtproto::readyToRequest() const {
	return !_requested.empty();
}

bool LoaderMtproto::allowLargeRequests() const {
	return !_priority && isLargeDocument(_size);
}

Storage::DownloadRequest LoaderMtproto::takeNextRequest(int budget) {
	const auto request = _requested.takeRequest(_size, budget);
	const auto time = crl::now();
	if (!_firstRequestStart) {
		_firstRequestStart = time;
	}
	for (auto i = 0; i < request.limit; i += kPartSize) {
		_stats.push_back({ .start = time, .offset = request.offset + i });
	}
	return request;
}

bool LoaderMtproto::feedPart(int64 offset, const QByteArray &bytes) {
	if (!Storage::ValidDownloadPart(offset, bytes.size(), _size)) {
		cancelOnFail();
		return false;
	}
	const auto time = crl::now();
	for (auto &entry : _stats) {
		if (!entry.end
			&& entry.offset >= offset
			&& entry.offset < offset + bytes.size()) {
			entry.end = time;
		}
	}
	if (!_statsTimer.isActive()) {
		const auto checkAt = std::max(
			time + kCheckStatsInterval,
			_firstRequestStart + kInitialStatsWait);
		_statsTimer.callOnce(checkAt - time);
	}
	if (bytes.size() <= kPartSize) {
		_parts.fire({ offset, bytes });
		return true;
	}
	const auto weak = base::make_weak(this);
	for (auto i = 0; i < bytes.size(); i += kPartSize) {
		_parts.fire({ offset + i, bytes.mid(i, kPartSize) });
		if (!weak) {
			return false;
		}
	}
	return true;
}

void LoaderMtproto::cancelOnFail() {
	_parts.fire({ LoadedPart::kFailedOffset });
}

rpl::producer<LoadedPart> LoaderMtproto::parts() const {
	return _parts.events();
}

rpl::producer<SpeedEstimate> LoaderMtproto::speedEstimate() const {
	return _speedEstimate.events();
}

void LoaderMtproto::checkStats() {
	const auto time = crl::now();
	const auto from = time - kInitialStatsWait;
	std::erase_if(_stats, [&](const StatsEntry &entry) {
		return entry.end && entry.end < from;
	});
	if (_stats.empty()) {
		return;
	}
	// Count duration for which at least one request was in progress.
	// This is the time we should consider for download speed.
	// We don't count time when no requests were in progress.
	auto durationCountedTill = _stats.front().start;
	auto duration = crl::time(0);
	auto received = int64(0);
	for (const auto &entry : _stats) {
		if (entry.start > durationCountedTill) {
			durationCountedTill = entry.start;
		}
		const auto till = entry.end ? entry.end : time;
		if (till > durationCountedTill) {
			duration += (till - durationCountedTill);
			durationCountedTill = till;
		}
		if (entry.end) {
			received += std::min(kPartSize, _size - entry.offset);
		}
	}
	if (duration) {
		_speedEstimate.fire({
			.bytesPerSecond = int(std::clamp(
				int64(received * 1000 / duration),
				int64(0),
				int64(64 * 1024 * 1024))),
			.unreliable = (received < 3 * Storage::kDownloadPartSize),
		});
	}
}

} // namespace Streaming
} // namespace Media
