#include "pch.h"

#include <shellapi.h>

#include "Views/RecommendPage.h"
#include "Views/RecommendPage.g.cpp"

#include "Services/AppPaths.h"
#include "Services/DiscoverSettings.h"
#include "Services/RecommendService.h"
#include "Services/Services.h"
#include "ViewModels/RecommendViewModel.h"

using namespace winrt;
using namespace Windows::Foundation;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;

namespace winrt::w_music::implementation
{
    namespace
    {
        /// Opens |path| in the file manager. Returns false when the shell
        /// refused (missing path, no handler).
        bool OpenInFileManager(std::wstring const& path)
        {
            if (path.empty())
            {
                return false;
            }
            const auto rc = ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return reinterpret_cast<INT_PTR>(rc) > 32;
        }
    } // namespace

    RecommendPage::RecommendPage()
    {
        InitializeComponent();

        RefreshButton().Click([](auto&&, auto&&) { wm::app::RecommendVm().RefreshFeedAsync(); });
        ShuffleButton().Click([](auto&&, auto&&) { wm::app::RecommendVm().ShuffleFeedAsync(); });
        SimilarButton().Click([](auto&&, auto&&) { wm::app::RecommendVm().LoadSimilarNowAsync(); });
        AnalyzeButton().Click([](auto&&, auto&&) { wm::app::RecommendVm().AnalyzeLibraryAsync(); });
        ResetButton().Click([](auto&&, auto&&) { wm::app::RecommendVm().ResetTasteAsync(); });
        TextQueryButton().Click([this](auto&&, auto&&) { SubmitTextQuery(); });
        RecommendList().ItemClick({ this, &RecommendPage::OnItemClick });
    }

    winrt::w_music::RecommendViewModel RecommendPage::ViewModel() const
    {
        return wm::app::RecommendVm();
    }

    void RecommendPage::OnLoaded(IInspectable const&, RoutedEventArgs const&)
    {
        m_propertyToken = ViewModel().PropertyChanged({ this, &RecommendPage::OnViewModelPropertyChanged });
        RebuildChips();
        UpdateChipStyles();

        // 引擎这一格是设置 + 诊断：目录、状态、缓存路径一次看清，
        // 不用再去翻 %LOCALAPPDATA%\w-music\settings.json。
        m_fillingEngineUi = true;
        EngineDirBox().Text(wm::app::Recommend().RepoDir());
        PrewarmToggle().IsOn(wm::app::Settings().RecommendPrewarm());
        m_fillingEngineUi = false;
        UpdateEngineUi();

        // The view model initializes once per app run (guard inside); later
        // visits to this page just show the current state.
        wm::app::RecommendVm().InitializeAsync();
    }

    void RecommendPage::OnUnloaded(IInspectable const&, RoutedEventArgs const&)
    {
        ViewModel().PropertyChanged(m_propertyToken);
    }

    void RecommendPage::OnViewModelPropertyChanged(IInspectable const&,
                                                   Microsoft::UI::Xaml::Data::PropertyChangedEventArgs const& args)
    {
        if (args.PropertyName() == L"SelectedCategoryId")
        {
            UpdateChipStyles();
        }
        else if (args.PropertyName() == L"Categories")
        {
            // The engine re-lists categories after a library analysis: the
            // discovered ones are a function of the library.
            RebuildChips();
            UpdateChipStyles();
        }
        else if (args.PropertyName() == L"StatusText" || args.PropertyName() == L"BusyText" ||
                 args.PropertyName() == L"IsBusy")
        {
            // 引擎的生死都体现在这几条通知里，顺手把状态条刷一遍。
            UpdateEngineUi();
        }
    }

    std::wstring RecommendPage::EngineDirSource() const
    {
        wchar_t env[MAX_PATH]{};
        const DWORD len = GetEnvironmentVariableW(L"WMUSIC_RECOMMEND_DIR", env, MAX_PATH);
        if (len > 0 && len < MAX_PATH)
        {
            return L"环境变量 WMUSIC_RECOMMEND_DIR";
        }
        if (!wm::app::Settings().RecommendServerDir().empty())
        {
            return L"settings.json（界面里保存的）";
        }
        return L"默认位置（桌面\\music-recommend）";
    }

