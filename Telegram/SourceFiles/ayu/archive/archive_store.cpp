#include "ayu/archive/archive_store.h"

#include "ayu/libs/sqlite/sqlite3.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QRegularExpression>
#include <QtCore/QUuid>

#include <memory>
#include <stdexcept>

namespace Ayu::Archive {
namespace {

using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

std::unique_ptr<QLockFile> LockWriter(const QString &path) {
	if (path == QStringLiteral(":memory:")) {
		return nullptr;
	}
	auto lock = std::make_unique<QLockFile>(path + QStringLiteral(".lock"));
	lock->setStaleLockTime(0);
	if (!lock->tryLock(0)) {
		throw std::runtime_error(
			"Cannot lock the account archive. Another client may be using it.");
	}
	return lock;
}

void Check(sqlite3 *db, int code) {
	if (code != SQLITE_OK) {
		throw std::runtime_error(sqlite3_errmsg(db));
	}
}

Statement Prepare(sqlite3 *db, const char *sql, const Params &params) {
	sqlite3_stmt *raw = nullptr;
	Check(db, sqlite3_prepare_v2(db, sql, -1, &raw, nullptr));
	auto statement = Statement(raw, &sqlite3_finalize);
	if (sqlite3_bind_parameter_count(raw) != params.size()) {
		throw std::logic_error("Archive SQL parameter count mismatch");
	}
	for (auto i = 0; i != params.size(); ++i) {
		const auto &v = params[i];
		if (!v.isValid()) {
			Check(db, sqlite3_bind_null(raw, i + 1));
		} else if (v.userType() == QMetaType::QString) {
			const auto bytes = v.toString().toUtf8();
			Check(
				db,
				sqlite3_bind_text(
					raw,
					i + 1,
					bytes.constData(),
					bytes.size(),
					SQLITE_TRANSIENT));
		} else {
			Check(db, sqlite3_bind_int64(raw, i + 1, v.toLongLong()));
		}
	}
	return statement;
}

QStringList Extensions(QString list) {
	list = list.toLower();
	auto result =
		list.split(QRegularExpression(QStringLiteral("[,;\\s]+")), Qt::SkipEmptyParts);
	for (auto &value : result) {
		if (value.startsWith('.')) {
			value.remove(0, 1);
		}
	}
	return result;
}

Item RuleItem(const Row &row) {
	auto result = Item();
	result.kind = int(Number(row, "kind"));
	result.name = Text(row, "name");
	result.size = Number(row, "size");
	result.date = Number(row, "date");
	result.caption = Text(row, "caption");
	return result;
}

void ExtendTable(
	Database &db,
	const QByteArray &table,
	std::initializer_list<std::pair<const char *, const char *>> columns) {
	auto existing = QSet<QString>();
	const auto info = "PRAGMA table_info(" + table + ')';
	for (const auto &row : db.rows(info.constData())) {
		existing.insert(Text(row, "name"));
	}
	for (const auto &[name, declaration] : columns) {
		if (!existing.contains(QString::fromLatin1(name))) {
			const auto sql =
				"ALTER TABLE " + table + " ADD COLUMN " + name + ' ' + declaration;
			db.execute(sql.constData());
		}
	}
}

} // namespace

Database::Database(const QString &path, bool readOnly, bool existingOnly) {
	const auto bytes = path.toUtf8();
	const auto mode = readOnly		 ? SQLITE_OPEN_READONLY
					  : existingOnly ? SQLITE_OPEN_READWRITE
									 : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
	if (sqlite3_open_v2(bytes.constData(), &_db, mode, nullptr) != SQLITE_OK) {
		const auto message = std::string(sqlite3_errmsg(_db));
		sqlite3_close(_db);
		throw std::runtime_error(message);
	}
	sqlite3_busy_timeout(_db, 3000);
}

Database::~Database() {
	sqlite3_close(_db);
}

void Database::execute(const char *sql, const Params &params) {
	const auto statement = Prepare(_db, sql, params);
	auto code = sqlite3_step(statement.get());
	while (code == SQLITE_ROW) {
		code = sqlite3_step(statement.get());
	}
	if (code != SQLITE_DONE) {
		Check(_db, code);
	}
}

Rows Database::rows(const char *sql, const Params &params) const {
	const auto statement = Prepare(_db, sql, params);
	const auto s = statement.get();
	auto result = Rows();
	auto code = SQLITE_OK;
	while ((code = sqlite3_step(s)) == SQLITE_ROW) {
		auto row = Row();
		for (auto i = 0; i != sqlite3_column_count(s); ++i) {
			const auto key = QString::fromUtf8(sqlite3_column_name(s, i));
			if (sqlite3_column_type(s, i) == SQLITE_INTEGER) {
				row.insert(key, qint64(sqlite3_column_int64(s, i)));
			} else if (sqlite3_column_type(s, i) == SQLITE_TEXT) {
				row.insert(
					key,
					QString::fromUtf8(
						reinterpret_cast<const char *>(sqlite3_column_text(s, i)),
						sqlite3_column_bytes(s, i)));
			}
		}
		result.push_back(std::move(row));
	}
	if (code != SQLITE_DONE) {
		Check(_db, code);
	}
	return result;
}

Row Database::one(const char *sql, const Params &params) const {
	auto result = rows(sql, params);
	return result.empty() ? Row() : std::move(result.front());
}

qint64 Database::lastId() const {
	return sqlite3_last_insert_rowid(_db);
}

int Database::changes() const {
	return sqlite3_changes(_db);
}

QString Database::path() const {
	return QString::fromUtf8(sqlite3_db_filename(_db, "main"));
}

void Database::transaction(const std::function<void()> &work) {
	const auto nested = !sqlite3_get_autocommit(_db);
	execute(nested ? "SAVEPOINT archive_change" : "BEGIN IMMEDIATE");
	try {
		work();
		execute(nested ? "RELEASE archive_change" : "COMMIT");
	} catch (...) {
		if (!sqlite3_get_autocommit(_db)) {
			execute(nested ? "ROLLBACK TO archive_change" : "ROLLBACK");
			if (nested) {
				execute("RELEASE archive_change");
			}
		}
		throw;
	}
}

qint64 Number(const Row &row, const char *field) {
	return row.value(QString::fromLatin1(field)).toLongLong();
}

QString Text(const Row &row, const char *field) {
	return row.value(QString::fromLatin1(field)).toString();
}

QString SafeName(QString name) {
	static const auto invalid =
		QRegularExpression(QStringLiteral("[<>:\"/\\\\|?*\\x00-\\x1f]"));
	static const auto end = QRegularExpression(QStringLiteral("[ .]+$"));
	static const auto device = QRegularExpression(
		QStringLiteral(
			"^(CON(?:IN\\$|OUT\\$)?|PRN|AUX|NUL|COM[1-9¹²³]|LPT[1-9¹²³])(?: *\\.| *$)"),
		QRegularExpression::CaseInsensitiveOption);
	name = name.trimmed().replace(invalid, QStringLiteral("_")).remove(end);
	constexpr auto kBudget = 205;
	if (name.toUtf8().size() > kBudget) {
		const auto dot = name.lastIndexOf('.');
		auto extension = (dot > 0) ? name.mid(dot) : QString();
		if (extension.toUtf8().size() > 48) {
			extension.clear();
		}
		name.chop(extension.size());
		const auto budget = kBudget - extension.toUtf8().size();
		name = name.left(budget);
		while (!name.isEmpty() && name.toUtf8().size() > budget) {
			name.chop(1);
		}
		if (!name.isEmpty() && name.at(name.size() - 1).isHighSurrogate()) {
			name.chop(1);
		}
		name += extension;
	}
	if (name.isEmpty()) {
		return QStringLiteral("_");
	}
	if (device.match(name).hasMatch()) {
		name.prepend('_');
	}
	return name;
}

Rule ReadRule(const Row &r) {
	return { int(Number(r, "mask")),  Text(r, "extensions"), Text(r, "excluded"),
			 Number(r, "min_size"),	  Number(r, "max_size"), Text(r, "directory"),
			 Number(r, "start_date"), Number(r, "end_date"), Text(r, "filename_regex"),
			 Text(r, "caption_regex") };
}

bool Matches(const Item &item, const Rule &rule) {
	if (!(rule.mask & item.kind) || item.size < rule.minSize
		|| (rule.maxSize && item.size > rule.maxSize)
		|| (rule.startDate && item.date < rule.startDate)
		|| (rule.endDate && item.date > rule.endDate)
		|| (!rule.filenamePattern.isEmpty()
			&& !QRegularExpression(rule.filenamePattern).match(item.name).hasMatch())
		|| (!rule.captionPattern.isEmpty()
			&& !QRegularExpression(rule.captionPattern)
					.match(item.caption)
					.hasMatch())) {
		return false;
	}
	const auto ext = QFileInfo(item.name).suffix().toLower();
	const auto allowed = Extensions(rule.extensions);
	return (allowed.isEmpty() || allowed.contains(ext))
		   && !Extensions(rule.excluded).contains(ext);
}

QString SourceName(const Row &row) {
	const auto topic = Text(row, "topic_name");
	return Text(row, "peer_name")
		   + (topic.isEmpty() ? QString() : QStringLiteral(" · #") + topic);
}

Store::Store(const QString &path, bool recoverInterrupted)
: _lock(recoverInterrupted ? LockWriter(path) : nullptr)
, _db(path, false, !recoverInterrupted) {
	_db.execute("PRAGMA foreign_keys=ON");
	_db.execute("PRAGMA synchronous=FULL");
	const auto version = Number(_db.one("PRAGMA user_version"), "user_version");
	constexpr auto kSchemaVersion = 3;
	if (version > kSchemaVersion
		|| (!recoverInterrupted && version != kSchemaVersion)) {
		throw std::runtime_error("Unsupported or uninitialized archive database.");
	}
	if (!recoverInterrupted) {
		return;
	}
	_db.execute("PRAGMA journal_mode=WAL");
	_db.transaction([&] {
		_db.execute("CREATE TABLE IF NOT EXISTS settings(key TEXT PRIMARY KEY,value "
					"TEXT NOT NULL)");
		_db.execute(R"(CREATE TABLE IF NOT EXISTS folders(
			parent INTEGER NOT NULL,identity INTEGER NOT NULL,name TEXT NOT NULL,folded TEXT NOT NULL,
			PRIMARY KEY(parent,identity),UNIQUE(parent,folded)))");
		_db.execute(R"(CREATE TABLE IF NOT EXISTS sources(
			peer INTEGER NOT NULL,topic INTEGER NOT NULL,peer_name TEXT NOT NULL,topic_name TEXT NOT NULL,
			access INTEGER NOT NULL DEFAULT 0,since INTEGER NOT NULL,cursor INTEGER NOT NULL DEFAULT 0,
			mask INTEGER NOT NULL DEFAULT 7,extensions TEXT NOT NULL DEFAULT '',excluded TEXT NOT NULL DEFAULT '',
			min_size INTEGER NOT NULL DEFAULT 0,max_size INTEGER NOT NULL DEFAULT 0,directory TEXT NOT NULL DEFAULT '',
			start_date INTEGER DEFAULT 0,end_date INTEGER DEFAULT 0,filename_regex TEXT DEFAULT '',caption_regex TEXT DEFAULT '',
			paused INTEGER NOT NULL DEFAULT 0,generation TEXT NOT NULL DEFAULT '',PRIMARY KEY(peer,topic)))");
		_db.execute(R"(CREATE TABLE IF NOT EXISTS jobs(
			id INTEGER PRIMARY KEY,peer INTEGER NOT NULL,topic INTEGER NOT NULL,msg INTEGER NOT NULL,object INTEGER NOT NULL,
			peer_name TEXT NOT NULL,topic_name TEXT NOT NULL,access INTEGER NOT NULL DEFAULT 0,kind INTEGER NOT NULL,
			name TEXT NOT NULL,size INTEGER NOT NULL,date INTEGER NOT NULL,ready INTEGER NOT NULL DEFAULT 0,
			caption TEXT NOT NULL DEFAULT '',
			manual INTEGER NOT NULL DEFAULT 0,live INTEGER NOT NULL DEFAULT 0,held INTEGER NOT NULL DEFAULT 0,
			forced INTEGER NOT NULL DEFAULT 0,state TEXT NOT NULL DEFAULT 'queue',path TEXT NOT NULL DEFAULT '',
			part TEXT NOT NULL DEFAULT '',retry_at INTEGER NOT NULL DEFAULT 0,
			part_key TEXT NOT NULL DEFAULT '',part_mtime INTEGER NOT NULL DEFAULT 0,directory TEXT NOT NULL DEFAULT '',
			detached INTEGER NOT NULL DEFAULT 0,legacy_owner TEXT NOT NULL DEFAULT '',
			attempts INTEGER NOT NULL DEFAULT 0,error TEXT NOT NULL DEFAULT '',UNIQUE(peer,msg,object)))");
		_db.execute(R"(CREATE TABLE IF NOT EXISTS batches(
			id INTEGER PRIMARY KEY,peer INTEGER NOT NULL,topic INTEGER NOT NULL,date_from INTEGER NOT NULL,
			date_until INTEGER NOT NULL,offset INTEGER NOT NULL DEFAULT 0,scanned INTEGER NOT NULL DEFAULT 0,
			started INTEGER NOT NULL DEFAULT 0,stopped INTEGER NOT NULL DEFAULT 0,retry_at INTEGER NOT NULL DEFAULT 0,error TEXT NOT NULL DEFAULT ''))");
		_db.execute(R"(CREATE TABLE IF NOT EXISTS members(
			batch INTEGER REFERENCES batches(id),job INTEGER REFERENCES jobs(id),PRIMARY KEY(batch,job)))");
		_db.execute(R"(CREATE TABLE IF NOT EXISTS chunks(
			job INTEGER NOT NULL REFERENCES jobs(id),begin_offset INTEGER NOT NULL,end_offset INTEGER NOT NULL,
			sha256 TEXT NOT NULL,CHECK(end_offset>begin_offset),PRIMARY KEY(job,begin_offset)))");
		_db.execute("CREATE TABLE IF NOT EXISTS discarded(path TEXT PRIMARY KEY,job "
					"INTEGER NOT NULL,file_key TEXT NOT NULL)");
		if (!version) {
			ExtendTable(
				_db,
				"jobs",
				{
					{ "caption", "TEXT NOT NULL DEFAULT ''" },
					{ "part_key", "TEXT NOT NULL DEFAULT ''" },
					{ "part_mtime", "INTEGER NOT NULL DEFAULT 0" },
					{ "directory", "TEXT NOT NULL DEFAULT ''" },
					{ "detached", "INTEGER NOT NULL DEFAULT 0" },
					{ "legacy_owner", "TEXT NOT NULL DEFAULT ''" },
				});
			ExtendTable(
				_db,
				"sources",
				{
					{ "start_date", "INTEGER NOT NULL DEFAULT 0" },
					{ "end_date", "INTEGER NOT NULL DEFAULT 0" },
					{ "filename_regex", "TEXT NOT NULL DEFAULT ''" },
					{ "caption_regex", "TEXT NOT NULL DEFAULT ''" },
				});
			ExtendTable(
				_db,
				"batches",
				{ { "retry_at", "INTEGER NOT NULL DEFAULT 0" } });
			_db.execute("DROP VIEW IF EXISTS eligible");
			_db.execute(
				"UPDATE jobs SET state='failed',error='Saved partial has no verifiable "
				"checkpoint.' "
				"WHERE ready>0 AND state IN ('queue','active','wait','publishing') "
				"AND NOT EXISTS(SELECT 1 FROM chunks c WHERE c.job=jobs.id)");
			_db.execute("UPDATE jobs SET part='' WHERE ready=0 AND part_key='' AND "
						"state IN ('queue','active','wait')");
		}
		if (version < 2) {
			ExtendTable(
				_db,
				"sources",
				{ { "generation", "TEXT NOT NULL DEFAULT ''" } });
			_db.execute(
				"UPDATE sources SET generation=LOWER(HEX(RANDOMBLOB(16))) WHERE generation=''");
		}
		if (version < 3) {
			// A peer hash belongs to the login session that received it.
			_db.execute("UPDATE sources SET access=0 WHERE access<>0");
			_db.execute("UPDATE jobs SET access=0 WHERE access<>0");
			_db.execute("PRAGMA user_version=3");
		}
		_db.execute("CREATE INDEX IF NOT EXISTS jobs_scope ON jobs(peer,topic,state)");
		_db.execute("CREATE INDEX IF NOT EXISTS jobs_queue ON jobs(state,retry_at)");
		_db.execute("CREATE INDEX IF NOT EXISTS members_job ON members(job,batch)");
		_db.execute(R"(CREATE VIEW IF NOT EXISTS eligible AS SELECT j.* FROM jobs j
			LEFT JOIN sources s ON s.peer=j.peer AND s.topic=j.topic
			WHERE j.state='publishing' OR (j.held=0 AND (j.forced OR NOT COALESCE(s.paused,0))
			AND (j.manual OR j.live OR j.detached OR EXISTS(SELECT 1 FROM members m JOIN batches b ON b.id=m.batch
				WHERE m.job=j.id AND b.started AND NOT b.stopped))))");
		_db.execute("UPDATE jobs SET state='queue' WHERE state='active'");
		_db.execute("UPDATE jobs SET state='wait',retry_at=0 WHERE state='relocating'");
		if (setting(QStringLiteral("instance")).isEmpty()) {
			setSetting(
				QStringLiteral("instance"),
				QUuid::createUuid().toString(QUuid::WithoutBraces));
		}
	});
}

