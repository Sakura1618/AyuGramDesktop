#pragma once

#include <QtCore/QString>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace Ayu::Archive {

struct HistoryScan {
	qint64 peer = 0;
	qint64 topic = 0;
	qint64 floor = 0;
	qint64 since = 0;
	qint64 until = 0;
	qint64 offset = 0;
	qint64 high = 0;
	qint64 batch = 0;
	QString generation;
};

class HistoryPage {
public:
	explicit HistoryPage(HistoryScan scan)
	: _scan(std::move(scan)) {}

	void recordReturnedId(qint64 message) {
		if (message > 0 && message != _scan.topic) {
			_oldestRaw = _oldestRaw ? std::min(_oldestRaw, message) : message;
		}
	}

	bool visit(qint64 peer, qint64 topic, qint64 message, qint64 date) {
		if (peer != _scan.peer || topic != _scan.topic || message == _scan.topic) {
			return false;
		}
		_oldestInScope = _oldestInScope ? std::min(_oldestInScope, message) : message;
		if (message <= _scan.floor || date < _scan.since) {
			_reachedBoundary = true;
			return false;
		}
		if (_scan.until && date >= _scan.until) {
			return false;
		}
		_scan.high = std::max(_scan.high, message);
		return true;
	}

	[[nodiscard]] bool finished() const {
		return _reachedBoundary || !_oldestRaw;
	}

	[[nodiscard]] HistoryScan continuation() const {
		auto next = _scan;
		next.offset = _oldestInScope ? _oldestInScope : _oldestRaw;
		if (!finished() && _scan.offset && next.offset >= _scan.offset) {
			throw std::runtime_error("Telegram history page did not advance.");
		}
		return next;
	}

private:
	HistoryScan _scan;
	qint64 _oldestRaw = 0;
	qint64 _oldestInScope = 0;
	bool _reachedBoundary = false;
};

} // namespace Ayu::Archive
