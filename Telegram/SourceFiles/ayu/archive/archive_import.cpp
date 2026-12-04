#include "ayu/archive/archive_store.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QRegularExpression>

#include <stdexcept>

namespace Ayu::Archive {
namespace {

const auto History = QByteArrayLiteral(R"(WITH legacy AS (
	SELECT h.id,h.dialog_id,h.topic_id,h.message_id,h.document_id,h.file_name,h.size,
		h.output_path,h.completed_at,d.peer_type,d.title AS peer_name,
		COALESCE(t.title,CAST(NULLIF(h.topic_id,0) AS TEXT),'') AS topic_name,
		(d.id IS NOT NULL AND d.peer_type IN ('channel','chat','user') AND h.document_id<>0) AS identifiable,
		LOWER(REPLACE(REPLACE(REPLACE(h.status,' ',''),'_',''),'-','')) IN
			('completed','moved','missing','localmissing','deleted','deletedbyuser') AS archived
	FROM download_history h LEFT JOIN dialogs d ON d.account_id=h.account_id AND d.peer_id=h.dialog_id
	LEFT JOIN topics t ON t.dialog_id=d.id AND t.topic_id=h.topic_id WHERE h.account_id=?)
)");

qint64 Account(Database &old, qint64 user) {
	const auto row = old.one("SELECT id FROM accounts WHERE tg_user_id=?", { user });
	if (row.isEmpty()) {
		throw std::runtime_error(
			"This database has no record for the current Telegram account.");
	}
	return Number(row, "id");
}

Rows Sources(Database &old, qint64 id) {
	return old.rows(
		R"(SELECT s.id,s.dialog_id,s.topic_id,s.enabled,s.realtime_enabled,s.output_directory,
		s.media_types,s.allowed_extensions,s.denied_extensions,s.min_size,s.max_size,s.start_date,
		s.end_date,s.filename_regex,s.caption_regex,d.peer_type,d.title AS peer_name,d.is_forum,
		COALESCE(t.title,CAST(NULLIF(s.topic_id,0) AS TEXT),'') AS topic_name,
		COALESCE((SELECT MAX(message_id) FROM messages m WHERE m.account_id=s.account_id
		AND m.dialog_id=s.dialog_id AND (s.topic_id=0 OR m.topic_id=s.topic_id)),0) AS cursor
		FROM subscriptions s JOIN dialogs d ON d.account_id=s.account_id AND d.peer_id=s.dialog_id
		LEFT JOIN topics t ON t.dialog_id=d.id AND t.topic_id=s.topic_id WHERE s.account_id=? ORDER BY s.id)",
		{ id });
}

Rows Pending(Database &old, qint64 id) {
	return old.rows(
		R"(SELECT j.id,j.dialog_id,j.topic_id,j.message_id,j.document_id,j.state,j.output_path,
		j.downloaded_bytes,j.total_bytes,j.created_at,d.peer_type,d.title AS peer_name,
		(d.id IS NOT NULL AND d.peer_type IN ('channel','chat','user') AND j.document_id<>0) AS identifiable,
		COALESCE(s.output_directory,'') AS legacy_directory,
		COALESCE(t.title,CAST(NULLIF(j.topic_id,0) AS TEXT),'') AS topic_name,
		COALESCE(m.file_name,'') AS name,COALESCE(m.media_type,'document') AS media_type
		FROM download_jobs j LEFT JOIN dialogs d ON d.account_id=j.account_id AND d.peer_id=j.dialog_id
		LEFT JOIN subscriptions s ON s.account_id=j.account_id AND s.dialog_id=j.dialog_id AND s.topic_id=j.topic_id
		LEFT JOIN topics t ON t.dialog_id=d.id AND t.topic_id=j.topic_id
		LEFT JOIN media m ON m.account_id=j.account_id AND m.dialog_id=j.dialog_id
		AND m.message_id=j.message_id AND m.document_id=j.document_id
		WHERE j.account_id=? AND j.state NOT IN ('Completed','Cancelled')
		AND NOT EXISTS(SELECT 1 FROM download_history h WHERE h.account_id=j.account_id
		AND h.dialog_id=j.dialog_id AND h.message_id=j.message_id AND h.document_id=j.document_id
		) ORDER BY j.id)",
		{ id });
}