Database &Store::db() {
	return _db;
}

QString Store::setting(const QString &key) const {
	return Text(_db.one("SELECT value FROM settings WHERE key=?", { key }), "value");
}

void Store::setSetting(const QString &key, const QString &value) {
	_db.execute("INSERT OR REPLACE INTO settings VALUES(?,?)", { key, value });
}

Row Store::source(qint64 peer, qint64 topic) const {
	return _db.one("SELECT * FROM sources WHERE peer=? AND topic=?", { peer, topic });
}

Rows Store::sources() const {
	return _db.rows("SELECT * FROM sources ORDER BY peer_name,topic_name");
}

void Store::subscribe(const Source &s, qint64 since, qint64 cursor) {
	_db.transaction([&] {
		rememberFolders(s);
		_db.execute(
			"INSERT INTO sources(peer,topic,peer_name,topic_name,access,since,cursor,generation) "
			"VALUES(?,?,?,?,0,?,?,LOWER(HEX(RANDOMBLOB(16)))) "
			"ON CONFLICT(peer,topic) DO NOTHING",
			{ s.peer, s.topic, s.peerName, s.topicName, since, cursor });
	});
}

void Store::setPaused(qint64 peer, qint64 topic, bool paused) {
	_db.transaction([&] {
		const auto existing = source(peer, topic);
		if (existing.isEmpty() || bool(Number(existing, "paused")) == paused) {
			return;
		}
		_db.execute(
			"UPDATE sources SET paused=? WHERE peer=? AND topic=?",
			{ paused, peer, topic });
		_db.execute(
			"UPDATE jobs SET forced=0 WHERE peer=? AND topic=?",
			{ peer, topic });
	});
}

