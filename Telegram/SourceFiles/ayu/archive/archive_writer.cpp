#include "ayu/archive/archive_writer.h"

#include <QtCore/QDebug>

namespace Ayu::Archive {

Writer::Writer(QObject *owner, QString path, Row job)
: _owner(owner)
, _context(new QObject())
, _path(std::move(path))
, _job(std::move(job)) {
	_context->moveToThread(&_thread);
	QObject::connect(&_thread, &QThread::finished, _context, &QObject::deleteLater);
	_thread.start();
}

Writer::~Writer() {
	QMetaObject::invokeMethod(
		_context,
		[this] {
			try {
				dispose();
			} catch (const std::exception &e) {
				qWarning() << "Media archive final checkpoint:" << e.what();
			}
		},
		Qt::BlockingQueuedConnection);
	_thread.quit();
	_thread.wait();
}

void Writer::post(std::function<void()> operation, Callback callback) {
	QMetaObject::invokeMethod(
		_context,
		[=, this] {
			auto result = DiskResult();
			try {
				operation();
				result.offset = _file ? _file->offset() : _committed;
			} catch (const std::exception &e) {
				result.error = QString::fromUtf8(e.what());
			}
			QMetaObject::invokeMethod(
				_owner,
				[=] { callback(result); },
				Qt::QueuedConnection);
		},
		Qt::QueuedConnection);
}

void Writer::open(Callback callback) {
	post(
		[this] {
			_store = std::make_unique<Store>(_path, false);
			_file = std::make_unique<ArchiveFile>(*_store, _job);
			_committed = _file->offset();
		},
		std::move(callback));
}

void Writer::write(QByteArray data, Callback callback) {
	post(
		[this, data = std::move(data)] {
			_file->append(data);
			if (_file->offset() - _committed >= 4 * 1024 * 1024) {
				_file->checkpoint();
				_committed = _file->offset();
			}
		},
		std::move(callback));
}

void Writer::publish(Callback callback) {
	post([this] { _file->publish(); }, std::move(callback));
}

void Writer::dispose() {
	if (_file) {
		auto file = std::move(_file);
		file->checkpoint();
		_committed = file->offset();
	}
	_store.reset();
}

void Writer::close(Callback callback) {
	post([this] { dispose(); }, std::move(callback));
}

} // namespace Ayu::Archive
