#include "ayu/archive/archive_peers.h"

#include "apiwrap.h"
#include "data/data_channel.h"
#include "data/data_folder.h"
#include "data/data_session.h"
#include "main/main_session.h"

namespace Ayu::Archive {

PeerResolver::PeerResolver(not_null<Main::Session *> session)
: _session(session) {
	_advance.setSingleShot(true);
	_timeout.setSingleShot(true);
	connect(&_advance, &QTimer::timeout, this, [=] { advance(); });
	connect(&_timeout, &QTimer::timeout, this, [=] { timeout(); });
	rpl::merge(session->data().chatsListChanges(), session->data().chatsListLoadedEvents())
		| rpl::on_next([=](Data::Folder *) { schedule(); }, _lifetime);
}

PeerData *PeerResolver::known(qint64 id) const {
	const auto peer = _session->data().peer(PeerId(quint64(id)));
	const auto channel = peer->asChannel();
	if (!channel
		|| (channel->isLoaded() && !channel->isForbidden() && channel->accessHash())) {
		return peer;
	}
	return nullptr;
}

void PeerResolver::resolve(qint64 id, Callback done) {
	if (const auto peer = known(id)) {
		done(peer, PeerAvailability::Ready);
		return;
	}
	_waiting[id].push_back(std::move(done));
	if (!_timeout.isActive()) {
		_timeout.start(45000);
	}
	schedule();
}

void PeerResolver::schedule() {
	if (!_waiting.empty() && !_advance.isActive()) {
		_advance.start(0);
	}
}

void PeerResolver::advance() {
	if (_waiting.empty()) {
		return;
	}
	auto &data = _session->data();
	const auto archived = data.folder(Data::Folder::kId);
	const auto mainLoaded = data.chatsListLoaded();
	const auto archiveLoaded = data.chatsListLoaded(archived);
	auto ready = std::vector<std::pair<PeerData *, std::vector<Callback>>>();
	for (auto it = _waiting.begin(); it != _waiting.end();) {
		const auto peer = known(it->first);
		if (peer || (mainLoaded && archiveLoaded)) {
			ready.emplace_back(peer, std::move(it->second));
			it = _waiting.erase(it);
		} else {
			++it;
		}
	}
	if (_waiting.empty()) {
		_timeout.stop();
	} else {
		if (!mainLoaded) {
			_session->api().requestDialogs();
		}
		if (!archiveLoaded) {
			_session->api().requestDialogs(archived);
		}
	}
	for (auto &[peer, callbacks] : ready) {
		for (auto &done : callbacks) {
			done(peer, peer ? PeerAvailability::Ready : PeerAvailability::NotListed);
		}
	}
}

void PeerResolver::timeout() {
	auto waiting = std::exchange(_waiting, {});
	for (auto &[id, callbacks] : waiting) {
		const auto peer = known(id);
		for (auto &done : callbacks) {
			done(peer, peer ? PeerAvailability::Ready : PeerAvailability::TimedOut);
		}
	}
}

} // namespace Ayu::Archive
