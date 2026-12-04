#include "ayu/archive/archive_panel.h"

#include "ayu/archive/archive_service.h"
#include "ayu/archive/archive_text.h"
#include "main/main_session.h"
#include "mainwindow.h"
#include "window/window_session_controller.h"

#include <QtWidgets/QCheckBox>
#include <QtWidgets/QDateEdit>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QDoubleSpinBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QTabWidget>

namespace Ayu::Archive {
namespace {

using Window = ::Window::SessionController;

QDialog *Dialog(QWidget *parent, const QString &title) {
	const auto box = new QDialog(parent);
	box->setAttribute(Qt::WA_DeleteOnClose);
	box->setWindowModality(Qt::WindowModal);
	box->setWindowTitle(title);
	return box;
}

QDialogButtonBox *Buttons(QDialog *box, QVBoxLayout *layout, const QString &accept) {
	const auto buttons =
		new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, box);
	buttons->button(QDialogButtonBox::Ok)->setText(accept);
	buttons->button(QDialogButtonBox::Cancel)->setText(Translate(Label::Cancel));
	layout->addWidget(buttons);
	QObject::connect(buttons, &QDialogButtonBox::rejected, box, &QDialog::reject);
	return buttons;
}

void ShowError(QWidget *parent, const QString &message) {
	auto box = new QMessageBox(QMessageBox::Warning,
		Translate(Label::Title),
		message,
		QMessageBox::Ok,
		parent);
	box->setTextFormat(Qt::PlainText);
	box->setAttribute(Qt::WA_DeleteOnClose);
	box->open();
}

QString MiB(qint64 bytes) {
	return QString::number(bytes / (1024. * 1024.), 'f', 1) + u" MiB"_q;
}

} // namespace

void PickDirectory(QWidget *parent, const QString &initial, Fn<void(QString)> callback) {
	const auto chooser = new QFileDialog(parent, Translate(Label::PickRoot), initial);
	chooser->setAttribute(Qt::WA_DeleteOnClose);
	chooser->setFileMode(QFileDialog::Directory);
	chooser->setOption(QFileDialog::ShowDirsOnly);
	QObject::connect(chooser,
		&QFileDialog::fileSelected,
		chooser,
		[callback = std::move(callback)](const QString &path) {
			if (!path.isEmpty()) {
				callback(QDir::cleanPath(path));
			}
		});
	chooser->open();
}

void WithRoot(not_null<Window *> window, Fn<void()> ready) {
	auto &service = window->session().mediaArchive();
	if (!service.open()) {
		window->showToast(service.error());
		return;
	}
	try {
		const auto root = service.store()->setting(u"root"_q);
		if (!root.isEmpty()) {
			ready();
			return;
		}
	} catch (const std::exception &e) {
		window->showToast(QString::fromUtf8(e.what()));
		return;
	}
	PickDirectory(window->widget(),
		{},
		crl::guard(window, [=, ready = std::move(ready)](QString path) {
			if (window->session().mediaArchive().apply(
					[&](Store &store) { store.setSetting(u"root"_q, path); })) {
				ready();
			}
		}));
}