    void RecommendPage::UpdateEngineUi()
    {
        auto& engine = wm::app::Recommend();
        const auto stage = engine.CurrentStage();

        std::wstring shortState;
        std::wstring detail;
        switch (stage)
        {
        case wm::app::RecommendService::Stage::Ready:
            shortState = L"运行中";
            detail = L"引擎已就绪，监听 127.0.0.1:" + std::to_wstring(engine.Port()) +
                     L"（只监听本机，不联网）。";
            break;
        case wm::app::RecommendService::Stage::Starting:
            shortState = L"启动中";
            detail = L"引擎正在启动（冷启动要几秒），就绪后这一页会自动刷新。";
            break;
        case wm::app::RecommendService::Stage::Analyzing:
            shortState = L"正在分析曲库";
            detail = L"引擎正在提取曲库的音频特征（分钟级），这段时间新的推荐会排在后面。";
            break;
        default:
            shortState = L"未运行";
            detail = L"引擎现在没跑。点上面的推荐按钮时会自动拉起它（第一次启动要几秒）。";
            break;
        }

        EngineHeaderText().Text(L"推荐引擎 · " + shortState);
        EngineStateText().Text(detail);
        EngineSourceText().Text(L"目录来源：" + EngineDirSource());

        const auto error = std::wstring{ engine.LastError() };
        if (error.empty())
        {
            EngineErrorText().Text(L"");
            EngineErrorText().Visibility(Visibility::Collapsed);
        }
        else
        {
            EngineErrorText().Text(error + L"　先确认上面的目录里有 music-recommend 仓库，再点「重启引擎」。");
            EngineErrorText().Visibility(Visibility::Visible);
        }

        EnginePathText().Text(L"缓存文件：" + wm::app::RecommendCacheFilePath().wstring() +
                              L"　·　设置文件：" + wm::app::SettingsFilePath().wstring());
    }

    void RecommendPage::OnSaveEngineDirClick(winrt::Windows::Foundation::IInspectable const&,
                                             RoutedEventArgs const&)
    {
        // Trim the spaces a pasted path usually carries along.
        std::wstring dir{ EngineDirBox().Text() };
        while (!dir.empty() && (dir.front() == L' ' || dir.front() == L'"'))
        {
            dir.erase(dir.begin());
        }
        while (!dir.empty() && (dir.back() == L' ' || dir.back() == L'"'))
        {
            dir.pop_back();
        }

        if (dir.empty())
        {
            EngineErrorText().Text(L"目录不能为空。留空表示用默认位置（桌面\\music-recommend）。");
            EngineErrorText().Visibility(Visibility::Visible);
            return;
        }

        wm::app::Settings().RecommendServerDir(dir);
        UpdateEngineUi();
        EngineErrorText().Text(L"已保存。点「重启引擎」让新的目录立刻生效。");
        EngineErrorText().Visibility(Visibility::Visible);
    }

    void RecommendPage::OnOpenEngineDirClick(winrt::Windows::Foundation::IInspectable const&,
                                             RoutedEventArgs const&)
    {
        const auto dir = wm::app::Recommend().RepoDir();
        if (dir.empty())
        {
            EngineErrorText().Text(L"还没有可打开的目录，先在上面填一个。");
            EngineErrorText().Visibility(Visibility::Visible);
            return;
        }

        if (!OpenInFileManager(dir))
        {
            EngineErrorText().Text(L"打不开这个目录（路径不存在或没有权限）：" + dir);
            EngineErrorText().Visibility(Visibility::Visible);
            return;
        }
        EngineErrorText().Visibility(Visibility::Collapsed);
    }

    winrt::fire_and_forget RecommendPage::OnRestartEngineClick(winrt::Windows::Foundation::IInspectable const&,
                                                               RoutedEventArgs const&)
    {
        auto lifetime = get_strong();

        wm::app::Recommend().Shutdown();
        UpdateEngineUi();

        const auto error = co_await wm::app::Recommend().EnsureStartedAsync();
        co_await wm::app::ResumeOnUi();

        if (error.empty())
        {
            EngineErrorText().Visibility(Visibility::Collapsed);
        }
        else
        {
            EngineErrorText().Text(error + L"　先确认上面的目录里有 music-recommend 仓库。");
            EngineErrorText().Visibility(Visibility::Visible);
        }
        UpdateEngineUi();
    }

    void RecommendPage::OnPrewarmToggled(winrt::Windows::Foundation::IInspectable const& sender,
                                         Microsoft::UI::Xaml::RoutedEventArgs const&)
    {
        if (m_fillingEngineUi)
        {
            return;
        }
        // ToggleSwitch 的 Toggled 走 RoutedEventArgs，开没开得问控件自己。
        auto toggle = sender.try_as<ToggleSwitch>();
        if (toggle == nullptr)
        {
            return;
        }
        wm::app::Settings().RecommendPrewarm(toggle.IsOn());
    }

    Button RecommendPage::MakeChip(winrt::w_music::CategoryItem const& category) const
    {
        Button chip;
        chip.Tag(category);
        chip.Padding(ThicknessHelper::FromLengths(14, 6, 14, 6));
        chip.CornerRadius(CornerRadiusHelper::FromUniformRadius(15));
        chip.Margin(ThicknessHelper::FromLengths(0, 0, 8, 8));
        chip.FontSize(13);

        std::wstring label{ category.Label() };
        if (!category.SupportText().empty())
        {
            label += L" · " + std::wstring{ category.SupportText() };
        }
        if (category.HasNote())
        {
            ToolTipService::SetToolTip(chip, box_value(hstring{ category.Note() }));
        }
        // Content is a plain string: the label is short and the chip needs no
        // template of its own.
        chip.Content(box_value(hstring{ label }));

        auto const categoryCopy = category;
        chip.Click([categoryCopy](IInspectable const&, RoutedEventArgs const&)
            {
                wm::app::Diag("rec chip click id=" + wm::app::Utf8(std::wstring{ categoryCopy.Id() }));
                wm::app::RecommendVm().SelectCategoryAsync(categoryCopy);
            });
        return chip;
    }

