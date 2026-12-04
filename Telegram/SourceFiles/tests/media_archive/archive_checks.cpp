#include "ayu/archive/archive_file.h"
#include "ayu/archive/archive_store.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QCryptographicHash>
#include <QtCore/QDir>
#include <QtCore/QProcess>
#include <QtCore/QTemporaryDir>
#include <QtCore/QThread>

#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace {

using namespace Ayu::Archive;

void Check(bool ok, const char *message) {
	if (!ok) {
		throw std::runtime_error(message);
	}
}

void Write(const QString &path, const QByteArray &value) {
	QFile f(path);
	Check(f.open(QIODevice::WriteOnly | QIODevice::Truncate), "create fixture file");
	Check(f.write(value) == value.size(), "write fixture file");
}

QByteArray Read(const QString &path) {
	QFile f(path);
	Check(f.open(QIODevice::ReadOnly), "read fixture file");
	return f.readAll();
}

Item Media(
	const Source &source,
	int message,
	int object,
	const QString &name = "take.mp4") {
	return { source, message, object, 8, 1700000000, Video, name, {} };
}

qint64 Current(Store &store) {
	return Number(store.next(QDateTime::currentSecsSinceEpoch()), "id");
}

void QueueAndPause(const QString &directory) {
	const auto path = QDir(directory).filePath("queue.sqlite");
	const auto stage = Source{ 201, 7, "Studio", "Stage", 32 };
	const auto cinema = Source{ 202, 0, "Cinema", {}, 42 };
	qint64 video = 0;
	qint64 backup = 0;
	qint64 other = 0;
	{
		Store store(path);
		store.subscribe(stage, 10);
		store.subscribe(cinema, 20);
		video = store.enqueue(Media(stage, 1, 991), Origin::Live);
		backup = store.enqueue(Media(stage, 2, 992), Origin::Manual);
		other = store.enqueue(Media(cinema, 8, 991), Origin::Live);
		Check(Current(store) == backup, "manual takes a free slot first");
		store.pauseJob(backup);
		store.setPaused(stage.peer, stage.topic, true);
		Check(Current(store) == other, "source pause affects only one scope");
		store.startJob(video);
		Check(Current(store) == video, "start one file while its source is paused");
		store.setPaused(stage.peer, stage.topic, true);
		Check(
			Current(store) == video,
			"repeating an existing pause preserves explicit bypass");
	}
	{
		Store store(path);
		Check(Current(store) == video, "manual bypass survives restart");
		store.setPaused(stage.peer, stage.topic, false);
		Check(
			Number(store.job(backup), "held") == 1,
			"source resume preserves a file's pause");
		store.skipJob(video);
		Check(
			store.enqueue(Media(stage, 1, 991), Origin::Live) == video,
			"unique attachment identity");
		Check(
			Text(store.job(video), "state") == "skipped",
			"live never undoes explicit skip");
		store.enqueue(Media(stage, 1, 991), Origin::Manual);
		Check(Current(store) == video, "manual add reverses skip");
	}
}

void BatchesAndRules(const QString &directory) {
	const auto s = Source{ 1, 7, "Forum", "Topic", 0 };
	Store store(QDir(directory).filePath("batch.sqlite"));
	store.subscribe(s, 110);
	auto rule = ReadRule(store.source(s.peer, s.topic));
	rule.directory = QDir(directory).filePath("custom");
	store.changeRule(s.peer, s.topic, rule);
	const auto first = store.newBatch(s, 0, 0);
	const auto second = store.newBatch(s, 0, 0);
	const auto unique = store.enqueue(Media(s, 2, 2), Origin::History, first);
	const auto shared = store.enqueue(Media(s, 3, 3), Origin::History, first);
	const auto hand = store.enqueue(Media(s, 4, 4), Origin::Manual);
	store.enqueue(Media(s, 3, 3), Origin::History, second);
	store.enqueue(Media(s, 4, 4), Origin::History, first);
	Check(Current(store) == hand, "preview does not start history transfers");
	store.pauseJob(hand);
	Check(store.next(1800000000).isEmpty(), "unstarted batch stays parked");
	store.startBatch(first);
	store.startBatch(second);
	Check(Current(store) == unique, "start admits previewed rows");
	store.stopBatch(first);
	Check(
		Text(store.job(unique), "state") == "withdrawn",
		"cancel only single-batch automatic rows");
	Check(Current(store) == shared, "overlapping batch retains ownership");
	Check(
		Number(store.job(hand), "held") == 1,
		"manual selection survives batch cancellation");
	store.db().execute("UPDATE jobs SET ready=1 WHERE id=?", { shared });
	rule.mask = Photo;
	store.changeRule(s.peer, s.topic, rule);
	Check(
		Current(store) == shared,
		"narrowed rule preserves an already started transfer");
	const auto name = store.destination(store.job(hand));
	store.unsubscribe(s.peer, s.topic, true);
	Check(
		store.destination(store.job(hand)) == name,
		"unsubscribe keeps the selected job's output location");
	Check(Current(store) == shared, "finish outstanding batch on unsubscribe");
	const auto meta = store.job(shared);
	Check(
		!Number(meta, "live"),
		"finishing history after unsubscribe retains its priority");
}

