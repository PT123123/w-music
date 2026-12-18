#include "pch.h"

#include "Views/LibraryPage.h"
#include "Views/LibraryPage.g.cpp"

#include "Services/AppPaths.h"
#include "Services/LibraryService.h"
#include "Services/Services.h"
#include "ViewModels/LibraryViewModel.h"
#include "ViewModels/PlayerViewModel.h"

using namespace winrt;
using namespace Windows::Foundation;
using namespace Windows::Foundation::Collections;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Controls::Primitives;

namespace winrt::w_music::implementation
{
    namespace
    {
        std::wstring Lower(std::wstring_view value)
        {
            std::wstring result(value);
            std::transform(result.begin(), result.end(), result.begin(), [](wchar_t c) {
                return static_cast<wchar_t>(towlower(c));
            });
            return result;
        }

        bool Contains(std::wstring_view haystack, std::wstring const& needle)
        {
            return Lower(haystack).find(needle) != std::wstring::npos;
        }
    } // namespace

    LibraryPage::LibraryPage()
    {
        InitializeComponent();

        Loaded({ this, &LibraryPage::OnLoaded });
        Unloaded({ this, &LibraryPage::OnUnloaded });
        PlaylistList().SelectionChanged({ this, &LibraryPage::OnPlaylistSelectionChanged });
        TrackList().ItemClick({ this, &LibraryPage::OnTrackItemClick });
        BackToLibraryButton().Click({ this, &LibraryPage::OnBackToLibraryClicked });
        NewPlaylistButton().Click({ this, &LibraryPage::OnNewPlaylistClicked });
        DeletePlaylistButton().Click({ this, &LibraryPage::OnDeletePlaylistClicked });
        PlayPlaylistButton().Click({ this, &LibraryPage::OnPlayClicked });
        AddFolderButton().Click({ this, &LibraryPage::OnAddFolderClick });
        RescanButton().Click({ this, &LibraryPage::OnRescanClick });
        ShuffleButton().Click({ this, &LibraryPage::OnShuffleClick });
        SearchBox().TextChanged({ this, &LibraryPage::OnSearchChanged });
        ViewAllChip().Click({ this, &LibraryPage::OnViewChipClick });
        ViewRecentChip().Click({ this, &LibraryPage::OnViewChipClick });
        ViewTopChip().Click({ this, &LibraryPage::OnViewChipClick });
    }

    winrt::w_music::LibraryViewModel LibraryPage::ViewModel() const
    {
        return wm::app::LibraryVm();
    }

