#include "ayu/archive/archive_service.h"

#include "ayu/archive/archive_writer.h"
#include "apiwrap.h"
#include "core/application.h"
#include "core/core_settings.h"
#include "core/core_settings_proxy.h"
#include "data/data_channel.h"
#include "data/data_changes.h"
#include "data/data_document.h"
#include "data/data_forum_topic.h"
#include "data/data_media_types.h"
#include "data/data_messages.h"
#include "data/data_photo.h"
#include "data/data_search_controller.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "main/main_session.h"
#include "media/streaming/media_streaming_loader_mtproto.h"
#include "mtproto/facade.h"
#include "mtproto/mtp_instance.h"
#include "settings.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QThread>

namespace Ayu::Archive {
namespace {

using Loader = Media::Streaming::Loader;
using LoadedPart = Media::Streaming::LoadedPart;
constexpr auto WindowParts = Storage::kDownloadWindowParts;
constexpr auto MaxTransfers = 3;
constexpr auto ScanLimit = 100;

qint64 Now() {
	return QDateTime::currentSecsSinceEpoch();
}

const QVector<MTPMessage> &RemoteMessages(const MTPmessages_Messages &page) {
	switch (page.type()) {
	case mtpc_messages_messages:
		return page.c_messages_messages().vmessages().v;
	case mtpc_messages_messagesSlice:
		return page.c_messages_messagesSlice().vmessages().v;
	case mtpc_messages_channelMessages:
		return page.c_messages_channelMessages().vmessages().v;
	default:
		throw std::runtime_error("Telegram returned an unexpected history page.");
	}
}

qint64 RemoteId(const MTPMessage &message) {
	return message.match([](const auto &item) { return qint64(item.vid().v); });
}

QString StorageRoot(const Row &job, Store &store) {
	auto configured = Text(job, "directory");
	if (configured.isEmpty()) {
		configured = store.setting(u"root"_q);
	}
	auto path = Text(job, "path");
	if (path.isEmpty()) {
		path = configured;
	}
	path.replace('\\', '/');
	if (path.startsWith(u"//"_q)) {
		const auto unc = path.mid(2).split('/', Qt::SkipEmptyParts);
		if (unc.size() >= 2) {
			return u"//"_q + unc[0] + '/' + unc[1] + '/';
		}
	}
	if (path.size() >= 3 && path[1] == ':' && path[2] == '/') {
		return path.left(3);
	}
	if (configured.isEmpty()) {
		configured = QFileInfo(path).absolutePath();
	}
	return QDir::cleanPath(configured) + '/';
}

Source Scope(not_null<PeerData *> peer, qint64 topic) {
	const auto thread = topic ? peer->forumTopicFor(MsgId(topic)) : nullptr;
	return {qint64(peer->id.value),
		topic,
		peer->name(),
		thread		? thread->title()
			: topic ? QString::number(topic)
					: QString(),
		0};
}

int Category(not_null<DocumentData *> doc) {
	if (doc->sticker()) {
		return Sticker;
	}
	if (doc->isVideoMessage()) {
		return RoundVideo;
	}
	if (doc->isVoiceMessage()) {
		return Voice;
	}
	if (doc->isAnimation()) {
		return Animation;
	}
	if (doc->isSong() || doc->isAudioFile()) {
		return Music;
	}
	if (doc->isVideoFile()) {
		return Video;
	}
	return File;
}

std::unique_ptr<Loader> MakeLoader(not_null<HistoryItem *> item, qint64 size) {
	const auto media = item->media();
	if (const auto doc = media->document()) {
		const auto location = doc->videoPreloadLocation();
		if (location.valid()) {
			return std::make_unique<Media::Streaming::LoaderMtproto>(
				&item->history()->session().downloader(),
				location,
				size,
				item->fullId());
		}
	} else if (const auto photo = media->photo()) {
		const auto &download = photo->location(Data::PhotoSize::Large).file().data;
		if (v::is<StorageFileLocation>(download)) {
			return std::make_unique<Media::Streaming::LoaderMtproto>(
				&item->history()->session().downloader(),
				v::get<StorageFileLocation>(download),
				size,
				item->fullId());
		}
	}
	return nullptr;
}

} // namespace

Source Describe(not_null<Data::Thread *> thread) {
	return Scope(thread->peer(), thread->topicRootId().bare);
}

std::optional<Item> Describe(not_null<HistoryItem *> item) {
	if (!IsServerMsgId(item->id) || !item->isRegular() || item->forbidsSaving()) {
		return std::nullopt;
	}
	const auto media = item->media();
	if (!media || media->ttlSeconds()) {
		return std::nullopt;
	}
	const auto peer = item->history()->peer;
	auto result = Item();
	result.source = Scope(peer, peer->isForum() ? item->topicRootId().bare : 0);
	result.message = item->id.bare;
	result.date = item->date();
	result.caption = item->originalText().text;
	if (const auto doc = media->document()) {
		result.object = qint64(doc->id);
		result.size = doc->size;
		result.kind = Category(doc);
		result.name = doc->filename();
		if (result.name.isEmpty()) {
			const auto ext = doc->isVideoFile() ? u".mp4"_q
				: doc->isVoiceMessage()			? u".ogg"_q
												: QString();
			result.name = QString::number(result.message) + ext;
		}
	} else if (const auto photo = media->photo()) {
		result.object = qint64(photo->id);
		result.size = photo->imageByteSize(Data::PhotoSize::Large);
		result.name = QString::number(result.message) + u".jpg"_q;
		result.kind = Photo;
	} else {
		return std::nullopt;
	}
	return (result.object
			   && (result.size > 0
				   || (result.size == 0 && media->document()
					   && media->document()->hasRemoteLocation())))
		? std::optional<Item>(result)
		: std::nullopt;
}

qint64 LegacyPeer(qint64 bare, const QString &type) {
	if (type == u"channel"_q) {
		return qint64(peerFromChannel(ChannelId(bare)).value);
	}
	if (type == u"chat"_q) {
		return qint64(peerFromChat(ChatId(bare)).value);
	}
	if (type == u"user"_q) {
		return qint64(peerFromUser(UserId(bare)).value);
	}
	throw std::runtime_error("Unknown Telegram peer type.");
}

struct Service::Run {
	quint64 serial = 0;
	qint64 id = 0;
	qint64 size = 0;
	qint64 requested = 0;
	qint64 offset = 0;
	qint64 lastResponse = 0;
	qint64 meterOffset = 0;
	qint64 rate = 0;
	bool busy = false;
	bool stopping = false;
	bool opening = true;
	QString storageRoot;
	QString failure;
	bool permanent = false;
	int delay = 0;
	std::unique_ptr<Writer> writer;
	std::unique_ptr<Loader> loader;
	std::map<qint64, QByteArray> buffer;
	rpl::lifetime lifetime;
};

Service::Service(not_null<Main::Session *> session)
: _session(session)
, _api(&session->mtp())
, _peers(session)
, _databasePath(QDir(cWorkingDir())
		  .filePath(u"tdata/media-archive-%1.sqlite"_q.arg(session->uniqueId()))) {
	_pump.setSingleShot(true);
	_updates.setSingleShot(true);
	connect(&_updates, &QTimer::timeout, this, [=] { _changes.fire({}); });
	connect(&_pump, &QTimer::timeout, this, [=] {
		try {
			pump();
		} catch (const std::exception &e) {
			report(QString::fromUtf8(e.what()));
		}
	});
	connect(&_meter, &QTimer::timeout, this, [=] { measure(); });
	session->data().newItemAdded()
		| rpl::on_next([=](not_null<HistoryItem *> item) { observe(item, false); },
			_lifetime);
	session->changes().messageUpdates(Data::MessageUpdate::Flag::Edited)
		| rpl::on_next(
			[=](const Data::MessageUpdate &update) { observe(update.item, true); },
			_lifetime);
	Core::App().settings().proxy().connectionTypeValue()
		| rpl::on_next(
			[=] {
				const auto ready = (_session->mtp().dcstate() == MTP::ConnectedState);
				if (ready && !_connected) {
					QTimer::singleShot(0, this, [=] { reconcile(); });
				}
				_connected = ready;
			},
			_lifetime);
	if (QFileInfo::exists(_databasePath) && open()) {
		QTimer::singleShot(0, this, [=] {
			reconcile();
			retireDiscarded();
		});
	}
}

Service::~Service() {
	_lifetime.destroy();
	_pump.stop();
	_updates.stop();
	_meter.stop();
	if (_maintenance.isRunning()) {
		_maintenance.quit();
		_maintenance.wait();
	}
	if (!_store) {
		return;
	}
	_runs.clear();
}

bool Service::open() {
	if (_store) {
		return true;
	}
	try {
		_store = std::make_unique<Store>(_databasePath);
		return true;
	} catch (const std::exception &e) {
		report(QString::fromUtf8(e.what()));
		return false;
	}
}

Store *Service::store() const {
	return _store.get();
}
QString Service::error() const {
	return _error;
}
qint64 Service::speed() const {
	return _speed;
}
int Service::running() const {
	return int(_runs.size());
}
qint64 Service::transferred(qint64 id, qint64 saved) const {
	const auto it = _runs.find(id);
	return it != _runs.end() ? std::max(saved, it->second->offset) : saved;
}

qint64 Service::fileSpeed(qint64 id) const {
	const auto it = _runs.find(id);
	return (it == _runs.end()) ? 0 : it->second->rate;
}
rpl::producer<> Service::changes() const {
	return _changes.events();
}

void Service::notify() {
	_badgeCache.clear();
	if (!_updates.isActive()) {
		_updates.start(150);
	}
}

void Service::report(const QString &error) {
	_error = error;
	LOG(("Media archive: %1").arg(error));
	notify();
}

bool Service::apply(const std::function<void(Store &)> &change) {
	if (!open()) {
		return false;
	}
	try {
		change(*_store);
		stopIneligible();
		_error.clear();
		wake();
		notify();
		return true;
	} catch (const std::exception &e) {
		report(QString::fromUtf8(e.what()));
		return false;
	}
}

void Service::background(std::function<void(Store &)> work,
	std::function<void(QString)> finished) {
	if (!open()) {
		finished(_error);
		return;
	}
	if (!_maintenanceContext) {
		_maintenanceContext = new QObject();
		_maintenanceContext->moveToThread(&_maintenance);
		connect(&_maintenance,
			&QThread::finished,
			_maintenanceContext,
			&QObject::deleteLater);
		_maintenance.start();
	}
	QMetaObject::invokeMethod(
		_maintenanceContext,
		[=, this] {
			auto error = QString();
			try {
				Store connection(_databasePath, false);
				work(connection);
			} catch (const std::exception &e) {
				error = QString::fromUtf8(e.what());
			}
			QMetaObject::invokeMethod(
				this,
				[=, this] {
					if (!error.isEmpty()) {
						report(error);
					} else {
						apply([](Store &) {});
					}
					finished(error);
				},
				Qt::QueuedConnection);
		},
		Qt::QueuedConnection);
}

void Service::retireDiscarded() {
	if (_retiring) {
		_retireAgain = true;
		return;
	}
	_retiring = true;
	background([](Store &s) { s.retireDiscardedParts(); },
		[=](QString) {
			_retiring = false;
			if (std::exchange(_retireAgain, false)) {
				retireDiscarded();
			}
		});
}

void Service::observe(not_null<HistoryItem *> item, bool edited) {
	if (!_store || !IsServerMsgId(item->id)) {
		return;
	}
	try {
		const auto peer = item->history()->peer;
		const auto topic = peer->isForum() ? item->topicRootId().bare : 0;
		const auto s = _store->source(qint64(peer->id.value), topic);
		if (s.isEmpty()) {
			return;
		}
		if (item->date() < Number(s, "since") || item->id.bare <= Number(s, "cursor")) {
			if (!edited
				|| _store->db()
					.one("SELECT id FROM jobs WHERE peer=? AND msg=? LIMIT 1",
						{qint64(peer->id.value), qint64(item->id.bare)})
					.isEmpty()) {
				return;
			}
		}
		const auto media = Describe(item);
		if (media && Matches(*media, ReadRule(s))) {
			_store->enqueue(*media, Origin::Live);
			wake();
			notify();
		}
		if (!edited && ++_sinceVerified >= 128 && _connected) {
			_sinceVerified = 0;
			reconcile();
		}
	} catch (const std::exception &e) {
		report(QString::fromUtf8(e.what()));
	}
}

QString Service::badge(not_null<HistoryItem *> item) const {
	if (!_store) {
		return {};
	}
	const auto media = item->media();
	if (!media) {
		return {};
	}
	const auto doc = media->document();
	const auto photo = media->photo();
	if (!doc && !photo) {
		return {};
	}
	const auto key = std::make_tuple(qint64(item->history()->peer->id.value),
		qint64(item->id.bare),
		qint64(doc ? doc->id : photo->id));
	const auto cached = _badgeCache.find(key);
	if (cached != _badgeCache.end()) {
		return cached->second;
	}
	try {
		const auto &[peer, message, object] = key;
		const auto row = _store->db().one(
			"SELECT j.state,j.held,j.forced,COALESCE(s.paused,0) AS paused FROM jobs j "
			"LEFT JOIN sources s ON s.peer=j.peer AND s.topic=j.topic WHERE j.peer=? AND "
			"j.msg=? AND j.object=? "
			"AND (j.live OR j.manual OR j.detached OR j.state IN "
			"('done','old','skipped','publishing') OR EXISTS(SELECT 1 FROM members m "
			"JOIN batches b ON b.id=m.batch WHERE m.job=j.id AND b.started AND NOT "
			"b.stopped))",
			{peer, message, object});
		const auto state = Text(row, "state");
		const auto text = [&]() -> QString {
			if (state.isEmpty() || state == u"withdrawn"_q) {
				return {};
			}
			if (state == u"done"_q) {
				return u"✓"_q;
			}
			if (state == u"active"_q || state == u"publishing"_q) {
				return u"↓"_q;
			}
			if (state == u"skipped"_q) {
				return u"−"_q;
			}
			if (Number(row, "held") || (!Number(row, "forced") && Number(row, "paused"))) {
				return u"Ⅱ"_q;
			}
			if (state == u"wait"_q || state == u"failed"_q) {
				return u"!"_q;
			}
			return u"◷"_q;
		}();
		if (_badgeCache.size() >= 1024) {
			_badgeCache.clear();
		}
		_badgeCache.emplace(key, text);
		return text;
	} catch (const std::exception &e) {
		LOG(("Media archive status: %1").arg(QString::fromUtf8(e.what())));
		return {};
	}
}

PeerResolver &Service::peerResolver() {
	return _peers;
}

void Service::wake() {
	_pump.start(0);
}

QString Service::scanIssue(const QString &generation) const {
	const auto it = _failedScopes.find(generation);
	return it == _failedScopes.end() ? QString() : it->second;
}

void Service::retrySource(const QString &generation) {
	_failedScopes.erase(generation);
	reconcile();
}

void Service::reconcile() {
	if (!_store) {
		return;
	}
	try {
		for (const auto &s : _store->sources()) {
			auto scan = Scan();
			scan.peer = Number(s, "peer");
			scan.topic = Number(s, "topic");
			scan.since = Number(s, "since");
			scan.floor = Number(s, "cursor");
			scan.generation = Text(s, "generation");
			if (_failedScopes.count(scan.generation)) {
				continue;
			}
			const auto same = [&](const Scan &other) {
				return !other.batch && other.peer == scan.peer && other.topic == scan.topic
					&& other.generation == scan.generation;
			};
			if ((!_scanning || !same(*_scanning))
				&& std::none_of(_gaps.begin(), _gaps.end(), same)) {
				_gaps.push_back(scan);
			}
		}
		wake();
	} catch (const std::exception &e) {
		report(QString::fromUtf8(e.what()));
	}
}

void Service::requestNextScan() {
	if (_scanning || !_connected) {
		return;
	}
	auto scan = Scan();
	if (!_gaps.empty()) {
		scan = _gaps.front();
		_gaps.pop_front();
	} else {
		const auto row = _store->db().one(
			"SELECT b.* FROM batches b JOIN sources s ON s.peer=b.peer AND s.topic=b.topic "
			"WHERE NOT stopped AND NOT scanned AND retry_at<=? ORDER BY id LIMIT 1",
			{Now()});
		if (row.isEmpty()) {
			return;
		}
		scan.peer = Number(row, "peer");
		scan.topic = Number(row, "topic");
		scan.since = Number(row, "date_from");
		scan.until = Number(row, "date_until");
		scan.offset = Number(row, "offset");
		scan.batch = Number(row, "id");
	}
	const auto s = _store->source(scan.peer, scan.topic);
	if (s.isEmpty()) {
		wake();
		return;
	}
	if (!scan.batch && scan.generation != Text(s, "generation")) {
		wake();
		return;
	}
	if (!scan.batch && scan.since != Number(s, "since")) {
		scan.since = Number(s, "since");
		scan.floor = Number(s, "cursor");
		scan.offset = scan.high = 0;
	}
	_scanning = scan;
	const auto serial = ++_scanSerial;
	_peers.resolve(scan.peer, [=](PeerData *peer, PeerAvailability status) {
		if (serial != _scanSerial) {
			return;
		}
		if (!peer) {
			_scanning.reset();
			scanError(scan,
				status == PeerAvailability::TimedOut
					? u"Waiting for this account’s Telegram chat list."_q
					: u"This channel is unavailable in the current Telegram account."_q,
				status == PeerAvailability::TimedOut ? 30 : -1);
			return;
		}
		requestPage(scan, serial, peer);
	});
}

void Service::requestPage(Scan scan, quint64 serial, not_null<PeerData *> p) {
	const auto input = p->isChat()
		? MTPInputPeer(MTP_inputPeerChat(MTP_long(peerToChat(p->id).bare)))
		: p->input();
	const auto done = [=](const MTPmessages_Messages &result) {
		if (serial != _scanSerial) {
			return;
		}
		_scanRequest = 0;
		_scanning.reset();
		try {
			scanDone(scan, result);
		} catch (const std::exception &e) {
			scanError(scan, QString::fromUtf8(e.what()), 30);
		}
	};
	const auto fail = [=](const MTP::Error &error) {
		if (serial != _scanSerial) {
			return;
		}
		_scanRequest = 0;
		_scanning.reset();
		const auto wait =
			MTP::IsFloodError(error) ? error.type().section('_', -1).toInt() : 45;
		scanError(scan,
			error.type(),
			MTP::IsTemporaryError(error) ? std::max(1, wait) : -1);
	};
	const auto date = (!scan.offset && scan.until) ? int(scan.until) : 0;
	if (scan.topic) {
		_scanRequest = _api.request(MTPmessages_GetReplies(input,
										MTP_int(scan.topic),
										MTP_int(scan.offset),
										MTP_int(date),
										MTP_int(0),
										MTP_int(ScanLimit),
										MTP_int(0),
										MTP_int(0),
										MTP_long(0)))
						   .done(done)
						   .fail(fail)
						   .handleFloodErrors()
						   .send();
	} else {
		_scanRequest = _api.request(MTPmessages_GetHistory(input,
										MTP_int(scan.offset),
										MTP_int(date),
										MTP_int(0),
										MTP_int(ScanLimit),
										MTP_int(0),
										MTP_int(0),
										MTP_long(0)))
						   .done(done)
						   .fail(fail)
						   .handleFloodErrors()
						   .send();
	}
}

void Service::scanError(Scan scan, const QString &error, int seconds) {
	report(error);
	if (!scan.batch) {
		_failedScopes[scan.generation] = error;
	}
	if (scan.batch) {
		try {
			_store->db().execute("UPDATE batches SET error=?,retry_at=? WHERE id=?",
				{error,
					seconds < 0 ? std::numeric_limits<qint64>::max() : Now() + seconds,
					scan.batch});
		} catch (const std::exception &e) {
			report(QString::fromUtf8(e.what()));
		}
	}
	if (seconds > 0) {
		const auto delay =
			int(std::min<qint64>(qint64(seconds) * 1000, std::numeric_limits<int>::max()));
		QTimer::singleShot(delay, this, [=] {
			if (!scan.batch) {
				_gaps.push_back(scan);
			}
			wake();
		});
	}
	wake();
}

void Service::scanDone(Scan scan, const MTPmessages_Messages &result) {
	const auto source = _store->source(scan.peer, scan.topic);
	if (source.isEmpty() || (!scan.batch && scan.generation != Text(source, "generation"))
		|| (scan.batch
			&& Number(
				_store->db().one("SELECT stopped FROM batches WHERE id=?", {scan.batch}),
				"stopped"))) {
		wake();
		return;
	}
	const auto p = _session->data().peer(PeerId(quint64(scan.peer)));
	if (!scan.batch) {
		_failedScopes.erase(scan.generation);
	}
	const auto &messages = RemoteMessages(result);
	auto page = HistoryPage(scan);
	for (const auto &message : messages) {
		page.recordReturnedId(RemoteId(message));
	}
	const auto parsed =
		Api::ParseHistoryResult(p, MsgId(scan.offset), Data::LoadDirection::Before, result);
	const auto rule = ReadRule(source);
	_store->db().transaction([&] {
		for (const auto msg : parsed.messageIds) {
			const auto item = _session->data().message({p->id, msg});
			if (!item || item->history()->peer->id != p->id) {
				continue;
			}
			const auto actualTopic = p->isForum() ? item->topicRootId().bare : 0;
			if (!page.visit(qint64(item->history()->peer->id.value),
					actualTopic,
					msg.bare,
					item->date())) {
				continue;
			}
			const auto media = Describe(item);
			if (media && Matches(*media, rule)) {
				_store->enqueue(*media,
					scan.batch ? Origin::History : Origin::Live,
					scan.batch);
			}
		}
		scan = page.continuation();
		if (scan.batch) {
			_store->db().execute(
				"UPDATE batches SET offset=?,scanned=?,retry_at=0,error='' WHERE id=?",
				{scan.offset, page.finished(), scan.batch});
		} else if (page.finished()) {
			_store->db().execute(
				"UPDATE sources SET cursor=MAX(cursor,?) WHERE peer=? AND topic=?",
				{scan.high, scan.peer, scan.topic});
		}
	});
	if (!scan.batch && !page.finished()) {
		_gaps.push_back(scan);
	}
	notify();
	wake();
}

void Service::pump() {
	if (!_store) {
		return;
	}
	requestNextScan();
	const auto now = Now();
	auto blocked = QStringList();
	for (auto it = _unavailable.begin(); it != _unavailable.end();) {
		if (it->second <= now) {
			it = _unavailable.erase(it);
		} else {
			blocked.push_back(it->first);
			++it;
		}
	}
	for (const auto &[id, run] : _runs) {
		if (run->opening) {
			blocked.push_back(run->storageRoot);
		}
	}
	while (_connected && _runs.size() < MaxTransfers) {
		auto reserved = QSet<qint64>();
		for (const auto &[id, run] : _runs) {
			reserved.insert(id);
		}
		const auto row = _store->next(now, reserved, blocked);
		if (row.isEmpty()) {
			break;
		}
		begin(row);
		blocked.push_back(StorageRoot(row, *_store));
	}
	auto nextTime =
		Number(_store->db().one("SELECT MIN(retry_at) AS due FROM eligible "
								"WHERE state IN ('wait','publishing') AND retry_at>?",
				   {Now()}),
			"due");
	const auto batchDue = Number(
		_store->db().one("SELECT MIN(retry_at) AS due FROM batches "
						 "WHERE NOT stopped AND NOT scanned AND retry_at>? AND retry_at<?",
			{now, std::numeric_limits<qint64>::max()}),
		"due");
	if (batchDue) {
		nextTime = nextTime ? std::min(nextTime, batchDue) : batchDue;
	}
	for (const auto &[root, until] : _unavailable) {
		nextTime = nextTime ? std::min(nextTime, until) : until;
	}
	if (nextTime && !_pump.isActive()) {
		_pump.start(int(std::clamp<qint64>(nextTime - Now(), 1, 3600) * 1000));
	}
	if (!_runs.empty() && !_meter.isActive()) {
		_meterClock.start();
		_meter.start(1000);
	}
}

void Service::begin(const Row &candidate) {
	if (!_store->claim(candidate, Now())) {
		wake();
		return;
	}
	const auto id = Number(candidate, "id");
	const auto row = _store->job(id);
	auto run = std::make_unique<Run>();
	run->id = id;
	run->size = Number(row, "size");
	run->serial = ++_serial;
	run->storageRoot = StorageRoot(row, *_store);
	run->lastResponse = Now();
	const auto serial = run->serial;
	_runs.emplace(id, std::move(run));
	try {
		auto &r = *_runs.at(id);
		const auto recovering = Text(row, "state") == u"publishing"_q;
		r.busy = true;
		r.writer = std::make_unique<Writer>(this, _databasePath, row);
		r.writer->open([=](DiskResult result) {
			if (!_runs.count(id) || _runs.at(id)->serial != serial
				|| _runs.at(id)->stopping) {
				return;
			}
			auto &run = *_runs.at(id);
			run.busy = false;
			run.opening = false;
			if (!result.error.isEmpty()) {
				storageFailure(id, result.error);
				return;
			}
			wake();
			run.requested = run.offset = run.meterOffset = result.offset;
			run.lastResponse = Now();
			try {
				if (recovering || (run.size > 0 && run.offset == run.size)) {
					publish(id);
				} else {
					resolve(id, serial);
				}
			} catch (const std::exception &e) {
				settle(id, QString::fromUtf8(e.what()), false, 30);
			}
		});
	} catch (const std::exception &e) {
		settle(id, QString::fromUtf8(e.what()), false, 30);
	}
}

void Service::resolve(qint64 id, quint64 serial) {
	const auto row = _store->job(id);
	_peers.resolve(Number(row, "peer"), [=](PeerData *peer, PeerAvailability status) {
		if (!_runs.count(id) || _runs.at(id)->serial != serial || _runs.at(id)->stopping) {
			return;
		}
		if (!peer) {
			settle(id,
				status == PeerAvailability::TimedOut
					? u"Waiting for this account’s Telegram chat list."_q
					: u"This channel is unavailable in the current Telegram account."_q,
				status == PeerAvailability::NotListed,
				30);
			return;
		}
		try {
			fetchMessage(id, serial, peer);
		} catch (const std::exception &e) {
			settle(id, QString::fromUtf8(e.what()), false, 30);
		}
	});
}

void Service::fetchMessage(qint64 id, quint64 serial, not_null<PeerData *> p) {
	const auto row = _store->job(id);
	const auto msg = MsgId(Number(row, "msg"));
	const auto cached = _session->data().message({p->id, msg});
	if (cached && !Number(row, "attempts")) {
		resolved(id, serial, cached);
		return;
	}
	const auto ids = MTP_vector<MTPInputMessage>(1, MTP_inputMessageID(MTP_int(msg)));
	const auto done = [=](const MTPmessages_Messages &result) {
		if (!_runs.count(id) || _runs.at(id)->serial != serial || _runs.at(id)->stopping) {
			return;
		}
		try {
			const auto &messages = RemoteMessages(result);
			const auto present =
				std::any_of(messages.begin(), messages.end(), [&](const MTPMessage &entry) {
					return entry.type() != mtpc_messageEmpty && RemoteId(entry) == msg.bare;
				});
			_session->data().processExistingMessages(p->asChannel(), result);
			resolved(id,
				serial,
				present ? _session->data().message({p->id, msg}) : nullptr);
		} catch (const std::exception &e) {
			settle(id, QString::fromUtf8(e.what()), false, 30);
		}
	};
	const auto fail = [=](const MTP::Error &e) {
		if (_runs.count(id) && _runs.at(id)->serial == serial) {
			const auto wait = MTP::IsFloodError(e) ? e.type().section('_', -1).toInt() : 20;
			settle(id, e.type(), !MTP::IsTemporaryError(e), std::max(1, wait));
		}
	};
	if (const auto channel = p->asChannel()) {
		_api.request(MTPchannels_GetMessages(channel->inputChannel(), ids))
			.done(done)
			.fail(fail)
			.handleFloodErrors()
			.send();
	} else {
		_api.request(MTPmessages_GetMessages(ids))
			.done(done)
			.fail(fail)
			.handleFloodErrors()
			.send();
	}
}

void Service::resolved(qint64 id, quint64 serial, HistoryItem *item) {
	if (!_runs.count(id) || _runs.at(id)->serial != serial || _runs.at(id)->stopping) {
		return;
	}
	const auto row = _store->job(id);
	const auto media = item ? Describe(item) : std::nullopt;
	if (!media || media->object != Number(row, "object")
		|| media->source.peer != Number(row, "peer")
		|| media->source.topic != Number(row, "topic")
		|| (Number(row, "size") > 0 && media->size != Number(row, "size"))) {
		settle(id, u"Source attachment is no longer available for saving."_q, true, 0);
		return;
	}
	auto &run = *_runs.at(id);
	if (!Number(row, "size") && media->size > 0) {
		_store->db().execute("UPDATE jobs SET size=?,kind=?,name=? WHERE id=? AND ready=0",
			{media->size, media->kind, media->name, id});
		release(id);
		return;
	}
	if (!media->size) {
		publish(id);
		return;
	}
	run.loader = MakeLoader(item, run.size);
	if (!run.loader) {
		settle(id, u"Telegram did not supply a downloadable file location."_q, true, 0);
		return;
	}
	run.loader->parts()
		| rpl::on_next(
			[=](const LoadedPart &part) {
				const auto copy = part;
				QTimer::singleShot(0, this, [=] {
					receive(id, serial, copy.offset, copy.bytes);
				});
			},
			run.lifetime);
	requestParts(run);
}

void Service::requestParts(Run &r) {
	const auto start = r.offset - (r.offset % Storage::kMaxDownloadRequest);
	const auto until = std::min<qint64>(
		r.size,
		start + WindowParts * Loader::kPartSize);
	while (r.requested < until) {
		r.loader->load(r.requested);
		r.requested += Loader::kPartSize;
	}
}

void Service::receive(qint64 id, quint64 serial, qint64 offset, const QByteArray &bytes) {
	if (!_runs.count(id) || _runs.at(id)->serial != serial || _runs.at(id)->stopping) {
		return;
	}
	auto &r = *_runs.at(id);
	try {
		if (offset < 0 || offset >= r.size || offset % Loader::kPartSize
			|| bytes.size() != std::min<qint64>(Loader::kPartSize, r.size - offset)) {
			settle(id, u"Telegram file transfer interrupted."_q, false, 10);
			return;
		}
		if (offset < r.offset || offset >= r.requested) {
			return;
		}
		r.lastResponse = Now();
		r.buffer.emplace(offset, bytes);
		drainBuffer(id);
	} catch (const std::exception &e) {
		settle(id, QString::fromUtf8(e.what()), false, 30);
	}
}

void Service::drainBuffer(qint64 id) {
	auto &r = *_runs.at(id);
	if (r.busy || r.stopping) {
		return;
	}
	auto data = QByteArray();
	auto offset = r.offset;
	while (true) {
		const auto next = r.buffer.find(offset);
		if (next == r.buffer.end()) {
			break;
		}
		data += next->second;
		offset += next->second.size();
		r.buffer.erase(next);
	}
	if (data.isEmpty()) {
		return;
	}
	r.busy = true;
	const auto serial = r.serial;
	r.writer->write(std::move(data), [=](DiskResult result) {
		if (!_runs.count(id) || _runs.at(id)->serial != serial || _runs.at(id)->stopping) {
			return;
		}
		auto &run = *_runs.at(id);
		run.busy = false;
		if (!result.error.isEmpty()) {
			storageFailure(id, result.error);
			return;
		}
		_bytes += result.offset - run.offset;
		run.offset = result.offset;
		run.lastResponse = Now();
		if (run.offset == run.size) {
			publish(id);
		} else {
			requestParts(run);
			drainBuffer(id);
		}
	});
}

void Service::publish(qint64 id) {
	auto &run = *_runs.at(id);
	run.busy = true;
	run.writer->publish([=](DiskResult result) {
		if (!_runs.count(id) || _runs.at(id)->stopping) {
			return;
		}
		if (!result.error.isEmpty()) {
			storageFailure(id, result.error);
		} else {
			release(id);
		}
	});
}

void Service::storageFailure(qint64 id, const QString &reason) {
	const auto root = _runs.at(id)->storageRoot;
	_unavailable[root] = Now() + 30;
	settle(id, root + u" · "_q + reason, false, 30);
}

void Service::release(qint64 id) {
	auto &r = *_runs.at(id);
	if (r.stopping) {
		return;
	}
	r.stopping = true;
	r.lifetime.destroy();
	r.loader.reset();
	const auto closed = [=](DiskResult result) {
		const auto found = _runs.find(id);
		if (found == _runs.end()) {
			return;
		}
		const auto permanent = found->second->permanent;
		const auto delay = found->second->delay;
		auto reason = found->second->failure;
		if (!result.error.isEmpty()) {
			reason += (reason.isEmpty() ? QString() : u" · "_q) + result.error;
		}
		_runs.erase(found);
		try {
			if (reason.isEmpty()) {
				_store->db().execute(
					"UPDATE jobs SET state='queue' WHERE id=? AND state='active'",
					{id});
			} else {
				_store->db().execute("UPDATE jobs SET state=CASE WHEN state='publishing' "
									 "THEN state ELSE ? END,"
									 "attempts=attempts+1,error=?,retry_at=? WHERE id=? "
									 "AND state IN ('active','publishing')",
					{permanent ? u"failed"_q : u"wait"_q,
						reason,
						Now() + std::max(1, delay),
						id});
			}
			const auto state = Text(_store->job(id), "state");
			if (state == u"withdrawn"_q || state == u"skipped"_q) {
				retireDiscarded();
			}
		} catch (const std::exception &e) {
			report(QString::fromUtf8(e.what()));
			return;
		}
		notify();
		wake();
	};
	if (r.writer) {
		r.writer->close(closed);
	} else {
		QTimer::singleShot(0, this, [=] { closed({}); });
	}
}

void Service::settle(qint64 id, const QString &reason, bool permanent, int delay) {
	const auto found = _runs.find(id);
	if (found == _runs.end() || found->second->stopping) {
		return;
	}
	found->second->failure = reason;
	found->second->permanent = permanent;
	found->second->delay = delay;
	release(id);
}

void Service::stopIneligible() {
	if (_scanning) {
		const auto scan = *_scanning;
		const auto removed = _store->source(scan.peer, scan.topic).isEmpty()
			|| (scan.batch
				&& Number(_store->db().one("SELECT stopped FROM batches WHERE id=?",
							  {scan.batch}),
					"stopped"));
		if (removed) {
			++_scanSerial;
			if (_scanRequest) {
				_api.request(base::take(_scanRequest)).cancel();
			}
			_scanning.reset();
		}
	}
	for (const auto &[id, run] : _runs) {
		if (!run->stopping
			&& _store->db()
				.one("SELECT id FROM eligible WHERE id=? "
					 "AND state IN ('active','publishing')",
					{id})
				.isEmpty()) {
			release(id);
		}
	}
}

void Service::measure() {
	const auto elapsed = std::max<qint64>(1, _meterClock.restart());
	_speed = std::exchange(_bytes, 0) * 1000 / elapsed;
	std::vector<qint64> expired;
	for (const auto &[id, run] : _runs) {
		run->rate = std::max<qint64>(0, run->offset - run->meterOffset) * 1000 / elapsed;
		run->meterOffset = run->offset;
		if (!run->busy && !run->stopping && Now() - run->lastResponse > 120) {
			expired.push_back(id);
		}
	}
	for (const auto id : expired) {
		settle(id, u"Waiting for Telegram."_q, false, 15);
	}
	if (_runs.empty() && !_speed) {
		_meter.stop();
	}
	notify();
}

} // namespace Ayu::Archive
