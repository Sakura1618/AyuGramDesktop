#pragma once

#include "ayu/archive/archive_history.h"
#include "ayu/archive/archive_peers.h"
#include "ayu/archive/archive_store.h"
#include "mtproto/sender.h"

#include <QtCore/QObject>
#include <QtCore/QElapsedTimer>
#include <QtCore/QTimer>
#include <QtCore/QThread>
#include <deque>
#include <map>

namespace Main {
class Session;
}
namespace Data {
class Thread;
}
class HistoryItem;
class PeerData;

namespace Ayu::Archive {

[[nodiscard]] Source Describe(not_null<Data::Thread *> thread);
[[nodiscard]] std::optional<Item> Describe(not_null<HistoryItem *> item);
[[nodiscard]] qint64 LegacyPeer(qint64 bare, const QString &type);

class Service final : public QObject {
public:
	explicit Service(not_null<Main::Session *> session);
	~Service();
	bool open();
	[[nodiscard]] Store *store() const;
	[[nodiscard]] QString error() const;
	[[nodiscard]] qint64 speed() const;
	[[nodiscard]] int running() const;
	[[nodiscard]] qint64 transferred(qint64 id, qint64 saved) const;
	[[nodiscard]] qint64 fileSpeed(qint64 id) const;
	[[nodiscard]] QString scanIssue(const QString &generation) const;
	[[nodiscard]] PeerResolver &peerResolver();
	void retrySource(const QString &generation);
	[[nodiscard]] rpl::producer<> changes() const;
	bool apply(const std::function<void(Store &)> &change);
	void background(std::function<void(Store &)> work,
		std::function<void(QString)> finished);
	void reconcile();
	void retireDiscarded();
	[[nodiscard]] QString badge(not_null<HistoryItem *> item) const;

private:
	struct Run;
	using Scan = HistoryScan;
	void notify();
	void report(const QString &error);
	void wake();
	void pump();
	void observe(not_null<HistoryItem *> item, bool edited);
	void requestNextScan();
	void requestPage(Scan scan, quint64 serial, not_null<PeerData *> peer);
	void scanDone(Scan scan, const MTPmessages_Messages &result);
	void scanError(Scan scan, const QString &error, int seconds);
	void begin(const Row &job);
	void resolve(qint64 id, quint64 serial);
	void fetchMessage(qint64 id, quint64 serial, not_null<PeerData *> peer);
	void resolved(qint64 id, quint64 serial, HistoryItem *item);
	void receive(qint64 id, quint64 serial, qint64 offset, const QByteArray &bytes);
	void drainBuffer(qint64 id);
	void publish(qint64 id);
	void release(qint64 id);
	void storageFailure(qint64 id, const QString &reason);
	void requestParts(Run &run);
	void settle(qint64 id, const QString &reason, bool permanent, int delay);
	void stopIneligible();
	void measure();

	const not_null<Main::Session *> _session;
	MTP::Sender _api;
	PeerResolver _peers;
	QString _databasePath;
	std::unique_ptr<Store> _store;
	std::map<qint64, std::unique_ptr<Run>> _runs;
	std::map<QString, qint64> _unavailable;
	std::map<QString, QString> _failedScopes;
	std::deque<Scan> _gaps;
	std::optional<Scan> _scanning;
	mtpRequestId _scanRequest = 0;
	quint64 _scanSerial = 0;
	quint64 _serial = 0;
	bool _connected = false;
	QTimer _pump;
	QTimer _updates;
	QTimer _meter;
	QElapsedTimer _meterClock;
	QThread _maintenance;
	QObject *_maintenanceContext = nullptr;
	bool _retiring = false;
	bool _retireAgain = false;
	qint64 _bytes = 0;
	qint64 _speed = 0;
	int _sinceVerified = 0;
	mutable std::map<std::tuple<qint64, qint64, qint64>, QString> _badgeCache;
	QString _error;
	rpl::event_stream<> _changes;
	rpl::lifetime _lifetime;
};

} // namespace Ayu::Archive
