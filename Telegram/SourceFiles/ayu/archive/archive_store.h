#pragma once

#include <QtCore/QDateTime>
#include <QtCore/QLockFile>
#include <QtCore/QSet>
#include <QtCore/QStringList>
#include <QtCore/QVariant>

#include <functional>
#include <memory>
#include <vector>

struct sqlite3;

namespace Ayu::Archive {

using Row = QVariantMap;
using Rows = std::vector<Row>;
using Params = QVariantList;

enum Kind {
	Photo = 1,
	Video = 2,
	File = 4,
	Animation = 8,
	Sticker = 16,
	Voice = 32,
	RoundVideo = 64,
	Music = 128,
};
constexpr auto DefaultKinds = Photo | Video | File;

enum class Origin { Live, Manual, History };

struct Source {
	qint64 peer = 0;
	qint64 topic = 0;
	QString peerName;
	QString topicName;
	qint64 access = 0;
};

struct Item {
	Source source;
	qint64 message = 0;
	qint64 object = 0;
	qint64 size = 0;
	qint64 date = 0;
	int kind = File;
	QString name;
	QString caption;
};

struct Rule {
	int mask = DefaultKinds;
	QString extensions;
	QString excluded;
	qint64 minSize = 0;
	qint64 maxSize = 0;
	QString directory;
	qint64 startDate = 0;
	qint64 endDate = 0;
	QString filenamePattern;
	QString captionPattern;
};

[[nodiscard]] QString SafeName(QString name);
[[nodiscard]] Rule ReadRule(const Row &row);
[[nodiscard]] bool Matches(const Item &item, const Rule &rule);
[[nodiscard]] QString SourceName(const Row &row);
[[nodiscard]] qint64 Number(const Row &row, const char *field);
[[nodiscard]] QString Text(const Row &row, const char *field);

class Database {
public:
	explicit Database(
		const QString &path,
		bool readOnly = false,
		bool existingOnly = false);
	~Database();
	Database(const Database &) = delete;
	Database &operator=(const Database &) = delete;

	void execute(const char *sql, const Params &params = {});
	[[nodiscard]] Rows rows(const char *sql, const Params &params = {}) const;
	[[nodiscard]] Row one(const char *sql, const Params &params = {}) const;
	[[nodiscard]] qint64 lastId() const;
	[[nodiscard]] int changes() const;
	[[nodiscard]] QString path() const;
	void transaction(const std::function<void()> &work);

private:
	sqlite3 *_db = nullptr;

};

class Store {
public:
	explicit Store(const QString &path, bool recoverInterrupted = true);
	[[nodiscard]] QString setting(const QString &key) const;
	void setSetting(const QString &key, const QString &value);
	[[nodiscard]] Row source(qint64 peer, qint64 topic) const;
	[[nodiscard]] Rows sources() const;
	void subscribe(const Source &scope, qint64 since, qint64 cursor = 0);
	void setPaused(qint64 peer, qint64 topic, bool paused);
	[[nodiscard]] int affectedByRule(qint64 peer, qint64 topic, const Rule &rule) const;
	void changeRule(qint64 peer, qint64 topic, const Rule &rule);
	void unsubscribe(qint64 peer, qint64 topic, bool finish);
	qint64 enqueue(const Item &item, Origin origin, qint64 batch = 0);
	[[nodiscard]] Row byIdentity(qint64 peer, qint64 message, qint64 object) const;
	[[nodiscard]] Row job(qint64 id) const;
	[[nodiscard]] Rows jobs(int limit, int offset) const;
	[[nodiscard]] Row next(
		qint64 now,
		const QSet<qint64> &excluded = {},
		const QStringList &blockedRoots = {}) const;
	[[nodiscard]] bool claim(const Row &candidate, qint64 now);
	void pauseJob(qint64 id);
	void startJob(qint64 id);
	void skipJob(qint64 id);
	void redirectJob(qint64 id, const QString &directory, bool restartFromZero);
	void retireDiscardedParts();
	qint64 newBatch(const Source &scope, qint64 from, qint64 until);
	void startBatch(qint64 id);
	void stopBatch(qint64 id);
	[[nodiscard]] Rows batches() const;
	[[nodiscard]] QString destination(const Row &job) const;
	[[nodiscard]] Database &db();

private:
	void prune(qint64 peer, qint64 topic);
	void rememberFolders(const Source &scope);
	std::unique_ptr<QLockFile> _lock;
	Database _db;

};

struct LegacyPreview {
	Rows sources;
	Rows pending;
	qint64 completed = 0;
	qint64 unresolved = 0;
};

using PeerEncoder = std::function<qint64(qint64, const QString &)>;
[[nodiscard]] LegacyPreview InspectLegacy(const QString &path, qint64 account);
void ImportLegacy(
	Store &store,
	const QString &path,
	qint64 account,
	const QSet<qint64> &subscriptions,
	const QSet<qint64> &restart,
	bool refreshOnly,
	const PeerEncoder &encodePeer);
} // namespace Ayu::Archive
