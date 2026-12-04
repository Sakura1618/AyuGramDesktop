#pragma once

#include "ayu/archive/archive_store.h"
#include "window/window_peer_menu.h"

class HistoryItem;
class Painter;
class QPushButton;
class QWidget;
namespace Info {
struct SelectedItems;
}
namespace Data {
class Thread;
}
namespace Ui {
class PopupMenu;
class SettingsButton;
}

namespace Ayu::Archive {

void ShowPanel(not_null<Window::SessionController *> window,
	bool downloads = false,
	Source focus = {});
void AddSourceAction(not_null<Window::SessionController *> window,
	Data::Thread *thread,
	const Window::PeerMenuCallback &menu);
void AddMediaAction(not_null<Window::SessionController *> window,
	not_null<Ui::PopupMenu *> menu,
	const std::vector<FullMsgId> &messages);
void PaintBadge(Painter &p, not_null<HistoryItem *> item);
[[nodiscard]] object_ptr<Ui::SettingsButton> CreateSummaryButton(
	QWidget *parent,
	not_null<Window::SessionController*> window);
void SetupSelectionButton(not_null<QPushButton *> button,
	not_null<Window::SessionController *> window,
	rpl::producer<Info::SelectedItems> selected,
	Fn<void(bool)> visible,
	rpl::lifetime &lifetime);
void ShowRules(
		not_null<Window::SessionController *> window,
		Source scope,
		bool defaults = false);
void ShowSubscribe(
		not_null<Window::SessionController *> window,
		Source scope,
		qint64 cursor);
void ShowHistory(not_null<Window::SessionController *> window, Source scope);
void ShowImport(
		not_null<Window::SessionController *> window,
		const QString &path = {});
void WithRoot(not_null<Window::SessionController *> window, Fn<void()> ready);
void PickDirectory(QWidget *parent, const QString &initial, Fn<void(QString)> callback);

} // namespace Ayu::Archive