int Store::affectedByRule(qint64 peer, qint64 topic, const Rule &rule) const {
	auto count = 0;
	for (const auto &r : _db.rows(
			 "SELECT kind,name,size,date,caption FROM jobs WHERE peer=? AND topic=? "
			 "AND manual=0 "
			 "AND ready=0 AND state IN ('queue','wait','failed')",
			 { peer, topic })) {
		if (!Matches(RuleItem(r), rule)) {
			++count;
		}
	}
	return count;
}

void Store::changeRule(qint64 peer, qint64 topic, const Rule &r) {
	if (r.minSize < 0 || r.maxSize < 0 || (r.maxSize && r.maxSize < r.minSize)) {
		throw std::invalid_argument("Invalid archive size range");
	}
	if (!r.directory.isEmpty() && !QDir::isAbsolutePath(r.directory)) {
		throw std::invalid_argument("Choose an absolute archive directory.");
	}
	_db.transaction([&] {
		const auto old = source(peer, topic);
		if (old.isEmpty()) {
			throw std::invalid_argument("This archive subscription no longer exists.");
		}
		_db.execute(
			"UPDATE sources SET "
			"mask=?,extensions=?,excluded=?,min_size=?,max_size=?,directory=?,"
			"start_date=?,end_date=?,filename_regex=?,caption_regex=? WHERE peer=? AND "
			"topic=?",
			{ r.mask,
			  r.extensions,
			  r.excluded,
			  r.minSize,
			  r.maxSize,
			  r.directory,
			  r.startDate,
			  r.endDate,
			  r.filenamePattern,
			  r.captionPattern,
			  peer,
			  topic });
		if (Text(old, "directory") != r.directory) {
			_db.execute(
				"UPDATE jobs SET directory=?,path='' WHERE peer=? AND topic=? AND "
				"part='' "
				"AND state IN ('queue','wait','failed')",
				{ r.directory, peer, topic });
		}
		for (const auto &j : _db.rows(
				 "SELECT id,kind,name,size,date,caption FROM jobs WHERE peer=? AND "
				 "topic=? AND manual=0 "
				 "AND ready=0 AND state IN ('queue','wait','failed')",
				 { peer, topic })) {
			if (!Matches(RuleItem(j), r)) {
				_db.execute("DELETE FROM members WHERE job=?", { Number(j, "id") });
				_db.execute(
					"UPDATE jobs SET state='withdrawn',live=0 WHERE id=?",
					{ Number(j, "id") });
			}
		}
	});
}

