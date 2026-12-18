#include "pch.h"

#include "Services/DownloadQueueService.h"

#include "Services/AppPaths.h"
#include "Services/LibraryService.h"
#include "Services/OnlineProviderService.h"
#include "Services/Services.h"

#include "Models/DownloadQueueItem.h"
#include "Models/OnlineTrackItem.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>

using namespace winrt;
using namespace Windows::Foundation;
using namespace Windows::Foundation::Collections;
using namespace Windows::Storage;

namespace wm::app
{
    namespace json = wm::core::json;

    namespace
    {
        /// How many downloads run at once; the rest wait as "排队中".
        constexpr std::size_t kMaxConcurrent = 3;

        std::string Narrow(hstring const& value)
        {
            if (value.empty())
            {
                return {};
            }
            return Utf8(std::wstring_view{ value.c_str(), value.size() });
        }

        hstring Wide(std::string const& value)
        {
            return hstring{ Utf16(value) };
        }

        std::wstring Trimmed(std::wstring value)
        {
            while (!value.empty() && iswspace(value.front()))
            {
                value.erase(value.begin());
            }
            while (!value.empty() && iswspace(value.back()))
            {
                value.pop_back();
            }
            return value;
        }

        std::wstring SanitizeFileName(std::wstring const& name)
        {
            static const std::wstring kForbidden = L"\\/:*?\"<>|";
            std::wstring out;
            for (wchar_t c : name)
            {
                out.push_back(kForbidden.find(c) == std::wstring::npos ? c : L'_');
            }
            while (!out.empty() && (out.back() == L' ' || out.back() == L'.'))
            {
                out.pop_back();
            }
            return out.empty() ? std::wstring(L"track") : out;
        }

        /// File name for a QQ download: "歌手 - 歌名.m4a" (same rule the page
        /// used before the queue absorbed it).
        std::wstring QqFileName(std::wstring const& title, std::wstring const& artist)
        {
            std::wstring displayName = Trimmed(artist);
            if (!displayName.empty())
            {
                displayName += L" - ";
            }
            displayName += title;
            std::wstring base = SanitizeFileName(displayName);
            if (base.size() > 120)
            {
                base.resize(120);
            }
            return base + L".m4a";
        }

        std::wstring PartPathOf(std::wstring const& target)
        {
            return target + L".part";
        }

        std::string ReadFile(std::string const& path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
            {
                return {};
            }
            std::ostringstream ss;
            ss << in.rdbuf();
            return ss.str();
        }

        bool WriteFileAtomic(std::string const& path, std::string const& content)
        {
            const std::string tmp = path + ".tmp";
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                if (!out)
                {
                    return false;
                }
                out.write(content.data(), static_cast<std::streamsize>(content.size()));
                out.flush();
                if (!out)
                {
                    return false;
                }
            }
            std::remove(path.c_str());
            return std::rename(tmp.c_str(), path.c_str()) == 0;
        }

        std::string JStr(wm::core::json::Object const& object, char const* key,
                         std::string const& fallback = {})
        {
            if (auto const it = object.find(key); it != object.end())
            {
                return it->second.asString(fallback);
            }
            return fallback;
        }

        std::int64_t JInt(wm::core::json::Object const& object, char const* key,
                          std::int64_t fallback = 0)
        {
            if (auto const it = object.find(key); it != object.end())
            {
                return it->second.asInt(fallback);
            }
            return fallback;
        }

        std::wstring NewJobId()
        {
            static std::mt19937_64 rng{ std::random_device{}() };
            wchar_t buffer[32];
            swprintf_s(buffer, L"%016llx", static_cast<unsigned long long>(rng()));
            return buffer;
        }

