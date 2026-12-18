#pragma once

/// Loads online-music-source adapters and runs them.
///
/// Two kinds of adapters coexist:
///
///   1. Built-ins for freely licensed sources (see BuiltinProviders.h) that
///      make the online tab work out of the box.
///   2. User supplied plain JSON files describing how to search a site and how
///      to get a playable / downloadable URL. They are never compiled into the
///      app: they are read at runtime from
///
///        1. %WMUSIC_PROVIDER_DIR%   (semicolon separated list)
///        2. %LOCALAPPDATA%\w-music\providers
///        3. <exe folder>\adapters
///
/// An external adapter with the same "id" replaces a built-in one. See
/// adapters/README.md next to the solution for the file format.

#include "pch.h"

// IHttpRequestHeaderCollection / IHttpContentHeaderCollection live in the
// Headers namespace, and winrt/Windows.Web.Http.h only forward-declares the
// collection types -- without this the members are "auto-returning functions
// that cannot be used before they are defined" (C3779).
#include <winrt/Windows.Web.Http.Headers.h>

#include "Models/OnlineTrackItem.h"
#include "Models/TrackItem.h"

#include <wm/core/OnlineSources.h>
#include <wm/core/ProviderAdapter.h>

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace wm::app
{
    struct LoadedAdapter
    {
        wm::core::ProviderAdapter adapter;
        std::wstring path;
        bool builtin = false;
    };

    class OnlineProviderService
    {
    public:
        OnlineProviderService();

        /// (Re)scans the external directories. Cheap; call it before searching.
        void Reload();

        std::size_t Count() const noexcept { return m_adapters.size(); }
        /// "Name (id)" entries, ready to drop into a ComboBox. Built-ins carry
        /// a "·内置" marker.
        std::vector<hstring> AdapterNames() const;
        hstring AdapterIdAt(int32_t index) const;
        /// Free-form description of the adapter at |index| (search hints,
        /// licensing), shown under the search box.
        hstring AdapterNoteAt(int32_t index) const;
        /// One line describing what was loaded, for the 在线 page.
        hstring StatusText() const;
        std::vector<std::wstring> SearchPaths() const noexcept { return m_searchPaths; }

        /// Runs the adapter's search step. Returns an empty vector on failure.
        winrt::Windows::Foundation::IAsyncOperation<
            winrt::Windows::Foundation::Collections::IVector<winrt::w_music::OnlineTrackItem>>
            SearchAsync(hstring adapterId, hstring query);

        /// Fills play/download URLs of |item| through the adapter's detail step
        /// when they are still empty. Returns the item unchanged otherwise.
        winrt::Windows::Foundation::IAsyncOperation<winrt::w_music::OnlineTrackItem>
            ResolveAsync(winrt::w_music::OnlineTrackItem item);

        /// Whether previews of this source must be fetched by the app first
        /// (adapter "preview": "cache") because the host rejects players.
        bool CachesPreview(hstring const& adapterId) const;

        /// The adapter's display name ("名称"), falling back to |adapterId|.
        hstring AdapterNameOf(hstring const& adapterId) const;

        /// Downloads the file of |item| into the app's PreviewCache and returns
        /// the local path, or an empty string on failure. Already cached files
        /// are returned as-is.
        winrt::Windows::Foundation::IAsyncOperation<hstring>
            CachePreviewAsync(winrt::w_music::OnlineTrackItem item);

        /// Streams the remote url through the player without downloading it.
        void PlayOnline(winrt::w_music::OnlineTrackItem const& item);

        // ---- helpers for the built-in a-music replica sources ----

        /// HTTP transport for wm::core::QqSource / Net24Source, which the
        /// online page drives directly (mirroring how a-music's UI calls its
        /// QqOnlineApi / Net24Api objects).
        wm::core::FetchFn Transport() const;

        /// QqSource pre-wired with the persisted login session (when present),
        /// so preview / direct-url / download-queue requests honour the
        /// logged-in account.
        wm::core::QqSource MakeQqSource() const;

        /// The built-in lossless site source, built from the persisted base
        /// URL and cached here so the page and the download queue share one
        /// resolve cache. ResetNet24() drops it after a settings change.
        wm::core::Net24Source& Net24();
        void ResetNet24();

        /// The download target directory (created on demand):
        /// %LOCALAPPDATA%\w-music\Downloads.
        std::wstring DownloadsDirectory() const;

        /// Streams |url| to |filePath|, resuming from an existing
        /// "<filePath>.part" when the server honours range requests (a plain
        /// 200 answer restarts from zero). Reports progress as a 0..1 fraction
        /// of the whole file from any worker thread; |isCancelled| is polled
        /// between chunks and keeps the .part file when it fires, so a later
        /// call can resume. On success the .part is renamed onto |filePath|;
        /// on a failure it is kept too (the download queue decides whether to
        /// retry or delete it). Returns false on failure; |error| says why.
        bool DownloadUrlToFile(std::wstring const& filePath,
                               std::string const& url,
                               std::map<std::string, std::string> const& headers,
                               std::uint64_t expectedBytes,
                               std::function<void(double)> progress,
                               std::function<bool()> isCancelled = nullptr,
                               std::wstring* error = nullptr) const;

        /// The download queue's adapter pipeline: resolves |item| to a direct
        /// URL when needed, streams it to "<targetBase><ext of url>" and
        /// writes the adapter's .lrc next to it when available. Returns the
        /// final file path, empty on failure. Blocks on HTTP round trips, so
        /// co_await it from a background thread.
        winrt::Windows::Foundation::IAsyncOperation<winrt::hstring>
            DownloadAdapterTrackAsync(winrt::w_music::OnlineTrackItem item,
                                      std::wstring targetBase,
                                      std::function<void(double)> progress,
                                      std::function<bool()> isCancelled);

    private:
        wm::core::ProviderAdapter const* Find(hstring const& adapterId) const;
        /// Blocking WinRT HttpClient round trip used by the core engine.
        wm::core::HttpResponse Fetch(wm::core::HttpRequest const& request) const;
        /// GET |url| (with the adapter's headers when present) into |file|.
        bool DownloadTo(winrt::Windows::Storage::StorageFile const& file,
                        std::string const& url,
                        wm::core::ProviderAdapter const* adapter) const;

        winrt::Windows::Web::Http::HttpClient m_http{ nullptr };
        std::vector<LoadedAdapter> m_adapters;
        std::vector<std::wstring> m_searchPaths;
        std::wstring m_status;

        /// Shared lossless-site handle; guarded because the download queue's
        /// workers reach it from background threads.
        std::mutex m_net24Mutex;
        std::unique_ptr<wm::core::Net24Source> m_net24;
        std::wstring m_net24BaseUrl;
    };
} // namespace wm::app
