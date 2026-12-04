#include "ayu/archive/archive_panel.h"

#include "ayu/archive/archive_service.h"
#include "ayu/archive/archive_text.h"
#include "base/unixtime.h"
#include "base/unique_qptr.h"
#include "core/application.h"
#include "core/core_settings.h"
#include "data/data_forum_topic.h"
#include "data/data_peer.h"
#include "data/data_session.h"
#include "history/history.h"
#include "history/history_item.h"
#include "info/info_content_widget.h"
#include "info/info_controller.h"
#include "info/info_memento.h"
#include "main/main_session.h"
#include "mainwindow.h"
#include "ui/boxes/confirm_box.h"
#include "ui/text/format_values.h"
#include "ui/text/text_utilities.h"
#include "ui/toast/toast.h"
#include "ui/widgets/checkbox.h"
#include "ui/widgets/popup_menu.h"
#include "ui/painter.h"
#include "ui/vertical_list.h"
#include "window/window_session_controller.h"

#include "styles/style_ayu_styles.h"
#include "styles/style_layers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_widgets.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QSignalBlocker>
#include <QtGui/QDesktopServices>
#include <QtWidgets/QAbstractButton>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QLabel>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QStyledItemDelegate>
#include <QtWidgets/QStyle>
#include <QtWidgets/QTabBar>
#include <QtWidgets/QToolButton>
#include <QtWidgets/QTreeWidget>
#include <QtWidgets/QVBoxLayout>

namespace Ayu::Archive {
namespace {

using Controller = ::Window::SessionController;
constexpr auto PageSize = 80;

Source ToSource(const Row &row) {
	return {Number(row, "peer"),
		Number(row, "topic"),
		Text(row, "peer_name"),
		Text(row, "topic_name"),
		Number(row, "access")};
}

bool MatchesSource(const Source &a, const Source &b) {
	return a.peer == b.peer && a.topic == b.topic;
}

QString Size(qint64 value) {
	return Ui::FormatSizeText(value);
}

QString Summary(const Service &service) {
	return Translate(Label::Summary).arg(service.running()).arg(Size(service.speed()));
}

QString State(const Row &j) {
	const auto state = Text(j, "state");
	if (state == u"done"_q) {
		return Translate(Label::Done);
	}
	if (state == u"old"_q) {
		return Translate(Label::Old);
	}
	if (state == u"skipped"_q) {
		return Translate(Label::Skipped);
	}
	if (Number(j, "held") || (Number(j, "source_paused") && !Number(j, "forced"))) {
		return Translate(Label::Paused);
	}
	if (state == u"active"_q || state == u"publishing"_q) {
		return Translate(Label::Active);
	}
	if (state == u"wait"_q) {
		return Translate(Label::Waiting);
	}
	if (state == u"failed"_q) {
		return Translate(Label::Failed);
	}
	return Translate(Label::Queued);
}

class Panel;

class RowDelegate final : public QStyledItemDelegate {
public:
	RowDelegate(not_null<Main::Session *> session, QObject *parent);
	QSize sizeHint(const QStyleOptionViewItem &option,
		const QModelIndex &index) const override;
	void paint(QPainter *p,
		const QStyleOptionViewItem &option,
		const QModelIndex &index) const override;

private:
	const not_null<Main::Session *> _session;
	mutable std::map<qint64, Ui::PeerUserpicView> _avatars;
};

RowDelegate::RowDelegate(not_null<Main::Session *> session, QObject *parent)
: QStyledItemDelegate(parent)
, _session(session) {}

QSize RowDelegate::sizeHint(const QStyleOptionViewItem &option, const QModelIndex &) const {
	return QSize(option.rect.width(), st::ayuArchiveRowHeight);
}

void RowDelegate::paint(QPainter *p,
	const QStyleOptionViewItem &option,
	const QModelIndex &index) const {
	auto opt = QStyleOptionViewItem(option);
	initStyleOption(&opt, index);
	opt.text.clear();
	opt.widget->style()->drawControl(QStyle::CE_ItemViewItem, &opt, p, opt.widget);
	const auto pad = st::ayuArchiveRowPadding;
	const auto track = st::ayuArchiveTrackHeight;
	const auto iconSize = st::ayuArchiveRowIconSize;
	const auto icon = QRect(opt.rect.left() + pad,
		opt.rect.center().y() - iconSize / 2,
		iconSize,
		iconSize);
	const auto box = opt.rect.adjusted(2 * pad + iconSize, 0, -pad, 0);
	const auto selected = opt.state.testFlag(QStyle::State_Selected);
	p->save();
	const auto kind = index.data(Qt::UserRole + 1).toString();
	const auto row = index.data(Qt::UserRole).toMap();
	if (kind == u"source"_q) {
		const auto id = Number(row, "peer");
		const auto peer = _session->data().peer(PeerId(quint64(id)));
		peer->paintUserpic(*p, _avatars[id], icon.x(), icon.y(), iconSize);
	} else {
		p->setRenderHint(QPainter::Antialiasing);
		p->setPen(Qt::NoPen);
		p->setBrush(st::windowBgOver->c);
		p->drawRoundedRect(icon, pad, pad);
		auto ext = QFileInfo(Text(row, "name")).suffix().toUpper();
		if (ext.isEmpty() || kind == u"batch"_q) {
			st::menuIconDownload.paint(*p,
				icon.center().x() - st::menuIconDownload.width() / 2,
				icon.center().y() - st::menuIconDownload.height() / 2,
				opt.rect.right() + 1);
		} else {
			p->setFont(st::semiboldFont->f);
			p->setPen(st::windowActiveTextFg->c);
			p->drawText(icon,
				Qt::AlignCenter,
				p->fontMetrics().elidedText(ext, Qt::ElideRight, iconSize));
		}
	}
	p->setFont(st::semiboldFont->f);
	p->setPen(selected ? opt.palette.highlightedText().color() : st::windowFg->c);
	const auto metric = index.data(Qt::UserRole + 5).toString();
	const auto metricWidth =
		metric.isEmpty() ? 0 : p->fontMetrics().horizontalAdvance(metric) + pad;
	const auto title = p->fontMetrics().elidedText(index.data(Qt::UserRole + 2).toString(),
		Qt::ElideMiddle,
		std::max(0, box.width() - metricWidth));
	p->drawText(box.adjusted(0, pad, 0, 0), Qt::AlignLeft | Qt::AlignTop, title);
	if (!metric.isEmpty()) {
		p->setPen(
			selected ? opt.palette.highlightedText().color() : st::windowActiveTextFg->c);
		p->drawText(box.adjusted(0, pad, 0, 0), Qt::AlignRight | Qt::AlignTop, metric);
	}
	p->setFont(st::normalFont->f);
	p->setPen(selected ? opt.palette.highlightedText().color() : st::windowSubTextFg->c);
	const auto detail = p->fontMetrics().elidedText(index.data(Qt::UserRole + 3).toString(),
		Qt::ElideRight,
		box.width());
	p->drawText(box.adjusted(0, 0, 0, -pad), Qt::AlignLeft | Qt::AlignBottom, detail);
	const auto fraction = index.data(Qt::UserRole + 4).toDouble();
	if (fraction >= 0.) {
		const auto bar = QRect(box.left(), box.bottom() - track + 1, box.width(), track);
		p->fillRect(bar, st::windowBgOver->c);
		p->fillRect(QRect(bar.topLeft(), QSize(qRound(bar.width() * fraction), track)),
			st::activeButtonBg->c);
	}
	p->restore();
}

class Memento final : public Info::ContentMemento {
public:
	Memento(bool downloads, Source source);
	Info::Section section() const override;
	object_ptr<Info::ContentWidget> createWidget(QWidget *parent,
		not_null<Info::Controller *> controller,
		const QRect &geometry) override;

