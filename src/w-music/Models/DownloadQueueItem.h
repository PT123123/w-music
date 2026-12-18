#pragma once

#include "DownloadQueueItem.g.h"

namespace winrt::w_music::implementation
{
    /// One row of the online page's download queue panel. Pure presentation
    /// state -- the job bookkeeping lives in DownloadQueueService, which
    /// updates these properties as the job moves along.
    struct DownloadQueueItem : DownloadQueueItemT<DownloadQueueItem>
    {
        DownloadQueueItem() = default;

        hstring Id() const noexcept { return m_id; }
        void Id(hstring const& value);

        hstring Title() const noexcept { return m_title; }
        void Title(hstring const& value);

        hstring Subtitle() const noexcept { return m_subtitle; }
        void Subtitle(hstring const& value);

        hstring StateText() const noexcept { return m_stateText; }
        void StateText(hstring const& value);

        double ProgressPercent() const noexcept { return m_progressPercent; }
        void ProgressPercent(double value);

        bool IsDownloading() const noexcept { return m_isDownloading; }
        void IsDownloading(bool value);

        bool IsFailed() const noexcept { return m_isFailed; }
        void IsFailed(bool value);

        bool IsCompleted() const noexcept { return m_isCompleted; }
        void IsCompleted(bool value);

        winrt::Microsoft::UI::Xaml::Visibility ProgressVisibility() const noexcept;
        winrt::Microsoft::UI::Xaml::Visibility RetryVisibility() const noexcept;
        winrt::Microsoft::UI::Xaml::Visibility DoneVisibility() const noexcept;

        winrt::event_token PropertyChanged(winrt::Microsoft::UI::Xaml::Data::PropertyChangedEventHandler const& handler);
        void PropertyChanged(winrt::event_token const& token) noexcept { m_propertyChanged.remove(token); }

    private:
        void RaisePropertyChanged(std::wstring_view const& name);

        hstring m_id;
        hstring m_title;
        hstring m_subtitle;
        hstring m_stateText;
        double m_progressPercent = 0;
        bool m_isDownloading = false;
        bool m_isFailed = false;
        bool m_isCompleted = false;
        winrt::event<winrt::Microsoft::UI::Xaml::Data::PropertyChangedEventHandler> m_propertyChanged;
    };
}

namespace winrt::w_music::factory_implementation
{
    struct DownloadQueueItem : DownloadQueueItemT<DownloadQueueItem, implementation::DownloadQueueItem>
    {
    };
}