void Store::prune(qint64 peer, qint64 topic) {
	_db.execute(
		"UPDATE jobs SET state='withdrawn',forced=0 WHERE peer=? AND topic=? AND NOT "
		"manual AND NOT live AND NOT detached "
		"AND state IN ('queue','active','wait','failed','relocating') AND NOT "
		"EXISTS(SELECT 1 FROM members m "
		"JOIN batches b ON b.id=m.batch WHERE m.job=jobs.id AND NOT b.stopped)",
		{ peer, topic });
}

void Store::unsubscribe(qint64 peer, qint64 topic, bool finish) {
	_db.transaction([&] {
		if (finish) {
			_db.execute(
				"UPDATE jobs SET detached=1 WHERE peer=? AND topic=? AND id IN (SELECT "
				"m.job FROM members m "
				"JOIN batches b ON b.id=m.batch WHERE b.started AND NOT b.stopped)",
				{ peer, topic });
		} else {
			_db.execute(
				"UPDATE jobs SET live=0 WHERE peer=? AND topic=?",
				{ peer, topic });
		}
		_db.execute(
			"UPDATE batches SET stopped=1 WHERE peer=? AND topic=?",
			{ peer, topic });
		prune(peer, topic);
		_db.execute("DELETE FROM sources WHERE peer=? AND topic=?", { peer, topic });
	});
}