void ScopeDirectories(const QString &directory) {
	Store store(QDir(directory).filePath("paths.sqlite"));
	store.setSetting("root", directory);
	const auto a = Source{ 10, 2, "Studio", "Photo", 0 };
	const auto b = Source{ 11, 2, "studio", "Photo", 0 };
	const auto c = Source{ 10, 5, "Studio", "photo", 0 };
	const auto forward = [&](const Source &s, int n) {
		const auto id = store.enqueue(Media(s, n, 23), Origin::Manual);
		return QFileInfo(store.destination(store.job(id)))
			.absolutePath()
			.toCaseFolded();
	};
	const auto pa = forward(a, 1);
	const auto pb = forward(b, 1);
	const auto pc = forward(c, 2);
	Check(
		pa != pb && pa != pc && pb != pc,
		"distinct same-named sources get separate physical folders");
	Check(
		SafeName("..") != ".." && !SafeName("CON.txt").startsWith("CON")
			&& SafeName(QStringLiteral("CONOUT$.txt")).startsWith('_'),
		"safe Windows filenames");
	const auto longName = SafeName(QString(160, QChar(0x65e5)) + ".zip");
	Check(
		longName.toUtf8().size() < 220 && longName.endsWith(".zip"),
		"long Unicode filename fits with suffix");
}

void ResumeAndPublish(const QString &directory) {
	const auto db = QDir(directory).filePath("files.sqlite");
	const auto s = Source{ 1, 7, "Forum", "Topic", 0 };
	Store store(db);
	store.setSetting("root", directory);
	const auto id = store.enqueue(Media(s, 12, 888), Origin::Manual);
	{
		ArchiveFile first(store, store.job(id));
		first.append("abcd");
		first.checkpoint();
		first.append("zz");
	}
	const auto dest = Text(store.job(id), "path");
	const auto part = Text(store.job(id), "part");
	Write(dest, "Original");
	{
		ArchiveFile resumed(store, store.job(id));
		Check(
			resumed.offset() == 4 && Read(part) == "abcd",
			"resume discards an uncommitted suffix");
		resumed.append("efgh");
		resumed.publish();
	}
	const auto finished = store.job(id);
	Check(
		Text(finished, "state") == "done" && Number(finished, "ready") == 8,
		"published durable completion");
	Check(
		Read(dest) == "Original" && Read(Text(finished, "path")) == "abcdefgh",
		"do not overwrite collision");
	Check(
		QFile::rename(Text(finished, "path"), QDir(directory).filePath("moved.copy")),
		"move completed fixture file");
	store.enqueue(Media(s, 12, 888), Origin::Live);
	Check(store.next(1800000000).isEmpty(), "moving output cannot undo completion");
}

void ReplacedPartial(const QString &directory) {
	Store store(QDir(directory).filePath("replace.sqlite"));
	store.setSetting("root", directory);
	const auto id =
		store.enqueue(Media({ 13, 0, "Source", {}, 0 }, 1, 1), Origin::Manual);
	{
		ArchiveFile f(store, store.job(id));
		f.append("abcd");
		f.checkpoint();
	}
	const auto part = Text(store.job(id), "part");
	Write(part, "unrelated file bytes");
	auto rejected = false;
	try {
		ArchiveFile wrong(store, store.job(id));
	} catch (const std::exception &) {
		rejected = true;
	}
	Check(rejected, "a modified partial fails before checkpoint truncation");
	Check(
		Read(part) == "unrelated file bytes",
		"rejecting a replaced partial preserves its contents");
}

void InterruptedPublication(const QString &directory) {
	const auto dbpath = QDir(directory).filePath("publication.sqlite");
	const auto scope = Source{ 334, 0, "Cinema", {}, 0 };
	const auto payload = QByteArray("abcdefgh");
	qint64 beforeRename = 0;
	qint64 afterRename = 0;
	QString othersFile;
	{
		Store store(dbpath);
		store.setSetting("root", directory);
		const auto prepare = [&](int msg, const QString &name) {
			const auto id =
				store.enqueue(Media(scope, msg, 750 + msg, name), Origin::Manual);
			ArchiveFile f(store, store.job(id));
			f.append(payload);
			f.checkpoint();
			store.db().execute("UPDATE jobs SET state='publishing' WHERE id=?", { id });
			return id;
		};
		beforeRename = prepare(1, "collision.mp4");
		othersFile = Text(store.job(beforeRename), "path");
		Write(othersFile, payload);
		afterRename = prepare(2, "renamed.mp4");
		const auto row = store.job(afterRename);
		Check(
			QFile::rename(Text(row, "part"), Text(row, "path")),
			"simulate crash after final rename");
	}
	{
		Store recovered(dbpath);
		ArchiveFile first(recovered, recovered.job(beforeRename));
		first.publish();
		Check(
			Text(recovered.job(beforeRename), "path") != othersFile,
			"identical foreign file cannot be claimed before publish");
		Check(Read(othersFile) == payload, "collision remains untouched");
		const auto storedPath = Text(recovered.job(afterRename), "path");
		ArchiveFile second(recovered, recovered.job(afterRename));
		second.publish();
		Check(
			Text(recovered.job(afterRename), "state") == "done",
			"recover rename before DB commit");
		Check(
			Text(recovered.job(afterRename), "path") == storedPath,
			"recovery does not create another file");
	}
}