void ShowRules(QWidget *parent,
	not_null<Main::Session *> session,
	Source scope,
	bool defaults) {
	auto &svc = session->mediaArchive();
	if (!svc.open()) {
		ShowError(parent, svc.error());
		return;
	}
	auto initial = Rule();
	auto generation = QString();
	try {
		if (defaults) {
			const auto raw = svc.store()->setting(u"default_mask"_q);
			if (!raw.isEmpty()) {
				initial.mask = raw.toInt();
			}
			initial.extensions = svc.store()->setting(u"default_extensions"_q);
			initial.excluded = svc.store()->setting(u"default_excluded"_q);
			initial.minSize = svc.store()->setting(u"default_min"_q).toLongLong();
			initial.maxSize = svc.store()->setting(u"default_max"_q).toLongLong();
		} else {
			const auto s = svc.store()->source(scope.peer, scope.topic);
			if (s.isEmpty()) {
				return;
			}
			initial = ReadRule(s);
			generation = Text(s, "generation");
		}
	} catch (const std::exception &e) {
		ShowError(parent, QString::fromUtf8(e.what()));
		return;
	}
	const auto box =
		Dialog(parent, defaults ? Translate(Label::DefaultScope) : Translate(Label::Rules));
	const auto layout = new QVBoxLayout(box);
	if (!defaults) {
		const auto title = new QLabel(scope.peerName
				+ (scope.topic ? u" · #"_q + scope.topicName : QString()),
			box);
		title->setTextFormat(Qt::PlainText);
		layout->addWidget(title);
	}
	const auto grid = new QGridLayout();
	layout->addLayout(grid);
	std::vector<std::pair<int, QCheckBox *>> kinds;
	const auto labels = std::array{Label::Photos,
		Label::Videos,
		Label::Files,
		Label::GIFs,
		Label::Stickers,
		Label::Voices,
		Label::Rounds,
		Label::Music};
	for (auto i = 0; i != int(labels.size()); ++i) {
		const auto bit = 1 << i;
		const auto button = new QCheckBox(Translate(labels[i]), box);
		button->setChecked((initial.mask & bit) != 0);
		grid->addWidget(button, i / 2, i % 2);
		kinds.emplace_back(bit, button);
	}
	const auto form = new QFormLayout();
	form->setRowWrapPolicy(QFormLayout::WrapLongRows);
	layout->addLayout(form);
	const auto allow = new QLineEdit(initial.extensions, box);
	const auto deny = new QLineEdit(initial.excluded, box);
	form->addRow(Translate(Label::Extensions), allow);
	form->addRow(Translate(Label::Exclude), deny);
	const auto sizeField = [&](Label label, qint64 bytes) {
		const auto edit = new QDoubleSpinBox(box);
		edit->setRange(0, 1024. * 1024. * 1024.);
		edit->setDecimals(6);
		edit->setValue(double(bytes) / 1048576.);
		form->addRow(Translate(label), edit);
		return edit;
	};
	const auto min = sizeField(Label::Min, initial.minSize);
	const auto max = sizeField(Label::Max, initial.maxSize);
	const auto directory = new QLineEdit(initial.directory, box);
	if (!defaults) {
		const auto path = new QHBoxLayout();
		directory->setPlaceholderText(Translate(Label::Inherit));
		path->addWidget(directory);
		const auto browse = new QPushButton(Translate(Label::Choose), box);
		path->addWidget(browse);
		QObject::connect(browse, &QPushButton::clicked, box, [=] {
			PickDirectory(box, directory->text(), [=](QString folder) {
				directory->setText(folder);
			});
		});
		form->addRow(Translate(Label::Destination), path);
	} else {
		directory->hide();
	}
	const auto buttons = Buttons(box, layout, Translate(Label::Apply));
	QObject::connect(buttons, &QDialogButtonBox::accepted, box, crl::guard(session, [=] {
		auto rule = initial;
		rule.mask = 0;
		for (const auto &[bit, check] : kinds) {
			if (check->isChecked()) {
				rule.mask |= bit;
			}
		}
		rule.extensions = allow->text().trimmed();
		rule.excluded = deny->text().trimmed();
		rule.minSize = qRound64(min->value() * 1048576.);
		rule.maxSize = qRound64(max->value() * 1048576.);
		rule.directory = directory->text().trimmed();
		if (!rule.directory.isEmpty() && !QDir::isAbsolutePath(rule.directory)) {
			ShowError(box, Translate(Label::PathError));
			return;
		}
		auto &service = session->mediaArchive();
		const auto save = [=] {
			const auto ok = session->mediaArchive().apply([&](Store &store) {
				if (defaults) {
					if (rule.maxSize && rule.minSize > rule.maxSize) {
						throw std::invalid_argument("Invalid archive size range.");
					}
					store.db().transaction([&] {
						store.setSetting(u"default_mask"_q, QString::number(rule.mask));
						store.setSetting(u"default_extensions"_q, rule.extensions);
						store.setSetting(u"default_excluded"_q, rule.excluded);
						store.setSetting(u"default_min"_q, QString::number(rule.minSize));
						store.setSetting(u"default_max"_q, QString::number(rule.maxSize));
					});
				} else {
					if (Text(store.source(scope.peer, scope.topic), "generation")
						!= generation) {
						throw std::runtime_error(
							Translate(Label::StaleSubscription).toStdString());
					}
					store.changeRule(scope.peer, scope.topic, rule);
				}
			});
			if (ok) {
				if (!defaults) {
					session->mediaArchive().retireDiscarded();
				}
				box->accept();
			} else {
				ShowError(box, session->mediaArchive().error());
			}
		};
		try {
			const auto count = defaults
				? 0
				: service.store()->affectedByRule(scope.peer, scope.topic, rule);
			if (count) {
				const auto confirm = new QMessageBox(QMessageBox::Question,
					Translate(Label::Rules),
					Translate(Label::ConfirmRule).arg(count),
					QMessageBox::Ok | QMessageBox::Cancel,
					box);
				confirm->setAttribute(Qt::WA_DeleteOnClose);
				QObject::connect(confirm,
					&QDialog::finished,
					box,
					crl::guard(session, [=](int result) {
						if (result == QMessageBox::Ok) {
							save();
						}
					}));
				confirm->open();
			} else {
				save();
			}
		} catch (const std::exception &e) {
			ShowError(box, QString::fromUtf8(e.what()));
		}
	}));
	box->open();
}

