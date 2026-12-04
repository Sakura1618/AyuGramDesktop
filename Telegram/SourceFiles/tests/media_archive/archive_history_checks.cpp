#include "ayu/archive/archive_history.h"

#include <iostream>
#include <optional>
#include <stdexcept>

using namespace Ayu::Archive;

namespace {

void Check(bool condition, const char *message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

void TopicAndPagination() {
	auto scan = HistoryScan();
	scan.peer = 91;
	scan.topic = 7;
	scan.floor = 80;
	scan.since = 100;
	auto page = HistoryPage(scan);
	for (const auto id : {110, 99, 61, 7}) {
		page.recordReturnedId(id);
	}
	Check(page.visit(91, 7, 110, 140), "Current topic did not match");
	Check(page.visit(91, 7, 99, 130), "Older matching reply did not match");
	Check(!page.visit(91, 6, 61, 40), "Sibling topic was accepted");
	Check(!page.visit(91, 7, 7, 1), "Injected root entered the queue");
	Check(!page.finished(), "Foreign context prematurely ended backfill");
	const auto next = page.continuation();
	Check(next.offset == 99 && next.high == 110,
		"Foreign IDs moved the cursor past unscanned replies");
	auto final = HistoryPage(next);
	final.recordReturnedId(96);
	final.recordReturnedId(80);
	Check(final.visit(91, 7, 96, 125), "Continuation lost a reply");
	Check(!final.visit(91, 7, 80, 115), "The already-confirmed message was returned");
	Check(final.finished() && final.continuation().high == 110,
		"Incorrect durable gap watermark");
}

void DatesAndEmptyMessages() {
	auto scan = HistoryScan();
	scan.peer = 8;
	scan.topic = 1;
	scan.since = 100;
	scan.until = 200;
	auto page = HistoryPage(scan);
	for (const auto id : {77, 76, 75, 74}) {
		page.recordReturnedId(id);
	}
	Check(!page.visit(8, 1, 77, 200), "Exclusive upper date bound was included");
	Check(page.visit(8, 1, 76, 199) && page.visit(8, 1, 75, 100),
		"Inclusive range lost files");
	Check(!page.visit(8, 1, 74, 99) && page.finished(), "Lower boundary was ignored");
	auto empty = HistoryPage(scan);
	empty.recordReturnedId(66);
	Check(!empty.finished() && empty.continuation().offset == 66,
		"Deleted placeholders ended the scan early");
	auto stalled = HistoryPage(empty.continuation());
	stalled.recordReturnedId(66);
	bool detected = false;
	std::optional<HistoryScan> continuation;
	try {
		continuation = stalled.continuation();
	} catch (const std::runtime_error &) {
		detected = true;
	}
	Check(detected && !continuation,
		"A nonadvancing page was falsely accepted as complete");
	auto general = HistoryPage(scan);
	general.recordReturnedId(1);
	Check(general.finished(), "Topic containing only the root did not finish");
}

} // namespace

int main() {
	try {
		TopicAndPagination();
		DatesAndEmptyMessages();
		std::cout
			<< "pass: topic isolation, raw paging, date interval, catch-up watermark\n";
	} catch (const std::exception &e) {
		std::cerr << e.what() << '\n';
		return 1;
	}
}