qint64 Store::enqueue(const Item &v, Origin origin, qint64 batch) {
	const auto manual = origin == Origin::Manual;
	const auto live = origin == Origin::Live;
	auto id = qint64(0);
	_db.transaction([&] {
		if (origin == Origin::History
			&& _db.one(
					  "SELECT id FROM batches WHERE id=? AND peer=? AND topic=? AND "
					  "NOT stopped",
					  { batch, v.source.peer, v.source.topic })
				   .isEmpty()) {
			throw std::invalid_argument(
				"Archive batch closed or does not match the selected source.");
		}
		rememberFolders(v.source);
		const auto directory = Text(source(v.source.peer, v.source.topic), "directory");
		_db.execute(
			R"(INSERT INTO jobs(peer,topic,msg,object,peer_name,topic_name,access,kind,name,size,date,caption,manual,live,directory)
		VALUES(?,?,?,?,?,?,0,?,?,?,?,?,?,?,?) ON CONFLICT(peer,msg,object) DO UPDATE SET
		manual=MAX(jobs.manual,excluded.manual),live=MAX(jobs.live,excluded.live),
		state=CASE WHEN jobs.state='withdrawn' OR (jobs.state='skipped' AND excluded.manual) THEN 'queue' ELSE jobs.state END,
		held=CASE WHEN jobs.state='skipped' AND excluded.manual THEN 0 ELSE jobs.held END,
		retry_at=CASE WHEN jobs.state='withdrawn' OR (jobs.state='skipped' AND excluded.manual)
			THEN 0 ELSE jobs.retry_at END)",
			{ v.source.peer,
			  v.source.topic,
			  v.message,
			  v.object,
			  v.source.peerName,
			  v.source.topicName,
			  v.kind,
			  v.name,
			  v.size,
			  v.date,
			  v.caption,
			  manual,
			  live,
			  directory });
		id = Number(byIdentity(v.source.peer, v.message, v.object), "id");
		if (batch) {
			_db.execute("INSERT OR IGNORE INTO members VALUES(?,?)", { batch, id });
		}
	});
	return id;
}