	bool downloads = false;
	Source focus;
};

class Panel final : public Info::ContentWidget {
public:
	Panel(QWidget *parent, not_null<Info::Controller *> controller, const Memento &memento);
	bool showInternal(not_null<Info::ContentMemento *> state) override;
	rpl::producer<QString> title() override;
	rpl::producer<int> desiredHeightValue() const override;

private:
	std::shared_ptr<Info::ContentMemento> doCreateMemento() override;
	void refresh();
	void actions();
	void toggle();
	void menu();
	void tools();
	void unsubscribe(const Row &row);
	void redirect(const Row &row);
	void batchMenu(Ui::PopupMenu &menu, const Row &row);
	void jobMenu(Ui::PopupMenu &menu, const Row &row);
	void sourceMenu(Ui::PopupMenu &menu, const Row &row);
	void append(const Row &row,
		const QString &type,
		const QString &title,
		const QString &detail);
	void notice(const QString &message);
	[[nodiscard]] Row selected() const;
	[[nodiscard]] QString type() const;

	const not_null<Controller *> _window;
	Service &_service;
	QTabBar *_tabs = nullptr;
	QTreeWidget *_list = nullptr;
	base::unique_qptr<Ui::PopupMenu> _popup;
	QLabel *_status = nullptr;
	QWidget *_empty = nullptr;
	QLabel *_emptyTitle = nullptr;
	QLabel *_emptyHint = nullptr;
	QPushButton *_emptyImport = nullptr;
	QPushButton *_toggle = nullptr;
	QToolButton *_more = nullptr;
	QToolButton *_options = nullptr;
	QPushButton *_prev = nullptr;
	QPushButton *_next = nullptr;
	int _page = 0;
	int _rowIndex = 0;
	bool _hasNext = false;
	Source _focus;
};

Memento::Memento(bool tab, Source source)
: ContentMemento(Info::Downloads::Tag{})
, downloads(tab)
, focus(std::move(source)) {}

Info::Section Memento::section() const {
	return Info::Section(Info::Section::Type::SubscriptionDownloads);
}

object_ptr<Info::ContentWidget> Memento::createWidget(QWidget *parent,
	not_null<Info::Controller *> controller,
	const QRect &geometry) {
	auto result = object_ptr<Panel>(parent, controller, *this);
	result->setGeometry(geometry);
	return result;
}

Panel::Panel(QWidget *parent,
	not_null<Info::Controller *> controller,
	const Memento &memento)
: Info::ContentWidget(parent, controller)
, _window(controller->parentController())
, _service(_window->session().mediaArchive())
, _focus(memento.focus) {
	const auto body = setInnerWidget(object_ptr<Ui::RpWidget>(this));
	body->setAutoFillBackground(true);
	body->setFont(st::normalFont->f);
	const auto restyle = [=] {
		auto palette = body->palette();
		palette.setColor(QPalette::Window, st::windowBg->c);
		palette.setColor(QPalette::Base, st::windowBg->c);
		palette.setColor(QPalette::Button, st::windowBgOver->c);
		palette.setColor(QPalette::WindowText, st::windowFg->c);
		palette.setColor(QPalette::Text, st::windowFg->c);
		palette.setColor(QPalette::ButtonText, st::windowFg->c);
		palette.setColor(QPalette::Highlight, st::activeButtonBg->c);
		palette.setColor(QPalette::HighlightedText, st::activeButtonFg->c);
		body->setPalette(palette);
		const auto sheet = QString::fromLatin1(R"(
			QTabBar#archiveTabs::tab { border: none; border-bottom: %1px solid transparent;
				background: transparent; color: %2; padding: %3px %4px; }
			QTabBar#archiveTabs::tab:selected { color: %5; border-bottom-color: %5; }
			QTabBar#archiveTabs::tab:hover { background: %6; }
			QTreeWidget#archiveList { border: none; outline: none; background: %7; }
			QLabel#archiveHint, QLabel#archiveStatus { color: %2; }
			QLabel#archiveEmptyTitle { color: %8; }
			QPushButton, QToolButton { border: none; border-radius: %3px; background: transparent;
				color: %5; padding: %3px %4px; }
			QPushButton:hover, QToolButton:hover { background: %6; }
			QPushButton:focus, QToolButton:focus { border: %9px solid %5; }
			QPushButton#archivePrimary { background: %6; }
		)")
							   .arg(st::ayuArchiveTrackHeight)
							   .arg(st::windowSubTextFg->c.name())
							   .arg(st::ayuArchiveBadgeSkip)
							   .arg(st::ayuArchiveRowPadding)
							   .arg(st::windowActiveTextFg->c.name())
							   .arg(st::windowBgOver->c.name())
							   .arg(st::windowBg->c.name())
							   .arg(st::windowFg->c.name())
							   .arg(st::lineWidth);
		body->setStyleSheet(sheet);
	};
	restyle();
	style::PaletteChanged() | rpl::on_next(restyle, lifetime());
	const auto layout = new QVBoxLayout(body);
	const auto inset = st::ayuArchiveRowPadding;
	layout->setContentsMargins(inset, inset, inset, inset);
	layout->setSpacing(st::ayuArchiveBadgeSkip);
	const auto header = new QHBoxLayout();
	layout->addLayout(header);
	_tabs = new QTabBar(body);
	_tabs->setObjectName(u"archiveTabs"_q);
	_tabs->setFont(st::semiboldFont->f);
	_tabs->setDrawBase(false);
	_tabs->setExpanding(false);
	_tabs->addTab(Translate(Label::Subs));
	_tabs->addTab(Translate(Label::Jobs));
	_tabs->setCurrentIndex(memento.downloads ? 1 : 0);
	header->addWidget(_tabs, 1);
	_options = new QToolButton(body);
	_options->setAutoRaise(true);
	_options->setFont(st::normalFont->f);
	_options->setText(u"⋯"_q);
	_options->setAccessibleName(Translate(Label::Tools));
	header->addWidget(_options);
	_status = new QLabel(body);
	_status->setObjectName(u"archiveStatus"_q);
	_status->setTextFormat(Qt::PlainText);
	_status->setFont(st::normalFont->f);
	_status->setWordWrap(true);
	layout->addWidget(_status);
	_list = new QTreeWidget(body);
	_list->setObjectName(u"archiveList"_q);
	_list->setFrameShape(QFrame::NoFrame);
	body->setFocusProxy(_list);
	_list->setItemDelegate(new RowDelegate(&_window->session(), _list));
	_list->setUniformRowHeights(true);
	_list->setRootIsDecorated(false);
	_list->setHeaderHidden(true);
	_list->setSelectionMode(QAbstractItemView::SingleSelection);
	_list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	_list->setWordWrap(true);
	_list->setContextMenuPolicy(Qt::CustomContextMenu);
	layout->addWidget(_list, 1);
	_empty = new QWidget(body);
	const auto emptyLayout = new QVBoxLayout(_empty);
	emptyLayout->setContentsMargins(inset, inset, inset, inset);
	emptyLayout->addStretch();
	_emptyTitle = new QLabel(_empty);
	_emptyTitle->setObjectName(u"archiveEmptyTitle"_q);
	_emptyTitle->setFont(st::boxTitleFont->f);
	_emptyTitle->setAlignment(Qt::AlignCenter);
	emptyLayout->addWidget(_emptyTitle);
	_emptyHint = new QLabel(Translate(Label::EmptySubs), _empty);
	_emptyHint->setFont(st::normalFont->f);
	_emptyHint->setObjectName(u"archiveHint"_q);
	_emptyHint->setWordWrap(true);
	_emptyHint->setAlignment(Qt::AlignCenter);
	_emptyHint->setContentsMargins(0, st::ayuArchiveBadgeSkip, 0, st::ayuArchiveBadgeSkip);
	_emptyHint->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
	emptyLayout->addWidget(_emptyHint);
	_emptyImport = new QPushButton(Translate(Label::Import), _empty);
	_emptyImport->setFont(st::semiboldFont->f);
	emptyLayout->addWidget(_emptyImport, 0, Qt::AlignHCenter);
	connect(_emptyImport, &QPushButton::clicked, this, [=] {
		WithRoot(_window, crl::guard(this, [=] { ShowImport(_window); }));
	});
	emptyLayout->addStretch();
	layout->addWidget(_empty, 1);
	const auto footer = new QHBoxLayout();
	layout->addLayout(footer);
	_toggle = new QPushButton(body);
	_toggle->setObjectName(u"archivePrimary"_q);
	_more = new QToolButton(body);
	_more->setAutoRaise(true);
	_more->setText(Translate(Label::Options));
	_prev = new QPushButton(u"‹"_q, body);
	_prev->setAccessibleName(Translate(Label::Previous));
	_next = new QPushButton(u"›"_q, body);
	_next->setAccessibleName(Translate(Label::Next));
	footer->addWidget(_toggle);
	footer->addWidget(_more);
	footer->addStretch();
	footer->addWidget(_prev);
	footer->addWidget(_next);
	connect(_options, &QToolButton::clicked, this, [=] { tools(); });
	connect(_tabs, &QTabBar::currentChanged, this, [=] {
		_page = 0;
		_focus = {};
		refresh();
	});
	connect(_list, &QTreeWidget::itemSelectionChanged, this, [=] { actions(); });
	connect(_list, &QTreeWidget::customContextMenuRequested, this, [=](QPoint point) {
		if (const auto row = _list->itemAt(point)) {
			_list->setCurrentItem(row);
			menu();
		}
	});
	connect(_list, &QTreeWidget::itemDoubleClicked, this, [=] { menu(); });
	connect(_toggle, &QPushButton::clicked, this, [=] { toggle(); });
	connect(_more, &QToolButton::clicked, this, [=] { menu(); });
	connect(_prev, &QPushButton::clicked, this, [=] {
		if (_page) {
			--_page;
		}
		refresh();
	});
	connect(_next, &QPushButton::clicked, this, [=] {
		if (_hasNext) {
			++_page;
		}
		refresh();
	});
	scrollHeightValue()
		| rpl::on_next(
			[=](int viewportHeight) {
				const auto height =
					std::max(viewportHeight, body->minimumSizeHint().height());
				if (body->height() != height) {
					body->resize(body->width(), height);
				}
			},
			body->lifetime());
	body->widthValue()
		| rpl::on_next(
			[=](int width) {
				const auto available =
					std::max(st::ayuArchiveRowIconSize, width - 4 * inset);
				const auto textHeight = _emptyHint->fontMetrics()
											.boundingRect(0,
												0,
												available,
												QWIDGETSIZE_MAX,
												Qt::TextWordWrap | Qt::AlignHCenter,
												_emptyHint->text())
											.height();
				_emptyHint->setMinimumHeight(textHeight + 2 * st::ayuArchiveBadgeSkip);
			},
			body->lifetime());
	_service.changes() | rpl::on_next([=] { refresh(); }, lifetime());
	_window->session().downloaderTaskFinished()
		| rpl::on_next(
			[=] {
				if (_tabs->currentIndex() == 0) {
					_list->viewport()->update();
				}
			},
			lifetime());
	_service.open();
	refresh();
}

bool Panel::showInternal(not_null<Info::ContentMemento *> state) {
	const auto incoming = dynamic_cast<Memento *>(state.get());
	if (!incoming) {
		return false;
	}
	_tabs->setCurrentIndex(incoming->downloads ? 1 : 0);
	_focus = incoming->focus;
	refresh();
	return true;
}

std::shared_ptr<Info::ContentMemento> Panel::doCreateMemento() {
	return std::make_shared<Memento>(_tabs->currentIndex() == 1, _focus);
}

rpl::producer<QString> Panel::title() {
	return rpl::single(Translate(Label::Title));
}

rpl::producer<int> Panel::desiredHeightValue() const {
	return sizeValue()
		| rpl::map([=](QSize size) { return std::max(maxVisibleHeight(), size.height()); })
		| rpl::distinct_until_changed();
}

Row Panel::selected() const {
	const auto item = _list->currentItem();
	return item ? item->data(0, Qt::UserRole).toMap() : Row();
}

QString Panel::type() const {
	const auto item = _list->currentItem();
	return item ? item->data(0, Qt::UserRole + 1).toString() : QString();
}

void Panel::append(const Row &r,
	const QString &kind,
	const QString &name,
	const QString &detail) {
	const auto row = _rowIndex == _list->topLevelItemCount()
		? new QTreeWidgetItem(_list)
		: _list->topLevelItem(_rowIndex);
	++_rowIndex;
	row->setData(0, Qt::UserRole, r);
	row->setData(0, Qt::UserRole + 1, kind);
	row->setData(0, Qt::UserRole + 2, name);
	row->setData(0, Qt::UserRole + 3, detail);
	const auto size = Number(r, "size");
	const auto state = Text(r, "state");
	const auto partial = Number(r, "ready") > 0 && state != u"done"_q
		&& state != u"skipped"_q && state != u"old"_q;
	const auto progress = kind == u"job"_q && (state == u"active"_q || partial) && size
		? std::clamp(double(Number(r, "ready")) / size, 0., 1.)
		: -1.;
	row->setData(0, Qt::UserRole + 4, progress);
	const auto rate = kind == u"job"_q ? _service.fileSpeed(Number(r, "id")) : 0;
	const auto metric = rate ? Size(rate) + u"/s"_q
		: progress >= 0.	 ? QString::number(qRound(progress * 100)) + u"%"_q
							 : QString();
	row->setData(0, Qt::UserRole + 5, metric);
	row->setText(0, name + '\n' + detail);
	row->setToolTip(0, detail);
}

void Panel::notice(const QString &message) {
	_window->showToast(message);
}

void Panel::refresh() {
	const auto store = _service.store();
	if (!store) {
		_status->setText(_service.error());
		actions();
		return;
	}
	try {
		const auto before = selected();
		const auto originalType = type();
		const auto scrollTop = _list->verticalScrollBar()->value();
		const auto freeze = QSignalBlocker(_list);
		_list->setUpdatesEnabled(false);
		const auto restoreUpdates = gsl::finally([=] { _list->setUpdatesEnabled(true); });
		_rowIndex = 0;
		const auto jobs = _tabs->currentIndex() == 1;
		_hasNext = false;
		if (jobs) {
			auto rows = store->jobs(PageSize + 1, _page * PageSize);
			_hasNext = int(rows.size()) > PageSize;
			if (_hasNext) {
				rows.pop_back();
			}
			for (auto &j : rows) {
				const auto id = Number(j, "id");
				j[u"ready"_q] = _service.transferred(id, Number(j, "ready"));
				auto detail = SourceName(j) + u" · "_q + State(j) + u" · "_q
					+ Translate(Label::Progress)
						  .arg(Size(Number(j, "ready")), Size(Number(j, "size")));
				const auto state = Text(j, "state");
				if (state != u"done"_q && state != u"old"_q && state != u"skipped"_q) {
					const auto origin = Number(j, "manual") ? Label::Manual
						: Number(j, "live")					? Label::Live
															: Label::Batch;
					detail = Translate(origin) + u" · "_q + detail;
				}
				const auto err = Text(j, "error");
				if (!err.isEmpty()) {
					detail += u" · "_q + err;
				}
				append(j, u"job"_q, Text(j, "name"), detail);
			}
		} else {
			const auto counts = store->db().rows(
				"SELECT peer,topic,COUNT(*) AS n,SUM(state='active') AS active "
				"FROM jobs WHERE state IN ('queue','active','wait','publishing','failed') "
				"AND (manual OR live OR detached OR EXISTS("
				"SELECT 1 FROM members m JOIN batches b ON b.id=m.batch WHERE "
				"m.job=jobs.id AND b.started AND NOT b.stopped)) "
				"GROUP BY peer,topic");
			std::map<std::pair<qint64, qint64>, Row> counters;
			for (const auto &r : counts) {
				counters.emplace(std::make_pair(Number(r, "peer"), Number(r, "topic")), r);
			}
			for (const auto &s : store->sources()) {
				const auto &stats = counters[{Number(s, "peer"), Number(s, "topic")}];
				const auto active = Number(stats, "active");
				const auto issue = _service.scanIssue(Text(s, "generation"));
				append(s,
					u"source"_q,
					SourceName(s),
					(!issue.isEmpty()			  ? issue
							: Number(s, "paused") ? Translate(Label::Paused)
												  : Translate(Label::Listening))
						+ u" · "_q
						+ Translate(Label::Pending)
							.arg(Number(stats, "n") - active)
							.arg(active));
			}
			for (const auto &b : store->batches()) {
				auto detail = Translate(Label::Stats)
								  .arg(Number(b, "found"))
								  .arg(Number(b, "completed"))
								  .arg(Size(Number(b, "bytes")));
				if (!Text(b, "error").isEmpty()) {
					detail += u" · "_q + Text(b, "error");
				}
				append(b,
					u"batch"_q,
					Translate(Label::Batch) + u" · "_q + SourceName(b),
					detail + u" · "_q
						+ (Number(b, "scanned") ? Translate(Label::Scanned)
												: Translate(Label::Scanning)));
			}
		}
		while (_list->topLevelItemCount() > _rowIndex) {
			delete _list->takeTopLevelItem(_rowIndex);
		}
		for (auto i = 0; i < _list->topLevelItemCount(); ++i) {
			const auto item = _list->topLevelItem(i);
			const auto data = item->data(0, Qt::UserRole).toMap();
			const auto k = item->data(0, Qt::UserRole + 1).toString();
			if ((_focus.peer && k == u"source"_q && MatchesSource(_focus, ToSource(data)))
				|| (!before.isEmpty() && k == originalType
					&& Number(data, "id") == Number(before, "id")
					&& MatchesSource(ToSource(data), ToSource(before)))) {
				_list->setCurrentItem(item);
				break;
			}
		}
		_focus = {};
		_list->verticalScrollBar()->setValue(scrollTop);
		_prev->setVisible(jobs && _page);
		_next->setVisible(jobs && _hasNext);
		const auto status = !_service.error().isEmpty() ? _service.error()
			: !_list->topLevelItemCount()
			? Translate(jobs ? Label::EmptyJobs : Label::EmptySubs)
			: Summary(_service);
		const auto empty = !_list->topLevelItemCount();
		_list->setVisible(!empty);
		_empty->setVisible(empty);
		_emptyTitle->setText(Translate(jobs ? Label::EmptyJobs : Label::NoSubscriptions));
		_emptyHint->setVisible(!jobs);
		_emptyImport->setVisible(!jobs);
		_status->setVisible(!empty || !_service.error().isEmpty());
		_status->setText(status);
		actions();
	} catch (const std::exception &e) {
		_status->setText(QString::fromUtf8(e.what()));
	}
}

void Panel::actions() {
	const auto row = selected();
	const auto t = type();
	const auto state = Text(row, "state");
	_more->setVisible(!row.isEmpty());
	const auto can = t == u"source"_q || (t == u"batch"_q && !Number(row, "started"))
		|| (t == u"job"_q && state != u"done"_q && state != u"publishing"_q);
	_toggle->setVisible(can);
	if (!can) {
		return;
	}
	const auto paused =
		Number(row, "held") || (Number(row, "source_paused") && !Number(row, "forced"));
	_toggle->setText(t == u"source"_q
			? Translate(Number(row, "paused") ? Label::Start : Label::Pause)
			: t == u"batch"_q							 ? Translate(Label::StartBatch)
			: state == u"old"_q							 ? Translate(Label::LegacyStart)
			: paused || state == u"skipped"_q			 ? Translate(Label::Start)
			: state == u"wait"_q || state == u"failed"_q ? Translate(Label::Retry)
														 : Translate(Label::Pause));
}

void Panel::toggle() {
	const auto row = selected();
	const auto t = type();
	const auto id = Number(row, "id");
	_service.apply([&](Store &s) {
		if (t == u"source"_q) {
			s.setPaused(Number(row, "peer"), Number(row, "topic"), !Number(row, "paused"));
		} else if (t == u"batch"_q) {
			s.startBatch(id);
		} else if (t == u"job"_q) {
			const auto state = Text(row, "state");
			if ((state == u"queue"_q || state == u"active"_q) && !Number(row, "held")
				&& (!Number(row, "source_paused") || Number(row, "forced"))) {
				s.pauseJob(id);
			} else {
				s.startJob(id);
			}
		}
	});
	refresh();
}

void Panel::tools() {
	_popup = base::make_unique_q<Ui::PopupMenu>(this, st::popupMenuWithIcons);
	const auto menu = _popup.get();
	menu->addAction(Translate(Label::Root), [=] {
		PickDirectory(this, {}, crl::guard(this, [=](QString path) {
			_service.apply([&](Store &store) { store.setSetting(u"root"_q, path); });
		}));
	});
	menu->addAction(
		Translate(Label::DefaultScope),
		[=] { ShowRules(_window, {}, true); });
	menu->addAction(Translate(Label::Import), [=] {
		WithRoot(_window, crl::guard(this, [=] { ShowImport(_window); }));
	});
	if (_service.store() && !_service.store()->setting(u"legacy"_q).isEmpty()) {
		menu->addAction(Translate(Label::Refresh), [=] {
			const auto user = qint64(_window->session().userId().bare);
			_service.background(
				[=](Store &s) {
					ImportLegacy(s, s.setting(u"legacy"_q), user, {}, {}, true, LegacyPeer);
				},
				crl::guard(this, [=](QString error) {
					notice(error.isEmpty() ? Translate(Label::Saved) : error);
				}));
		});
	}
	menu->popup(_options->mapToGlobal(QPoint(0, _options->height())));
}

void Panel::unsubscribe(const Row &row) {
	auto &s = *_service.store();
	const auto source = ToSource(row);
	const auto n = Number(
		s.db().one("SELECT COUNT(*) AS n FROM jobs WHERE peer=? AND topic=? AND manual=0 "
				   "AND state IN ('queue','active','wait','failed')",
			{source.peer, source.topic}),
		"n");
	const auto window = _window;
	const auto generation = Text(row, "generation");
	window->show(Box([=](not_null<Ui::GenericBox *> box) {
		auto checkbox = object_ptr<Ui::Checkbox>(
			box,
			Translate(Label::Finish),
			false,
			st::defaultBoxCheckbox);
		const auto finish = checkbox.data();
		Ui::ConfirmBox(box, {
			.text = Translate(Label::UnsubscribeConfirm).arg(n),
			.confirmed = crl::guard(window, [=](Fn<void()> close) {
				const auto keep = finish->checked();
				auto &service = window->session().mediaArchive();
				if (service.apply([&](Store &store) {
						if (Text(store.source(source.peer, source.topic), "generation")
							!= generation) {
							throw std::runtime_error(
								Translate(Label::StaleSubscription).toStdString());
						}
						store.unsubscribe(source.peer, source.topic, keep);
				})) {
					service.retireDiscarded();
					close();
				} else {
					window->show(Ui::MakeInformBox(service.error()));
				}
			}),
			.confirmText = Translate(Label::UnsubscribeDo),
			.cancelText = Translate(Label::Cancel),
			.confirmStyle = &st::attentionBoxButton,
			.title = Translate(Label::UnsubscribeDo),
		});
		box->addRow(std::move(checkbox));
		Ui::AddSkip(box->verticalLayout());
	}));
}

void Panel::redirect(const Row &row) {
	const auto id = Number(row, "id");
	const auto picked = crl::guard(this, [=](QString dir) {
		_service.background([=](Store &s) { s.redirectJob(id, dir, false); },
			crl::guard(this, [=](QString error) {
				if (error.isEmpty()) {
					return;
				}
				if (!Number(row, "ready")) {
					notice(error);
					return;
				}
				_window->show(Ui::MakeConfirmBox({
					.text = error,
					.confirmed = crl::guard(this, [=](Fn<void()> close) {
						close();
						_service.background([=](Store &s) { s.redirectJob(id, dir, true); },
							crl::guard(this, [=](QString reason) {
								if (!reason.isEmpty()) {
									notice(reason);
								}
							}));
					}),
					.confirmText = Translate(Label::LegacyStart),
					.cancelText = Translate(Label::Cancel),
					.title = Translate(Label::ChangePath),
				}));
			}));
	});
	PickDirectory(this, QFileInfo(Text(row, "path")).absolutePath(), picked);
}

void Panel::sourceMenu(Ui::PopupMenu &menu, const Row &row) {
	const auto source = ToSource(row);
	const auto generation = Text(row, "generation");
	if (!_service.scanIssue(generation).isEmpty()) {
		menu.addAction(Translate(Label::Retry), [=] { _service.retrySource(generation); });
	}
	menu.addAction(
		Translate(Label::Rules),
		[=] { ShowRules(_window, source); });
	menu.addAction(
		Translate(Label::History),
		[=] { ShowHistory(_window, source); });
	menu.addAction(Translate(Label::Unsub), [=] { unsubscribe(row); });
}

void Panel::batchMenu(Ui::PopupMenu &menu, const Row &row) {
	const auto id = Number(row, "id");
	if (Number(row, "retry_at") == std::numeric_limits<qint64>::max()) {
		menu.addAction(Translate(Label::Retry), [=] {
			_service.apply([&](Store &s) {
				s.db().execute(
					"UPDATE batches SET retry_at=0,error='' WHERE id=? AND NOT stopped",
					{id});
			});
		});
	}
	menu.addAction(Translate(Label::StopBatch), [=] {
		if (_service.apply([&](Store &s) { s.stopBatch(id); })) {
			_service.retireDiscarded();
		}
	});
}

void Panel::jobMenu(Ui::PopupMenu &menu, const Row &row) {
	const auto id = Number(row, "id");
	const auto state = Text(row, "state");
	menu.addAction(Translate(Label::Original), [=] {
		const auto peer = PeerId(quint64(Number(row, "peer")));
		const auto message = MsgId(Number(row, "msg"));
		if (const auto topic = Number(row, "topic")) {
			_window->showRepliesForMessage(_window->session().data().history(peer),
				MsgId(topic),
				message,
				::Window::SectionShow::Way::Forward);
		} else {
			_window->showPeerHistory(peer, ::Window::SectionShow::Way::Forward, message);
		}
	});
	const auto path = Text(row, "path");
	if (!path.isEmpty()) {
		menu.addAction(Translate(Label::Folder), [=] {
			QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
		});
	}
	if (state == u"wait"_q || state == u"failed"_q) {
		menu.addAction(Translate(Label::ChangePath), [=] { redirect(row); });
	}
	if (state != u"done"_q && state != u"publishing"_q && state != u"skipped"_q) {
		menu.addAction(Translate(Label::Skip), [=] {
			if (_service.apply([&](Store &s) { s.skipJob(id); })) {
				_service.retireDiscarded();
			}
		});
	}
}

void Panel::menu() {
	const auto row = selected();
	if (row.isEmpty()) {
		return;
	}
	_popup = base::make_unique_q<Ui::PopupMenu>(this, st::popupMenuWithIcons);
	const auto menu = _popup.get();
	if (type() == u"source"_q) {
		sourceMenu(*menu, row);
	} else if (type() == u"batch"_q) {
		batchMenu(*menu, row);
	} else {
		jobMenu(*menu, row);
	}
	menu->popup(QCursor::pos());
}

} // namespace