QStringList List(const Row &row, const char *field) {
	const auto raw = Text(row, field).toUtf8().trimmed();
	if (raw.isEmpty() || raw == "null") {
		return {};
	}
	auto error = QJsonParseError();
	const auto doc = QJsonDocument::fromJson(raw, &error);
	if (error.error != QJsonParseError::NoError || !doc.isArray()) {
		throw std::runtime_error("Invalid filter in the selected legacy subscription.");
	}
	auto result = QStringList();
	for (const auto &v : doc.array()) {
		if (!v.isString()) {
			throw std::runtime_error("Invalid legacy filter value.");
		}
		result.push_back(v.toString());
	}
	return result;
}

int KindOf(const QString &type) {
	if (type == QStringLiteral("document")) {
		return File;
	}
	if (type == QStringLiteral("video")) {
		return Video;
	}
	if (type == QStringLiteral("photo")) {
		return Photo;
	}
	if (type == QStringLiteral("animation")) {
		return Animation;
	}
	if (type == QStringLiteral("audio")) {
		return Music;
	}
	if (type == QStringLiteral("voice")) {
		return Voice;
	}
	if (type == QStringLiteral("sticker")) {
		return Sticker;
	}
	throw std::runtime_error("Unknown legacy media category.");
}

Source Scope(const Row &r, const PeerEncoder &encode) {
	return { encode(Number(r, "dialog_id"), Text(r, "peer_type")),
			 Number(r, "topic_id"),
			 Text(r, "peer_name"),
			 Text(r, "topic_name") };
}

void ImportRule(Store &store, const Row &r, const Source &s) {
	if (!store.source(s.peer, s.topic).isEmpty()) {
		return;
	}
	if (!s.topic && Number(r, "is_forum")) {
		throw std::runtime_error(
			"Choose a specific forum topic for native subscriptions.");
	}
	const auto kinds = List(r, "media_types");
	auto mask = kinds.isEmpty() ? 255 : 0;
	for (const auto &type : kinds) {
		const auto kind = KindOf(type);
		mask |= (kind == Video) ? (Video | RoundVideo) : kind;
	}
	const auto expr = Text(r, "filename_regex");
	const auto caption = Text(r, "caption_regex");
	if (!QRegularExpression(expr).isValid() || !QRegularExpression(caption).isValid()) {
		throw std::runtime_error(
			"Invalid regular expression in the selected legacy subscription.");
	}
	const auto cursor = Number(r, "cursor");
	store.subscribe(s, cursor ? 0 : QDateTime::currentSecsSinceEpoch(), cursor);
	store.db().execute(
		R"(UPDATE sources SET mask=?,extensions=?,excluded=?,min_size=?,max_size=?,directory=?,
		start_date=?,end_date=?,filename_regex=?,caption_regex=?,paused=? WHERE peer=? AND topic=?)",
		{ mask,
		  List(r, "allowed_extensions").join(','),
		  List(r, "denied_extensions").join(','),
		  Number(r, "min_size"),
		  Number(r, "max_size"),
		  Text(r, "output_directory"),
		  Number(r, "start_date"),
		  Number(r, "end_date"),
		  expr,
		  caption,
		  !Number(r, "enabled") || !Number(r, "realtime_enabled"),
		  s.peer,
		  s.topic });
}

QString LegacyTarget(const Row &r, const QString &name) {
	const auto output = QDir::fromNativeSeparators(Text(r, "output_path"));
	if (!QDir::isAbsolutePath(output)) {
		return {};
	}
	const auto directory = QDir::fromNativeSeparators(Text(r, "legacy_directory"));
	const auto windows = output.startsWith(QStringLiteral("//"))
						 || (output.size() > 1 && output.at(1) == ':');
	const auto sensitivity = windows ? Qt::CaseInsensitive : Qt::CaseSensitive;
	const auto pendingDirectory =
		Text(r, "state") == QStringLiteral("Queued") && !Number(r, "downloaded_bytes")
		&& QFileInfo(output).fileName().compare(name, sensitivity) != 0;
	if (output.endsWith('/')
		|| (!directory.isEmpty()
			&& QDir::cleanPath(output).compare(QDir::cleanPath(directory), sensitivity)
				   == 0)
		|| pendingDirectory) {
		return QDir(output).filePath(SafeName(name));
	}
	return output;
}