        std::int64_t NowMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
        }

        winrt::w_music::DownloadQueueItem MakeItem(DownloadQueueService::State state,
                                                   std::wstring const& id,
                                                   std::wstring const& title,
                                                   std::wstring const& subtitle,
                                                   std::wstring const& errorText,
                                                   double progress)
        {
            auto item = winrt::make<winrt::w_music::implementation::DownloadQueueItem>();
            item.Id(hstring{ id });
            item.Title(hstring{ title });
            item.Subtitle(hstring{ subtitle });
            item.ProgressPercent(progress * 100.0);
            item.IsDownloading(state == DownloadQueueService::StateDownloading);
            item.IsFailed(state == DownloadQueueService::StateFailed);
            item.IsCompleted(state == DownloadQueueService::StateCompleted);
            std::wstring stateText;
            switch (state)
            {
            case DownloadQueueService::StateDownloading:
                stateText = L"下载中 " + std::to_wstring(static_cast<int>(progress * 100.0)) + L"%";
                break;
            case DownloadQueueService::StateFailed:
                stateText = L"失败：" + errorText;
                break;
            case DownloadQueueService::StateCompleted:
                stateText = L"已完成";
                break;
            default:
                stateText = L"排队中";
                break;
            }
            item.StateText(hstring{ stateText });
            return item;
        }
    } // namespace

    DownloadQueueService::DownloadQueueService()
    {
        m_items = winrt::single_threaded_observable_vector<winrt::w_music::DownloadQueueItem>();
    }

    int DownloadQueueService::ActiveCount() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_active;
    }

    // ---- enqueue -----------------------------------------------------------

    int DownloadQueueService::EnqueueAdapter(IVectorView<IInspectable> items)
    {
        int added = 0;
        for (std::uint32_t i = 0; i < items.Size(); ++i)
        {
            auto item = items.GetAt(i).try_as<winrt::w_music::OnlineTrackItem>();
            if (item == nullptr)
            {
                continue;
            }
            const std::wstring sourceId{ item.SourceId().c_str() };
            const std::wstring trackId{ item.Id().c_str() };
            const std::wstring dedupe = L"adapter:" + sourceId + L":" + trackId;

            auto job = std::make_shared<QueueJob>();
            job->id = NewJobId();
            job->kind = KindAdapter;
            job->dedupeKey = dedupe;
            job->title = std::wstring{ item.Title().c_str() };
            job->subtitle = std::wstring{ Online().AdapterNameOf(item.SourceId()).c_str() };
            // The extension depends on the resolved URL, so the target is
            // stored without one and completed with it when the job runs.
            job->targetPath = (std::filesystem::path{ Online().DownloadsDirectory() } /
                               SanitizeFileName(job->title)).wstring();
            job->state = StatePending;
            job->addedAt = NowMs();
            job->payload["sourceId"] = json::Value(Narrow(item.SourceId()));
            job->payload["id"] = json::Value(Narrow(item.Id()));
            job->payload["title"] = json::Value(Narrow(item.Title()));
            job->payload["artist"] = json::Value(Narrow(item.Artist()));
            job->payload["album"] = json::Value(Narrow(item.Album()));
            job->payload["durationMs"] = json::Value(item.DurationMs());
            job->payload["playUrl"] = json::Value(Narrow(item.PlayUrl()));
            job->payload["downloadUrl"] = json::Value(Narrow(item.DownloadUrl()));
            job->payload["detailUrl"] = json::Value(Narrow(item.DetailUrl()));

            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (AlreadyQueuedLocked(dedupe))
                {
                    continue;
                }
                AppendLocked(std::move(job));
            }
            ++added;
        }
        if (added > 0)
        {
            Pump();
        }
        return added;
    }

    bool DownloadQueueService::EnqueueQq(winrt::w_music::OnlineTrackItem item)
    {
        const std::wstring mid{ item.Id().c_str() };
        const std::wstring dedupe = L"qq:" + mid;
        const std::wstring title{ item.Title().c_str() };
        const std::wstring artist{ item.Artist().c_str() };
        const std::wstring fileName = QqFileName(title, artist);
        const std::wstring target =
            (std::filesystem::path{ Online().DownloadsDirectory() } / fileName).wstring();
        if (TargetAlreadyImported(target))
        {
            return false; // already in the library
        }

        auto job = std::make_shared<QueueJob>();
        job->id = NewJobId();
        job->kind = KindQq;
        job->dedupeKey = dedupe;
        job->title = title;
        job->subtitle = L"QQ 音乐";
        job->targetPath = target;
        job->state = StatePending;
        job->addedAt = NowMs();
        job->payload["mid"] = json::Value(Narrow(item.Id()));
        job->payload["fileName"] = json::Value(Utf8(fileName));

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (AlreadyQueuedLocked(dedupe))
            {
                return false;
            }
            AppendLocked(std::move(job));
        }
        Pump();
        return true;
    }

    bool DownloadQueueService::EnqueueNet24(winrt::w_music::OnlineTrackItem row,
                                            wm::core::Net24Quality quality,
                                            wm::core::Net24Download const& download)
    {
        wm::core::Net24Song song;
        song.title = Narrow(row.Title());
        song.artist = Narrow(row.Artist());
        song.album = Narrow(row.Album());
        song.masterId = Narrow(row.MasterId());
        song.losslessId = Narrow(row.LosslessId());
        const std::wstring dedupe = L"net24:" + Utf16(song.Key(quality));
        const std::wstring fileName = Utf16(download.fileName);
        const std::wstring target =
            (std::filesystem::path{ Online().DownloadsDirectory() } / fileName).wstring();
        if (TargetAlreadyImported(target))
        {
            return false; // already in the library
        }

        auto job = std::make_shared<QueueJob>();
        job->id = NewJobId();
        job->kind = KindNet24;
        job->dedupeKey = dedupe;
        job->title = std::wstring{ row.Title().c_str() };
        job->subtitle = L"无损站 · " + Utf16(wm::core::Net24QualityShort(quality));
        job->targetPath = target;
        job->state = StatePending;
        job->addedAt = NowMs();
        job->payload["title"] = json::Value(song.title);
        job->payload["artist"] = json::Value(song.artist);
        job->payload["album"] = json::Value(song.album);
        job->payload["masterId"] = json::Value(song.masterId);
        job->payload["losslessId"] = json::Value(song.losslessId);
        job->payload["quality"] = json::Value(static_cast<std::int64_t>(quality));
        job->payload["url"] = json::Value(download.url);
        job->payload["fileName"] = json::Value(download.fileName);
        job->payload["sizeBytes"] = json::Value(download.sizeBytes);

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (AlreadyQueuedLocked(dedupe))
            {
                return false;
            }
            AppendLocked(std::move(job));
        }
        Pump();
        return true;
    }

    // ---- queue operations --------------------------------------------------

    void DownloadQueueService::CancelItem(std::wstring const& id)
    {
        std::shared_ptr<QueueJob> job;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (std::size_t i = 0; i < m_jobs.size(); ++i)
            {
                if (m_jobs[i]->id == id)
                {
                    job = m_jobs[i];
                    m_jobs.erase(m_jobs.begin() + static_cast<std::ptrdiff_t>(i));
                    m_items.RemoveAt(static_cast<std::uint32_t>(i));
                    break;
                }
            }
            if (job == nullptr)
            {
                return;
            }
            job->cancelFlag->store(true);
            PersistLocked();
        }
        std::error_code ec;
        std::filesystem::remove(PartPathOf(job->targetPath), ec);
    }

    void DownloadQueueService::CancelAll()
    {
        std::vector<std::wstring> ids;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto const& job : m_jobs)
            {
                ids.push_back(job->id);
            }
        }
        for (auto const& id : ids)
        {
            CancelItem(id);
        }
    }

    void DownloadQueueService::RetryItem(std::wstring const& id)
    {
        std::shared_ptr<QueueJob> job = Find(id);
        if (job == nullptr || job->state != StateFailed)
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            job->state = StatePending;
            job->errorText.clear();
            job->progressPercent.store(0.0);
            PersistLocked();
        }
        SyncItem(job);
        Pump();
    }

    void DownloadQueueService::RetryFailed()
    {
        std::vector<std::wstring> ids;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (auto const& job : m_jobs)
            {
                if (job->state == StateFailed)
                {
                    ids.push_back(job->id);
                }
            }
        }
        for (auto const& id : ids)
        {
            RetryItem(id);
        }
    }

    void DownloadQueueService::ClearCompleted()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (std::size_t i = m_jobs.size(); i-- > 0;)
            {
                if (m_jobs[i]->state == StateCompleted)
                {
                    m_jobs.erase(m_jobs.begin() + static_cast<std::ptrdiff_t>(i));
                    m_items.RemoveAt(static_cast<std::uint32_t>(i));
                }
            }
            PersistLocked();
        }
    }

    int DownloadQueueService::JobStateOf(std::wstring const& dedupeKey) const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto const& job : m_jobs)
        {
            if (job->dedupeKey == dedupeKey)
            {
                return job->state;
            }
        }
        return -1;
    }

    void DownloadQueueService::SetStateChangedHandler(
        std::function<void(int kind, std::wstring const& dedupeKey, int state)> handler)
    {
        m_stateChanged = std::move(handler);
    }

    // ---- restore -----------------------------------------------------------

    void DownloadQueueService::RestoreAndResume()
    {
        const std::string text = ReadFile(DownloadQueueFilePath().string());
        std::vector<std::shared_ptr<QueueJob>> loaded;
        if (!text.empty())
        {
            std::string error;
            if (auto const root = json::Parse(text, &error); root.has_value())
            {
                if (auto const* jobs = root->Find("jobs"); jobs != nullptr && jobs->isArray())
                {
                    for (auto const& entry : jobs->asArray())
                    {
                        if (!entry.isObject())
                        {
                            continue;
                        }
                        auto job = std::make_shared<QueueJob>();
                        job->id = Utf16(entry.Find("id") ? entry.Find("id")->asString() : "");
                        job->kind = static_cast<int>(entry.Find("kind") ? entry.Find("kind")->asInt() : 0);
                        job->dedupeKey = Utf16(entry.Find("key") ? entry.Find("key")->asString() : "");
                        job->title = Utf16(entry.Find("title") ? entry.Find("title")->asString() : "");
                        job->subtitle = Utf16(entry.Find("subtitle") ? entry.Find("subtitle")->asString() : "");
                        job->targetPath = Utf16(entry.Find("target") ? entry.Find("target")->asString() : "");
                        job->errorText = Utf16(entry.Find("error") ? entry.Find("error")->asString() : "");
                        job->state = static_cast<int>(entry.Find("state") ? entry.Find("state")->asInt() : 0);
                        job->addedAt = entry.Find("addedAt") ? entry.Find("addedAt")->asInt() : 0;
                        if (auto const* payload = entry.Find("payload"); payload != nullptr && payload->isObject())
                        {
                            job->payload = payload->asObject();
                        }
                        if (job->id.empty() || job->payload.empty())
                        {
                            continue;
                        }
                        loaded.push_back(std::move(job));
                    }
                }
            }
        }

        std::vector<std::shared_ptr<QueueJob>> kept;
        for (auto& job : loaded)
        {
            // Interrupted by the app closing: start over (the .part file makes
            // that cheap for the byte-level resume).
            if (job->state == StateDownloading)
            {
                job->state = StatePending;
            }
            if (job->state == StateCompleted)
            {
                // Skip what already made it into the library; a completed job
                // whose file vanished re-runs instead.
                if (!job->targetPath.empty() &&
                    std::filesystem::exists(std::filesystem::path{ job->targetPath }) &&
                    TargetAlreadyImported(job->targetPath))
                {
                    continue;
                }
                job->state = StatePending;
            }
            kept.push_back(std::move(job));
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_jobs = std::move(kept);
            m_active = 0;
            m_restored = true;
            m_items.Clear();
            for (auto const& job : m_jobs)
            {
                m_items.Append(MakeItem(static_cast<State>(job->state), job->id, job->title,
                                        job->subtitle, job->errorText,
                                        job->progressPercent.load()));
            }
            PersistLocked();
            // Pumping happens once the caller releases the lock; the jobs are
            // pending, so the next Pump() (from this method's tail) starts them.
        }
        Pump();
    }

    // ---- internals ---------------------------------------------------------

    std::shared_ptr<DownloadQueueService::QueueJob> DownloadQueueService::Find(std::wstring const& id)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return FindLocked(id);
    }

    std::shared_ptr<DownloadQueueService::QueueJob> DownloadQueueService::FindLocked(std::wstring const& id)
    {
        for (auto const& job : m_jobs)
        {
            if (job->id == id)
            {
                return job;
            }
        }
        return nullptr;
    }

    bool DownloadQueueService::AlreadyQueuedLocked(std::wstring const& dedupeKey) const
    {
        for (auto const& job : m_jobs)
        {
            if (job->dedupeKey == dedupeKey)
            {
                return true;
            }
        }
        return false;
    }

    bool DownloadQueueService::TargetAlreadyImported(std::wstring const& path) const
    {
        const std::string trackId = wm::core::LibraryStore::MakeTrackId(Utf8(path));
        return Library().FindTrack(hstring{ Utf16(trackId) }) != nullptr;
    }

    void DownloadQueueService::AppendLocked(std::shared_ptr<QueueJob> job)
    {
        m_items.Append(MakeItem(static_cast<State>(job->state), job->id, job->title,
                                job->subtitle, job->errorText, job->progressPercent.load()));
        m_jobs.push_back(std::move(job));
        PersistLocked();
    }

    void DownloadQueueService::PersistLocked()
    {
        json::Array entries;
        entries.reserve(m_jobs.size());
        for (auto const& job : m_jobs)
        {
            json::Object entry;
            entry["id"] = json::Value(Utf8(job->id));
            entry["kind"] = json::Value(static_cast<std::int64_t>(job->kind));
            entry["key"] = json::Value(Utf8(job->dedupeKey));
            entry["title"] = json::Value(Utf8(job->title));
            entry["subtitle"] = json::Value(Utf8(job->subtitle));
            entry["target"] = json::Value(Utf8(job->targetPath));
            entry["error"] = json::Value(Utf8(job->errorText));
            entry["state"] = json::Value(static_cast<std::int64_t>(job->state));
            entry["addedAt"] = json::Value(job->addedAt);
            json::Object payload;
            for (auto const& [key, value] : job->payload)
            {
                payload[key] = value;
            }
            entry["payload"] = json::Value(std::move(payload));
            entries.push_back(json::Value(std::move(entry)));
        }

        json::Object root;
        root["version"] = json::Value(std::int64_t{ 1 });
        root["jobs"] = json::Value(std::move(entries));

        const std::string path = DownloadQueueFilePath().string();
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path{ path }.parent_path(), ec);
        WriteFileAtomic(path, json::Serialize(json::Value(std::move(root)), false));
    }

    void DownloadQueueService::SyncItem(std::shared_ptr<QueueJob> const& job)
    {
        winrt::w_music::DownloadQueueItem item{ nullptr };
        std::wstring title;
        std::wstring subtitle;
        std::wstring error;
        int state = StatePending;
        double progress = 0.0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (std::size_t i = 0; i < m_jobs.size(); ++i)
            {
                if (m_jobs[i] == job)
                {
                    item = m_items.GetAt(static_cast<std::uint32_t>(i));
                    break;
                }
            }
            if (item == nullptr)
            {
                return; // cancelled and removed meanwhile
            }
            title = job->title;
            subtitle = job->subtitle;
            error = job->errorText;
            state = job->state;
            progress = job->progressPercent.load();
        }

        // The setters marshal onto the UI thread themselves, but the whole
        // sweep is cheapest done there in one go.
        PostToUi([item, title, subtitle, error, state, progress] {
            item.Title(hstring{ title });
            item.Subtitle(hstring{ subtitle });
            item.ProgressPercent(progress * 100.0);
            item.IsDownloading(state == DownloadQueueService::StateDownloading);
            item.IsFailed(state == DownloadQueueService::StateFailed);
            item.IsCompleted(state == DownloadQueueService::StateCompleted);
            std::wstring stateText;
            switch (state)
            {
            case DownloadQueueService::StateDownloading:
                stateText = L"下载中 " + std::to_wstring(static_cast<int>(progress * 100.0)) + L"%";
                break;
            case DownloadQueueService::StateFailed:
                stateText = L"失败：" + error;
                break;
            case DownloadQueueService::StateCompleted:
                stateText = L"已完成";
                break;
            default:
                stateText = L"排队中";
                break;
            }
            item.StateText(hstring{ stateText });
        });
    }

    void DownloadQueueService::Pump()
    {
        std::vector<std::shared_ptr<QueueJob>> started;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (!m_restored)
            {
                return; // enqueue is allowed before startup restore; run nothing yet
            }
            for (auto const& job : m_jobs)
            {
                if (m_active >= static_cast<int>(kMaxConcurrent))
                {
                    break;
                }
                if (job->state != StatePending)
                {
                    continue;
                }
                job->state = StateDownloading;
                job->progressPercent.store(0.0);
                job->lastReportedPercent.store(-1);
                ++m_active;
                started.push_back(job);
            }
            if (!started.empty())
            {
                PersistLocked();
            }
        }
        for (auto const& job : started)
        {
            SyncItem(job);
            RunJob(job->id);
        }
    }

    void DownloadQueueService::ApplyState(std::shared_ptr<QueueJob> const& job, int state,
                                          std::wstring errorText)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            job->state = state;
            if (!errorText.empty())
            {
                job->errorText = std::move(errorText);
            }
            if (state == StateCompleted)
            {
                job->progressPercent.store(1.0);
            }
            PersistLocked();
        }
        SyncItem(job);
        if (m_stateChanged)
        {
            const int kind = job->kind;
            const std::wstring key = job->dedupeKey;
            PostToUi([handler = m_stateChanged, kind, key, state] {
                handler(kind, key, state);
            });
        }
        if (state == StatePending || state == StateDownloading)
        {
            Pump();
        }
    }

    winrt::fire_and_forget DownloadQueueService::RunJob(std::wstring id)
    {
        co_await winrt::resume_background();

        std::shared_ptr<QueueJob> job = Find(id);
        if (job == nullptr)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            --m_active;
            co_return;
        }

        // Keep |job| (and its cancel flag) alive for the whole download.
        const std::wstring finalPath = RunJobCore(job);

        std::shared_ptr<QueueJob> stillQueued = Find(id);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            --m_active;
        }
        if (stillQueued == nullptr)
        {
            // Cancelled and removed mid-flight; CancelItem already cleaned up
            // the row, this side just drops the leftover partial file.
            if (job->cancelFlag->load())
            {
                std::error_code ec;
                std::filesystem::remove(PartPathOf(job->targetPath), ec);
            }
            co_return;
        }
        if (finalPath.empty())
        {
            if (job->cancelFlag->load())
            {
                co_return;
            }
            ApplyState(stillQueued, StateFailed,
                       stillQueued->errorText.empty() ? L"下载失败" : stillQueued->errorText);
        }
        else
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                stillQueued->targetPath = finalPath; // adapter: now carries the extension
            }
            ApplyState(stillQueued, StateCompleted);
        }
    }

    std::wstring DownloadQueueService::RunJobCore(std::shared_ptr<QueueJob> const& job)
    {
        auto& online = Online();
        auto cancelled = [flag = job->cancelFlag] { return flag->load(); };
        auto progress = [this, job](double fraction) {
            job->progressPercent.store(fraction);
            const int percent = static_cast<int>(fraction * 100.0);
            int expected = job->lastReportedPercent.load();
            if (percent != expected &&
                job->lastReportedPercent.compare_exchange_strong(expected, percent))
            {
                SyncItem(job);
            }
        };

        std::wstring finalPath;
        try
        {
            switch (job->kind)
            {
            case KindAdapter:
            {
                auto item = winrt::make<winrt::w_music::implementation::OnlineTrackItem>();
                item.SourceId(Wide(JStr(job->payload, "sourceId")));
                item.Id(Wide(JStr(job->payload, "id")));
                item.Title(Wide(JStr(job->payload, "title")));
                item.Artist(Wide(JStr(job->payload, "artist")));
                item.Album(Wide(JStr(job->payload, "album")));
                item.DurationMs(JInt(job->payload, "durationMs"));
                item.PlayUrl(Wide(JStr(job->payload, "playUrl")));
                item.DownloadUrl(Wide(JStr(job->payload, "downloadUrl")));
                item.DetailUrl(Wide(JStr(job->payload, "detailUrl")));
                finalPath = online.DownloadAdapterTrackAsync(item, job->targetPath,
                                                             progress, cancelled).get();
                break;
            }
            case KindQq:
            {
                const std::wstring target = job->targetPath;
                if (TargetAlreadyImported(target))
                {
                    return target; // finished earlier; only the bookkeeping was left
                }
                std::string url;
                {
                    wm::core::QqSource source = online.MakeQqSource();
                    url = source.DirectUrl(JStr(job->payload, "mid"));
                }
                if (url.empty())
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    job->errorText = L"需要 VIP 或已下架，无法下载";
                    return {};
                }
                std::wstring error;
                if (!online.DownloadUrlToFile(target, url, wm::core::QqSource::DownloadHeaders(),
                                              0, progress, cancelled, &error))
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    job->errorText = error.empty() ? L"下载失败" : error;
                    return {};
                }
                finalPath = target;
                break;
            }
            case KindNet24:
            {
                wm::core::Net24Song song;
                song.title = JStr(job->payload, "title");
                song.artist = JStr(job->payload, "artist");
                song.album = JStr(job->payload, "album");
                song.masterId = JStr(job->payload, "masterId");
                song.losslessId = JStr(job->payload, "losslessId");
                auto const quality = static_cast<wm::core::Net24Quality>(
                    JInt(job->payload, "quality"));

                wm::core::Net24Download download;
                download.url = JStr(job->payload, "url");
                download.fileName = JStr(job->payload, "fileName");
                download.sizeBytes = JInt(job->payload, "sizeBytes");
                if (download.url.empty() || download.fileName.empty())
                {
                    // A resumed job carries no URL: resolve again (the cache
                    // inside the source makes repeat asks free).
                    auto result = online.Net24().Resolve(song, quality);
                    if (!result.ok)
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        job->errorText = Utf16(result.reason);
                        return {};
                    }
                    download = result.download;
                }

                const std::wstring target =
                    (std::filesystem::path{ online.DownloadsDirectory() } /
                     Utf16(download.fileName)).wstring();
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    job->targetPath = target;
                }
                if (TargetAlreadyImported(target))
                {
                    return target;
                }
                std::wstring error;
                if (!online.DownloadUrlToFile(
                        target, download.url, online.Net24().DownloadHeaders(),
                        static_cast<std::uint64_t>(std::max<std::int64_t>(download.sizeBytes, 0)),
                        progress, cancelled, &error))
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    job->errorText = error.empty() ? L"下载失败" : error;
                    return {};
                }
                finalPath = target;
                break;
            }
            default:
                std::lock_guard<std::mutex> lock(m_mutex);
                job->errorText = L"未知的下载类型";
                return {};
            }

            if (finalPath.empty())
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (job->errorText.empty())
                {
                    job->errorText = L"源没有给出可用地址";
                }
                return {};
            }

            // Import into the library; UpsertTrack makes repeats idempotent.
            auto file = StorageFile::GetFileFromPathAsync(finalPath).get();
            auto imported = Library().ImportFileAsync(file).get();
            if (imported == nullptr)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                job->errorText = L"下载完成但导入失败";
                return {};
            }
            return finalPath;
        }
        catch (...)
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (job->errorText.empty())
            {
                job->errorText = L"下载失败";
            }
            return {};
        }
    }
} // namespace wm::app