void RedirectWaiting(const QString &directory) {
	Store store(QDir(directory).filePath("redirect.sqlite"));
	store.setSetting("root", directory);
	const auto scope = Source{ 200, 50, "Studio", "Live", 0 };
	const auto prepare = [&](int message) {
		const auto id =
			store.enqueue(Media(scope, message, 70 + message), Origin::Manual);
		ArchiveFile f(store, store.job(id));
		f.append("abcd");
		f.checkpoint();
		store.db().execute("UPDATE jobs SET state='wait' WHERE id=?", { id });
		return id;
	};
	const auto redirected = prepare(21);
	const auto old = Text(store.job(redirected), "part");
	const auto target = QDir(directory).filePath("NAS");
	store.redirectJob(redirected, target, false);
	const auto moved = store.job(redirected);
	Check(
		Text(moved, "part") != old && Number(moved, "ready") == 4,
		"redirect retains committed bytes");
	{
		ArchiveFile resumed(store, moved);
		Check(resumed.offset() == 4, "resumed redirected file has its verified prefix");
		resumed.append("efgh");
		resumed.publish();
	}
	Check(
		Read(Text(store.job(redirected), "path")) == "abcdefgh",
		"redirected file contains both runs");
	const auto unavailable = prepare(44);
	Check(
		QFile::rename(
			Text(store.job(unavailable), "part"),
			QDir(directory).filePath("old-offline.part")),
		"simulate an unavailable previous share");
	auto failed = false;
	try {
		store.redirectJob(unavailable, target, false);
	} catch (const std::exception &) {
		failed = true;
	}
	Check(
		failed && Number(store.job(unavailable), "ready") == 4,
		"offline redirect preserves previous progress");
	store.redirectJob(unavailable, target, true);
	Check(
		Number(store.job(unavailable), "ready") == 0
			&& Text(store.job(unavailable), "state") == "queue",
		"explicit restart at different target starts at zero");
}

void StoreInvariants(const QString &directory) {
	const auto path = QDir(directory).filePath("ownership.sqlite");
	const auto scope = Source{ 10, 2, "Source", "Topic", 0 };
	Store store(path);
	auto refused = false;
	try {
		Store other(path);
	} catch (const std::exception &) {
		refused = true;
	}
	Check(refused, "two live writers cannot share partial files");
	store.subscribe(scope, 1);
	const auto firstGeneration =
		Text(store.source(scope.peer, scope.topic), "generation");
	Check(!firstGeneration.isEmpty(), "new subscription has a generation");
	store.subscribe(scope, 4);
	store.setPaused(scope.peer, scope.topic, true);
	store.setPaused(scope.peer, scope.topic, false);
	Check(
		Text(store.source(scope.peer, scope.topic), "generation") == firstGeneration,
		"duplicate subscribe and pause preserve the current generation");
	const auto batch = store.newBatch(scope, 0, 0);
	const auto id = store.enqueue(Media(scope, 1, 1), Origin::History, batch);
	const auto state = store.byIdentity(scope.peer, 1, 1);
	Check(!Number(state, "owned"), "preview can still be manually queued");
	const auto wrong = Source{ scope.peer, 28, "Source", "Other", 0 };
	refused = false;
	try {
		store.enqueue(Media(wrong, 2, 2), Origin::History, batch);
	} catch (const std::exception &) {
		refused = true;
	}
	Check(
		refused && store.byIdentity(scope.peer, 2, 2).isEmpty(),
		"invalid scope rolls back the page item");
	store.startBatch(batch);
	Check(
		Current(store) == id && Number(store.byIdentity(scope.peer, 1, 1), "owned"),
		"starting the batch makes it queue-visible");
	store.db().execute("UPDATE jobs SET ready=3 WHERE id=?", { id });
	Check(
		Number(store.batches().front(), "bytes") == 5,
		"preview subtracts previously written bytes");
	store.unsubscribe(scope.peer, scope.topic, false);
	store.subscribe(scope, 9);
	Check(
		Text(store.source(scope.peer, scope.topic), "generation") != firstGeneration,
		"re-subscribing to the same topic cannot accept old callbacks");
}

void WorkerGates(const QString &directory) {
	const auto path = QDir(directory).filePath("worker.sqlite");
	const auto scope = Source{ 22, 0, "Source", {}, 0 };
	Store main(path);
	main.setSetting("root", directory);
	main.subscribe(scope, 10);
	const auto file = main.enqueue(Media(scope, 1, 100), Origin::Manual);
	const auto other = main.enqueue(Media(scope, 2, 200), Origin::Live);
	Check(
		Number(main.next(1800000000, { file }), "id") == other,
		"closing worker is excluded from admission");
	main.db().execute("UPDATE jobs SET state='active' WHERE id=?", { file });
	Store worker(path, false);
	Check(
		Text(main.job(file), "state") == "active",
		"second file worker cannot recover a live task");
	{
		ArchiveFile first(worker, worker.job(file));
		auto busy = false;
		try {
			ArchiveFile concurrent(main, main.job(file));
		} catch (const std::exception &) {
			busy = true;
		}
		Check(busy, "two workers cannot open the same partial");
		first.append("abcdefgh");
		main.pauseJob(file);
		auto stopped = false;
		try {
			first.publish();
		} catch (const std::exception &) {
			stopped = true;
		}
		const auto job = main.job(file);
		Check(
			stopped && Number(job, "ready") == 8 && Number(job, "held")
				&& !QFileInfo::exists(Text(job, "path")),
			"publication honors a concurrent pause");
		main.db().execute("UPDATE jobs SET state='queue' WHERE id=?", { file });
	}
	main.startJob(file);
	{
		ArchiveFile resumed(worker, main.job(file));
		resumed.publish();
	}
	Check(
		Text(main.job(file), "state") == "done",
		"resumed complete partial publishes without retransmission");
	const auto batch = main.newBatch(scope, 0, 0);
	const auto backfill = main.enqueue(Media(scope, 3, 300), Origin::History, batch);
	main.startBatch(batch);
	main.db().execute("UPDATE jobs SET state='active' WHERE id=?", { backfill });
	{
		ArchiveFile f(worker, main.job(backfill));
		f.append("abcdefgh");
		main.stopBatch(batch);
		auto stopped = false;
		try {
			f.publish();
		} catch (const std::exception &) {
			stopped = true;
		}
		Check(
			stopped && Text(main.job(backfill), "state") == "withdrawn",
			"stopped batch cannot publish from stale worker");
	}
}