void ShowHistory(QWidget *parent, not_null<Main::Session *> session, Source scope) {
	auto generation = QString();
	try {
		generation = Text(session->mediaArchive().store()->source(scope.peer, scope.topic),
			"generation");
	} catch (const std::exception &e) {
		ShowError(parent, QString::fromUtf8(e.what()));
		return;
	}
	if (generation.isEmpty()) {
		ShowError(parent, Translate(Label::StaleSubscription));
		return;
	}
	const auto box = Dialog(parent, Translate(Label::History));
	const auto layout = new QVBoxLayout(box);
	const auto all = new QCheckBox(Translate(Label::AllDates), box);
	all->setChecked(true);
	layout->addWidget(all);
	const auto form = new QFormLayout();
	layout->addLayout(form);
	const auto date = [&](Label label, QDate day) {
		const auto edit = new QDateEdit(day, box);
		edit->setCalendarPopup(true);
		edit->setEnabled(false);
		QObject::connect(all, &QCheckBox::toggled, edit, &QWidget::setDisabled);
		form->addRow(Translate(label), edit);
		return edit;
	};
	const auto from = date(Label::From, QDate::currentDate().addDays(-7));
	const auto to = date(Label::To, QDate::currentDate());
	const auto buttons = Buttons(box, layout, Translate(Label::Scan));
	QObject::connect(buttons, &QDialogButtonBox::accepted, box, crl::guard(session, [=] {
		auto &service = session->mediaArchive();
		if (service.apply([&](Store &store) {
				if (Text(store.source(scope.peer, scope.topic), "generation")
					!= generation) {
					throw std::runtime_error(
						Translate(Label::StaleSubscription).toStdString());
				}
				store.newBatch(scope,
					all->isChecked() ? 0 : from->date().startOfDay().toSecsSinceEpoch(),
					all->isChecked()
						? 0
						: to->date().addDays(1).startOfDay().toSecsSinceEpoch());
			})) {
			box->accept();
		} else {
			ShowError(box, service.error());
		}
	}));
	box->open();
}