void ImportPending(
	Store &store,
	const Row &r,
	bool take,
	const PeerEncoder &encodePeer) {
	if (!Number(r, "identifiable")) {
		return;
	}
	const auto scope = Scope(r, encodePeer);
	const auto msg = Number(r, "message_id");
	const auto object = Number(r, "document_id");
	auto name = Text(r, "name");
	if (name.isEmpty()) {
		name = QString::number(msg);
	}
	auto previous = store.byIdentity(scope.peer, msg, object);
	const auto owner = Text(previous, "legacy_owner");
	if (Text(previous, "state") == QStringLiteral("done")
		|| owner == QStringLiteral("new")
		|| (owner == QStringLiteral("old") && !take)) {
		return;
	}
	if (previous.isEmpty()) {
		const auto item = Item{ scope,
								msg,
								object,
								Number(r, "total_bytes"),
								Number(r, "created_at"),
								KindOf(Text(r, "media_type")),
								name,
								{} };
		const auto id = store.enqueue(item, Origin::Manual);
		previous = store.job(id);
	}
	const auto path = Text(previous, "part").isEmpty() ? LegacyTarget(r, name)
													   : Text(previous, "path");
	store.db().execute(
		R"(UPDATE jobs SET manual=?,state=?,legacy_owner=?,path=?,
		held=CASE WHEN ? THEN 0 ELSE held END WHERE id=?)",
		{ take,
		  take ? QStringLiteral("queue") : QStringLiteral("old"),
		  take ? QStringLiteral("new") : QStringLiteral("old"),
		  path,
		  take,
		  Number(previous, "id") });
}

void ImportHistory(
	Store &store,
	Database &old,
	qint64 account,
	const PeerEncoder &encodePeer) {
	auto after = qint64(0);
	const auto query =
		History
		+ "SELECT * FROM legacy WHERE identifiable AND id>? ORDER BY id LIMIT 256";
	while (true) {
		const auto rows = old.rows(query.constData(), { account, after });
		if (rows.empty()) {
			break;
		}
		for (const auto &r : rows) {
			after = Number(r, "id");
			const auto scope = Scope(r, encodePeer);
			const auto archived = bool(Number(r, "archived"));
			const auto size = Number(r, "size");
			store.db().execute(
				R"(INSERT INTO jobs(peer,topic,msg,object,peer_name,topic_name,access,kind,
				name,size,date,ready,path,state) VALUES(?,?,?,?,?,?,0,?,?,?,?,?,?,?)
				ON CONFLICT(peer,msg,object) DO UPDATE SET state=excluded.state,path=excluded.path,
				ready=excluded.ready,size=excluded.size,held=0,forced=0,retry_at=0,error=''
				WHERE jobs.state NOT IN ('done','publishing') AND jobs.legacy_owner!='new')",
				{ scope.peer,
				  scope.topic,
				  Number(r, "message_id"),
				  Number(r, "document_id"),
				  scope.peerName,
				  scope.topicName,
				  int(File),
				  Text(r, "file_name"),
				  size,
				  Number(r, "completed_at"),
				  archived ? size : 0,
				  Text(r, "output_path"),
				  archived ? QStringLiteral("done") : QStringLiteral("skipped") });
		}
	}
}

} // namespace

LegacyPreview InspectLegacy(const QString &path, qint64 account) {
	Database old(path, true);
	old.execute("BEGIN");
	const auto id = Account(old, account);
	const auto query = History
					   + "SELECT SUM(identifiable AND archived) AS completed, SUM(NOT "
						 "identifiable) AS unresolved FROM legacy";
	const auto counts = old.one(query.constData(), { id });
	auto result = LegacyPreview{ Sources(old, id),
								 {},
								 Number(counts, "completed"),
								 Number(counts, "unresolved") };
	for (auto &r : Pending(old, id)) {
		if (Number(r, "identifiable")) {
			result.pending.push_back(std::move(r));
		} else {
			++result.unresolved;
		}
	}
	return result;
}

void ImportLegacy(
	Store &store,
	const QString &path,
	qint64 account,
	const QSet<qint64> &subscriptions,
	const QSet<qint64> &restart,
	bool refreshOnly,
	const PeerEncoder &encodePeer) {
	Database old(path, true);
	old.execute("BEGIN");
	const auto id = Account(old, account);
	store.db().transaction([&] {
		ImportHistory(store, old, id, encodePeer);
		if (!refreshOnly) {
			for (const auto &r : Sources(old, id)) {
				if (subscriptions.contains(Number(r, "id"))) {
					ImportRule(store, r, Scope(r, encodePeer));
				}
			}
			for (const auto &r : Pending(old, id)) {
				ImportPending(store, r, restart.contains(Number(r, "id")), encodePeer);
			}
		}
		store.setSetting(QStringLiteral("legacy"), path);
	});
}

} // namespace Ayu::Archive
