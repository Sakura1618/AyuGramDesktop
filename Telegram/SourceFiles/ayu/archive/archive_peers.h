#pragma once

#include <QtCore/QObject>
#include <QtCore/QTimer>

#include <functional>
#include <map>
#include <vector>

namespace Main {
class Session;
}
class PeerData;

namespace Ayu::Archive {

enum class PeerAvailability { Ready, NotListed, TimedOut };

class PeerResolver final : public QObject {
public:
	using Callback = std::function<void(PeerData *, PeerAvailability)>;
	explicit PeerResolver(not_null<Main::Session *> session);
	void resolve(qint64 peer, Callback done);

private:
	[[nodiscard]] PeerData *known(qint64 id) const;
	void advance();
	void schedule();
	void timeout();

	const not_null<Main::Session *> _session;
	std::map<qint64, std::vector<Callback>> _waiting;
	QTimer _advance;
	QTimer _timeout;
	rpl::lifetime _lifetime;
};

} // namespace Ayu::Archive
