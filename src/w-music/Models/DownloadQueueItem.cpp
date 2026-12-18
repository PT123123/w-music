#include "pch.h"

#include "DownloadQueueItem.h"
#include "DownloadQueueItem.g.cpp"

#include "Services/AppPaths.h"

namespace winrt::w_music::implementation
{
    void DownloadQueueItem::RaisePropertyChanged(std::wstring_view const& name)
    {
        if (!wm::app::UiThread())
        {
            wm::app::PostToUi([strong = get_strong(), text = std::wstring{ name }] {
                strong->RaisePropertyChanged(text);
            });
            return;
        }
        m_propertyChanged(*this, winrt::Microsoft::UI::Xaml::Data::PropertyChangedEventArgs{ hstring{ name } });
    }

    void DownloadQueueItem::Id(hstring const& value)
    {
        if (m_id != value) { m_id = value; RaisePropertyChanged(L"Id"); }
    }

    void DownloadQueueItem::Title(hstring const& value)
    {
        if (m_title != value) { m_title = value; RaisePropertyChanged(L"Title"); }
    }

    void DownloadQueueItem::Subtitle(hstring const& value)
    {
        if (m_subtitle != value) { m_subtitle = value; RaisePropertyChanged(L"Subtitle"); }
    }

    void DownloadQueueItem::StateText(hstring const& value)
    {
        if (m_stateText != value) { m_stateText = value; RaisePropertyChanged(L"StateText"); }
    }

    void DownloadQueueItem::ProgressPercent(double value)
    {
        if (m_progressPercent != value)
        {
            m_progressPercent = value;
            RaisePropertyChanged(L"ProgressPercent");
        }
    }

    void DownloadQueueItem::IsDownloading(bool value)
    {
        if (m_isDownloading != value)
        {
            m_isDownloading = value;
            RaisePropertyChanged(L"IsDownloading");
            RaisePropertyChanged(L"ProgressVisibility");
        }
    }

    void DownloadQueueItem::IsFailed(bool value)
    {
        if (m_isFailed != value)
        {
            m_isFailed = value;
            RaisePropertyChanged(L"IsFailed");
            RaisePropertyChanged(L"RetryVisibility");
        }
    }

    void DownloadQueueItem::IsCompleted(bool value)
    {
        if (m_isCompleted != value)
        {
            m_isCompleted = value;
            RaisePropertyChanged(L"IsCompleted");
            RaisePropertyChanged(L"DoneVisibility");
        }
    }

    winrt::Microsoft::UI::Xaml::Visibility DownloadQueueItem::ProgressVisibility() const noexcept
    {
        return m_isDownloading
            ? winrt::Microsoft::UI::Xaml::Visibility::Visible
            : winrt::Microsoft::UI::Xaml::Visibility::Collapsed;
    }

    winrt::Microsoft::UI::Xaml::Visibility DownloadQueueItem::RetryVisibility() const noexcept
    {
        return m_isFailed
            ? winrt::Microsoft::UI::Xaml::Visibility::Visible
            : winrt::Microsoft::UI::Xaml::Visibility::Collapsed;
    }

    winrt::Microsoft::UI::Xaml::Visibility DownloadQueueItem::DoneVisibility() const noexcept
    {
        return m_isCompleted
            ? winrt::Microsoft::UI::Xaml::Visibility::Visible
            : winrt::Microsoft::UI::Xaml::Visibility::Collapsed;
    }

    winrt::event_token DownloadQueueItem::PropertyChanged(winrt::Microsoft::UI::Xaml::Data::PropertyChangedEventHandler const& handler)
    {
        return m_propertyChanged.add(handler);
    }
}