Row Store::byIdentity(qint64 peer, qint64 message, qint64 object) const {
	return _db.one(
		R"(SELECT j.*,COALESCE(s.paused,0) AS source_paused,
		(j.manual OR j.live OR j.detached OR EXISTS(SELECT 1 FROM members m JOIN batches b ON m.batch=b.id
		WHERE m.job=j.id AND b.started AND NOT b.stopped)) AS owned FROM jobs j
		LEFT JOIN sources s ON s.peer=j.peer AND s.topic=j.topic WHERE j.peer=? AND j.msg=? AND j.object=?)",
		{ peer, message, object });
}

Row Store::job(qint64 id) const {
	return _db.one("SELECT * FROM jobs WHERE id=?", { id });
}

Rows Store::jobs(int limit, int offset) const {
	return _db.rows(
		R"(SELECT j.*,IFNULL(s.paused,0) AS source_paused FROM jobs j
		LEFT JOIN sources s ON s.peer=j.peer AND s.topic=j.topic
		WHERE j.state!='withdrawn' AND (j.manual OR j.live OR j.detached OR j.state IN ('done','old','skipped','publishing')
		OR EXISTS(SELECT 1 FROM members m JOIN batches b ON b.id=m.batch WHERE m.job=j.id AND b.started AND NOT b.stopped))
		ORDER BY CASE j.state WHEN 'active' THEN 0 WHEN 'publishing' THEN 0 WHEN 'done' THEN 3
		WHEN 'skipped' THEN 4 ELSE 1 END,j.manual DESC,j.live DESC,j.date DESC,j.id DESC LIMIT ? OFFSET ?)",
		{ limit, offset });
}

