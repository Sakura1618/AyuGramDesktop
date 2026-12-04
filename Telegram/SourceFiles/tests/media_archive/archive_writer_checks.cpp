#include "ayu/archive/archive_writer.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QDir>
#include <QtCore/QEventLoop>
#include <QtCore/QFile>
#include <QtCore/QPointer>
#include <QtCore/QTemporaryDir>
#include <QtCore/QTimer>

#include <iostream>
#include <optional>
#include <stdexcept>

namespace {

using namespace Ayu::Archive;

void Require(bool condition, const char *message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

DiskResult Await(const std::function<void(Writer::Callback)> &submit) {
	QEventLoop loop;
	auto result = std::make_shared<std::optional<DiskResult>>();
	const auto guard = QPointer<QEventLoop>(&loop);
	submit([=](DiskResult value) {
		Require(QThread::currentThread() == QCoreApplication::instance()->thread(),
			"Unexpected callback thread");
		*result = std::move(value);
		if (guard) {
			guard->quit();
		}
	});
	QTimer timeout;
	timeout.setSingleShot(true);
	QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
	timeout.start(10000);
	if (!*result) {
		loop.exec();
	}
	Require(result->has_value(), "Timed out waiting for archive writer");
	return **result;
}

void Healthy(const DiskResult &result) {
	if (!result.error.isEmpty()) {
		throw std::runtime_error(result.error.toStdString());
	}
}

qint64 Add(Store &store, qint64 message, const QString &name, int size) {
	Item item;
	item.source = {101, 7, QStringLiteral("Studio"), QStringLiteral("Camera"), 0};
	item.message = message;
	item.object = 1000 + message;
	item.kind = File;
	item.name = name;
	item.size = size;
	const auto id = store.enqueue(item, Origin::Manual);
	store.db().execute("UPDATE jobs SET state='active' WHERE id=?", {id});
	return id;
}

void CheckWriter() {
	QTemporaryDir temp;
	Require(temp.isValid(), "Temporary directory unavailable");
	const auto path = temp.filePath(QStringLiteral("archive.sqlite"));
	auto store = std::make_unique<Store>(path);
	store->setSetting(QStringLiteral("root"), temp.filePath(QStringLiteral("archive")));
	const auto bytes = QByteArray(128 * 1024, 'A') + QByteArray(128 * 1024, 'B');
	const auto id = Add(*store, 11, QStringLiteral("原片.zip"), bytes.size());
	{
		Database blocker(path);
		blocker.execute("BEGIN IMMEDIATE");
		bool uiResponded = false;
		QTimer::singleShot(60, QCoreApplication::instance(), [&] {
			uiResponded = true;
			blocker.execute("COMMIT");
		});
		Writer writer(QCoreApplication::instance(), path, store->job(id));
		const auto opened = Await([&](auto callback) { writer.open(std::move(callback)); });
		Healthy(opened);
		Require(uiResponded && !opened.offset, "Disk open blocked the UI thread");
		Healthy(Await([&](auto callback) {
			writer.write(bytes.left(128 * 1024), std::move(callback));
		}));
		store->pauseJob(id);
		Healthy(Await([&](auto callback) { writer.close(std::move(callback)); }));
		Require(Number(store->job(id), "ready") == 128 * 1024,
			"Pause did not flush the last part");
	}
	store.reset();
	store = std::make_unique<Store>(path);
	Require(store->next(QDateTime::currentSecsSinceEpoch()).isEmpty(),
		"Restart lost explicit pause");
	store->startJob(id);
	store->db().execute("UPDATE jobs SET state='active' WHERE id=?", {id});
	{
		Writer writer(QCoreApplication::instance(), path, store->job(id));
		const auto opened = Await([&](auto callback) { writer.open(std::move(callback)); });
		Healthy(opened);
		Require(opened.offset == 128 * 1024, "Resume offset did not match durable bytes");
		Healthy(Await([&](auto callback) {
			writer.write(bytes.mid(opened.offset), std::move(callback));
		}));
		Healthy(Await([&](auto callback) { writer.publish(std::move(callback)); }));
		Healthy(Await([&](auto callback) { writer.close(std::move(callback)); }));
	}
	const auto receipt = store->job(id);
	QFile saved(Text(receipt, "path"));
	Require(Text(receipt, "state") == QStringLiteral("done")
			&& saved.open(QIODevice::ReadOnly),
		"Published archive missing");
	Require(saved.readAll() == bytes, "Published bytes do not match input");
	std::cout << "pass: GUI heartbeat, async writes, independent pause, restart, exact "
				 "publication\n";
}

void CheckUnavailableDestination() {
	QTemporaryDir temp;
	Require(temp.isValid(), "Temporary directory unavailable");
	const auto path = temp.filePath(QStringLiteral("archive.sqlite"));
	Store store(path);
	store.setSetting(QStringLiteral("root"), temp.filePath(QStringLiteral("healthy")));
	QFile obstacle(temp.filePath(QStringLiteral("unavailable")));
	Require(obstacle.open(QIODevice::WriteOnly), "Could not create storage fixture");
	obstacle.close();
	const auto bad = Add(store, 21, QStringLiteral("bad.zip"), 3);
	const auto good = Add(store, 22, QStringLiteral("good.zip"), 3);
	store.db().execute("UPDATE jobs SET directory=? WHERE id=?",
		{obstacle.fileName(), bad});
	Writer unavailable(QCoreApplication::instance(), path, store.job(bad));
	Writer healthy(QCoreApplication::instance(), path, store.job(good));
	const auto error = Await([&](auto cb) { unavailable.open(std::move(cb)); }).error;
	Require(!error.isEmpty(), "Unavailable directory was reported as ready");
	Healthy(Await([&](auto cb) { healthy.open(std::move(cb)); }));
	Healthy(Await([&](auto cb) { healthy.write(QByteArray("abc"), std::move(cb)); }));
	Healthy(Await([&](auto cb) { healthy.publish(std::move(cb)); }));
	Require(Text(store.job(good), "state") == QStringLiteral("done"),
		"Healthy destination did not finish");
	Require(Text(store.job(bad), "state") != QStringLiteral("done"),
		"Failed destination became archived");
	std::cout << "pass: unavailable destination leaves the other writer usable\n";
}

} // namespace

int main(int argc, char **argv) {
	QCoreApplication application(argc, argv);
	try {
		CheckWriter();
		CheckUnavailableDestination();
	} catch (const std::exception &e) {
		std::cerr << e.what() << '\n';
		return 1;
	}
}