void StorageScheduling(const QString &directory) {
	Store store(QDir(directory).filePath("storage.sqlite"));
	store.setSetting("root", "C:/Archive");
	const auto scope = Source{ 123, 1, "Source", "Topic", 0 };
	const auto a = store.enqueue(Media(scope, 1, 1), Origin::Manual);
	const auto b = store.enqueue(Media(scope, 2, 2), Origin::Live);
	const auto c = store.enqueue(Media(scope, 3, 3), Origin::Live);
	store.db().execute(
		"UPDATE jobs SET directory=? WHERE id=?",
		{ QStringLiteral("\\\\NAS\\share"), a });
	store.db().execute(
		"UPDATE jobs SET directory=? WHERE id=?",
		{ QStringLiteral("\\\\NAS\\share2"), b });
	Check(
		Number(store.next(1800000000, {}, { "//nas/share/" }), "id") == b,
		"offline share does not occupy a download slot or hide a similarly named "
		"share");
	store.db().execute(
		"UPDATE jobs SET path=? WHERE id=?",
		{ QStringLiteral("C:\\Archive\\take.mp4"), a });
	Check(
		Number(store.next(1800000000, {}, { "//nas/share/" }), "id") == a,
		"explicit job path supersedes an offline subscription directory");
	Check(
		Number(store.next(1800000000, { b }, { "c:/" }), "id") == 0,
		"account default root and explicit paths respect a blocked volume");
	Check(
		Number(store.next(1800000000, { b }, { "//NAS/share/", "C:/Other" }), "id")
			== a,
		"unrelated directory under the same drive remains usable");
	Check(
		Number(store.next(1800000000, { a, b }), "id") == c,
		"excluded jobs do not affect remaining admission");
}

void ClaimCollision(const QString &directory) {
	const auto path = QDir(directory).filePath("claim.sqlite");
	const auto scope = Source{ 10, 8, "Source", "Topic", 0 };
	Store main(path);
	Store other(path, false);
	main.subscribe(scope, 1);
	const auto id = main.enqueue(Media(scope, 1, 10), Origin::Live);
	const auto candidate = main.next(100);
	other.db().execute("UPDATE jobs SET state='old' WHERE id=?", { id });
	Check(
		!main.claim(candidate, 100) && Text(main.job(id), "state") == "old",
		"stale scheduler cannot take a transfer assigned to legacy");
	other.db().execute("UPDATE jobs SET state='done' WHERE id=?", { id });
	Check(
		!main.claim(candidate, 100) && Text(main.job(id), "state") == "done",
		"stale scheduler cannot reopen an imported completion");
	other.db().execute("UPDATE jobs SET state='queue' WHERE id=?", { id });
	other.setPaused(scope.peer, scope.topic, true);
	Check(
		!main.claim(candidate, 100),
		"source pause wins against an earlier queue selection");
	other.setPaused(scope.peer, scope.topic, false);
	other.pauseJob(id);
	Check(
		!main.claim(candidate, 100),
		"file pause wins against an earlier queue selection");
	other.startJob(id);
	other.db().execute("UPDATE jobs SET state='wait',retry_at=90 WHERE id=?", { id });
	const auto due = main.next(100);
	other.db().execute("UPDATE jobs SET retry_at=110 WHERE id=?", { id });
	Check(!main.claim(due, 100), "an extended retry window cannot be bypassed");
	const auto latest = main.next(110);
	Check(
		main.claim(latest, 110) && !main.claim(latest, 110)
			&& Text(main.job(id), "state") == "active",
		"only a still-eligible candidate is claimed once");
	other.db().execute("UPDATE jobs SET state='publishing' WHERE id=?", { id });
	const auto recovery = main.next(120);
	Check(
		main.claim(recovery, 120) && Text(main.job(id), "state") == "publishing",
		"publication recovery retains its durable state");
}

void DiscardPolicy(const QString &directory) {
	const auto db = QDir(directory).filePath("discard.sqlite");
	const auto scope = Source{ 40, 5, "Source", "Topic", 0 };
	Store main(db);
	main.setSetting("root", directory);
	main.subscribe(scope, 1);
	Store maintenance(db, false);
	const auto a = main.enqueue(Media(scope, 10, 100), Origin::Manual);
	QString original;
	{
		ArchiveFile file(main, main.job(a));
		file.append("abcd");
		file.checkpoint();
		original = Text(main.job(a), "part");
		main.skipJob(a);
		maintenance.retireDiscardedParts();
		main.enqueue(Media(scope, 10, 100), Origin::Manual);
	}
	maintenance.retireDiscardedParts();
	Check(
		QFileInfo::exists(original) && Number(main.job(a), "ready") == 4,
		"manual re-add before cleanup preserves valid progress");
	const auto sibling =
		QDir(QFileInfo(original).absolutePath()).filePath("old-sakuradepot.part");
	Write(sibling, "user file");
	main.skipJob(a);
	maintenance.retireDiscardedParts();
	Check(
		!QFileInfo::exists(original) && Read(sibling) == "user file",
		"only own discarded partial is removed");
	main.enqueue(Media(scope, 10, 100), Origin::Manual);
	{
		ArchiveFile file(main, main.job(a));
		Check(
			file.offset() == 0 && Text(main.job(a), "part") != original,
			"manual re-add after cleanup creates a separate fresh partial");
		file.append("abcdefgh");
		file.publish();
	}
	const auto published = Text(main.job(a), "path");
	const auto b = main.enqueue(Media(scope, 11, 101), Origin::Manual);
	{
		ArchiveFile file(main, main.job(b));
		file.append("1234");
		file.checkpoint();
	}
	const auto partial = Text(main.job(b), "part");
	main.skipJob(b);
	const auto mount = QFileInfo(partial).absolutePath();
	const auto absent = mount + "-offline";
	Check(QDir().rename(mount, absent), "simulate unavailable target during discard");
	maintenance.retireDiscardedParts();
	Check(
		!main.db().one("SELECT * FROM discarded WHERE path=?", { partial }).isEmpty(),
		"offline cleanup retains a receipt");
	Check(QDir().rename(absent, mount), "restore target");
	maintenance.retireDiscardedParts();
	maintenance.retireDiscardedParts();
	Check(
		!QFileInfo::exists(partial) && Read(published) == "abcdefgh"
			&& Read(sibling) == "user file",
		"cleanup after reconnect preserves completed and legacy files");
}

