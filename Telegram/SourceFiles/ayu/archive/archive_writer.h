#pragma once

#include "ayu/archive/archive_file.h"

#include <QtCore/QObject>
#include <QtCore/QThread>

namespace Ayu::Archive {

struct DiskResult {
	qint64 offset = 0;
	QString error;
};

class Writer {
public:
	using Callback = std::function<void(DiskResult)>;
	Writer(QObject *owner, QString path, Row job);
	~Writer();
	void open(Callback callback);
	void write(QByteArray data, Callback callback);
	void publish(Callback callback);
	void close(Callback callback);

private:
	void post(std::function<void()> operation, Callback callback);
	void dispose();
	QObject *const _owner;
	QObject *const _context;
	QThread _thread;
	const QString _path;
	const Row _job;
	std::unique_ptr<Store> _store;
	std::unique_ptr<ArchiveFile> _file;
	qint64 _committed = 0;
};

} // namespace Ayu::Archive