Row Store::next(
	qint64 now,
	const QSet<qint64> &excluded,
	const QStringList &blockedRoots) const {
	auto sql = QByteArrayLiteral("SELECT * FROM eligible WHERE state IN "
								 "('queue','wait','publishing') AND retry_at<=?");
	auto params = Params{ now };
	if (!excluded.isEmpty()) {
		sql += " AND id NOT IN (";
		for (const auto id : excluded) {
			sql += "?,";
			params.push_back(id);
		}
		sql.chop(1);
		sql += ')';
	}
	if (!blockedRoots.isEmpty()) {
		sql = "WITH candidates AS (" + sql
			  + "), targets AS (SELECT j.*,REPLACE(COALESCE(NULLIF(path,''),"
				"NULLIF(directory,''),(SELECT value FROM settings WHERE "
				"key='root'),''),CHAR(92),'/') AS target "
				"FROM candidates j) SELECT * FROM targets WHERE 1";
		for (auto root : blockedRoots) {
			if (root.isEmpty()) {
				continue;
			}
			root.replace('\\', '/');
			const auto windows = root.startsWith(QStringLiteral("//"))
								 || (root.size() >= 2 && root.at(1) == ':');
			while (root.endsWith('/')) {
				root.chop(1);
			}
			const auto prefix = root + '/';
			sql += windows ? " AND NOT (target=? COLLATE NOCASE OR "
							 "INSTR(LOWER(target),LOWER(?))=1)"
						   : " AND NOT (target=? OR INSTR(target,?)=1)";
			params.push_back(root);
			params.push_back(prefix);
		}
	}
	sql += " ORDER BY (state='publishing') DESC,manual DESC,live DESC,id LIMIT 1";
	return _db.one(sql.constData(), params);
}

bool Store::claim(const Row &candidate, qint64 now) {
	const auto id = Number(candidate, "id");
	_db.execute(
		"UPDATE jobs SET state=CASE WHEN state='publishing' THEN state ELSE 'active' END,"
		"retry_at=0,error='' WHERE id=? AND state=? AND state IN ('queue','wait','publishing') "
		"AND retry_at=? AND retry_at<=? AND id IN (SELECT id FROM eligible WHERE id=?)",
		{ id, Text(candidate, "state"), Number(candidate, "retry_at"), now, id });
	return _db.changes() == 1;
}

void Store::pauseJob(qint64 id) {
	_db.execute(
		"UPDATE jobs SET held=1,forced=0 WHERE id=? AND state IN "
		"('queue','active','wait','failed','relocating')",
		{ id });
}

void Store::startJob(qint64 id) {
	_db.execute(
		"UPDATE jobs SET "
		"held=0,forced=1,manual=1,retry_at=0,attempts=0,error='',state='queue',"
		"legacy_owner=CASE WHEN state='old' THEN 'new' ELSE legacy_owner END "
		"WHERE id=? AND state IN ('queue','wait','failed','old','skipped')",
		{ id });
}