void Legacy(const QString &directory) {
	const auto oldpath = QDir(directory).filePath("legacy.db");
	const auto target = QDir(directory).filePath("old-output");
	Check(QDir().mkpath(target), "legacy output directory");
	{
		Database db(oldpath);
		db.execute("CREATE TABLE accounts(id INTEGER PRIMARY KEY,tg_user_id INTEGER)");
		db.execute("CREATE TABLE dialogs(id INTEGER PRIMARY "
				   "KEY,account_id,peer_id,peer_type,title,access_hash,is_forum)");
		db.execute("CREATE TABLE topics(dialog_id,topic_id,title)");
		db.execute("CREATE TABLE messages(account_id,dialog_id,topic_id,message_id)");
		db.execute(
			"CREATE TABLE "
			"media(account_id,dialog_id,message_id,document_id,file_name,media_type)");
		db.execute(
			"CREATE TABLE subscriptions(id INTEGER PRIMARY "
			"KEY,account_id,dialog_id,topic_id,enabled,realtime_enabled,output_directory,media_types,allowed_extensions,denied_extensions,min_size,max_size,start_date,end_date,filename_regex,caption_regex)");
		db.execute("CREATE TABLE download_history(id INTEGER PRIMARY "
				   "KEY,account_id,dialog_id,topic_id,message_id,document_id,file_name,"
				   "size,output_path,status,completed_at)");
		db.execute("CREATE TABLE download_jobs(id INTEGER PRIMARY "
				   "KEY,account_id,dialog_id,topic_id,message_id,document_id,state,"
				   "output_path,downloaded_bytes,total_bytes,created_at)");
		db.execute("INSERT INTO accounts VALUES(2,999),(3,888)");
		db.execute("INSERT INTO dialogs "
				   "VALUES(5,2,44,'channel','Forum',42,1),(6,3,44,'channel','Other "
				   "account',92,1)");
		db.execute("INSERT INTO topics VALUES(5,3,'Stage'),(6,3,'Other stage')");
		db.execute("INSERT INTO messages VALUES(2,44,3,40),(2,44,4,99),(3,44,3,87)");
		db.execute(
			"INSERT INTO subscriptions "
			"VALUES(1,2,44,3,1,1,?,'[\"video\"]','[\"mp4\"]','[]',0,0,0,0,'','')",
			{ target });
		db.execute("INSERT INTO media VALUES(2,44,60,600,'draft.mp4','video')");
		db.execute("INSERT INTO media VALUES(2,44,61,601,'new.mp4','video')");
		db.execute(
			"INSERT INTO download_jobs "
			"VALUES(9,2,44,3,60,600,'Downloading',?,6,8,1),(10,2,44,3,61,601,'Queued',?"
			",0,8,1)",
			{ target, target });
		db.execute("INSERT INTO download_history "
				   "VALUES(7,2,44,3,20,200,'moved.mp4',8,'old.mp4','Moved',1),(8,3,44,"
				   "3,22,220,'foreign.mp4',8,'foreign.mp4','Completed',1),(9,2,44,3,25,"
				   "0,'unknown.mp4',8,'lost.mp4','Completed',1)");
	}
	const auto oldHash =
		QCryptographicHash::hash(Read(oldpath), QCryptographicHash::Sha256);
	const auto show = InspectLegacy(oldpath, 999);
	Check(
		show.sources.size() == 1 && show.pending.size() == 2 && show.completed == 1
			&& show.unresolved == 1,
		"preview distinguishes own exact history and missing attachment identity");
	Check(
		!show.sources.front().contains(QStringLiteral("access"))
			&& !show.pending.front().contains(QStringLiteral("access")),
		"legacy previews contain no authorization reference");
	Store dest(QDir(directory).filePath("new.sqlite"));
	const auto encode = [](qint64 bare, const QString &) { return bare + 500; };
	ImportLegacy(dest, oldpath, 999, { 1 }, { 10 }, false, encode);
	Check(
		Number(dest.source(544, 3), "cursor") == 40,
		"topic cursor excludes larger foreign and unrelated IDs");
	Check(
		Text(dest.byIdentity(544, 20, 200), "state") == "done",
		"moved or missing legacy output stays archived");
	Check(
		dest.byIdentity(544, 22, 220).isEmpty(),
		"legacy histories cannot cross accounts");
	Check(
		Text(dest.byIdentity(544, 60, 600), "state") == "old",
		"old app keeps pending ownership");
	dest.enqueue(Media({ 544, 3, "Forum", "Stage", 8080 }, 60, 600), Origin::Live);
	Check(
		Number(dest.source(544, 3), "access") == 0
			&& Number(dest.byIdentity(544, 20, 200), "access") == 0
			&& Number(dest.byIdentity(544, 60, 600), "access") == 0
			&& Number(dest.byIdentity(544, 61, 601), "access") == 0,
		"legacy and current login hashes are excluded from durable archive identities");
	Check(
		Text(dest.byIdentity(544, 60, 600), "state") == "old",
		"reconciliation cannot steal an old transfer");
	const auto restarted = dest.byIdentity(544, 61, 601);
	Check(
		Number(restarted, "ready") == 0 && Text(restarted, "state") == "queue",
		"native takeover restarts from byte zero");
	{
		ArchiveFile file(dest, restarted);
		file.append("12345678");
		file.publish();
	}
	Check(
		Text(dest.job(Number(restarted, "id")), "path")
			== QDir(target).filePath("new.mp4"),
		"queued legacy directory is not a filename");
	Check(
		QCryptographicHash::hash(Read(oldpath), QCryptographicHash::Sha256) == oldHash,
		"import does not write legacy SQLite");
	{
		Database old(oldpath);
		old.execute("PRAGMA journal_mode=WAL");
		old.execute("PRAGMA wal_autocheckpoint=0");
		old.execute(
			"INSERT INTO download_history "
			"VALUES(13,2,44,3,60,600,'draft.mp4',8,'moved/draft.mp4','Completed',2)");
		const auto journal = oldpath + QStringLiteral("-wal");
		const auto walHash =
			QCryptographicHash::hash(Read(journal), QCryptographicHash::Sha256);
		ImportLegacy(dest, oldpath, 999, {}, {}, true, encode);
		Check(
			Text(dest.byIdentity(544, 60, 600), "state") == "done",
			"live legacy writer exposes committed WAL rows to read-only refresh");
		Check(
			QCryptographicHash::hash(Read(journal), QCryptographicHash::Sha256)
				== walHash,
			"refresh leaves another client's write-ahead log unchanged");
	}
	ImportLegacy(dest, oldpath, 999, {}, {}, true, encode);
	ImportLegacy(dest, oldpath, 999, {}, {}, true, encode);
	Check(
		Text(dest.byIdentity(544, 60, 600), "state") == "done",
		"old completions are reconciled idempotently");
	{
		Database old(oldpath);
		old.execute(
			"INSERT INTO subscriptions VALUES(2,2,44,8,1,1,'','null','','[]',0,0,0,0,'','')");
		old.execute(
			"INSERT INTO subscriptions VALUES(3,2,44,9,1,1,'','[invalid','[]','[]',0,0,0,0,'','')");
	}
	const auto now = QDateTime::currentSecsSinceEpoch();
	auto rejected = false;
	try {
		ImportLegacy(dest, oldpath, 999, { 2, 3 }, {}, false, encode);
	} catch (const std::exception &) {
		rejected = true;
	}
	Check(
		rejected && dest.source(544, 8).isEmpty(),
		"malformed selected legacy rules roll back the entire import");
	ImportLegacy(dest, oldpath, 999, { 2 }, {}, false, encode);
	const auto fresh = dest.source(544, 8);
	Check(
		Number(fresh, "cursor") == 0 && Number(fresh, "since") >= now,
		"unseen old topic starts at the import time");
	{
		Database old(oldpath);
		old.execute("ALTER TABLE dialogs RENAME TO original_dialogs");
		old.execute(
			"CREATE VIEW dialogs AS SELECT id,account_id,peer_id,peer_type,title,is_forum FROM original_dialogs");
	}
	const auto restrictedHash =
		QCryptographicHash::hash(Read(oldpath), QCryptographicHash::Sha256);
	Check(
		InspectLegacy(oldpath, 999).completed == 2,
		"preview accepts a legacy projection without access_hash");
	Store repeat(QDir(directory).filePath("restricted.sqlite"));
	ImportLegacy(repeat, oldpath, 999, { 1 }, { 10 }, false, encode);
	Check(
		Text(repeat.byIdentity(544, 20, 200), "state") == "done"
			&& Number(repeat.source(544, 3), "cursor") == 40
			&& Text(repeat.byIdentity(544, 61, 601), "state") == "queue",
		"all import paths use stable identities when the old authorization column is unreadable");
	Check(
		QCryptographicHash::hash(Read(oldpath), QCryptographicHash::Sha256)
			== restrictedHash,
		"hash-free import is read-only for the original database");
}

