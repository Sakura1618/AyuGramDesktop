#include "ayu/archive/archive_panel.h"

#include "ayu/archive/archive_service.h"
#include "ayu/archive/archive_text.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_helpers.h"
#include "info/info_wrap_widget.h"
#include "main/main_session.h"
#include "ui/widgets/popup_menu.h"
#include "window/window_session_controller.h"

#include "styles/style_menu_icons.h"

#include <QtWidgets/QPushButton>

namespace Ayu::Archive {
namespace {

struct Selection {
	std::vector<FullMsgId> pending;
	int completed = 0;
};

Selection Inspect(not_null<Main::Session *> session, const std::vector<FullMsgId> &ids) {
	auto result = Selection();
	const auto db = session->mediaArchive().store();
	for (const auto id : ids) {
		const auto item = session->data().message(id);
		if (!item) {
			continue;
		}
		const auto media = Describe(item);
		if (!media) {
			continue;
		}
		const auto job =
			db ? db->byIdentity(media->source.peer, media->message, media->object) : Row();
		if (Text(job, "state") == u"done"_q) {
			++result.completed;
		} else {
			result.pending.push_back(id);
		}
	}
	return result;
}

QString Caption(const Selection &selection) {
	return Translate(Label::AddSelected)
		.arg(selection.pending.size())
		.arg(selection.completed);
}

void Enqueue(not_null<Window::SessionController *> window, std::vector<FullMsgId> ids) {
	WithRoot(window, crl::guard(window, [=] {
		auto &session = window->session();
		auto &service = session.mediaArchive();
		auto added = 0;
		const auto ok = service.apply([&](Store &store) {
			store.db().transaction([&] {
				for (const auto id : ids) {
					const auto item = session.data().message(id);
					const auto media = item ? Describe(item) : std::nullopt;
					if (!media) {
						continue;
					}
					const auto job =
						store.byIdentity(media->source.peer, media->message, media->object);
					if (Text(job, "state") == u"done"_q) {
						continue;
					}
					store.enqueue(*media, Origin::Manual);
					++added;
				}
			});
		});
		window->showToast(ok ? Translate(Label::AddedFiles).arg(added) : service.error());
	}));
}

} // namespace

void AddMediaAction(not_null<Window::SessionController *> window,
	not_null<Ui::PopupMenu *> menu,
	const std::vector<FullMsgId> &ids) {
	try {
		const auto selected = Inspect(&window->session(), ids);
		if (selected.pending.empty()) {
			return;
		}
		menu->addAction(Caption(selected),
			crl::guard(window, [=] { Enqueue(window, selected.pending); }),
			&st::menuIconDownload);
	} catch (const std::exception &e) {
		window->showToast(QString::fromUtf8(e.what()));
	}
}

void SetupSelectionButton(not_null<QPushButton *> button,
	not_null<Window::SessionController *> window,
	rpl::producer<Info::SelectedItems> selected,
	Fn<void(bool)> visible,
	rpl::lifetime &lifetime) {
	struct State {
		std::vector<FullMsgId> ids;
		Selection selection;
	};
	const auto state = lifetime.make_state<State>();
	const auto refresh = [=] {
		try {
			state->selection = Inspect(&window->session(), state->ids);
			const auto show = !state->ids.empty()
				&& (!state->selection.pending.empty() || state->selection.completed);
			button->setVisible(show);
			button->setEnabled(!state->selection.pending.empty());
			button->setText(Caption(state->selection));
			visible(show);
		} catch (const std::exception &e) {
			window->showToast(QString::fromUtf8(e.what()));
		}
	};
	std::move(selected)
		| rpl::on_next(
			[=](const Info::SelectedItems &items) {
				state->ids.clear();
				for (const auto &entry : items.list) {
					const auto item = MessageByGlobalId(entry.globalId);
					if (item && &item->history()->session() == &window->session()) {
						state->ids.push_back(item->fullId());
					}
				}
				refresh();
			},
			lifetime);
	window->session().mediaArchive().changes()
		| rpl::on_next(
			[=] {
				if (!state->ids.empty()) {
					refresh();
				}
			},
			lifetime);
	QObject::connect(button, &QPushButton::clicked, button, crl::guard(window, [=] {
		Enqueue(window, state->selection.pending);
	}));
}

} // namespace Ayu::Archive
