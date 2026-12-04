#include "ayu/archive/archive_text.h"

#include "lang/lang_instance.h"
#include "lang/lang_keys.h"

namespace Ayu::Archive {

QString Translate(Label label) {
	struct Entry {
		tr::phrase<> phrase;
		const char16_t *chinese;
	};
	static constexpr Entry entries[] = {
		{tr::ayu_ArchiveTitle, u"订阅下载"},
		{tr::ayu_ArchiveSubs, u"订阅"},
		{tr::ayu_ArchiveJobs, u"下载"},
		{tr::ayu_ArchiveSubscribeTopic, u"订阅此话题的媒体"},
		{tr::ayu_ArchiveSubscribeChat, u"订阅此会话的媒体"},
		{tr::ayu_ArchiveRules, u"订阅设置"},
		{tr::ayu_ArchiveAdded, u"已开始订阅媒体"},
		{tr::ayu_ArchiveUndo, u"撤销"},
		{tr::ayu_ArchiveRoot, u"归档根目录"},
		{tr::ayu_ArchiveChoose, u"选择…"},
		{tr::ayu_ArchiveImport, u"导入 SakuraDepot…"},
		{tr::ayu_ArchiveRefresh, u"更新旧库完成记录"},
		{tr::ayu_ArchiveStart, u"开始"},
		{tr::ayu_ArchivePause, u"暂停"},
		{tr::ayu_ArchiveSkip, u"跳过此文件"},
		{tr::ayu_ArchiveRetry, u"重试"},
		{tr::ayu_ArchiveLegacyStart, u"交给 AyuGram 从头下载"},
		{tr::ayu_ArchiveOriginal, u"查看原消息"},
		{tr::ayu_ArchiveFolder, u"打开所在目录"},
		{tr::ayu_ArchiveHistory, u"补历史…"},
		{tr::ayu_ArchiveUnsub, u"退订…"},
		{tr::ayu_ArchiveStopBatch, u"停止本次补档"},
		{tr::ayu_ArchiveStartBatch, u"开始本次补档"},
		{tr::ayu_ArchivePhotos, u"照片"},
		{tr::ayu_ArchiveVideos, u"普通视频"},
		{tr::ayu_ArchiveFiles, u"文件附件"},
		{tr::ayu_ArchiveGIFs, u"动画 / GIF"},
		{tr::ayu_ArchiveStickers, u"贴纸"},
		{tr::ayu_ArchiveVoices, u"语音"},
		{tr::ayu_ArchiveRounds, u"圆形视频"},
		{tr::ayu_ArchiveMusic, u"音乐"},
		{tr::ayu_ArchiveExtensions, u"允许的扩展名"},
		{tr::ayu_ArchiveExclude, u"排除的扩展名"},
		{tr::ayu_ArchiveMin, u"最小大小 (MiB)"},
		{tr::ayu_ArchiveMax, u"最大大小 (MiB，0 为不限)"},
		{tr::ayu_ArchiveDestination, u"此订阅的目录"},
		{tr::ayu_ArchiveInherit, u"沿用账号归档目录"},
		{tr::ayu_ArchiveApply, u"保存"},
		{tr::ayu_ArchiveCancel, u"取消"},
		{tr::ayu_ArchiveConfirmRule, u"保存后将移出 %1 个尚未开始的自动任务。"},
		{tr::ayu_ArchiveUnsubscribeConfirm, u"此订阅还剩 %1 个自动任务。"},
		{tr::ayu_ArchiveFinish, u"让已有任务下完"},
		{tr::ayu_ArchiveUnsubscribeDo, u"退订"},
		{tr::ayu_ArchiveAllDates, u"全部历史"},
		{tr::ayu_ArchiveFrom, u"开始日期"},
		{tr::ayu_ArchiveTo, u"截止日期"},
		{tr::ayu_ArchiveScan, u"扫描匹配文件"},
		{tr::ayu_ArchiveBatch, u"历史补档"},
		{tr::ayu_ArchiveStats, u"已匹配 %1 项 · 已归档 %2 项 · 待下载 %3"},
		{tr::ayu_ArchiveScanning, u"扫描中"},
		{tr::ayu_ArchiveScanned, u"已扫完"},
		{tr::ayu_ArchiveListening, u"追更中"},
		{tr::ayu_ArchivePaused, u"已暂停"},
		{tr::ayu_ArchiveActive, u"下载中"},
		{tr::ayu_ArchiveWaiting, u"等待中"},
		{tr::ayu_ArchiveFailed, u"需要处理"},
		{tr::ayu_ArchiveDone, u"已归档"},
		{tr::ayu_ArchiveSkipped, u"已跳过"},
		{tr::ayu_ArchiveOld, u"等待旧版完成"},
		{tr::ayu_ArchiveQueued, u"排队中"},
		{tr::ayu_ArchiveSummary, u"订阅下载 · %1 个进行中 · %2/秒"},
		{tr::ayu_ArchiveAddSelected, u"加入剩余 %1 项（%2 项已归档）"},
		{tr::ayu_ArchiveAddedFiles, u"已将 %1 个文件加入归档队列"},
		{tr::ayu_ArchiveEmptySubs, u"在聊天或话题上右键即可订阅。"},
		{tr::ayu_ArchiveEmptyJobs, u"还没有归档任务。"},
		{tr::ayu_ArchivePickRoot, u"选择此账号的归档根目录"},
		{tr::ayu_ArchiveTools, u"选项"},
		{tr::ayu_ArchivePrevious, u"上一页"},
		{tr::ayu_ArchiveNext, u"下一页"},
		{tr::ayu_ArchivePending, u"待下载 %1 项 · 传输中 %2 项"},
		{tr::ayu_ArchiveLegacyJobs,
			u"勾选的未完成文件会由 AyuGram 从头下载，其余留给旧版收尾。"},
		{tr::ayu_ArchiveLegacyCount, u"此账号有 %1 条完成记录可导入。"},
		{tr::ayu_ArchiveLegacyCursor, u"从消息 %1 之后补漏"},
		{tr::ayu_ArchiveLegacyNow, u"从本次导入起追更"},
		{tr::ayu_ArchiveLegacyForum, u"请在群内选择具体话题"},
		{tr::ayu_ArchiveImportDo, u"导入"},
		{tr::ayu_ArchiveSaved, u"已保存"},
		{tr::ayu_ArchiveDefaultScope, u"新订阅的账号默认规则"},
		{tr::ayu_ArchiveOptions, u"更多操作"},
		{tr::ayu_ArchiveManual, u"手选"},
		{tr::ayu_ArchiveLive, u"实时"},
		{tr::ayu_ArchiveProgress, u"%1 / %2"},
		{tr::ayu_ArchiveChangePath, u"更改目标目录…"},
		{tr::ayu_ArchivePathError, u"请选择绝对目录。"},
		{tr::ayu_ArchiveUnresolved, u"另有 %1 条旧记录缺少附件或会话身份，无法精确匹配。"},
		{tr::ayu_ArchiveStaleSubscription, u"这条订阅已改变，请重新打开。"},
		{tr::ayu_ArchiveNoSubscriptions, u"还没有媒体订阅"},
	};
	const auto &entry = entries[static_cast<int>(label)];
	const auto key = entry.phrase.base;
	const auto translated = entry.phrase(tr::now);
	const auto chinese = Lang::Id().startsWith(u"zh"_q, Qt::CaseInsensitive)
		|| Lang::GetInstance().baseId().startsWith(u"zh"_q, Qt::CaseInsensitive);
	return chinese && translated == Lang::GetOriginalValue(key)
		? QString::fromUtf16(entry.chinese)
		: translated;
}

} // namespace Ayu::Archive