    void LibraryPage::OnLoaded(Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
    {
        // 曲库在后台被扫描/导入时列表会变：跟着 view model 的通知重排一次，
        // 免得用户盯着一个旧快照。退订放在 Unloaded，页面没了就不再回调。
        if (!m_propertyToken)
        {
            auto weak = get_weak();
            m_propertyToken = wm::app::LibraryVm().PropertyChanged(
                [weak](winrt::Windows::Foundation::IInspectable const&,
                       winrt::Microsoft::UI::Xaml::Data::PropertyChangedEventArgs const& args)
                {
                    if (auto self = weak.get())
                    {
                        if (args.PropertyName() == L"TrackCount" || args.PropertyName() == L"StatusText")
                        {
                            self->ApplyView();
                        }
                    }
                });
        }
        ApplyView();
    }

    void LibraryPage::OnUnloaded(Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
    {
        if (m_propertyToken)
        {
            wm::app::LibraryVm().PropertyChanged(m_propertyToken);
            m_propertyToken = {};
        }
    }

    void LibraryPage::OnBackToLibraryClicked(Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
    {
        PlaylistList().SelectedIndex(-1);
        m_selectedPlaylist = nullptr;
        ApplyView();
    }

    void LibraryPage::OnPlaylistSelectionChanged(Windows::Foundation::IInspectable const&, SelectionChangedEventArgs const& args)
    {
        auto item = PlaylistList().SelectedItem().try_as<winrt::w_music::PlaylistItem>();
        if (item == nullptr)
        {
            return;
        }

        m_selectedPlaylist = item;
        wm::app::LibraryVm().OpenPlaylistAsync(item.Id());
        ApplyView();
    }

    void LibraryPage::OnViewChipClick(Windows::Foundation::IInspectable const& sender, RoutedEventArgs const&)
    {
        auto chip = sender.as<ToggleButton>();
        if (chip == nullptr)
        {
            return;
        }

        m_view = winrt::unbox_value<hstring>(chip.Tag());
        // 三枚胶囊里只有一枚是当前视图：点过的亮起来，其余两个灭掉。
        ViewAllChip().IsChecked(m_view == L"all");
        ViewRecentChip().IsChecked(m_view == L"recent");
        ViewTopChip().IsChecked(m_view == L"top");
        ApplyView();
    }

    void LibraryPage::OnSearchChanged(Windows::Foundation::IInspectable const& sender,
                                      AutoSuggestBoxTextChangedEventArgs const& args)
    {
        if (args.Reason() == AutoSuggestionBoxTextChangeReason::ProgrammaticChange)
        {
            return;
        }
        m_search = SearchBox().Text();
        ApplyView();
    }

    void LibraryPage::OnAddFolderClick(Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
    {
        wm::app::LibraryVm().AddFolderAsync();
    }

    void LibraryPage::OnRescanClick(Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
    {
        wm::app::LibraryVm().RescanAsync();
    }

    void LibraryPage::OnShuffleClick(Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
    {
        wm::app::LibraryVm().PlayRandom(20);
    }

    winrt::Windows::Foundation::Collections::IVector<winrt::w_music::TrackItem> LibraryPage::Scope() const
    {
        auto vm = wm::app::LibraryVm();
        if (m_selectedPlaylist != nullptr)
        {
            return vm.PlaylistTracks();
        }
        if (m_view == L"recent")
        {
            return vm.RecentTracks();
        }
        if (m_view == L"top")
        {
            return vm.TopTracks();
        }
        return vm.Tracks();
    }

    void LibraryPage::ApplyView()
    {
        auto scope = Scope();
        const auto needle = Lower(m_search);

        auto visible = winrt::single_threaded_vector<winrt::w_music::TrackItem>();
        for (auto const& track : scope)
        {
            if (needle.empty() ||
                Contains(track.Title(), needle) ||
                Contains(track.Artist(), needle) ||
                Contains(track.Album(), needle))
            {
                visible.Append(track);
            }
        }

        m_visible = visible;
        TrackList().ItemsSource(visible);

        UpdateScopeUi();
        UpdateCaptions(static_cast<std::uint32_t>(scope.Size()), static_cast<std::uint32_t>(visible.Size()));
        UpdateEmptyState(static_cast<std::uint32_t>(scope.Size()), static_cast<std::uint32_t>(visible.Size()));
    }

    void LibraryPage::UpdateCaptions(std::uint32_t scopeCount, std::uint32_t visibleCount)
    {
        // 副标题只说「这是什么」，不重复数字——数字统一沉在底栏那一行。
        if (m_selectedPlaylist != nullptr)
        {
            ListTitle().Text(m_selectedPlaylist.Name());
            ListSubtitle().Text(L"歌单");
        }
        else if (m_view == L"recent")
        {
            ListTitle().Text(L"最近添加");
            ListSubtitle().Text(L"本机曲库");
        }
        else if (m_view == L"top")
        {
            ListTitle().Text(L"常听");
            ListSubtitle().Text(L"本机曲库");
        }
        else
        {
            ListTitle().Text(L"全部音乐");
            ListSubtitle().Text(L"本机曲库");
        }

        // 播放键说什么，取决于它会放哪一批。
        if (!m_search.empty())
        {
            PlayButtonText().Text(L"播放这 " + std::to_wstring(visibleCount) + L" 首");
        }
        else if (m_selectedPlaylist != nullptr)
        {
            PlayButtonText().Text(L"播放歌单");
        }
        else if (m_view == L"recent")
        {
            PlayButtonText().Text(L"播放最近添加");
        }
        else if (m_view == L"top")
        {
            PlayButtonText().Text(L"播放常听");
        }
        else
        {
            PlayButtonText().Text(L"播放全部音乐");
        }

        if (m_search.empty())
        {
            CountText().Text(std::to_wstring(visibleCount) + L" 首");
        }
        else
        {
            CountText().Text(L"匹配 " + std::to_wstring(visibleCount) + L" 首 / 共 " + std::to_wstring(scopeCount) + L" 首");
        }
    }

    void LibraryPage::UpdateScopeUi()
    {
        // 看曲库时给三枚排法胶囊；看歌单时歌单里没有「全部/最近添加/常听」，
        // 所以换成一枚返回胶囊，两样东西占同一个位置。
        const bool inPlaylist = m_selectedPlaylist != nullptr;
        ViewChips().Visibility(inPlaylist ? Visibility::Collapsed : Visibility::Visible);
        BackToLibraryButton().Visibility(inPlaylist ? Visibility::Visible : Visibility::Collapsed);

        // 内置歌单删不掉：与其点了没反应，不如直接灰掉并说清为什么。
        const bool deletable = inPlaylist && !m_selectedPlaylist.IsBuiltIn();
        DeletePlaylistButton().IsEnabled(deletable);
        ToolTipService::SetToolTip(DeletePlaylistButton(),
            box_value(hstring{ deletable ? L"删掉左边选中的这个歌单" :
                                         L"先在左边选一个自己建的歌单（内置的两个删不掉）" }));
    }

    void LibraryPage::UpdateEmptyState(std::uint32_t scopeCount, std::uint32_t visibleCount)
    {
        if (visibleCount > 0)
        {
            EmptyPanel().Visibility(Visibility::Collapsed);
            return;
        }

        EmptyPanel().Visibility(Visibility::Visible);
        if (m_selectedPlaylist != nullptr)
        {
            EmptyTitle().Text(L"这个歌单还是空的");
            EmptyHint().Text(L"在「全部音乐」里找到歌，点行末的 + 号加进来。");
            EmptyActionButton().Visibility(Visibility::Collapsed);
        }
        else if (!m_search.empty())
        {
            EmptyTitle().Text(L"没有匹配的歌");
            EmptyHint().Text(L"换个关键词，或者清掉搜索框。");
            EmptyActionButton().Visibility(Visibility::Collapsed);
        }
        else if (scopeCount == 0)
        {
            EmptyTitle().Text(L"曲库还是空的");
            EmptyHint().Text(L"点「添加音乐文件夹」选一个本机音乐目录，扫完就能在这里挑歌。");
            EmptyActionButton().Visibility(Visibility::Visible);
        }
        else
        {
            EmptyTitle().Text(L"这一批还没有歌");
            EmptyHint().Text(L"换一种排法看看，或者重新扫描一次已添加的目录。");
            EmptyActionButton().Visibility(Visibility::Collapsed);
        }
    }

    void LibraryPage::OnTrackItemClick(Windows::Foundation::IInspectable const&, ItemClickEventArgs const& args)
    {
        wm::app::Diag("click track");
        try
        {
            auto track = args.ClickedItem().try_as<winrt::w_music::TrackItem>();
            if (track == nullptr)
            {
                return;
            }

            auto player = wm::app::Player();
            std::uint32_t index = 0;

            // 队列 = 当前屏幕上这一批（搜索过滤后的），所以连着点也是这一批的顺序。
            if (m_visible != nullptr)
            {
                m_visible.IndexOf(track, index);
                player.SetQueue(m_visible, static_cast<int32_t>(index));
            }

            player.PlayTrack(track);
        }
        catch (...)
        {
            wm::app::Diag("click track exception");
        }
    }

    void LibraryPage::OnPlayClicked(Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
    {
        // 播放的就是屏幕上这一批（搜索过滤后的），跟点行首时的队列一致。
        if (m_visible == nullptr || m_visible.Size() == 0)
        {
            return;
        }

        auto player = wm::app::Player();
        player.SetQueue(m_visible, 0);
        player.PlayTrack(m_visible.GetAt(0));
    }

    void LibraryPage::OnNewPlaylistClicked(Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
    {
        ShowNewPlaylistDialog();
    }

    winrt::fire_and_forget LibraryPage::ShowNewPlaylistDialog()
    {
        auto lifetime = get_strong();

        TextBox box;
        box.PlaceholderText(hstring{ L"歌单名称" });
        box.MinWidth(280);

        ContentDialog dialog;
        dialog.Title(box_value(L"新建歌单"));
        dialog.Content(box);
        dialog.PrimaryButtonText(hstring{ L"创建" });
        dialog.CloseButtonText(hstring{ L"取消" });
        dialog.XamlRoot(XamlRoot());

        if (co_await dialog.ShowAsync() != ContentDialogResult::Primary)
        {
            co_return;
        }

        const auto name = box.Text();
        if (!name.empty())
        {
            wm::app::LibraryVm().CreatePlaylist(name);
        }
    }

    void LibraryPage::OnDeletePlaylistClicked(Windows::Foundation::IInspectable const&, RoutedEventArgs const&)
    {
        if (m_selectedPlaylist == nullptr || m_selectedPlaylist.IsBuiltIn())
        {
            return; // built-in playlists are protected
        }

        wm::app::Library().DeletePlaylist(m_selectedPlaylist.Id());
        m_selectedPlaylist = nullptr;
        PlaylistList().SelectedIndex(-1);
        ApplyView();
    }

    void LibraryPage::OnFavoriteClick(Windows::Foundation::IInspectable const& sender, RoutedEventArgs const&)
    {
        auto button = sender.as<Button>();
        if (button.Tag() == nullptr)
        {
            return;
        }
        const auto id = winrt::unbox_value<hstring>(button.Tag());
        if (auto track = wm::app::Library().FindTrack(id))
        {
            wm::app::LibraryVm().ToggleFavorite(track);
        }
    }

    void LibraryPage::OnAddToPlaylistClick(Windows::Foundation::IInspectable const& sender, RoutedEventArgs const&)
    {
        auto button = sender.as<Button>();
        if (button.Tag() == nullptr)
        {
            return;
        }
        const auto id = winrt::unbox_value<hstring>(button.Tag());
        if (auto track = wm::app::Library().FindTrack(id))
        {
            ShowAddToPlaylistDialog(track);
        }
    }

    winrt::fire_and_forget LibraryPage::ShowAddToPlaylistDialog(winrt::w_music::TrackItem track)
    {
        auto lifetime = get_strong();

        ComboBox box;
        box.MinWidth(280);
        box.PlaceholderText(hstring{ L"选择歌单" });

        for (auto const& playlist : wm::app::LibraryVm().Playlists())
        {
            if (playlist.IsBuiltIn())
            {
                continue;
            }
            ComboBoxItem item;
            item.Content(box_value(playlist.Name()));
            item.Tag(box_value(playlist.Id()));
            box.Items().Append(item);
        }

        if (box.Items().Size() == 0)
        {
            ContentDialog tip;
            tip.Title(box_value(L"还没有歌单"));
            tip.Content(box_value(L"请先在左下角新建一个歌单。"));
            tip.CloseButtonText(hstring{ L"知道了" });
            tip.XamlRoot(XamlRoot());
            co_await tip.ShowAsync();
            co_return;
        }

        box.SelectedIndex(0);

        ContentDialog dialog;
        dialog.Title(box_value(L"添加到歌单"));
        dialog.Content(box);
        dialog.PrimaryButtonText(hstring{ L"添加" });
        dialog.CloseButtonText(hstring{ L"取消" });
        dialog.XamlRoot(XamlRoot());

        if (co_await dialog.ShowAsync() != ContentDialogResult::Primary)
        {
            co_return;
        }

        auto selected = box.SelectedItem().as<ComboBoxItem>();
        wm::app::Library().AddToPlaylist(winrt::unbox_value<hstring>(selected.Tag()), track.Id());
    }
}
