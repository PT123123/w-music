#pragma once

#include "pch.h"

#include "Models/DownloadQueueItem.h"
#include "Models/OnlineTrackItem.h"

#include <wm/core/Json.h>
#include <wm/core/OnlineSources.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace wm::app
{
    /// Resumable concurrent download queue behind the online page.
    ///
    /// Every download -- the adapter batch ("下载所选"), a QQ single, a
    /// lossless-tier single -- becomes a job here. Jobs run with a small
    /// concurrency limit, stream into "<target>.part" (HTTP-range resume) and
    /// are imported into the library on success. The queue is persisted to
    /// %LOCALAPPDATA%\w-music\downloads.json on every state change, so an app
    /// restart resumes unfinished jobs and drops ones whose track was already
    /// imported.
    class DownloadQueueService
    {
    public:
        enum Kind
        {
            KindAdapter = 0,
            KindQq = 1,
            KindNet24 = 2,
        };
        enum State
        {
            StatePending = 0,
            StateDownloading = 1,
            StateFailed = 2,
            StateCompleted = 3,
        };

        DownloadQueueService();

        /// Live row models for the queue panel (XAML binds this collection).
        winrt::Windows::Foundation::Collections::IObservableVector<winrt::w_music::DownloadQueueItem>
            Items() const noexcept { return m_items; }

        /// How many jobs are running right now (for the panel header).
        int ActiveCount() const;

        // ---- enqueue (call on the UI thread) ----

        /// The adapter batch entry. Returns how many jobs were actually
        /// added; duplicates already in the queue are skipped.
        int EnqueueAdapter(
            winrt::Windows::Foundation::Collections::IVectorView<
                winrt::Windows::Foundation::IInspectable> items);
        /// QQ single download. The direct URL is resolved when the job runs,
        /// so a resumed job re-fetches instead of reusing a stale URL.
        bool EnqueueQq(winrt::w_music::OnlineTrackItem item);
        /// Lossless-tier single download; |download| is the already-resolved
        /// tier (url / fileName / size), kept in the payload so the first run
        /// needs no extra quota; a resumed job re-resolves when it is empty.
        bool EnqueueNet24(winrt::w_music::OnlineTrackItem row,
                          wm::core::Net24Quality quality,
                          wm::core::Net24Download const& download);

        // ---- queue operations (call on the UI thread) ----

        /// Cancels |id| (also when it is running: the worker stops between
        /// chunks), removes the row and deletes the partial file.
        void CancelItem(std::wstring const& id);
        /// Cancels and removes every job, including running ones.
        void CancelAll();
        /// Puts a failed job back into the pending state.
        void RetryItem(std::wstring const& id);
        /// Ditto for every failed job.
        void RetryFailed();
        /// Drops the completed rows from the panel.
        void ClearCompleted();

        /// Queue state of a source-specific identity key (as produced by the
        /// Enqueue* helpers): -1 when unknown, else a State value. Row
        /// buttons use it to show the …/✓ markers without keeping sets.
        int JobStateOf(std::wstring const& dedupeKey) const;

        /// Page hook: fires on the UI thread whenever a job changes state, so
        /// row buttons can refresh their markers. Pass nullptr to detach.
        void SetStateChangedHandler(
            std::function<void(int kind, std::wstring const& dedupeKey, int state)> handler);

        /// Loads downloads.json, drops completed-and-imported jobs, resets
        /// interrupted ones to pending and starts pumping. Call once at
        /// startup, after the library finished loading.
        void RestoreAndResume();

    private:
        struct QueueJob
        {
            std::wstring id;
            int kind = KindAdapter;
            std::wstring dedupeKey;
            wm::core::json::Object payload;
            std::wstring title;
            std::wstring subtitle;
            std::wstring targetPath; // final path; adapter jobs carry it without extension
            std::wstring errorText;
            int state = StatePending;
            std::int64_t addedAt = 0;
            /// Live download fraction (0..1); not persisted.
            std::atomic<double> progressPercent{ 0.0 };
            /// Last percent value pushed to the row model (1% throttling).
            std::atomic<int> lastReportedPercent{ -1 };
            std::shared_ptr<std::atomic_bool> cancelFlag{
                std::make_shared<std::atomic_bool>(false) };
        };

        // ---- internals (m_mutex guards the job list and m_active) ----
        std::shared_ptr<QueueJob> Find(std::wstring const& id);
        std::shared_ptr<QueueJob> FindLocked(std::wstring const& id);
        void AppendLocked(std::shared_ptr<QueueJob> job);
        void PersistLocked();
        void ApplyState(std::shared_ptr<QueueJob> const& job, int state,
                        std::wstring errorText = {});
        void SyncItem(std::shared_ptr<QueueJob> const& job);
        bool AlreadyQueuedLocked(std::wstring const& dedupeKey) const;
        bool TargetAlreadyImported(std::wstring const& path) const;
        /// Starts pending jobs while below the concurrency limit.
        void Pump();
        winrt::fire_and_forget RunJob(std::wstring id);
        /// The per-kind download; returns the final file path, empty on
        /// failure (job->errorText then says why). Runs on a background
        /// thread and imports the finished file into the library.
        std::wstring RunJobCore(std::shared_ptr<QueueJob> const& job);

        std::vector<std::shared_ptr<QueueJob>> m_jobs;
        winrt::Windows::Foundation::Collections::IObservableVector<winrt::w_music::DownloadQueueItem>
            m_items{ nullptr };
        int m_active = 0;
        bool m_restored = false;
        mutable std::mutex m_mutex;
        std::function<void(int, std::wstring const&, int)> m_stateChanged;
    };

    /// Process-wide queue singleton (see Services.h).
    DownloadQueueService& DownloadQueue();
}