void LoginScopedPeerReferences(const QString &directory) {
	const auto path = QDir(directory).filePath("native-login.sqlite");
	const auto first = Source{ 123, 7, "Forum", "Stage", 111001 };
	auto id = qint64(0);
	auto generation = QString();
	{
		Store store(path);
		store.subscribe(first, 12, 41);
		id = store.enqueue(Media(first, 51, 651), Origin::Manual);
		store.pauseJob(id);
		generation = Text(store.source(123, 7), "generation");
		Check(
			Number(store.source(123, 7), "access") == 0
				&& Number(store.job(id), "access") == 0,
			"even a nonzero compatibility argument from the current login is not persisted");
	}
	{
		Database earlier(path);
		earlier.transaction([&] {
			earlier.execute("UPDATE sources SET access=?", { first.access });
			earlier.execute("UPDATE jobs SET access=?", { first.access });
			earlier.execute("PRAGMA user_version=2");
		});
	}
	auto workerRejected = false;
	try {
		Store oldWorker(path, false);
	} catch (const std::exception &) {
		workerRejected = true;
	}
	Check(
		workerRejected,
		"worker waits for the primary connection's authorization migration");
	{
		Store migrated(path);
		const auto source = migrated.source(123, 7);
		const auto pending = migrated.byIdentity(123, 51, 651);
		Check(
			Number(migrated.db().one("PRAGMA user_version"), "user_version") == 3
				&& Number(source, "access") == 0 && Number(pending, "access") == 0,
			"version two sources and jobs both lose their old login hash");
		Check(
			Text(source, "generation") == generation && Number(source, "cursor") == 41
				&& Number(pending, "id") == id && Number(pending, "held") == 1,
			"clearing an authorization reference preserves checkpoints, task identity and pause intent");
		const auto nextLogin = Source{ 123, 7, "Forum", "Stage", 222002 };
		migrated.subscribe(nextLogin, 99, 71);
		Check(
			migrated.enqueue(Media(nextLogin, 51, 651), Origin::Live) == id
				&& Number(migrated.job(id), "access") == 0
				&& Number(migrated.source(123, 7), "access") == 0,
			"later login deduplicates the same attachment without writing either login's hash");
	}
}