void ShowPanel(not_null<Controller *> window, bool downloads, Source focus) {
	auto params = ::Window::SectionShow(::Window::SectionShow::Way::Forward);
	params.forbidLayer = true;
	if (window->activeChatCurrent() && window->canShowThirdSectionWithoutResize()) {
		Core::App().settings().setThirdSectionInfoEnabled(true);
		window->resizeForThirdSection();
		window->updateColumnLayout();
		params.thirdColumn = true;
	}
	window->showSection(
		std::make_shared<Info::Memento>(std::vector<std::shared_ptr<Info::ContentMemento>>{
			std::make_shared<Memento>(downloads, std::move(focus))}),
		params);
}

void SetupSummary(not_null<QAbstractButton *> button, not_null<Controller *> window) {
	auto &service = window->session().mediaArchive();
	button->setText(Summary(service));
	auto life = std::make_shared<rpl::lifetime>();
	service.changes()
		| rpl::on_next([=, &service] { button->setText(Summary(service)); }, *life);
	QObject::connect(button, &QObject::destroyed, [life] { life->destroy(); });
	QObject::connect(button, &QAbstractButton::clicked, button, crl::guard(window, [=] {
		ShowPanel(window, true);
	}));
}

void AddSourceAction(not_null<Controller *> window,
	Data::Thread *thread,
	const ::Window::PeerMenuCallback &menu) {
	if (!thread || thread->asSublist() || thread->peer()->isUser()
		|| (thread->peer()->isForum() && !thread->asTopic())) {
		return;
	}
	const auto scope = Describe(thread);
	const auto last = thread->asTopic() ? thread->asTopic()->lastServerMessage()
		: thread->asHistory()			? thread->asHistory()->lastServerMessage()
										: nullptr;
	const auto cursor = last && IsServerMsgId(last->id) ? qint64(last->id.bare) : qint64(0);
	auto &svc = window->session().mediaArchive();
	bool subscribed = false;
	try {
		subscribed = svc.store() && !svc.store()->source(scope.peer, scope.topic).isEmpty();
	} catch (const std::exception &e) {
		window->showToast(QString::fromUtf8(e.what()));
		return;
	}
	if (subscribed) {
		menu(Translate(Label::Rules),
			crl::guard(window,
				[=] { ShowRules(window, scope); }),
			&st::menuIconSettings);
		return;
	}
	menu(Translate(scope.topic ? Label::SubscribeTopic : Label::SubscribeChat),
		crl::guard(window,
			[=] {
				WithRoot(window, crl::guard(window, [=] {
					auto &service = window->session().mediaArchive();
					auto generation = QString();
					const auto ok = service.apply([&](Store &store) {
						store.db().transaction([&] {
							if (!store.source(scope.peer, scope.topic).isEmpty()) {
								return;
							}
							store.subscribe(scope, base::unixtime::now(), cursor);
							const auto mask = store.setting(u"default_mask"_q);
							auto rule = Rule();
							if (!mask.isEmpty()) {
								rule.mask = mask.toInt();
							}
							rule.extensions = store.setting(u"default_extensions"_q);
							rule.excluded = store.setting(u"default_excluded"_q);
							rule.minSize = store.setting(u"default_min"_q).toLongLong();
							rule.maxSize = store.setting(u"default_max"_q).toLongLong();
							store.changeRule(scope.peer, scope.topic, rule);
							generation =
								Text(store.source(scope.peer, scope.topic), "generation");
						});
					});
					if (!ok) {
						window->showToast(service.error());
						return;
					}
					if (generation.isEmpty()) {
						return;
					}
					service.reconcile();
					auto text = TextWithEntities{Translate(Label::Added) + u"  "_q};
					text.append(Ui::Text::Link(Translate(Label::Undo)));
					window->showToast(Ui::Toast::Config{
						.text = text,
						.filter = crl::guard(window,
							[=](const auto &...) {
								auto &archive = window->session().mediaArchive();
								if (archive.apply([&](Store &s) {
										if (generation
											== Text(s.source(scope.peer, scope.topic),
												"generation")) {
											s.unsubscribe(scope.peer, scope.topic, false);
										}
									})) {
									archive.retireDiscarded();
								}
								return false;
							}),
						.duration = 5000,
					});
				}));
			}),
		&st::menuIconDownload);
}

void PaintBadge(Painter &p, not_null<HistoryItem *> item) {
	const auto archive = item->history()->session().mediaArchiveIfReady();
	if (!archive) {
		return;
	}
	const auto badge = archive->badge(item);
	if (badge.isEmpty()) {
		return;
	}
	const auto size = st::ayuArchiveBadgeSize;
	const auto rect = QRect(st::ayuArchiveBadgeSkip, st::ayuArchiveBadgeSkip, size, size);
	p.save();
	p.setRenderHint(QPainter::Antialiasing);
	p.setPen(Qt::NoPen);
	p.setBrush(st::activeButtonBg);
	p.drawEllipse(rect);
	p.setPen(st::activeButtonFg);
	p.setFont(st::semiboldFont->f);
	p.drawText(rect, Qt::AlignCenter, badge);
	p.restore();
}

} // namespace Ayu::Archive
