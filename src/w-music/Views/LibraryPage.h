#pragma once

#include "LibraryPage.g.h"

namespace winrt::w_music::implementation
{
    struct LibraryPage : LibraryPageT<LibraryPage>
    {
        LibraryPage();

        winrt::w_music::LibraryViewModel ViewModel() const;

        /// XAML 里挂的处理器必须是 public：生成的 LibraryPage.xaml.g.hpp 和
        /// w_music.h 都从外面调它们（private 成员外部够不着）。模板里的
        /// OnFavoriteClick / OnAddToPlaylistClick 还要进 runtimeclass 元数据
        /// （见 LibraryPage.idl），所以它们是投影出来的方法。
        void OnFavoriteClick(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);
        void OnAddToPlaylistClick(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);
        void OnAddFolderClick(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);
        void OnRescanClick(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);
        void OnShuffleClick(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);
        void OnSearchChanged(winrt::Windows::Foundation::IInspectable const& sender,
                             winrt::Microsoft::UI::Xaml::Controls::AutoSuggestBoxTextChangedEventArgs const& args);
        void OnViewChipClick(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);
        void OnPlayClicked(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);

    private:
        void OnLoaded(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);
        void OnUnloaded(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);
        void OnBackToLibraryClicked(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);
        void OnNewPlaylistClicked(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);
        void OnDeletePlaylistClicked(winrt::Windows::Foundation::IInspectable const& sender, winrt::Microsoft::UI::Xaml::RoutedEventArgs const& args);
        void OnPlaylistSelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                        winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& args);
        void OnTrackItemClick(winrt::Windows::Foundation::IInspectable const& sender,
                              winrt::Microsoft::UI::Xaml::Controls::ItemClickEventArgs const& args);

        /// Rebuilds the visible list from (scope, view, search) and refreshes
        /// every caption around it. One place decides what the page shows.
        void ApplyView();
        /// The rows the current scope offers (before the search filter).
        winrt::Windows::Foundation::Collections::IVector<winrt::w_music::TrackItem> Scope() const;
        void UpdateCaptions(std::uint32_t scopeCount, std::uint32_t visibleCount);
        void UpdateEmptyState(std::uint32_t scopeCount, std::uint32_t visibleCount);
        /// 曲库视图给三枚排法胶囊，歌单视图换成一枚返回胶囊。
        void UpdateScopeUi();

        winrt::fire_and_forget ShowNewPlaylistDialog();
        /// By value: this is fire-and-forget and the caller is a plain event
        /// handler, so a reference parameter would dangle after the first await.
        winrt::fire_and_forget ShowAddToPlaylistDialog(winrt::w_music::TrackItem track);

        winrt::w_music::PlaylistItem m_selectedPlaylist{ nullptr };
        winrt::Windows::Foundation::Collections::IVector<winrt::w_music::TrackItem> m_visible{ nullptr };
        /// Subscription to the library view model, dropped again on Unloaded.
        winrt::event_token m_propertyToken{};
        /// "all" / "recent" / "top" -- the three ways the whole library is listed.
        std::wstring m_view{ L"all" };
        std::wstring m_search;
    };
}

namespace winrt::w_music::factory_implementation
{
    struct LibraryPage : LibraryPageT<LibraryPage, implementation::LibraryPage>
    {
    };
}