constexpr auto kLargeBytes = (qint64(4) << 30) + 19;
constexpr auto kRestartOffset = qint64(3328) << 20;
constexpr auto kMegabyte = 1 << 20;

QByteArray ExpectedBlock(qint64 offset) {
	auto data = QByteArray(int(std::min<qint64>(kMegabyte, kLargeBytes - offset)), 'a');
	data[0] = char((offset / kMegabyte) % 251);
	return data;
}

void WriteBlocks(ArchiveFile &file, qint64 until) {
	while (file.offset() < until) {
		file.append(ExpectedBlock(file.offset()));
		if (!(file.offset() % (qint64(32) << 20))) {
			file.checkpoint();
		}
	}
}

void WriteLargePartial(const QString &dir) {
	Store store(QDir(dir).filePath("resume.sqlite"));
	store.setSetting("root", dir);
	auto media =
		Media({ 99, 3, "撮影", "現場", 0 }, 17, 456, QStringLiteral("原片.bin"));
	media.size = kLargeBytes;
	const auto id = store.enqueue(media, Origin::Manual);
	store.db().execute("UPDATE jobs SET state='active' WHERE id=?", { id });
	ArchiveFile f(store, store.job(id));
	WriteBlocks(f, kRestartOffset);
	f.append(ExpectedBlock(f.offset()));
	std::cout << "checkpointed\n" << std::flush;
	QThread::sleep(300);
}

void LargeRestart() {
	QTemporaryDir dir;
	Check(dir.isValid(), "large-file test directory");
	QProcess writer;
	writer.start(
		QCoreApplication::applicationFilePath(),
		{ QStringLiteral("--large-writer"), dir.path() });
	if (!writer.waitForStarted() || !writer.waitForReadyRead(300000)
		|| !writer.readAllStandardOutput().contains("checkpointed")) {
		writer.kill();
		writer.waitForFinished();
		throw std::runtime_error("writer did not reach the 3.25 GiB checkpoint");
	}
	writer.kill();
	Check(
		writer.waitForFinished() && writer.exitStatus() == QProcess::CrashExit,
		"terminate only the isolated archive writer");
	Store recovered(QDir(dir.path()).filePath("resume.sqlite"));
	const auto row = recovered.next(QDateTime::currentSecsSinceEpoch());
	Check(
		Number(row, "ready") == kRestartOffset && Text(row, "state") == "queue",
		"recover the durable offset after a forced exit");
	{
		ArchiveFile f(recovered, row);
		Check(f.offset() == kRestartOffset, "resume at 3.25 GiB");
		WriteBlocks(f, kLargeBytes);
		f.publish();
	}
	const auto finished = recovered.job(Number(row, "id"));
	QFile file(Text(finished, "path"));
	Check(
		file.open(QIODevice::ReadOnly) && file.size() == kLargeBytes,
		"real file exceeds 4 GiB");
	QCryptographicHash hash(QCryptographicHash::Sha256);
	for (auto offset = qint64(0); offset < kLargeBytes; offset += kMegabyte) {
		const auto actual = file.read(kMegabyte);
		Check(
			actual == ExpectedBlock(offset),
			"archived bytes match the original at every offset");
		hash.addData(actual);
	}
	std::cout << "PASS killed-writer resume: " << kRestartOffset << " -> "
			  << file.size() << " bytes, SHA-256 " << hash.result().toHex().constData()
			  << '\n';
}