    void RecommendPage::RebuildChips()
    {
        auto const& panelPreset = PresetChips().Children();
        auto const& panelAuto = AutoChips().Children();
        panelPreset.Clear();
        panelAuto.Clear();
        int discovered = 0;
        for (auto const& category : ViewModel().Categories())
        {
            if (category.IsDiscovered())
            {
                panelAuto.Append(MakeChip(category));
                ++discovered;
            }
            else
            {
                panelPreset.Append(MakeChip(category));
            }
        }
        // Keep the row when the engine explained why it produced none -- the
        // "too small to cluster honestly" line is the useful half of a failed
        // discovery, not something to collapse away.
        bool const hasCaption = !std::wstring{ ViewModel().DiscoveryText() }.empty();
        AutoCategorySection().Visibility(discovered > 0 || hasCaption
            ? Visibility::Visible
            : Visibility::Collapsed);
    }

    void RecommendPage::SubmitTextQuery()
    {
        wm::app::RecommendVm().SearchByTextAsync(TextQueryBox().Text());
    }

    void RecommendPage::OnTextQueryKeyDown(IInspectable const&, Input::KeyRoutedEventArgs const& args)
    {
        if (args.Key() == Windows::System::VirtualKey::Enter)
        {
            SubmitTextQuery();
            args.Handled(true);
        }
    }

    void RecommendPage::OnLikeClick(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto item = ItemOf(sender).try_as<winrt::w_music::RecommendItem>())
        {
            wm::app::RecommendVm().LikeItem(item);
        }
    }

    void RecommendPage::OnDislikeClick(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto item = ItemOf(sender).try_as<winrt::w_music::RecommendItem>())
        {
            wm::app::RecommendVm().DislikeItem(item);
        }
    }

    void RecommendPage::OnItemClick(IInspectable const&, ItemClickEventArgs const& args)
    {
        if (auto item = args.ClickedItem().try_as<winrt::w_music::RecommendItem>())
        {
            wm::app::RecommendVm().PlayItem(item);
        }
    }

    winrt::Windows::Foundation::IInspectable RecommendPage::ItemOf(IInspectable const& sender)
    {
        // Buttons inside a DataTemplate carry the bound row as DataContext.
        if (auto element = sender.try_as<FrameworkElement>())
        {
            return element.DataContext();
        }
        return nullptr;
    }

    void RecommendPage::UpdateChipStyles()
    {
        std::wstring const selected{ ViewModel().SelectedCategoryId() };

        // WmAccentBrush lives in the app-level theme dictionaries (not the
        // root resources); grab the shared instance so theme changes keep
        // applying to the chips as well.
        Media::Brush accentBrush{ nullptr };
        auto resources = Application::Current().Resources();
        for (wchar_t const* key : { L"Dark", L"Light" })
        {
            auto const dictionaryKey = box_value(hstring{ key });
            if (!resources.ThemeDictionaries().HasKey(dictionaryKey))
            {
                continue;
            }
            auto dictionary = resources.ThemeDictionaries().Lookup(dictionaryKey).try_as<ResourceDictionary>();
            if (dictionary == nullptr)
            {
                continue;
            }
            auto const brushKey = box_value(hstring{ L"WmAccentBrush" });
            if (dictionary.HasKey(brushKey))
            {
                accentBrush = dictionary.Lookup(brushKey).try_as<Media::SolidColorBrush>();
            }
            if (accentBrush != nullptr)
            {
                break;
            }
        }

        // 本地 null 会压掉样式里的默认前景色，文字会变成"看不见"——所以未选中
        // 态也给显式画刷（与发现页搜索框同一档玻璃感），不用 nullptr 回退。
        Media::Brush const idleBackground = Media::SolidColorBrush{ Windows::UI::Color{ 0x26, 0xFF, 0xFF, 0xFF } };
        Media::Brush const idleForeground = Media::SolidColorBrush{ Windows::UI::Colors::White() };

        auto styleChip = [&](Button const& button)
        {
            auto const category = button.Tag().try_as<winrt::w_music::CategoryItem>();
            if (category != nullptr && std::wstring{ category.Id() } == selected && accentBrush != nullptr)
            {
                button.Background(accentBrush);
                button.Foreground(Media::SolidColorBrush{ Windows::UI::Colors::White() });
            }
            else
            {
                button.Background(idleBackground);
                button.Foreground(idleForeground);
            }
        };

        for (auto const& child : PresetChips().Children())
        {
            if (auto button = child.try_as<Button>())
            {
                styleChip(button);
            }
        }
        for (auto const& child : AutoChips().Children())
        {
            if (auto button = child.try_as<Button>())
            {
                styleChip(button);
            }
        }
    }
}
