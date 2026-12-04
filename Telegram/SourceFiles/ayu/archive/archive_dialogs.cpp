#include "ayu/archive/archive_panel.h"

#include "ayu/archive/archive_service.h"
#include "ayu/archive/archive_text.h"
#include "base/unixtime.h"
#include "core/file_utilities.h"
#include "main/main_session.h"
#include "mainwindow.h"
#include "ui/boxes/calendar_box.h"
#include "ui/boxes/confirm_box.h"
#include "ui/text/format_values.h"
#include "ui/text/text_utilities.h"
#include "ui/toast/toast.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/checkbox.h"
#include "ui/widgets/discrete_sliders.h"
#include "ui/widgets/fields/input_field.h"
#include "ui/widgets/labels.h"
#include "ui/wrap/slide_wrap.h"
#include "ui/vertical_list.h"
#include "window/window_session_controller.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>
#include <QtCore/QLocale>

#include <cmath>
#include <tuple>

#include "styles/style_layers.h"
#include "styles/style_settings.h"
#include "styles/style_widgets.h"

namespace Ayu::Archive {
namespace {

using Window = ::Window::SessionController;
constexpr auto kMiB = qint64(1024) * 1024;

rpl::producer<QString> TextFor(Label label) {
	return rpl::single(Translate(label));
}

[[nodiscard]] style::margins ChoiceRowPadding() {
	return {
		st::boxRowPadding.left(),
		st::settingsSendTypePadding.top(),
		st::boxRowPadding.right(),
		st::settingsSendTypePadding.bottom(),
	};
}

void SetupBox(not_null<Ui::GenericBox *> box, Label title) {
	box->setWidth(st::boxWideWidth);
	box->setTitle(TextFor(title));
	box->setCloseByOutsideClick(false);
	box->addTopButton(st::boxTitleClose, [=] { box->closeBox(); });
}

void AddCancel(not_null<Ui::GenericBox *> box) {
	box->addButton(TextFor(Label::Cancel), [=] { box->closeBox(); });
}

void ShowError(not_null<Window *> window, const QString &message) {
	window->show(Ui::MakeInformBox(Ui::ConfirmBoxArgs{
		.text = message,
		.title = Translate(Label::Title),
	}));
}

QLocale SizeLocale() {
	auto result = QLocale();
	result.setNumberOptions(QLocale::OmitGroupSeparator | QLocale::RejectGroupSeparator);
	return result;
}

QString FormatMiB(qint64 bytes) {
	return SizeLocale().toString(
		double(bytes) / kMiB,
		'f',
		bytes % kMiB ? 7 : 0);
}

std::optional<qint64> ParseMiB(const QString &input) {
	const auto text = input.trimmed();
	if (text.isEmpty()) {
		return 0;
	}
	auto ok = false;
	auto value = SizeLocale().toDouble(text, &ok);
	if (!ok) {
		value = text.toDouble(&ok);
	}
	if (!ok || !std::isfinite(value) || value < 0 || value > 1024. * 1024. * 1024.) {
		return std::nullopt;
	}
	return qRound64(value * kMiB);
}

QString ProgressMiB(qint64 bytes) {
	return QString::number(double(bytes) / kMiB, 'f', 1) + u" MiB"_q;
}

void SaveRule(
		Store &store,
		const Source &scope,
		const QString &generation,
		bool defaults,
		const Rule &rule) {
	if (defaults) {
		store.db().transaction([&] {
			if (!rule.directory.isEmpty()) {
				store.setSetting(u"root"_q, QDir::cleanPath(rule.directory));
			}
			store.setSetting(u"default_mask"_q, QString::number(rule.mask));
			store.setSetting(u"default_extensions"_q, rule.extensions);
			store.setSetting(u"default_excluded"_q, rule.excluded);
			store.setSetting(u"default_min"_q, QString::number(rule.minSize));
			store.setSetting(u"default_max"_q, QString::number(rule.maxSize));
		});
		return;
	}
	if (Text(store.source(scope.peer, scope.topic), "generation") != generation) {
		throw std::runtime_error(Translate(Label::StaleSubscription).toStdString());
	}
	store.changeRule(scope.peer, scope.topic, rule);
}

using HistoryInterval = std::pair<qint64, qint64>;

[[nodiscard]] QString DefaultSubscriptionDirectory(Store &store, const Source &scope) {
	const auto root = QDir(store.setting(u"root"_q));
	const auto title = scope.topic ? scope.topicName : scope.peerName;
	const auto name = SafeName(title.isEmpty()
		? QString::number(scope.topic ? scope.topic : scope.peer)
		: title);
	const auto normalized = [](const QString &path) {
		return QDir::cleanPath(QDir::fromNativeSeparators(path))
			.normalized(QString::NormalizationForm_C).toCaseFolded();
	};
	auto occupied = QSet<QString>();
	for (const auto &source : store.sources()) {
		occupied.insert(normalized(QFileInfo(store.destination(source)).absolutePath()));
	}
	auto path = root.filePath(name);
	for (auto number = 2; occupied.contains(normalized(path)); ++number) {
		path = root.filePath(name + u" (%1)"_q.arg(number));
	}
	return path;
}

void ShowSubscriptionToast(
		not_null<Window *> window,
		const Source &scope,
		const QString &generation) {
	auto text = TextWithEntities{ Translate(Label::Added) + u"  "_q };
	text.append(Ui::Text::Link(Translate(Label::Undo)));
	window->showToast(Ui::Toast::Config{
		.text = text,
		.filter = crl::guard(window, [=](const auto &...) {
			auto &service = window->session().mediaArchive();
			if (service.apply([&](Store &store) {
				if (generation == Text(store.source(scope.peer, scope.topic), "generation")) {
					store.unsubscribe(scope.peer, scope.topic, false);
				}
			})) {
				service.retireDiscarded();
			}
			return false;
		}),
		.duration = 5000,
	});
}

Fn<HistoryInterval()> AddHistoryDates(
		not_null<Ui::GenericBox *> box,
		not_null<Window *> window,
		not_null<Ui::VerticalLayout *> layout) {
	const auto all = layout->add(
		object_ptr<Ui::Checkbox>(
			layout,
			Translate(Label::AllDates),
			true,
			st::defaultBoxCheckbox),
		ChoiceRowPadding());
	const auto wrap = layout->add(object_ptr<Ui::SlideWrap<Ui::VerticalLayout>>(
		layout,
		object_ptr<Ui::VerticalLayout>(layout)), style::margins());
	const auto dates = wrap->entity();
	const auto dateRow = [=](Label label, QDate initial) {
		const auto date = box->lifetime().make_state<rpl::variable<QDate>>(initial);
		const auto button = dates->add(object_ptr<Ui::SettingsButton>(
			dates,
			date->value() | rpl::map([=](QDate value) {
				return Translate(label)
					+ u" · "_q
					+ QLocale().toString(value, QLocale::ShortFormat);
			}),
			st::settingsButtonNoIcon));
		button->setClickedCallback(crl::guard(window, [=] {
			const auto day = date->current();
			window->show(Box<Ui::CalendarBox>(Ui::CalendarBoxArgs{
				.month = day,
				.highlighted = day,
				.callback = crl::guard(box, [=](QDate selected, Fn<void()> close) {
					*date = selected;
					close();
				}),
			}));
		}));
		return date;
	};
	const auto from = dateRow(Label::From, QDate::currentDate().addDays(-7));
	const auto to = dateRow(Label::To, QDate::currentDate());
	all->checkedValue() | rpl::on_next([=](bool wholeHistory) {
		wrap->toggle(!wholeHistory, anim::type::instant);
	}, box->lifetime());

	return [=] {
		return HistoryInterval{
			all->checked() ? 0 : from->current().startOfDay().toSecsSinceEpoch(),
			all->checked() ? 0 : to->current().addDays(1).startOfDay().toSecsSinceEpoch(),
		};
	};
}

void AddHistoryBatches(
		not_null<Ui::GenericBox *> box,
		not_null<Window *> window,
		const Source &scope) {
	const auto layout = box->addRow(
		object_ptr<Ui::VerticalLayout>(box),
		style::margins());
	struct BatchRows {
		std::vector<std::tuple<qint64, bool, bool, bool>> actions;
		std::vector<Ui::FlatLabel *> summaries;
	};
	const auto previous = box->lifetime().make_state<BatchRows>();
	const auto refresh = [=] {
		auto &service = window->session().mediaArchive();
		try {
			auto batches = service.store()->batches();
			std::erase_if(batches, [&](const Row &row) {
				return Number(row, "peer") != scope.peer || Number(row, "topic") != scope.topic;
			});
			auto actions = std::vector<std::tuple<qint64, bool, bool, bool>>();
			for (const auto &row : batches) {
				const auto pending = !Number(row, "scanned") || Number(row, "pending");
				actions.emplace_back(
					Number(row, "id"),
					pending && !Number(row, "started"),
					Number(row, "retry_at") == std::numeric_limits<qint64>::max(),
					pending);
			}
			const auto rebuild = previous->actions != actions;
			if (rebuild) {
				previous->actions = std::move(actions);
				previous->summaries.clear();
				layout->clear();
			}
			const auto addAction = [&](Label label, Fn<void()> action) {
				const auto button = layout->add(
					object_ptr<Ui::RoundButton>(
						layout,
						TextFor(label),
						(label == Label::StartBatch) ? st::defaultActiveButton : st::defaultLightButton),
					ChoiceRowPadding());
				button->setClickedCallback(crl::guard(window, std::move(action)));
			};
			for (auto i = size_t(0); i != batches.size(); ++i) {
				const auto &row = batches[i];
				const auto [id, canStart, canRetry, canStop] = previous->actions[i];
				const auto from = Number(row, "date_from");
				const auto until = Number(row, "date_until");
				const auto date = [](qint64 time) {
					return QLocale().toString(
						QDateTime::fromSecsSinceEpoch(time).date(), QLocale::ShortFormat);
				};
				const auto range = (from && until)
					? date(from) + u" – "_q + date(until - 1)
					: Translate(Label::AllDates);
				const auto state = Translate(!Number(row, "scanned")
					? Label::Scanning
					: (!canStop && Number(row, "found") == Number(row, "completed")
						&& Number(row, "found"))
					? Label::Done
					: Label::Scanned);
				const auto stats = Translate(Label::Stats)
					.arg(Number(row, "found"))
					.arg(Number(row, "completed"))
					.arg(Ui::FormatSizeText(Number(row, "bytes")));
				const auto error = Text(row, "error");
				const auto summary = range + u" · "_q + state + u"\n"_q + stats
					+ (error.isEmpty() ? QString() : u"\n"_q + error);
				if (!rebuild) {
					previous->summaries[i]->setText(summary);
					continue;
				}
				Ui::AddSkip(layout);
				Ui::AddDivider(layout);
				Ui::AddSkip(layout);
				previous->summaries.push_back(layout->add(
					object_ptr<Ui::FlatLabel>(layout, summary, st::boxLabel),
					st::boxRowPadding));
				if (canStart) {
					addAction(Label::StartBatch, [=] {
						window->session().mediaArchive().apply(
							[&](Store &store) { store.startBatch(id); });
					});
				}
				if (canRetry) {
					addAction(Label::Retry, [=] {
						window->session().mediaArchive().apply([&](Store &store) {
							store.db().execute(
								"UPDATE batches SET retry_at=0,error='' WHERE id=? AND NOT stopped",
								{ id });
						});
					});
				}
				if (canStop) {
					addAction(Label::StopBatch, [=] {
						auto &archive = window->session().mediaArchive();
						if (archive.apply([&](Store &store) { store.stopBatch(id); })) {
							archive.retireDiscarded();
						}
					});
				}
			}
		} catch (const std::exception &e) {
			window->showToast(QString::fromUtf8(e.what()));
		}
	};
	refresh();
	window->session().mediaArchive().changes() | rpl::on_next(refresh, box->lifetime());
}

void AddLegacySettings(not_null<Ui::GenericBox *> box, not_null<Window *> window) {
	const auto layout = box->verticalLayout();
	Ui::AddSkip(layout);
	Ui::AddDivider(layout);
	Ui::AddSkip(layout);
	const auto import = box->addRow(
		object_ptr<Ui::RoundButton>(box, TextFor(Label::Import), st::defaultLightButton),
		ChoiceRowPadding());
	import->setClickedCallback(crl::guard(window, [=] {
		WithRoot(window, crl::guard(box, [=] { ShowImport(window); }));
	}));
	const auto refresh = box->addRow(
		object_ptr<Ui::RoundButton>(box, TextFor(Label::Refresh), st::defaultLightButton),
		ChoiceRowPadding());
	const auto linked = box->addRow(
		object_ptr<Ui::SlideWrap<Ui::FlatLabel>>(
			box, object_ptr<Ui::FlatLabel>(box, QString(), st::boxDividerLabel)));
	const auto session = &window->session();
	const auto refreshing = box->lifetime().make_state<bool>(false);
	const auto update = [=] {
		try {
			const auto path = session->mediaArchive().store()->setting(u"legacy"_q);
			refresh->setDisabled(*refreshing || path.isEmpty());
			linked->entity()->setText(path);
			linked->toggle(!path.isEmpty(), anim::type::instant);
		} catch (const std::exception &e) {
			refresh->setDisabled(true);
			window->showToast(QString::fromUtf8(e.what()));
		}
	};
	update();
	session->mediaArchive().changes() | rpl::on_next(update, box->lifetime());
	refresh->setClickedCallback(crl::guard(window, [=] {
		if (refresh->isDisabled()) {
			return;
		}
		const auto user = qint64(session->userId().bare);
		auto &service = session->mediaArchive();
		*refreshing = true;
		refresh->setDisabled(true);
		service.background(
			[=](Store &store) {
				ImportLegacy(store, store.setting(u"legacy"_q), user, {}, {}, true, LegacyPeer);
			},
			crl::guard(box, crl::guard(window, [=](QString error) {
				*refreshing = false;
				update();
				if (error.isEmpty()) {
					window->showToast(Translate(Label::Saved));
				} else {
					ShowError(window, error);
				}
			})));
	}));
}

void RulesBox(
		not_null<Ui::GenericBox *> box,
		not_null<Window *> window,
		Source scope,
		bool defaults,
		Rule initial,
		QString generation,
		std::optional<qint64> cursor) {
	SetupBox(box, cursor
		? (scope.topic ? Label::SubscribeTopic : Label::SubscribeChat)
		: (defaults ? Label::DefaultScope : Label::Rules));
	const auto layout = box->verticalLayout();
	if (!defaults) {
		box->addRow(object_ptr<Ui::FlatLabel>(
			box,
			scope.peerName + (scope.topic ? u" · #"_q + scope.topicName : QString()),
			st::boxLabel));
		Ui::AddSkip(layout);
	}
	if (!defaults && !cursor) {
		const auto history = box->addRow(
			object_ptr<Ui::RoundButton>(box, TextFor(Label::History), st::defaultActiveButton),
			ChoiceRowPadding());
		history->setClickedCallback(crl::guard(window, [=] { ShowHistory(window, scope); }));
		Ui::AddSkip(layout);
	}
	Ui::Checkbox *backfill = nullptr;
	Fn<HistoryInterval()> historyDates;
	if (cursor) {
		backfill = box->addRow(
			object_ptr<Ui::Checkbox>(
				box, Translate(Label::Batch), false, st::defaultBoxCheckbox),
			ChoiceRowPadding());
		const auto wrap = box->addRow(
			object_ptr<Ui::SlideWrap<Ui::VerticalLayout>>(
				box, object_ptr<Ui::VerticalLayout>(box)),
			style::margins());
		historyDates = AddHistoryDates(box, window, wrap->entity());
		wrap->toggleOn(backfill->checkedValue(), anim::type::instant);
	}
	Ui::AddSkip(layout);
	const auto field = [&](Label label, const QString &value) {
		return box->addRow(object_ptr<Ui::InputField>(
			box,
			st::defaultInputField,
			Ui::InputField::Mode::SingleLine,
			TextFor(label),
			value));
	};

	const auto directory = field(defaults ? Label::Root : Label::Destination, initial.directory);
	if (directory) {
		Ui::AddSkip(layout);
		const auto choose = box->addRow(object_ptr<Ui::LinkButton>(
			box,
			Translate(Label::Choose),
			st::boxLinkButton));
		choose->setClickedCallback([=] {
			PickDirectory(
				box,
				directory->getLastText(),
				crl::guard(box, [=](QString path) {
					directory->setTextWithTags({ path });
				}));
		});
		if (!cursor && !defaults) {
			const auto hint = box->addRow(object_ptr<Ui::SlideWrap<Ui::FlatLabel>>(
				box,
				object_ptr<Ui::FlatLabel>(
					box,
					Translate(Label::Inherit),
					st::boxDividerLabel)));
			const auto updateHint = [=] {
				hint->toggle(directory->getLastText().trimmed().isEmpty(), anim::type::instant);
			};
			updateHint();
			directory->changes() | rpl::on_next(updateHint, box->lifetime());
		}
	}
	constexpr auto categories = std::array{
		std::pair{ Photo, Label::Photos },
		std::pair{ Video, Label::Videos },
		std::pair{ File, Label::Files },
		std::pair{ Animation, Label::GIFs },
		std::pair{ Sticker, Label::Stickers },
		std::pair{ Voice, Label::Voices },
		std::pair{ RoundVideo, Label::Rounds },
		std::pair{ Music, Label::Music },
	};
	auto checks = std::array<Ui::Checkbox *, categories.size()>();
	for (auto i = size_t(0); i != categories.size(); ++i) {
		const auto [kind, label] = categories[i];
		checks[i] = box->addRow(
			object_ptr<Ui::Checkbox>(
				box,
				Translate(label),
				(initial.mask & kind) != 0,
				st::defaultBoxCheckbox),
			ChoiceRowPadding());
	}
	const auto allow = field(Label::Extensions, initial.extensions);
	const auto deny = field(Label::Exclude, initial.excluded);
	const auto min = field(Label::Min, FormatMiB(initial.minSize));
	const auto max = field(Label::Max, FormatMiB(initial.maxSize));
	min->setInputMethodHints(Qt::ImhFormattedNumbersOnly);
	max->setInputMethodHints(Qt::ImhFormattedNumbersOnly);
	if (defaults) {
		AddLegacySettings(box, window);
	}

	Ui::AddSkip(layout);

	const auto submit = box->addButton(TextFor(Label::Apply), crl::guard(window, [=] {
		auto rule = initial;
		rule.mask = 0;
		for (auto i = size_t(0); i != categories.size(); ++i) {
			if (checks[i]->checked()) {
				rule.mask |= categories[i].first;
			}
		}
		const auto minimum = ParseMiB(min->getLastText());
		if (!minimum) {
			min->showError();
			box->scrollToWidget(min);
			return;
		}
		const auto maximum = ParseMiB(max->getLastText());
		if (!maximum || (*maximum && *minimum > *maximum)) {
			max->showError();
			box->scrollToWidget(max);
			return;
		}
		rule.minSize = *minimum;
		rule.maxSize = *maximum;
		rule.extensions = allow->getLastText().trimmed();
		rule.excluded = deny->getLastText().trimmed();
		rule.directory = directory->getLastText().trimmed();
		if (cursor && rule.directory.isEmpty()) {
			rule.directory = initial.directory;
		}
		if ((defaults && !initial.directory.isEmpty() && rule.directory.isEmpty())
			|| (!rule.directory.isEmpty() && !QDir::isAbsolutePath(rule.directory))) {
			directory->showError();
			ShowError(window, Translate(Label::PathError));
			return;
		}

		const auto interval = (backfill && backfill->checked())
			? std::make_optional(historyDates())
			: std::nullopt;
		auto &service = window->session().mediaArchive();
		const auto save = crl::guard(box, crl::guard(window, [=] {
			auto &current = window->session().mediaArchive();
			auto added = QString();
			if (!current.apply([&](Store &store) {
				if (!cursor) {
					SaveRule(store, scope, generation, defaults, rule);
					return;
				}
				store.db().transaction([&] {
					if (!store.source(scope.peer, scope.topic).isEmpty()) {
						throw std::runtime_error(Translate(Label::StaleSubscription).toStdString());
					}
					auto created = rule;
					if (created.directory == initial.directory) {
						created.directory = DefaultSubscriptionDirectory(store, scope);
					}
					store.subscribe(scope, base::unixtime::now(), *cursor);
					store.changeRule(scope.peer, scope.topic, created);
					if (interval) {
						store.newBatch(scope, interval->first, interval->second);
					}
					added = Text(store.source(scope.peer, scope.topic), "generation");
				});
			})) {
				ShowError(window, current.error());
				return;
			}
			if (!defaults) {
				current.retireDiscarded();
			}
			box->closeBox();
			if (cursor) {
				current.reconcile();
				ShowSubscriptionToast(window, scope, added);
				if (interval) {
					ShowHistory(window, scope);
				}
			}
		}));
		try {
			const auto affected = (defaults || cursor)
				? 0
				: service.store()->affectedByRule(scope.peer, scope.topic, rule);
			if (affected) {
				window->show(Ui::MakeConfirmBox({
					.text = Translate(Label::ConfirmRule).arg(affected),
					.confirmed = [=](Fn<void()> close) {
						close();
						save();
					},
					.confirmText = Translate(Label::Apply),
					.cancelText = Translate(Label::Cancel),
					.title = Translate(Label::Rules),
				}));
			} else {
				save();
			}
		} catch (const std::exception &e) {
			ShowError(window, QString::fromUtf8(e.what()));
		}
	}));
	for (const auto input : { allow, deny, min, max, directory }) {
		if (input) {
			input->submits() | rpl::on_next([=](Qt::KeyboardModifiers modifiers) {
				if (submit) {
					submit->clicked(modifiers, Qt::LeftButton);
				}
			}, box->lifetime());
		}
	}
	AddCancel(box);
}

void HistoryBox(
		not_null<Ui::GenericBox *> box,
		not_null<Window *> window,
		Source scope,
		QString generation) {
	SetupBox(box, Label::Batch);
	const auto layout = box->verticalLayout();
	const auto title = scope.peerName + (scope.topic ? u" · #"_q + scope.topicName : QString());
	box->addRow(object_ptr<Ui::FlatLabel>(box, title, st::boxLabel));
	Ui::AddSkip(layout);
	const auto dates = AddHistoryDates(box, window, layout);
	AddHistoryBatches(box, window, scope);

	box->addButton(TextFor(Label::Scan), crl::guard(window, [=] {
		auto &service = window->session().mediaArchive();
		if (!service.apply([&](Store &store) {
				if (Text(store.source(scope.peer, scope.topic), "generation")
					!= generation) {
					throw std::runtime_error(Translate(Label::StaleSubscription).toStdString());
				}
				const auto [from, until] = dates();
				const auto existing = store.db().one(
					"SELECT id FROM batches WHERE peer=? AND topic=? AND date_from=? "
					"AND date_until=? AND NOT stopped AND (NOT scanned OR NOT started)",
					{ scope.peer, scope.topic, from, until });
				if (existing.isEmpty()) {
					store.newBatch(scope, from, until);
				}
		})) {
			ShowError(window, service.error());
		}
	}), st::defaultActiveButton);
	AddCancel(box);
}

struct LegacyChoice {
	qint64 id = 0;
	not_null<Ui::Checkbox *> checkbox;
};

QSet<qint64> Checked(const std::vector<LegacyChoice> &choices) {
	auto result = QSet<qint64>();
	for (const auto &choice : choices) {
		if (!choice.checkbox->isDisabled() && choice.checkbox->checked()) {
			result.insert(choice.id);
		}
	}
	return result;
}

void ImportBox(
		not_null<Ui::GenericBox *> box,
		not_null<Window *> window,
		QString path,
		std::shared_ptr<LegacyPreview> preview) {
	SetupBox(box, Label::Import);
	const auto addNote = [](
			not_null<Ui::VerticalLayout *> layout,
			const QString &message) {
		layout->add(
			object_ptr<Ui::FlatLabel>(layout, message, st::boxLabel),
			st::boxRowPadding);
	};
	const auto layout = box->verticalLayout();
	addNote(layout, Translate(Label::LegacyCount).arg(preview->completed));
	if (preview->unresolved) {
		addNote(layout, Translate(Label::Unresolved).arg(preview->unresolved));
	}
	Ui::AddSkip(layout);
	const auto tabs = box->addRow(object_ptr<Ui::SettingsSlider>(box, st::settingsSlider));
	tabs->setSections(std::vector<QString>{
		Translate(Label::Subs),
		Translate(Label::Jobs),
	});
	Ui::AddSkip(layout);
	const auto addTab = [&] {
		return box->addRow(object_ptr<Ui::SlideWrap<Ui::VerticalLayout>>(
			box,
			object_ptr<Ui::VerticalLayout>(box)), style::margins());
	};
	const auto sources = addTab();
	const auto jobs = addTab();
	jobs->hide(anim::type::instant);
	tabs->sectionActivated() | rpl::on_next([=](int index) {
		sources->toggle(index == 0, anim::type::instant);
		jobs->toggle(index == 1, anim::type::instant);
	}, box->lifetime());

	const auto addChoice = [](
			not_null<Ui::VerticalLayout *> layout,
			const QString &text,
			const QString &details,
			bool enabled = true) {
		const auto check = layout->add(
			object_ptr<Ui::Checkbox>(
				layout,
				text + u"\n"_q + details,
				false,
				st::defaultBoxCheckbox),
			ChoiceRowPadding());
		check->setAllowTextLines(3);
		check->setDisabled(!enabled);
		return check;
	};
	auto subscriptions = std::vector<LegacyChoice>();
	for (const auto &source : preview->sources) {
		const auto unsupported = Number(source, "is_forum") && !Number(source, "topic_id");
		const auto cursor = Number(source, "cursor");
		const auto details = unsupported
			? Translate(Label::LegacyForum)
			: cursor
			? Translate(Label::LegacyCursor).arg(cursor)
			: Translate(Label::LegacyNow);
		subscriptions.push_back({
			Number(source, "id"),
			addChoice(sources->entity(), SourceName(source), details, !unsupported),
		});
	}
	addNote(jobs->entity(), Translate(Label::LegacyJobs));
	auto pending = std::vector<LegacyChoice>();
	for (const auto &job : preview->pending) {
		pending.push_back({
			Number(job, "id"),
			addChoice(
				jobs->entity(),
				Text(job, "name") + u" · "_q + SourceName(job),
				Translate(Label::Progress).arg(
					ProgressMiB(Number(job, "downloaded_bytes")),
					ProgressMiB(Number(job, "total_bytes")))),
		});
	}
	Ui::AddSkip(layout);

	const auto session = &window->session();
	const auto account = qint64(session->userId().bare);
	const auto confirm = box->addButton(TextFor(Label::ImportDo));
	confirm->setClickedCallback(crl::guard(window, [=,
			subscriptions = std::move(subscriptions),
			pending = std::move(pending)] {
		const auto selected = Checked(subscriptions);
		const auto restart = Checked(pending);
		const auto weak = base::make_weak(box);
		const auto weakWindow = base::make_weak(window);
		confirm->setDisabled(true);
		box->showLoading(true);
		session->mediaArchive().background(
			[=](Store &store) {
				ImportLegacy(store, path, account, selected, restart, false, LegacyPeer);
			},
			crl::guard(session, [=](QString error) {
				if (error.isEmpty()) {
					session->mediaArchive().reconcile();
					if (weak) {
						weak->closeBox();
					}
				} else if (weak && weakWindow) {
					confirm->setDisabled(false);
					weak->showLoading(false);
					ShowError(weakWindow.get(), error);
				}
			}));
	}));
	AddCancel(box);
}

} // namespace

void PickDirectory(QWidget *parent, const QString &initial, Fn<void(QString)> callback) {
	FileDialog::GetFolder(
		parent,
		Translate(Label::PickRoot),
		initial,
		[callback = std::move(callback)](QString path) {
			callback(QDir::cleanPath(path));
		});
}

void WithRoot(not_null<Window *> window, Fn<void()> ready) {
	auto &service = window->session().mediaArchive();
	if (!service.open()) {
		window->showToast(service.error());
		return;
	}
	try {
		if (!service.store()->setting(u"root"_q).isEmpty()) {
			ready();
			return;
		}
	} catch (const std::exception &e) {
		window->showToast(QString::fromUtf8(e.what()));
		return;
	}
	PickDirectory(
		window->widget(),
		{},
		crl::guard(window, [=, ready = std::move(ready)](QString path) {
			if (window->session().mediaArchive().apply([&](Store &store) {
					store.setSetting(u"root"_q, path);
			})) {
				ready();
			}
		}));
}

namespace {

void OpenRules(
		not_null<Window *> window,
		Source scope,
		bool defaults,
		std::optional<qint64> cursor) {
	auto &service = window->session().mediaArchive();
	if (!service.open()) {
		ShowError(window, service.error());
		return;
	}
	auto initial = Rule();
	auto generation = QString();
	try {
		const auto store = service.store();
		if (defaults || cursor) {
			const auto raw = store->setting(u"default_mask"_q);
			if (!raw.isEmpty()) {
				initial.mask = raw.toInt();
			}
			initial.extensions = store->setting(u"default_extensions"_q);
			initial.excluded = store->setting(u"default_excluded"_q);
			initial.minSize = store->setting(u"default_min"_q).toLongLong();
			initial.maxSize = store->setting(u"default_max"_q).toLongLong();
			if (defaults) {
				initial.directory = store->setting(u"root"_q);
			}
			if (cursor) {
				if (!store->source(scope.peer, scope.topic).isEmpty()) {
					OpenRules(window, std::move(scope), false, std::nullopt);
					return;
				}
				initial.directory = DefaultSubscriptionDirectory(*store, scope);
			}
		} else {
			const auto source = store->source(scope.peer, scope.topic);
			if (source.isEmpty()) {
				return;
			}
			initial = ReadRule(source);
			generation = Text(source, "generation");
		}
	} catch (const std::exception &e) {
		ShowError(window, QString::fromUtf8(e.what()));
		return;
	}
	window->show(Box(
		RulesBox,
		window,
		std::move(scope),
		defaults,
		std::move(initial),
		std::move(generation),
		cursor));
}

} // namespace

void ShowRules(not_null<Window *> window, Source scope, bool defaults) {
	OpenRules(window, std::move(scope), defaults, std::nullopt);
}

void ShowSubscribe(not_null<Window *> window, Source scope, qint64 cursor) {
	WithRoot(window, crl::guard(window, [=] {
		OpenRules(window, scope, false, cursor);
	}));
}

void ShowHistory(not_null<Window *> window, Source scope) {
	auto &service = window->session().mediaArchive();
	if (!service.open()) {
		ShowError(window, service.error());
		return;
	}
	auto generation = QString();
	try {
		generation = Text(service.store()->source(scope.peer, scope.topic), "generation");
	} catch (const std::exception &e) {
		ShowError(window, QString::fromUtf8(e.what()));
		return;
	}
	if (generation.isEmpty()) {
		ShowError(window, Translate(Label::StaleSubscription));
		return;
	}
	window->show(Box(HistoryBox, window, std::move(scope), std::move(generation)));
}

void ShowImport(not_null<Window *> window, const QString &path) {
	if (path.isEmpty()) {
		FileDialog::GetOpenPath(
			window->widget().get(),
			Translate(Label::Import),
			u"SQLite (*.db *.sqlite *.sqlite3);;"_q + FileDialog::AllFilesFilter(),
			crl::guard(window, [=](FileDialog::OpenResult &&result) {
				if (!result.paths.isEmpty()) {
					ShowImport(window, result.paths.front());
				}
			}));
		return;
	}
	const auto preview = std::make_shared<LegacyPreview>();
	const auto account = qint64(window->session().userId().bare);
	window->session().mediaArchive().background(
		[=](Store &) { *preview = InspectLegacy(path, account); },
		crl::guard(window, [=](QString error) {
			if (error.isEmpty()) {
				window->show(Box(ImportBox, window, path, preview));
			} else {
				ShowError(window, error);
			}
		}));
}

} // namespace Ayu::Archive
