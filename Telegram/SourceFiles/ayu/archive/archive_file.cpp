#include "ayu/archive/archive_file.h"

#include <QtCore/QDir>
#include <QtCore/QDebug>
#include <QtCore/QFileInfo>
#include <QtCore/QTemporaryFile>

#include <algorithm>
#include <cerrno>
#include <stdexcept>
#include <system_error>

#ifdef Q_OS_WIN
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if __has_include(<sys/syscall.h>)
#include <sys/syscall.h>
#endif
#endif

namespace Ayu::Archive {
namespace {

[[noreturn]] void Fail(const QString &reason) {
	throw std::runtime_error(reason.toUtf8().constData());
}

std::unique_ptr<QLockFile> TryLockJob(Store &store, qint64 id) {
	auto base = store.db().path();
	if (base.isEmpty()) {
		base =
			QDir(QDir::tempPath()).filePath(store.setting(QStringLiteral("instance")));
	}
	auto lock =
		std::make_unique<QLockFile>(base + QStringLiteral(".%1.transfer.lock").arg(id));
	lock->setStaleLockTime(0);
	return lock->tryLock() ? std::move(lock) : nullptr;
}

std::unique_ptr<QLockFile> LockJob(Store &store, qint64 id) {
	auto lock = TryLockJob(store, id);
	if (!lock) {
		Fail(QStringLiteral("Archive transfer is still closing. Try again shortly."));
	}
	return lock;
}

void Flush(QFile &file) {
	if (!file.flush()) {
		Fail(file.errorString());
	}
#ifdef Q_OS_WIN
	const auto ok = (::_commit(file.handle()) == 0);
#else
	const auto ok = (::fsync(file.handle()) == 0);
#endif
	if (!ok) {
		throw std::system_error(errno, std::generic_category(), "flush archive");
	}
}

void FlushDirectory(const QString &path) {
#ifndef Q_OS_WIN
	const auto directory = QFile::encodeName(QFileInfo(path).absolutePath());
	const auto fd = ::open(directory.constData(), O_RDONLY | O_DIRECTORY);
	if (fd < 0) {
		throw std::system_error(
			errno,
			std::generic_category(),
			"open archive directory");
	}
	const auto error = ::fsync(fd) ? errno : 0;
	const auto closeError = ::close(fd) ? errno : 0;
	if (error && error != EINVAL && error != EOPNOTSUPP) {
		throw std::system_error(
			error,
			std::generic_category(),
			"sync archive directory");
	} else if (closeError) {
		throw std::system_error(
			closeError,
			std::generic_category(),
			"close archive directory");
	}
#endif
}

QString FileKey(QFile &file) {
#ifdef Q_OS_WIN
	auto data = BY_HANDLE_FILE_INFORMATION();
	const auto handle = reinterpret_cast<HANDLE>(::_get_osfhandle(file.handle()));
	if (::GetFileInformationByHandle(handle, &data)
		&& (data.nFileIndexHigh || data.nFileIndexLow)) {
		return QStringLiteral("win:%1:%2:%3")
			.arg(data.dwVolumeSerialNumber)
			.arg(data.nFileIndexHigh)
			.arg(data.nFileIndexLow);
	}
#else
	struct stat data = {};
	if (::fstat(file.handle(), &data) == 0 && data.st_ino) {
		return QStringLiteral("unix:%1:%2")
			.arg(qulonglong(data.st_dev))
			.arg(qulonglong(data.st_ino));
	}
#endif
	return {};
}

qint64 Modified(QFile &file) {
	return QFileInfo(file).lastModified().toMSecsSinceEpoch();
}

QString NewPartTemplate(Store &store, qint64 id, const QString &path) {
	if (!QDir::isAbsolutePath(path)) {
		Fail(QStringLiteral("An absolute archive directory is required."));
	}
	const auto dir = QFileInfo(path).absoluteDir();
	if (!dir.mkpath(QStringLiteral("."))) {
		Fail(QStringLiteral("Cannot open archive directory: ") + dir.path());
	}
	return dir.filePath(QStringLiteral(".ayu-%1-%2-XXXXXX.part")
							.arg(store.setting(QStringLiteral("instance")))
							.arg(id));
}

QString CreatedPartPath(const QString &pattern, QTemporaryFile &file) {
	// Use the template directory because Qt 5 may return a bare "UNC/" prefix.
	const auto name = QFileInfo(file.fileName()).fileName();
	if (name.isEmpty()) {
		Fail(QStringLiteral("Cannot determine the archive temporary file name."));
	}
	return QFileInfo(pattern).absoluteDir().filePath(name);
}

QString ResolveUncPart(const QString &saved) {
#ifdef Q_OS_WIN
	const auto path = QDir::fromNativeSeparators(saved);
	if (path.startsWith(QStringLiteral("UNC/"), Qt::CaseInsensitive)) {
		return QStringLiteral("//") + path.mid(4);
	}
#endif
	return saved;
}

#ifdef Q_OS_WIN
QString WindowsLookupPath(const QString &path) {
	const auto normalized = QDir::fromNativeSeparators(path);
	if (normalized.startsWith(QStringLiteral("//?/UNC/"), Qt::CaseInsensitive)) {
		return QStringLiteral("//") + normalized.mid(8);
	}
	return normalized.startsWith(QStringLiteral("//?/")) ? normalized.mid(4) : normalized;
}
#endif

QString JobPartPath(const Row &job) {
	const auto saved = Text(job, "part");
	const auto resolved = ResolveUncPart(saved);
#ifdef Q_OS_WIN
	if (resolved != saved) {
		const auto target = Text(job, "path");
		if (Text(job, "part_key").isEmpty() || !QDir::isAbsolutePath(target)
			|| WindowsLookupPath(QFileInfo(resolved).absolutePath()).compare(
					WindowsLookupPath(QFileInfo(target).absolutePath()),
					Qt::CaseInsensitive) != 0) {
			Fail(QStringLiteral("Cannot verify the folder for the saved UNC partial."));
		}
	}
#endif
	return resolved;
}

void EnsureOwned(QFile &file, const Row &job) {
	const auto expected = Text(job, "part_key");
	if (QFileInfo(file).isSymLink()
		|| (!expected.isEmpty() && FileKey(file) != expected)) {
		Fail(QStringLiteral("The partial file was replaced: ") + file.fileName());
	}
}

void VerifyRanges(
	Store &store,
	const Row &job,
	QFile &file,
	bool full,
	QFile *copy = nullptr) {
	const auto ready = Number(job, "ready");
	if (file.size() < ready) {
		Fail(
			QStringLiteral("Partial file is shorter than its saved checkpoint: ")
			+ file.fileName());
	} else if (!ready) {
		return;
	}
	const auto id = Number(job, "id");
	const auto ranges =
		full
			? store.db().rows(
				  "SELECT * FROM chunks WHERE job=? ORDER BY begin_offset",
				  { id })
			: store.db().rows(
				  "SELECT * FROM chunks WHERE job=? ORDER BY begin_offset DESC LIMIT 1",
				  { id });
	constexpr auto kBufferSize = 256 * 1024;
	auto buffer = QByteArray(kBufferSize, Qt::Uninitialized);
	auto end = qint64(0);
	for (const auto &range : ranges) {
		const auto start = Number(range, "begin_offset");
		if ((full && start != end) || start < 0 || !file.seek(start)) {
			Fail(QStringLiteral("Invalid partial file checkpoint."));
		}
		end = Number(range, "end_offset");
		if (end > ready || end <= start) {
			Fail(QStringLiteral("Invalid partial file length."));
		}
		QCryptographicHash hash(QCryptographicHash::Sha256);
		for (auto offset = start; offset < end;) {
			const auto count = std::min<qint64>(end - offset, kBufferSize);
			if (file.read(buffer.data(), count) != count) {
				Fail(QStringLiteral("Cannot read saved bytes: ") + file.fileName());
			}
			hash.addData(QByteArray::fromRawData(buffer.constData(), int(count)));
			if (copy && copy->write(buffer.constData(), count) != count) {
				Fail(copy->errorString());
			}
			offset += count;
		}
		if (QString::fromLatin1(hash.result().toHex()) != Text(range, "sha256")) {
			Fail(
				QStringLiteral("Saved archive bytes do not match the checkpoint: ")
				+ file.fileName());
		}
	}
	if (end != ready) {
		Fail(QStringLiteral("Archive checkpoint is incomplete."));
	}
}

QString Candidate(const QString &original, qint64 msg, qint64 object, int attempt) {
	if (!attempt) {
		return original;
	}
	const auto info = QFileInfo(original);
	const auto extension = info.suffix();
	auto suffix = QStringLiteral(" (%1").arg(msg);
	if (attempt >= 2) {
		suffix += QStringLiteral("-%1").arg(quint64(object));
	}
	if (attempt >= 3) {
		suffix += QStringLiteral("-%1").arg(attempt - 1);
	}
	suffix += ')';
	const auto stem = extension.isEmpty() ? info.fileName() : info.completeBaseName();
	return info.dir().filePath(
		stem + suffix + (extension.isEmpty() ? QString() : '.' + extension));
}

bool PublishWithoutReplace(const QString &part, const QString &path) {
#ifdef Q_OS_WIN
	const auto longPath = [](const QString &input) {
		const auto native = QDir::toNativeSeparators(QDir::cleanPath(input));
		if (native.startsWith(QStringLiteral("\\\\?\\"))) {
			return native;
		}
		if (native.startsWith(QStringLiteral("\\\\"))) {
			return QStringLiteral("\\\\?\\UNC\\") + native.mid(2);
		}
		return QStringLiteral("\\\\?\\") + native;
	};
	const auto source = longPath(part);
	const auto destination = longPath(path);
	if (::MoveFileExW(
			reinterpret_cast<LPCWSTR>(source.utf16()),
			reinterpret_cast<LPCWSTR>(destination.utf16()),
			MOVEFILE_WRITE_THROUGH)) {
		return true;
	}
	const auto code = ::GetLastError();
	if (code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS) {
		return false;
	}
	throw std::system_error(int(code), std::system_category(), "publish archive");
#else
	const auto from = QFile::encodeName(part);
	const auto to = QFile::encodeName(path);
#if defined(SYS_renameat2)
	if (::syscall(
			SYS_renameat2,
			AT_FDCWD,
			from.constData(),
			AT_FDCWD,
			to.constData(),
			1U)
		== 0) {
		return true;
	}
	if (errno == EEXIST) {
		return false;
	} else if (errno != ENOSYS && errno != EINVAL && errno != EOPNOTSUPP) {
		throw std::system_error(errno, std::generic_category(), "publish archive");
	}
#elif defined(Q_OS_MAC)
	if (::renamex_np(from.constData(), to.constData(), RENAME_EXCL) == 0) {
		return true;
	}
	if (errno == EEXIST) {
		return false;
	} else if (errno != ENOTSUP && errno != EINVAL) {
		throw std::system_error(errno, std::generic_category(), "publish archive");
	}
#endif
	if (::link(from.constData(), to.constData()) == 0) {
		if (::unlink(from.constData()) != 0) {
			throw std::system_error(errno, std::generic_category(), "retire partial");
		}
		return true;
	} else if (errno == EEXIST) {
		return false;
	}
	throw std::system_error(errno, std::generic_category(), "publish archive");
#endif
}

void MarkDone(Store &store, qint64 id, const QString &path) {
	FlushDirectory(path);
	store.db().transaction([&] {
		store.db().execute(
			"UPDATE jobs SET "
			"state='done',ready=size,retry_at=0,error='',part='',part_key='' "
			"WHERE state='publishing' AND id=?",
			{ id });
		if (!store.db().changes()) {
			Fail(QStringLiteral("Archive publication no longer owns this task."));
		}
		store.db().execute("DELETE FROM chunks WHERE job=?", { id });
	});
}

void RememberDiscard(Store &store, const Row &job) {
	if (!Text(job, "part").isEmpty() && !Text(job, "part_key").isEmpty()) {
		store.db().execute(
			"INSERT OR IGNORE INTO discarded(path,job,file_key) VALUES(?,?,?)",
			{ JobPartPath(job), Number(job, "id"), Text(job, "part_key") });
	}
}

void PurgeDiscard(Store &store, const Row &receipt) {
	const auto saved = Text(receipt, "path");
	const auto path = ResolveUncPart(saved);
	const auto id = Number(receipt, "job");
	const auto info = QFileInfo(path);
	const auto prefix = QStringLiteral(".ayu-%1-%2-")
							.arg(store.setting(QStringLiteral("instance")))
							.arg(id);
	const auto name = info.fileName();
	if (!name.startsWith(prefix) || !name.endsWith(QStringLiteral(".part"))
		|| name.size() != prefix.size() + 11) {
		return;
	}
#ifdef Q_OS_WIN
	const auto normal = WindowsLookupPath(path);
	const auto unc = normal.startsWith(QStringLiteral("//"));
	const auto legacy = unc ? QStringLiteral("UNC/") + normal.mid(2) : normal;
	const auto extended = unc
		? QStringLiteral("//?/UNC/") + normal.mid(2)
		: QStringLiteral("//?/") + normal;
	const auto inUse = store.db().one(
		"SELECT id FROM jobs "
		"WHERE replace(part,char(92),'/') COLLATE NOCASE IN (?,?,?) "
		"OR (state='done' AND replace(path,char(92),'/') COLLATE NOCASE IN (?,?,?)) LIMIT 1",
		{ normal, legacy, extended, normal, legacy, extended });
#else
	const auto inUse = store.db().one(
		"SELECT id FROM jobs WHERE part=? COLLATE NOCASE "
		"OR (state='done' AND path=? COLLATE NOCASE) LIMIT 1", { path, path });
#endif
	if (!inUse.isEmpty()) {
		return;
	}
	if (info.exists()) {
		QFile f(path);
		if (info.isSymLink() || !f.open(QIODevice::ReadOnly)) {
			return;
		}
		const auto own = FileKey(f) == Text(receipt, "file_key");
		f.close();
		if (own && !f.remove()) {
			return;
		}
	} else if (!info.dir().exists()) {
		return;
	}
	store.db().execute(
		"DELETE FROM discarded WHERE path=? AND file_key=?",
		{ saved, Text(receipt, "file_key") });
}

void ReleaseDiscarded(Store &store, qint64 id) {
	store.db().transaction([&] {
		const auto job = store.job(id);
		const auto state = Text(job, "state");
		if (Text(job, "part").isEmpty()
			|| (state != QStringLiteral("skipped")
				&& state != QStringLiteral("withdrawn"))) {
			return;
		}
		RememberDiscard(store, job);
		store.db().execute(
			"UPDATE jobs SET ready=0,part='',path='',part_key='',part_mtime=0 WHERE "
			"id=?",
			{ id });
		store.db().execute("DELETE FROM chunks WHERE job=?", { id });
	});
}

} // namespace

ArchiveFile::ArchiveFile(Store &store, const Row &job)
: _store(store)
, _writer(LockJob(store, Number(job, "id")))
, _job(store.job(Number(job, "id")))
, _offset(Number(_job, "ready"))
, _committed(_offset) {
	const auto state = Text(_job, "state");
	if (recoveringPublication()) {
		return;
	} else if (
		state != QStringLiteral("queue") && state != QStringLiteral("active")
		&& state != QStringLiteral("wait")) {
		Fail(QStringLiteral("Archive task is no longer available for writing."));
	}
	const auto id = Number(_job, "id");
	auto path = Text(_job, "path");
	if (path.isEmpty()) {
		path = store.destination(_job);
	}
	const auto savedPart = Text(_job, "part");
	auto part = JobPartPath(_job);
	if (part.isEmpty()) {
		if (_committed) {
			Fail(QStringLiteral("Saved checkpoint has no partial file."));
		}
		const auto pattern = NewPartTemplate(store, id, path);
		QTemporaryFile fresh(pattern);
		if (!fresh.open()) {
			Fail(fresh.errorString());
		}
		part = CreatedPartPath(pattern, fresh);
		const auto key = FileKey(fresh);
		Flush(fresh);
		FlushDirectory(part);
		store.db().execute(
			"UPDATE jobs SET path=?,part=?,part_key=? WHERE id=?",
			{ path, part, key, id });
		fresh.setAutoRemove(false);
		_job[QStringLiteral("path")] = path;
		_job[QStringLiteral("part")] = part;
		_job[QStringLiteral("part_key")] = key;
	}
	_file.setFileName(part);
	if (!_file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) {
		Fail(_file.errorString());
	}
	EnsureOwned(_file, _job);
	if (!savedPart.isEmpty() && savedPart != part) {
		store.db().execute(
			"UPDATE jobs SET part=? WHERE id=? AND part=? AND part_key=?",
			{ part, id, savedPart, Text(_job, "part_key") });
		if (!store.db().changes()) {
			Fail(QStringLiteral("Archive partial changed while its UNC path was repaired."));
		}
		_job[QStringLiteral("part")] = part;
	}
	const auto changed =
		(_file.size() != _committed || Modified(_file) != Number(_job, "part_mtime")
		 || Text(_job, "part_key").isEmpty());
	VerifyRanges(store, _job, _file, changed);
	if (_file.size() > _committed) {
		if (!_committed && Text(_job, "part_key").isEmpty()) {
			Fail(
				QStringLiteral("Cannot safely truncate an unidentified partial file."));
		} else if (!_file.resize(_committed)) {
			Fail(_file.errorString());
		}
	}
	if (!_file.seek(_committed)) {
		Fail(_file.errorString());
	}
}

ArchiveFile::~ArchiveFile() {
	_file.close();
	try {
		const auto id = Number(_job, "id");
		const auto current = _store.job(id);
		const auto state = Text(current, "state");
		if (state == QStringLiteral("skipped")
			|| state == QStringLiteral("withdrawn")) {
			ReleaseDiscarded(_store, id);
			_writer.reset();
			for (const auto &receipt :
				 _store.db().rows("SELECT * FROM discarded WHERE job=?", { id })) {
				PurgeDiscard(_store, receipt);
			}
		}
	} catch (const std::exception &e) {
		qWarning() << "Media archive could not retire a partial:" << e.what();
	}
}

bool ArchiveFile::recoveringPublication() const {
	return Text(_job, "state") == QStringLiteral("publishing");
}

qint64 ArchiveFile::offset() const {
	return _offset;
}

void ArchiveFile::append(const QByteArray &bytes) {
	if (bytes.isEmpty() || bytes.size() > Number(_job, "size") - _offset) {
		Fail(QStringLiteral("Unexpected archive part size."));
	} else if (_file.write(bytes) != bytes.size()) {
		Fail(_file.errorString());
	}
	_pending.addData(bytes);
	_offset += bytes.size();
}

void ArchiveFile::checkpoint() {
	if (_committed == _offset) {
		return;
	}
	Flush(_file);
	const auto id = Number(_job, "id");
	const auto digest = QString::fromLatin1(_pending.result().toHex());
	_store.db().transaction([&] {
		const auto row = _store.job(id);
		const auto state = Text(row, "state");
		if (Text(row, "part") != Text(_job, "part") || state == QStringLiteral("done")
			|| state == QStringLiteral("old") || state == QStringLiteral("skipped")
			|| state == QStringLiteral("withdrawn")) {
			return;
		}
		_store.db().execute(
			"INSERT INTO chunks VALUES(?,?,?,?)",
			{ id, _committed, _offset, digest });
		_store.db().execute(
			"UPDATE jobs SET ready=?,part_mtime=? WHERE id=?",
			{ _offset, Modified(_file), id });
	});
	_committed = _offset;
	_pending.reset();
}

void ArchiveFile::publish() {
	const auto id = Number(_job, "id");
	const auto size = Number(_job, "size");
	const auto part = JobPartPath(_job);
	auto path = Text(_job, "path");
	if (!recoveringPublication()) {
		if (_offset != size || _file.size() != size) {
			Fail(QStringLiteral("Archive size mismatch."));
		}
		checkpoint();
		_file.close();
		const auto job = _store.job(id);
		QFile pending(part);
		if (!pending.open(QIODevice::ReadOnly) || pending.size() != size) {
			Fail(QStringLiteral("Cannot verify the completed partial: ") + part);
		}
		EnsureOwned(pending, job);
		VerifyRanges(
			_store,
			job,
			pending,
			Text(job, "part_key").isEmpty()
				|| Modified(pending) != Number(job, "part_mtime"));
		pending.close();
		_store.db().execute(
			"UPDATE jobs SET state='publishing' WHERE id=? AND state IN "
			"('queue','active') "
			"AND ready=size AND id IN (SELECT id FROM eligible WHERE id=?)",
			{ id, id });
		if (!_store.db().changes()) {
			Fail(QStringLiteral(
				"Archive publication stopped by a queue or subscription change."));
		}
	} else {
		const auto job = _store.job(id);
		const auto expected = Text(job, "part_key");
		QFile final(path);
		QFile pending(part);
		const auto havePart = QFileInfo::exists(part);
		if (final.open(QIODevice::ReadOnly) && final.size() == size
			&& !QFileInfo(final).isSymLink()) {
			const auto key = FileKey(final);
			if ((!havePart && (expected.isEmpty() || key == expected))
				|| (havePart && !expected.isEmpty() && key == expected
					&& pending.open(QIODevice::ReadOnly) && FileKey(pending) == key)) {
				VerifyRanges(_store, job, final, true);
				if (havePart) {
					pending.close();
					if (!QFile::remove(part)) {
						Fail(
							QStringLiteral("Cannot retire the published partial: ")
							+ part);
					}
				}
				MarkDone(_store, id, path);
				return;
			}
		}
		if (!havePart) {
			Fail(QStringLiteral("Cannot locate pending publication: ") + path);
		}
		if (!pending.isOpen() && !pending.open(QIODevice::ReadOnly)) {
			Fail(pending.errorString());
		}
		EnsureOwned(pending, job);
		if (pending.size() != size) {
			Fail(QStringLiteral("Pending publication size has changed: ") + part);
		}
		VerifyRanges(_store, job, pending, true);
	}
	const auto original = path;
	for (auto i = 0;; ++i) {
		path = Candidate(original, Number(_job, "msg"), Number(_job, "object"), i);
		if (QFileInfo::exists(path)) {
			continue;
		}
		_store.db().execute("UPDATE jobs SET path=? WHERE id=?", { path, id });
		if (PublishWithoutReplace(part, path)) {
			break;
		}
	}
	MarkDone(_store, id, path);
}

void Store::redirectJob(qint64 id, const QString &directory, bool restartFromZero) {
	const auto writer = LockJob(*this, id);
	const auto current = job(id);
	const auto state = Text(current, "state");
	if (state != QStringLiteral("wait") && state != QStringLiteral("failed")) {
		Fail(QStringLiteral(
			"Only waiting or failed archive transfers can change destination."));
	}
	if (directory.isEmpty() || !QDir::isAbsolutePath(directory)) {
		Fail(QStringLiteral("Choose an absolute archive directory."));
	}
	_db.execute(
		"UPDATE jobs SET state='relocating' WHERE id=? AND state=?",
		{ id, state });
	if (!_db.changes()) {
		Fail(QStringLiteral(
			"Archive transfer changed before its destination could be updated."));
	}
	try {
		const auto path = QDir(directory).filePath(SafeName(Text(current, "name")));
		const auto part = JobPartPath(current);
		const auto ready = restartFromZero ? qint64(0) : Number(current, "ready");
		const auto pattern = NewPartTemplate(*this, id, path);
		QTemporaryFile fresh(pattern);
		if (!fresh.open()) {
			Fail(fresh.errorString());
		}
		QFile old(part);
		if (ready) {
			if (!old.open(QIODevice::ReadOnly)) {
				Fail(
					QStringLiteral("Cannot read the previous partial to resume: ")
					+ part);
			}
			EnsureOwned(old, current);
			VerifyRanges(*this, current, old, true, &fresh);
			old.close();
		}
		const auto freshPath = CreatedPartPath(pattern, fresh);
		Flush(fresh);
		FlushDirectory(freshPath);
		const auto key = FileKey(fresh);
		const auto modified = QFileInfo(freshPath).lastModified().toMSecsSinceEpoch();
		_db.transaction([&] {
			RememberDiscard(*this, current);
			if (restartFromZero) {
				_db.execute("DELETE FROM chunks WHERE job=?", { id });
			}
			_db.execute(
				"UPDATE jobs SET "
				"ready=?,part=?,part_key=?,part_mtime=?,path=?,directory=?,"
				"state='queue',retry_at=0,attempts=0,error='' WHERE id=? AND "
				"state='relocating'",
				{ ready, freshPath, key, modified, path, directory, id });
			if (!_db.changes()) {
				Fail(QStringLiteral(
					"Archive transfer was cancelled while changing destination."));
			}
		});
		fresh.setAutoRemove(false);
		if (!restartFromZero) {
			for (const auto &receipt :
				 _db.rows("SELECT * FROM discarded WHERE job=?", { id })) {
				PurgeDiscard(*this, receipt);
			}
		}
	} catch (...) {
		_db.execute(
			"UPDATE jobs SET state=? WHERE id=? AND state='relocating'",
			{ state, id });
		throw;
	}
}

void Store::retireDiscardedParts() {
	for (const auto &row : _db.rows("SELECT id FROM jobs WHERE state IN "
									"('skipped','withdrawn') AND part<>''")) {
		const auto id = Number(row, "id");
		if (const auto writer = TryLockJob(*this, id)) {
			ReleaseDiscarded(*this, id);
		}
	}
	for (const auto &receipt : _db.rows("SELECT * FROM discarded")) {
		PurgeDiscard(*this, receipt);
	}
}

} // namespace Ayu::Archive