namespace {

void PresentLegacyChoice(QWidget *parent,
	not_null<Main::Session *> session,
	const QString &path,
	const LegacyPreview &preview) {
	const auto account = qint64(session->userId().bare);
	const auto box = Dialog(parent, Translate(Label::Import));
	const auto layout = new QVBoxLayout(box);
	layout->addWidget(
		new QLabel(Translate(Label::LegacyCount).arg(preview.completed), box));
	if (preview.unresolved) {
		const auto warn =
			new QLabel(Translate(Label::Unresolved).arg(preview.unresolved), box);
		warn->setWordWrap(true);
		layout->addWidget(warn);
	}
	const auto tabs = new QTabWidget(box);
	layout->addWidget(tabs);
	const auto subs = new QListWidget(tabs);
	const auto jobs = new QListWidget(tabs);
	tabs->addTab(subs, Translate(Label::Subs));
	const auto jobPage = new QWidget(tabs);
	const auto jobLayout = new QVBoxLayout(jobPage);
	const auto hint = new QLabel(Translate(Label::LegacyJobs), jobPage);
	hint->setWordWrap(true);
	jobLayout->addWidget(hint);
	jobLayout->addWidget(jobs);
	tabs->addTab(jobPage, Translate(Label::Jobs));
	for (const auto &s : preview.sources) {
		const auto unsupported = Number(s, "is_forum") && !Number(s, "topic_id");
		const auto cursor = Number(s, "cursor");
		const auto row = new QListWidgetItem(SourceName(s) + '\n'
				+ (unsupported	 ? Translate(Label::LegacyForum)
						: cursor ? Translate(Label::LegacyCursor).arg(cursor)
								 : Translate(Label::LegacyNow)),
			subs);
		row->setData(Qt::UserRole, Number(s, "id"));
		row->setCheckState(Qt::Unchecked);
		if (unsupported) {
			row->setFlags(Qt::NoItemFlags);
		}
	}
	for (const auto &j : preview.pending) {
		const auto row = new QListWidgetItem(Text(j, "name") + u" · "_q + SourceName(j)
				+ '\n'
				+ Translate(Label::Progress)
					.arg(MiB(Number(j, "downloaded_bytes")), MiB(Number(j, "total_bytes"))),
			jobs);
		row->setData(Qt::UserRole, Number(j, "id"));
		row->setCheckState(Qt::Unchecked);
	}
	const auto buttons = Buttons(box, layout, Translate(Label::ImportDo));
	QObject::connect(buttons, &QDialogButtonBox::accepted, box, crl::guard(session, [=] {
		const auto checked = [](QListWidget *list) {
			auto ids = QSet<qint64>();
			for (auto i = 0; i < list->count(); ++i) {
				const auto row = list->item(i);
				if (row->checkState() == Qt::Checked) {
					ids.insert(row->data(Qt::UserRole).toLongLong());
				}
			}
			return ids;
		};
		auto &service = session->mediaArchive();
		const auto selected = checked(subs);
		const auto take = checked(jobs);
		const auto guard = QPointer<QDialog>(box);
		buttons->setEnabled(false);
		service.background(
			[=](Store &store) {
				ImportLegacy(store, path, account, selected, take, false, LegacyPeer);
			},
			crl::guard(session, [=](QString error) {
				if (error.isEmpty()) {
					session->mediaArchive().reconcile();
				}
				if (!guard) {
					return;
				}
				if (error.isEmpty()) {
					guard->accept();
				} else {
					buttons->setEnabled(true);
					ShowError(guard, error);
				}
			}));
	}));
	box->open();
}

} // namespace

void ShowImport(QWidget *parent, not_null<Main::Session *> session) {
	const auto chooser = new QFileDialog(parent, Translate(Label::Import));
	chooser->setAttribute(Qt::WA_DeleteOnClose);
	chooser->setFileMode(QFileDialog::ExistingFile);
	chooser->setNameFilter(u"SQLite (*.db *.sqlite *.sqlite3);;All files (*)"_q);
	QObject::connect(chooser,
		&QFileDialog::fileSelected,
		chooser,
		crl::guard(session, [=](const QString &path) {
			if (path.isEmpty()) {
				return;
			}
			const auto preview = std::make_shared<LegacyPreview>();
			const auto account = qint64(session->userId().bare);
			const auto guard = QPointer<QWidget>(parent);
			session->mediaArchive().background(
				[=](Store &) { *preview = InspectLegacy(path, account); },
				crl::guard(session, [=](QString error) {
					if (!guard) {
						return;
					}
					if (error.isEmpty()) {
						PresentLegacyChoice(guard, session, path, *preview);
					} else {
						ShowError(guard, error);
					}
				}));
		}));
	chooser->open();
}

} // namespace Ayu::Archive