void Store::skipJob(qint64 id) {
	_db.execute(
		"UPDATE jobs SET held=0,forced=0,state='skipped' WHERE id=? AND state IN "
		"('queue','active','wait','failed','old','relocating')",
		{ id });
}

qint64 Store::newBatch(const Source &s, qint64 from, qint64 until) {
	if (from < 0 || (until && until <= from)) {
		throw std::invalid_argument("Invalid history interval");
	}
	if (source(s.peer, s.topic).isEmpty()) {
		throw std::invalid_argument("Choose an active archive subscription.");
	}
	_db.execute(
		"INSERT INTO batches(peer,topic,date_from,date_until) VALUES(?,?,?,?)",
		{ s.peer, s.topic, from, until });
	return _db.lastId();
}

void Store::startBatch(qint64 id) {
	_db.execute("UPDATE batches SET started=1 WHERE id=? AND NOT stopped", { id });
}

void Store::stopBatch(qint64 id) {
	_db.transaction([&] {
		const auto row = _db.one("SELECT peer,topic FROM batches WHERE id=?", { id });
		_db.execute("UPDATE batches SET stopped=1 WHERE id=?", { id });
		prune(Number(row, "peer"), Number(row, "topic"));
	});
}

Rows Store::batches() const {
	return _db.rows(R"(SELECT b.*,s.peer_name,s.topic_name,COUNT(j.id) AS found,
		COALESCE(SUM(j.state='done'),0) AS completed,
		COALESCE(SUM(j.state IN ('queue','active','wait','publishing','failed','relocating')),0) AS pending,
		COALESCE(SUM(CASE WHEN j.state NOT IN ('done','skipped','old') THEN MAX(j.size-j.ready,0) ELSE 0 END),0) AS bytes
		FROM batches b JOIN sources s ON b.peer=s.peer AND b.topic=s.topic
		LEFT JOIN members m ON m.batch=b.id LEFT JOIN jobs j ON j.id=m.job WHERE NOT b.stopped
		GROUP BY b.id ORDER BY b.id DESC)");
}

QString Store::destination(const Row &j) const {
	const auto peer = Number(j, "peer");
	const auto topic = Number(j, "topic");
	const auto custom = Text(j, "directory");
	if (!custom.isEmpty()) {
		return QDir(custom).filePath(SafeName(Text(j, "name")));
	}
	auto root = setting(QStringLiteral("root"));
	if (root.isEmpty()) {
		throw std::runtime_error("Choose the archive directory first.");
	}
	const auto folder = [&](qint64 parent, qint64 identity, const QString &fallback) {
		const auto row = _db.one(
			"SELECT name FROM folders WHERE parent=? AND identity=?",
			{ parent, identity });
		return row.isEmpty() ? SafeName(fallback) : Text(row, "name");
	};
	root = QDir(root).filePath(folder(0, peer, Text(j, "peer_name")));
	if (topic) {
		root = QDir(root).filePath(folder(peer, topic, Text(j, "topic_name")));
	}
	return QDir(root).filePath(SafeName(Text(j, "name")));
}

void Store::rememberFolders(const Source &scope) {
	const auto remember = [&](qint64 parent, qint64 identity, const QString &title) {
		if (!_db.one(
					"SELECT 1 FROM folders WHERE parent=? AND identity=?",
					{ parent, identity })
				 .isEmpty()) {
			return;
		}
		const auto base = SafeName(title.isEmpty() ? QString::number(identity) : title);
		auto name = base;
		for (auto attempt = 1;; ++attempt) {
			const auto folded =
				name.normalized(QString::NormalizationForm_C).toCaseFolded();
			_db.execute(
				"INSERT OR IGNORE INTO folders VALUES(?,?,?,?)",
				{ parent, identity, name, folded });
			if (!_db.one(
						"SELECT 1 FROM folders WHERE parent=? AND identity=?",
						{ parent, identity })
					 .isEmpty()) {
				return;
			}
			name = base + QStringLiteral(" (%1)").arg(identity);
			if (attempt > 1) {
				name += QStringLiteral("-%1").arg(attempt);
			}
		}
	};
	remember(0, scope.peer, scope.peerName);
	if (scope.topic) {
		remember(scope.peer, scope.topic, scope.topicName);
	}
}

} // namespace Ayu::Archive
