#pragma once

#include "ayu/archive/archive_store.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QFile>

namespace Ayu::Archive {

class ArchiveFile {
public:
	ArchiveFile(Store &store, const Row &job);
	~ArchiveFile();
	void append(const QByteArray &bytes);
	void checkpoint();
	void publish();
	[[nodiscard]] qint64 offset() const;
	[[nodiscard]] bool recoveringPublication() const;

private:
	Store &_store;
	std::unique_ptr<QLockFile> _writer;
	Row _job;
	QFile _file;
	QCryptographicHash _pending{ QCryptographicHash::Sha256 };
	qint64 _offset = 0;
	qint64 _committed = 0;

};

} // namespace Ayu::Archive