#ifdef Q_OS_WIN
void UncArchive(const QString &directory) {
	const auto root = QDir(QDir::fromNativeSeparators(directory));
	Check(root.path().startsWith(QStringLiteral("//")) && root.exists(),
		"UNC test requires a dedicated existing SMB directory");
	QTemporaryDir local;
	Check(local.isValid(), "local UNC fixture database directory");
	Store store(QDir(local.path()).filePath("unc-checks.sqlite"));
	store.setSetting("root", root.path());
	const auto source = Source{ 500, 17, "NAS test", QStringLiteral("续传"), 0 };
	const auto legacy = [](const QString &path) {
		const auto normalized = QDir::fromNativeSeparators(path);
		Check(normalized.startsWith(QStringLiteral("//")), "full UNC path in archive database");
		return QStringLiteral("UNC/") + normalized.mid(2);
	};
	const auto first = store.enqueue(Media(source, 1, 600, "verified.mp4"), Origin::Manual);
	{
		ArchiveFile archive(store, store.job(first));
		archive.append("abcd");
		archive.checkpoint();
	}
	const auto partial = Text(store.job(first), "part");
	const auto key = Text(store.job(first), "part_key");
	Check(!key.isEmpty(), "SMB exposes a durable file identity");
	Check(Read(partial) == "abcd", "create and reopen a real NAS partial");
	store.db().transaction([&] {
		store.db().execute("UPDATE jobs SET part=? WHERE id=?",
			{ QDir::toNativeSeparators(partial), first });
		store.db().execute("INSERT INTO discarded VALUES(?,?,?)",
			{ legacy(partial), first, key });
	});
	store.retireDiscardedParts();
	Check(Read(partial) == "abcd"
		&& !store.db().one("SELECT path FROM discarded WHERE job=?", { first }).isEmpty(),
		"legacy UNC cleanup protects a live partial recorded with backslashes");
	store.db().execute("DELETE FROM discarded WHERE job=?", { first });
	store.db().execute(
		"UPDATE jobs SET part=?,part_key=? WHERE id=?",
		{ legacy(partial), QStringLiteral("wrong identity"), first });
	auto rejected = false;
	try {
		ArchiveFile archive(store, store.job(first));
	} catch (const std::exception &) {
		rejected = true;
	}
	Check(rejected && Read(partial) == "abcd"
		&& Text(store.job(first), "part") == legacy(partial),
		"legacy UNC recovery leaves a mismatched file and its checkpoint intact");
	store.db().execute(
		"UPDATE jobs SET part_key=? WHERE id=?", { key, first });
	{
		ArchiveFile archive(store, store.job(first));
		Check(archive.offset() == 4 && Text(store.job(first), "part") == partial,
			"persist the recovered UNC path after verifying identity");
		archive.append("efgh");
		archive.checkpoint();
	}
	store.db().execute(
		"UPDATE jobs SET part=?,state='publishing' WHERE id=?",
		{ legacy(partial), first });
	{
		ArchiveFile archive(store, store.job(first));
		Check(archive.recoveringPublication(), "resume an interrupted UNC publication");
		archive.publish();
	}
	const auto completed = store.job(first);
	Check(Text(completed, "state") == "done" && Read(Text(completed, "path")) == "abcdefgh",
		"UNC publication matches all bytes");
	Check(!QFile::exists(partial), "published UNC partial was renamed");

	const auto second = store.enqueue(Media(source, 2, 601, "relocated.mp4"), Origin::Manual);
	{
		ArchiveFile archive(store, store.job(second));
		archive.append("mnop");
		archive.checkpoint();
	}
	const auto oldPart = Text(store.job(second), "part");
	store.db().execute(
		"UPDATE jobs SET part=?,state='wait' WHERE id=?",
		{ legacy(oldPart), second });
	store.redirectJob(second, root.filePath("relocated"), false);
	const auto moved = store.job(second);
	Check(QDir::fromNativeSeparators(Text(moved, "part")).startsWith(QStringLiteral("//"))
		&& !QFile::exists(oldPart) && Number(moved, "ready") == 4
		&& Read(Text(moved, "part")) == "mnop",
		"relocating a legacy UNC task preserves bytes and retires the old file");
	{
		ArchiveFile archive(store, store.job(second));
		archive.append("qrst");
		archive.publish();
	}
	Check(Read(Text(store.job(second), "path")) == "mnopqrst",
		"relocated UNC file verifies after publication");
	std::cout << "PASS actual SMB: create, reject wrong identity, recover, publish, relocate\n";
}
#endif

} // namespace

int main(int argc, char *argv[]) {
	QCoreApplication app(argc, argv);
	const auto arguments = app.arguments();
	if (arguments.size() > 1) {
		try {
			if (arguments.at(1) == QStringLiteral("--large")) {
				LargeRestart();
			} else if (
				arguments.size() == 3
				&& arguments.at(1) == QStringLiteral("--large-writer")) {
				WriteLargePartial(arguments.at(2));
#ifdef Q_OS_WIN
			} else if (arguments.size() == 3 && arguments.at(1) == QStringLiteral("--unc")) {
				UncArchive(arguments.at(2));
#endif
			} else {
				return 2;
			}
		} catch (const std::exception &e) {
			std::cerr << e.what() << '\n';
			return 1;
		}
		return 0;
	}
	const auto cases = std::vector<std::pair<const char *, void (*)(const QString &)>>{
		{ "pause and restart", QueueAndPause },
		{ "batch ownership and filtering", BatchesAndRules },
		{ "scope paths", ScopeDirectories },
		{ "resume and atomic publication", ResumeAndPublish },
		{ "changed partial", ReplacedPartial },
		{ "publication crash recovery", InterruptedPublication },
		{ "explicit change of target", RedirectWaiting },
		{ "writer and queue ownership", StoreInvariants },
		{ "asynchronous publication gates", WorkerGates },
		{ "storage target scheduling", StorageScheduling },
		{ "atomic task claim", ClaimCollision },
		{ "discard cleanup races", DiscardPolicy },
		{ "legacy migration", Legacy },
		{ "login-scoped peer references", LoginScopedPeerReferences },
	};
	auto failures = 0;
	for (const auto &[name, run] : cases) {
		try {
			QTemporaryDir directory;
			Check(directory.isValid(), "temporary directory");
			run(directory.path());
			std::cout << "PASS " << name << '\n';
		} catch (const std::exception &e) {
			std::cerr << "FAIL " << name << ": " << e.what() << '\n';
			++failures;
		}
	}
	return failures ? 1 : 0;
}
