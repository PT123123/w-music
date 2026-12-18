#include "pch.h"

#include "Services/RecommendService.h"

#include "Services/AppPaths.h"
#include "Services/DiscoverSettings.h"

#include <shlobj.h>

using namespace winrt;
using namespace Windows::Foundation;
using namespace Windows::Foundation::Collections;
using namespace Windows::Web::Http;

namespace wm::app
{
    namespace
    {
        /// Startup budget: uvicorn + librosa imports take a handful of seconds;
        /// 45 s leaves headroom for slower disks.
        constexpr int StartPolls = 90;
        constexpr std::chrono::milliseconds PollInterval{ 500 };

        /// The engine's README recommends --workers 6 for real libraries.
        constexpr int ScanWorkers = 6;

        /// Whole-library per-track analysis runs in installments: after every
        /// |AnalyzeBatchSize| tracks the stage drops back to Ready for
        /// |AnalyzeBatchPause| so feed refills / structure fetches can squeeze
        /// through, and the wait is never one endless block.
        constexpr std::size_t AnalyzeBatchSize = 8;
        constexpr std::chrono::milliseconds AnalyzeBatchPause{ 2000 };

        /// Unix milliseconds -- what the disk cache timestamps its entries with.
        std::int64_t NowMs()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
        }

        /// Cache keys for the two answers that are not per-query lists.
        constexpr wchar_t const* kChipsKey = L"chips";
        constexpr wchar_t const* kDiscoveryKey = L"discovery";

        /// "刚刚 / 12 分钟前 / 3 小时前 / 2 天前" -- how stale the painted list is.
        std::wstring CacheAgeText(std::int64_t fetchedAt, std::int64_t now)
        {
            std::int64_t const ageMs = now - fetchedAt;
            if (ageMs < 60'000)
            {
                return L"刚刚";
            }
            std::int64_t const minutes = ageMs / 60'000;
            if (minutes < 60)
            {
                return std::to_wstring(minutes) + L" 分钟前";
            }
            std::int64_t const hours = minutes / 60;
            if (hours < 24)
            {
                return std::to_wstring(hours) + L" 小时前";
            }
            return std::to_wstring(hours / 24) + L" 天前";
        }

        hstring Wide(std::string const& utf8)
        {
            return hstring{ Utf16(utf8) };
        }

        /// "C:\a\b\歌名.wav" -> "歌名" (used when a file has no tags and the
        /// engine correctly refuses to invent a title).
        hstring FileNameStem(std::string const& utf8Path)
        {
            auto const slash = utf8Path.find_last_of("/\\");
            std::string name = slash == std::string::npos ? utf8Path : utf8Path.substr(slash + 1);
            auto const dot = name.find_last_of('.');
            if (dot != std::string::npos)
            {
                name.resize(dot);
            }
            return Wide(name);
        }

        int IntOf(wm::core::json::Value const* value)
        {
            return value != nullptr ? static_cast<int>(value->asInt()) : 0;
        }

        /// Chinese for the hard-filter names the engine can only estimate.
        /// Unknown keys pass through verbatim -- better a raw identifier than
        /// a silent guess about a condition we do not know.
        std::wstring FilterLabel(std::string const& key)
        {
            if (key == "instrumental") return L"纯音乐 / 无人声";
            if (key == "has_vocal") return L"有人声";
            if (key == "language_is") return L"语种";
            if (key == "genre_is") return L"曲风";
            return Utf16(key);
        }

        std::wstring UnmatchedReason(std::string const& reason)
        {
            if (reason == "unrecognized-descriptor") return L"没有任何本地音频测量能支撑这个词";
            if (reason == "no-language-tag-in-library") return L"曲库里没有语种标签可比对";
            if (reason == "no-genre-tag-in-library") return L"曲库里没有曲风标签可比对";
            return Utf16(reason);
        }

        /// Joined string array, or "" when absent / empty.
        std::wstring JoinStrings(wm::core::json::Value const* array)
        {
            std::wstring text;
            if (array == nullptr || !array->isArray())
            {
                return text;
            }
            for (auto const& entry : array->asArray())
            {
                if (!text.empty())
                {
                    text += L"、";
                }
                text += Utf16(entry.asString());
            }
            return text;
        }
    } // namespace

    RecommendService::RecommendService()
    {
        m_http = HttpClient{};
        // No explicit timeout: Windows.Web.Http has none and requests live as
        // long as the connection does, which is exactly what the minutes-long
        // /v1/library/scan needs. A dead engine surfaces as a faulted request.

        std::string error;
        m_cache.Load(Utf8(CachePath()), &error);
        Diag("rec cache loaded n=" + std::to_string(m_cache.Size()) +
             (error.empty() ? std::string{} : " err=" + error));
    }

    RecommendService::~RecommendService()
    {
        Shutdown();
    }

    std::wstring RecommendService::DefaultRepoDir()
    {
        // Resolved at runtime so the default is not tied to one user name.
        wchar_t* known = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &known)) && known)
        {
            std::wstring dir{ known };
            CoTaskMemFree(known);
            return dir + L"\\music-recommend";
        }
        return {};
    }

    std::wstring RecommendService::RepoDir() const
    {
        // 1) explicit env override  2) settings.json  3) default location
        wchar_t env[MAX_PATH]{};
        const DWORD len = GetEnvironmentVariableW(L"WMUSIC_RECOMMEND_DIR", env, MAX_PATH);
        if (len > 0 && len < MAX_PATH)
        {
            return env;
        }
        std::wstring configured = Settings().RecommendServerDir();
        if (!configured.empty())
        {
            return configured;
        }
        return DefaultRepoDir();
    }

    unsigned short RecommendService::Port() const
    {
        return Settings().RecommendServerPort();
    }

    std::wstring RecommendService::BaseUri() const
    {
        return L"http://127.0.0.1:" + std::to_wstring(Port());
    }

    // -----------------------------------------------------------------------
    // disk cache
    // -----------------------------------------------------------------------

    std::wstring RecommendService::CachePath() const
    {
        return wm::app::RecommendCacheFilePath().wstring();
    }

    std::string RecommendService::Fingerprint() const
    {
        // The engine's categories and rankings are a function of the analyzed
        // library, so an answer may only be painted over the library it was
        // computed for. "lib:-1" (library size never reported) is deliberately
        // its own namespace: those entries just never get served.
        return "lib:" + std::to_string(m_librarySize.load());
    }

    std::wstring RecommendService::MakeKey(Answer kind, hstring const& id, int32_t limit) const
    {
        wchar_t const* prefix = kind == Answer::Feed ? L"feed:"
                              : kind == Answer::Category ? L"cat:"
                                                         : L"text:";
        return std::wstring{ prefix } + std::wstring{ id } + L":" + std::to_wstring(limit);
    }

    void RecommendService::CachePut(std::wstring_view key, std::wstring_view jsonText)
    {
        if (key.empty() || jsonText.empty())
        {
            return;
        }
        std::lock_guard lock{ m_cacheMutex };
        m_cache.Put(Utf8(key), Fingerprint(), Utf8(jsonText), NowMs());
        EnsureDataDirectory();
        std::string error;
        if (!m_cache.Save(Utf8(CachePath()), &error))
        {
            // A cache we cannot write is a page that paints slowly, not a page
            // that breaks: the live request already returned its answer.
            Diag(std::string{ "rec cache save failed: " } + error);
        }
    }

    bool RecommendService::CacheLookup(std::wstring const& key, std::int64_t maxAgeMs,
                                       std::wstring& payloadOut, std::int64_t& fetchedAtOut) const
    {
        payloadOut.clear();
        fetchedAtOut = 0;
        if (key.empty())
        {
            return false;
        }
        std::lock_guard lock{ m_cacheMutex };
        auto const* entry = m_cache.Find(Utf8(key), Fingerprint(), NowMs(), maxAgeMs);
        if (entry == nullptr)
        {
            return false;
        }
        // Copy under the lock: a background refresh may evict this entry at any
        // time, and RecommendCache hands out pointers into its own map.
        payloadOut = Utf16(entry->payload);
        fetchedAtOut = entry->fetchedAt;
        return true;
    }

    void RecommendService::SetLibrarySize(int32_t trackCount)
    {
        m_librarySize = trackCount;
    }

    void RecommendService::InvalidateCache()
    {
        {
            std::lock_guard lock{ m_timelineMutex };
            // 分析曲库之后，内存里那些曲线描述的是旧算法的分段，不能接着画。
            m_timelines.clear();
        }
        std::lock_guard lock{ m_cacheMutex };
        m_cache.Clear();
        EnsureDataDirectory();
        std::string error;
        if (!m_cache.Save(Utf8(CachePath()), &error))
        {
            Diag(std::string{ "rec cache clear failed: " } + error);
        }
    }

    // -----------------------------------------------------------------------
    // per-track structure timeline (GET /v1/analysis)
    // -----------------------------------------------------------------------

    namespace
    {
        /// Percent-encode one query value. A library path carries spaces,
        /// backslashes and Chinese file names, and Windows.Web.Http hands the
        /// query string to the socket exactly as it was given to it.
        std::wstring EncodeQuery(std::wstring_view value)
        {
            static wchar_t const* kHex = L"0123456789ABCDEF";
            std::string const utf8 = Utf8(value);
            std::wstring out;
            out.reserve(utf8.size());
            for (unsigned char const c : utf8)
            {
                if (isalnum(c) != 0 || c == '-' || c == '.' || c == '_' || c == '~')
                {
                    out += static_cast<wchar_t>(c);
                }
                else
                {
                    out += L'%';
                    out += kHex[(c >> 4) & 0xFu];
                    out += kHex[c & 0xFu];
                }
            }
            return out;
        }

        double NumOf(wm::core::json::Value const* value)
        {
            return value != nullptr && value->isNumber() ? value->asNumber() : 0.0;
        }

        double ConfOf(wm::core::json::Value const* value)
        {
            return std::clamp(NumOf(value), 0.0, 1.0);
        }

        std::wstring TextOf(wm::core::json::Value const* value, wchar_t const* fallback)
        {
            return value != nullptr && value->isString() ? std::wstring{ Utf16(value->asString()) }
                                                         : std::wstring{ fallback };
        }

        bool BoolOf(wm::core::json::Value const* value)
        {
            if (value == nullptr)
            {
                return false;
            }
            return value->isBool() ? value->asBool() : value->asNumber() != 0.0;
        }

        /// 界面真的印出来的那些代理量，需要引擎自己那句「它实际测的是什么」。
        /// 没在界面上出现的字段就别拿注解占地方。
        char const* const kNotedFields[] = {
            "onset_density", "vocal_ratio", "vocal_gender", "bass_energy_ratio",
            "drum_energy_ratio", "segment_type_sequence", "energy_curve", "confidence",
        };

        /// The engine only ever indexes .mp3/.wav (flac etc. stay w-music-only),
        /// so per-track indexing must not even try the other extensions.
        bool EngineSupportedAudio(std::wstring const& path)
        {
            auto const dot = path.find_last_of(L'.');
            if (dot == std::wstring::npos)
            {
                return false;
            }
            std::wstring ext = path.substr(dot);
            std::transform(ext.begin(), ext.end(), ext.begin(),
                           [](wchar_t c) { return static_cast<wchar_t>(::towlower(c)); });
            return ext == L".mp3" || ext == L".wav";
        }

        /// 文件名去掉目录和扩展名：进度行上只显示《歌名》，别把整条路径糊上去。
        std::wstring TrackDisplayName(std::wstring const& path)
        {
            auto const slash = path.find_last_of(L"\\/");
            std::wstring name = slash == std::wstring::npos ? path : path.substr(slash + 1);
            auto const dot = name.find_last_of(L'.');
            if (dot != std::wstring::npos)
            {
                name.resize(dot);
            }
            return name;
        }

        /// 引擎里是否已经有这首歌的当前版本全曲分析：GET /v1/analysis 只读库，
        /// 有 dynamics 全曲曲线且不是旧版（stale）就算数。
        bool HasFullCurve(wm::core::json::Value const& parsed)
        {
            if (auto const* stale = parsed.Find("stale"); stale != nullptr && BoolOf(stale))
            {
                return false;
            }
            auto const* dyn = parsed.Find("dynamics");
            if (dyn == nullptr)
            {
                return false;
            }
            auto const* times = dyn->Find("time_seconds");
            auto const* norm = dyn->Find("rms_norm");
            return times != nullptr && times->isArray() && !times->asArray().empty() &&
                   norm != nullptr && norm->isArray() && !norm->asArray().empty();
        }

        /// 通用曲线数组解析：逐点校验（有限值、时间不倒退），坏点标 valid=false
        /// 交给画图跳过（不补零——零可能是真实测量值），大半都坏的曲线整条丢。
        bool ParseCurvePoints(wm::core::json::Value const& c, wm::app::AnalysisCurve& out)
        {
            auto const* ts = c.Find("time_seconds");
            auto const* vs = c.Find("values");
            if (ts == nullptr || !ts->isArray() || vs == nullptr || !vs->isArray())
            {
                return false;
            }
            auto const& ta = ts->asArray();
            auto const& va = vs->asArray();
            std::size_t const n = std::min(ta.size(), va.size());
            if (n < 2)
            {
                return false;
            }
            out.times.reserve(n);
            out.values.reserve(n);
            out.valid.assign(n, true);
            double last = -1e300;
            std::size_t good = 0;
            for (std::size_t i = 0; i < n; ++i)
            {
                double const t = ta[i].isNumber() ? ta[i].asNumber() : std::numeric_limits<double>::quiet_NaN();
                double const v = va[i].isNumber() ? va[i].asNumber() : std::numeric_limits<double>::quiet_NaN();
                bool const ok = std::isfinite(t) && std::isfinite(v) && t >= last;
                out.valid[i] = ok;
                if (ok)
                {
                    last = t;
                    ++good;
                }
                out.times.push_back(t);
                out.values.push_back(v);
            }
            return good * 2 >= n;
        }

        /// 旧引擎回答（analysis_version 3 及更早）没有 curves 块：从 legacy
        /// dynamics 字段合成同一套曲线，老数据也能在界面上切换显示。
        void LegacyCurves(wm::core::json::Value const& parsed, TrackTimeline& tl)
        {
            auto const* dyn = parsed.Find("dynamics");
            if (dyn == nullptr)
            {
                return;
            }
            double const interval = tl.curveInterval > 0.0 ? tl.curveInterval : 0.5;
            std::vector<double> ts;
            if (auto const* times = dyn->Find("time_seconds"); times != nullptr && times->isArray())
            {
                for (auto const& v : times->asArray())
                {
                    if (v.isNumber())
                    {
                        ts.push_back(v.asNumber());
                    }
                }
            }
            if (ts.size() < 2)
            {
                for (double t = interval * 0.5; t < tl.duration; t += interval)
                {
                    ts.push_back(t);
                }
            }
            if (ts.size() < 2)
            {
                return;
            }
            auto build = [&](char const* key, wchar_t const* id, wchar_t const* unit, wchar_t const* meaning)
            {
                auto const* arr = dyn->Find(key);
                if (arr == nullptr || !arr->isArray() || arr->asArray().size() != ts.size())
                {
                    return;
                }
                AnalysisCurve c;
                c.id = id;
                c.unit = unit;
                c.meaning = meaning;
                c.scope = L"full_track";
                c.times = ts;
                c.values.reserve(arr->asArray().size());
                c.valid.assign(arr->asArray().size(), true);
                for (auto const& v : arr->asArray())
                {
                    c.values.push_back(v.isNumber() ? v.asNumber() : 0.0);
                }
                tl.curves.push_back(std::move(c));
            };
            build("rms_db", L"level_db", L"dBFS", L"短时电平 RMS（dBFS），不是感知响度 LUFS");
            build("onset_density", L"onset_activity", L"activity_proxy", L"onset 包络积分代理量（旧约定包络），不是起音次数");
            build("low_band_energy", L"low_band_ratio", L"ratio 0..1", L"20-250 Hz 功率占比；不等于 bass 乐器");
            build("spectral_brightness", L"spectral_brightness", L"Hz", L"功率加权频率质心");
            build("arrangement_change", L"spectral_flux", L"normalized 0..1", L"谱流：帧间正变化占比；只说明音色在变");
        }
    } // namespace

    TrackTimeline RecommendService::ParseTimeline(std::wstring_view jsonText, std::wstring filePath,
                                                  hstring const& engineError)
    {
        TrackTimeline tl;
        tl.filePath = std::move(filePath);

        if (jsonText.empty())
        {
            // 引擎在跑但库里没有这首（GET /v1/analysis 的 404 detail 是
            // "file_path not indexed: ..." / "track not found"）：这不是连接
            // 故障，是「还没分析过」，把引擎的原始报错换成可操作的指引。
            std::wstring const error{ engineError };
            if (error.find(L"not indexed") != std::wstring::npos ||
                error.find(L"track not found") != std::wstring::npos)
            {
                tl.note = L"这首歌还没有结构分析数据。点上面「生成分析」，引擎只分析当前这一首（几秒到十几秒）。";
            }
            else
            {
                // The handshake/HTTP reason is more specific than our guess, so use
                // it when there is one.
                tl.note = error.empty()
                    ? std::wstring{ L"引擎没有这首歌的分析（文件不在曲库里，或还没分析）。" }
                    : error;
            }
            return tl;
        }

        auto parsed = wm::core::json::Parse(Utf8(jsonText));
        if (!parsed)
        {
            tl.note = L"引擎的结构分析回答读不懂。";
            return tl;
        }

        tl.duration = NumOf(parsed->Find("duration_seconds"));
        if (auto const* stale = parsed->Find("stale"); stale != nullptr)
        {
            tl.stale = stale->asBool();
        }
        // 同一份回答里的 track_id 是下一次请求（拿标量列）的钥匙。
        tl.analysis.engineTrackId = TextOf(parsed->Find("track_id"), L"");
        tl.analysis.scope = TextOf(parsed->Find("analysis_scope"), L"");
        tl.analysis.fullTrack = tl.analysis.scope == L"full_track";

        // The engine's own second grid is the only curve worth drawing: the
        // legacy 64-value energy_curve has no time axis and cannot be placed
        // on a timeline at all.
        if (auto const* dyn = parsed->Find("dynamics"); dyn != nullptr)
        {
            auto const* times = dyn->Find("time_seconds");
            auto const* norm = dyn->Find("rms_norm");
            if (times != nullptr && times->isArray() && norm != nullptr && norm->isArray())
            {
                auto const& ts = times->asArray();
                auto const& rs = norm->asArray();
                std::size_t const n = std::min(ts.size(), rs.size());
                tl.curveTimes.reserve(n);
                tl.curve.reserve(n);
                for (std::size_t i = 0; i < n; ++i)
                {
                    tl.curveTimes.push_back(ts[i].asNumber());
                    tl.curve.push_back(std::clamp(rs[i].asNumber(), 0.0, 1.0));
                }
            }
            // 曲线的尺度由引擎自己声明：单位、平均电平、电平范围、每格几秒，
            // 以及「这个代理量不是什么」那几句注解——界面照抄，不另猜尺度。
            if (auto const* meta = dyn->Find("meta"); meta != nullptr && meta->isObject())
            {
                tl.levelMeanDb = NumOf(meta->Find("level_mean_db"));
                tl.levelRangeDb = NumOf(meta->Find("level_range_db"));
                tl.curveInterval = NumOf(meta->Find("interval_seconds"));
                tl.curveUnit = TextOf(meta->Find("rms_db_unit"), L"");
                if (auto const* notes = meta->Find("notes"); notes != nullptr && notes->isArray())
                {
                    for (auto const& row : notes->asArray())
                    {
                        if (row.isString() && !row.asString().empty())
                        {
                            tl.curveNotes.push_back(Utf16(row.asString()));
                        }
                    }
                }
            }
            // 事件的时间戳只有全曲分析才配放进全曲时间轴：旧版行带的是最响的 45 秒
            // 窗口里的相对偏移（实测本机旧行 8 段铺在 0–45 秒，而 duration_seconds 是
            // 190 秒），画到全曲轴上就是把窗口的形状冒充成这首歌的形状。
            if (auto const* evs = dyn->Find("events");
                tl.analysis.fullTrack && evs != nullptr && evs->isArray())
            {
                for (auto const& row : evs->asArray())
                {
                    DynamicsEvent ev;
                    ev.time = NumOf(row.Find("time"));
                    ev.type = TextOf(row.Find("type"), L"");
                    ev.confidence = ConfOf(row.Find("confidence"));
                    if (auto const* why = row.Find("evidence"); why != nullptr && why->isArray())
                    {
                        bool first = true;
                        for (auto const& w : why->asArray())
                        {
                            if (!w.isString())
                            {
                                continue;
                            }
                            ev.evidence += (first ? L"" : L" · ");
                            ev.evidence += Utf16(w.asString());
                            first = false;
                        }
                    }
                    if (!ev.type.empty())
                    {
                        tl.events.push_back(std::move(ev));
                    }
                }
            }
        }
        // 通用曲线契约：每条自带单位 / 含义 / 有效掩码，画图时按各自尺度归一化，
        // 不再共用"一个无单位的 0-1"。缺失的曲线不进列表（缺失不是零）。
        if (auto const* curves = parsed->Find("curves"); curves != nullptr && curves->isArray())
        {
            for (auto const& c : curves->asArray())
            {
                AnalysisCurve curve;
                curve.id = TextOf(c.Find("id"), L"");
                curve.unit = TextOf(c.Find("unit"), L"");
                curve.meaning = TextOf(c.Find("meaning"), L"");
                curve.scope = TextOf(c.Find("scope"), L"");
                if (curve.id.empty() || !ParseCurvePoints(c, curve))
                {
                    continue;
                }
                tl.curves.push_back(std::move(curve));
            }
        }
        else if (!tl.curveTimes.empty())
        {
            LegacyCurves(*parsed, tl);
        }
        // 引擎描述层（v5）：确定性模板生成的中文描述，逐句可追溯到测量字段。
        if (auto const* desc = parsed->Find("description"); desc != nullptr && desc->isObject())
        {
            tl.profileText = TextOf(desc->Find("text"), L"");
        }
        if (auto const* segs = parsed->Find("segments");
            tl.analysis.fullTrack && segs != nullptr && segs->isArray())
        {
            for (auto const& row : segs->asArray())
            {
                TimelineSegment s;
                s.start = NumOf(row.Find("start"));
                s.end = NumOf(row.Find("end"));
                if (s.end <= s.start)
                {
                    continue;
                }
                s.label = TextOf(row.Find("label"), L"unknown");
                s.group = TextOf(row.Find("group"), L"");
                s.boundaryConfidence = ConfOf(row.Find("boundary_confidence"));
                s.labelConfidence = ConfOf(row.Find("label_confidence"));
                tl.segments.push_back(std::move(s));
            }
        }

        // 段落序列和重复分组在两份载荷里都有，走这一份，标量列再补一次请求。
        tl.analysis.segmentTypeSequence = TextOf(parsed->Find("segment_type_sequence"), L"");
        tl.analysis.groupSequence = TextOf(parsed->Find("group_sequence"), L"");

        // x 轴不能只信 duration_seconds：那是容器声明的秒数，剪掉尾部静音、解码精度
        // 都可能让它比真实音频短，曲线最后几格和段落会画出界。
        double axis = tl.duration;
        if (tl.curveTimes.size() > 1)
        {
            double const halfBucket = (tl.curveTimes[1] - tl.curveTimes[0]) * 0.5;
            axis = std::max(axis, tl.curveTimes.back() + halfBucket);
        }
        for (auto const& s : tl.segments)
        {
            axis = std::max(axis, s.end);
        }
        if (axis > 0.0)
        {
            tl.duration = axis;
        }

        if (tl.curve.empty())
        {
            // A row written before the full-track pass exists but has no curve.
            tl.note = L"这首歌还是旧版分析，没有全曲响度曲线；在「推荐」页重新分析曲库后有。";
            return tl;
        }

        tl.ok = true;
        std::vector<std::wstring> caveats;
        if (tl.stale)
        {
            caveats.push_back(L"这条曲线由旧版算法算出，重新分析曲库后才是最新的");
        }
        if (tl.segments.empty())
        {
            caveats.push_back(L"引擎在这首歌里没找到站得住的段落边界，所以只有响度");
        }
        else
        {
            bool anyLabel = false;
            for (auto const& s : tl.segments)
            {
                if (s.label != L"unknown")
                {
                    anyLabel = true;
                    break;
                }
            }
            if (!anyLabel)
            {
                caveats.push_back(L"段落已按音色聚出（重复的段落同色），但没能命名");
            }
        }
        for (std::size_t i = 0; i < caveats.size(); ++i)
        {
            tl.note += caveats[i] + (i + 1 == caveats.size() ? L"。" : L"；");
        }
        return tl;
    }

    void RecommendService::MergeAnalysisRow(TrackTimeline& tl, std::wstring_view rowJson,
                                            hstring const& engineError)
    {
        TrackAnalysis& a = tl.analysis;
        if (rowJson.empty())
        {
            // 标量列拿不到不影响曲线：界面少一行，note 已经有了。
            Diag("rec analysis row empty: " + Utf8(engineError));
            return;
        }

        auto parsed = wm::core::json::Parse(Utf8(rowJson));
        if (!parsed)
        {
            Diag("rec analysis row unreadable");
            return;
        }

        a.ok = true;
        if (a.engineTrackId.empty())
        {
            a.engineTrackId = TextOf(parsed->Find("track_id"), L"");
        }
        a.bpm = NumOf(parsed->Find("bpm"));
        a.beatConsistency = ConfOf(parsed->Find("beat_consistency"));
        a.danceability = ConfOf(parsed->Find("danceability"));
        a.onsetDensity = NumOf(parsed->Find("onset_density"));
        a.key = TextOf(parsed->Find("key"), L"");
        a.mode = TextOf(parsed->Find("mode"), L"");
        a.chordSequence = TextOf(parsed->Find("chord_sequence"), L"");
        a.chorusChordSequence = TextOf(parsed->Find("chorus_chord_sequence"), L"");
        a.harmonicRhythm = NumOf(parsed->Find("harmonic_rhythm"));
        a.dissonance = NumOf(parsed->Find("dissonance_mean"));
        a.dynamicRange = NumOf(parsed->Find("dynamic_range"));
        a.crestFactor = NumOf(parsed->Find("crest_factor"));
        a.rmsMean = NumOf(parsed->Find("rms_mean"));
        a.hasVocal = BoolOf(parsed->Find("has_vocal"));
        a.vocalRatio = NumOf(parsed->Find("vocal_ratio"));
        a.vocalGender = TextOf(parsed->Find("vocal_gender"), L"");
        a.lowBandRatio = NumOf(parsed->Find("bass_energy_ratio"));
        a.drumRatio = NumOf(parsed->Find("drum_energy_ratio"));
        a.spectralCentroid = NumOf(parsed->Find("spectral_centroid_mean"));
        if (a.segmentTypeSequence.empty())
        {
            a.segmentTypeSequence = TextOf(parsed->Find("segment_type_sequence"), L"");
        }
        if (a.groupSequence.empty())
        {
            a.groupSequence = TextOf(parsed->Find("group_sequence"), L"");
        }
        a.chorusRepeatCount = static_cast<int>(NumOf(parsed->Find("chorus_repeat_count")));
        a.estimateFlags = TextOf(parsed->Find("estimate_flags"), L"");
        if (a.scope.empty())
        {
            a.scope = TextOf(parsed->Find("analysis_scope"), L"");
        }

        // features_json 是文本列：这些数字究竟测在哪一段（analysis_window）、
        // 低/中/高频比例、以及引擎那句「这个字段实际测的是什么」都藏在里面。
        auto const* rowJsonText = parsed->Find("features_json");
        if (rowJsonText != nullptr && rowJsonText->isString())
        {
            if (auto extra = wm::core::json::Parse(rowJsonText->asString()))
            {
                if (auto const* win = extra->Find("analysis_window");
                    win != nullptr && win->isArray() && win->asArray().size() >= 2)
                {
                    a.windowStart = win->asArray()[0].asNumber();
                    a.windowEnd = win->asArray()[1].asNumber();
                }
                a.lowEnergyRatio = NumOf(extra->Find("low_energy_ratio"));
                a.midEnergyRatio = NumOf(extra->Find("mid_energy_ratio"));
                a.highEnergyRatio = NumOf(extra->Find("high_energy_ratio"));
                if (auto const* fm = extra->Find("field_meaning"); fm != nullptr && fm->isObject())
                {
                    for (auto const& key : kNotedFields)
                    {
                        if (auto const* note = fm->Find(key); note != nullptr && note->isString())
                        {
                            a.fieldNotes.push_back(Utf16(key) + L"：" + Utf16(note->asString()));
                        }
                    }
                }
            }
        }
        // analysis_scope 只在 /v1/analysis 里给：这一行没带回窗口信息时不改动它。
        a.fullTrack = a.scope == L"full_track";
    }

    bool RecommendService::PeekTimeline(std::wstring_view filePath, TrackTimeline& out) const
    {
        if (filePath.empty())
        {
            return false;
        }
        std::lock_guard lock{ m_timelineMutex };
        auto const it = m_timelines.find(std::wstring{ filePath });
        // 只有标量、还没有全曲曲线的那一份也算命中：旧曲库重新分析之前，
        // 每次回到这一页都不该再问引擎要两遍。
        if (it == m_timelines.end() || (!it->second.ok && !it->second.analysis.ok))
        {
            return false;
        }
        out = it->second;
        return true;
    }

    winrt::fire_and_forget RecommendService::RequestTimelineAsync(std::wstring filePath,
                                                                 std::function<void(TrackTimeline)> done)
    {
        // One coroutine that cannot fault: a faulted fire-and-forget fail-fasts
        // the process, and a timeline is not worth the app.
        TrackTimeline tl;
        tl.filePath = filePath;
        try
        {
            // A curve is worth a request, not worth starting Python for. Users
            // who never opened 推荐 get the honest reason instead of a
            // background process.
            if (!m_ready && !wm::app::Settings().RecommendPrewarm())
            {
                tl.note = L"这首歌还没有结构分析数据。点上面「生成分析」，引擎只分析当前这一首（几秒到十几秒）。";
            }
            else
            {
                co_await resume_background();
                auto text = co_await CallAfterStartAsync(hstring{ L"GET" },
                                                         L"/v1/analysis?file_path=" + EncodeQuery(filePath), {});
                tl = ParseTimeline(text, filePath, m_lastError);
                // 同一首歌的标量（BPM / 调性 / 和弦 / 人声占比）只在按 id 的行接口里，
                // 而 id 就在刚才那份回答上。两次都是只读请求，一次会话每首只走一遍。
                if (!tl.analysis.engineTrackId.empty())
                {
                    auto row = co_await CallAfterStartAsync(hstring{ L"GET" },
                        L"/v1/tracks/" + EncodeQuery(tl.analysis.engineTrackId), {});
                    MergeAnalysisRow(tl, row, m_lastError);
                }
                Diag("rec analysis segs=" + std::to_string(tl.segments.size())
                     + " pts=" + std::to_string(tl.curve.size())
                     + " events=" + std::to_string(tl.events.size())
                     + " fullTrack=" + std::to_string(tl.analysis.fullTrack ? 1 : 0)
                     + " row=" + std::to_string(tl.analysis.ok ? 1 : 0));
                if (tl.ok || tl.analysis.ok)
                {
                    std::lock_guard lock{ m_timelineMutex };
                    if (m_timelines.size() >= kTimelineMax && m_timelines.count(tl.filePath) == 0)
                    {
                        m_timelines.clear();
                    }
                    m_timelines[tl.filePath] = tl;
                }
            }
        }
        catch (...)
        {
            tl.ok = false;
            tl.note = L"读取结构分析时出了异常（引擎可能未启动）。";
        }

        co_await wm::app::ResumeOnUi();
        if (done)
        {
            done(std::move(tl));
        }
    }

    namespace
    {
        /// The list field of a cached answer: the feed wraps its rows in
        /// "items", every /v1/recommend/* shape in "recommendations".
        wchar_t const* ListFieldOf(RecommendService::Answer kind)
        {
            return kind == RecommendService::Answer::Feed ? L"items" : L"recommendations";
        }
    } // namespace

    IVectorView<w_music::RecommendItem>
    RecommendService::CachedRows(Answer kind, hstring const& id, int32_t limit) const
    {
        std::wstring payload;
        std::int64_t fetchedAt = 0;
        if (!CacheLookup(MakeKey(kind, id, limit),
                         static_cast<std::int64_t>(wm::core::RecommendCache::kMaxUsableMs),
                         payload, fetchedAt))
        {
            return winrt::single_threaded_vector<w_music::RecommendItem>().GetView();
        }
        return RowsOf(payload, ListFieldOf(kind)).GetView();
    }

    hstring RecommendService::CachedNote(Answer kind, hstring const& id, int32_t limit) const
    {
        if (kind == Answer::Feed)
        {
            return {};
        }
        std::wstring payload;
        std::int64_t fetchedAt = 0;
        if (!CacheLookup(MakeKey(kind, id, limit),
                         static_cast<std::int64_t>(wm::core::RecommendCache::kMaxUsableMs),
                         payload, fetchedAt))
        {
            return {};
        }
        return NoteOf(payload);
    }

    hstring RecommendService::CachedAgeText(Answer kind, hstring const& id, int32_t limit) const
    {
        std::wstring payload;
        std::int64_t fetchedAt = 0;
        if (!CacheLookup(MakeKey(kind, id, limit),
                         static_cast<std::int64_t>(wm::core::RecommendCache::kMaxUsableMs),
                         payload, fetchedAt))
        {
            return {};
        }
        return hstring{ CacheAgeText(fetchedAt, NowMs()) };
    }

    IVectorView<w_music::CategoryItem> RecommendService::CachedChips() const
    {
        std::wstring payload;
        std::int64_t fetchedAt = 0;
        if (!CacheLookup(kChipsKey, static_cast<std::int64_t>(wm::core::RecommendCache::kMaxUsableMs),
                         payload, fetchedAt))
        {
            return winrt::single_threaded_vector<w_music::CategoryItem>().GetView();
        }
        return ChipsOf(payload).GetView();
    }

    hstring RecommendService::CachedDiscoveryText() const
    {
        std::wstring payload;
        std::int64_t fetchedAt = 0;
        if (!CacheLookup(kDiscoveryKey, static_cast<std::int64_t>(wm::core::RecommendCache::kMaxUsableMs),
                         payload, fetchedAt))
        {
            return {};
        }
        return DiscoveryNoteOf(payload);
    }

    IAsyncAction RecommendService::PrewarmAsync()
    {
        if (m_ready)
        {
            co_return;
        }
        // Called from MainWindow right after the window is up: the coroutine
        // hops to a background thread inside EnsureStartedAsync, so the UI
        // thread never waits on the 5-8 s engine boot.
        hstring const error = co_await EnsureStartedAsync();
        Diag(error.empty() ? "rec prewarm ok" : "rec prewarm failed: " + Utf8(error));
    }

    // -----------------------------------------------------------------------
    // engine lifecycle
    // -----------------------------------------------------------------------

    IAsyncOperation<bool> RecommendService::HealthCheckAsync()
    {
        co_await resume_background();
        try
        {
            HttpRequestMessage message{ HttpMethod{ hstring{ L"GET" } },
                                        Uri{ hstring{ BaseUri() + L"/v1/health" } } };
            auto response = co_await m_http.SendRequestAsync(message);
            if (!response.IsSuccessStatusCode())
            {
                co_return false;
            }
            auto buffer = co_await response.Content().ReadAsBufferAsync();
            std::string body(reinterpret_cast<char const*>(buffer.data()),
                             static_cast<std::size_t>(buffer.Length()));
            auto parsed = wm::core::json::Parse(body);
            auto const* status = parsed ? parsed->Find("status") : nullptr;
            co_return status != nullptr && status->asString() == "ok";
        }
        catch (...)
        {
            co_return false;
        }
    }

    hstring RecommendService::SpawnEngine()
    {
        // Non-throwing filesystem probes only: this runs inside a fire-and-forget
        // coroutine chain, and a std::filesystem_error escaping it would unwind
        // into an abandoned IAsyncAction -- std::terminate -- taking the whole
        // UI down with the recommend feature. Every probe below reports through
        // the returned error string instead.
        const std::wstring repo = RepoDir();
        std::error_code ec;
        if (repo.empty() || !std::filesystem::exists(repo, ec) || ec)
        {
            return hstring{ L"未找到 music-recommend 引擎目录（github.com/PT123123/music-recommend），"
                            L"可用环境变量 WMUSIC_RECOMMEND_DIR 指定" };
        }

        std::filesystem::path const venvPython = std::filesystem::path{ repo } / L".venv\\Scripts\\python.exe";
        std::wstring command;
        if (std::filesystem::exists(venvPython, ec) && !ec)
        {
            command = L"\"" + venvPython.wstring() + L"\"";
        }
        else
        {
            // Fall back to whatever python is on PATH (engine needs 3.10-3.12).
            command = L"python";
        }
        command += L" -u \"" + repo + L"\\scripts\\run_server.py\" --host 127.0.0.1 --port " +
                   std::to_wstring(Port());

        // Kill-on-close job object: whenever w-music exits (even crashing) the
        // engine child dies with it.
        if (m_job == nullptr)
        {
            m_job = CreateJobObjectW(nullptr, nullptr);
            if (m_job != nullptr)
            {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
                limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                SetInformationJobObject(m_job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
            }
        }

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring cmdline{ command };
        // CREATE_SUSPENDED so the process lands in the job before it can spawn
        // anything of its own.
        const BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE,
                                       CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                                       repo.c_str(), &si, &pi);
        if (!ok)
        {
            return hstring{ L"无法启动推荐引擎进程（Win32 错误 " + std::to_wstring(GetLastError()) + L"）" };
        }
        if (m_job != nullptr)
        {
            AssignProcessToJobObject(m_job, pi.hProcess);
        }
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);
        if (m_process != nullptr)
        {
            CloseHandle(m_process);
        }
        m_process = pi.hProcess;
        m_spawnedHere = true;
        return {};
    }

    IAsyncOperation<hstring> RecommendService::EnsureStartedAsync()
    {
        if (m_ready)
        {
            co_return hstring{};
        }
        // Whatever path this coroutine takes, the stage has to stay
        // descriptive: the page words its waiting hint from it, and a hint
        // stuck on "启动中" after a failed start is worse than no hint. The
        // success paths overwrite the stage, which stops this guard.
        struct StageExit
        {
            std::atomic_int& stage;
            ~StageExit()
            {
                if (stage.load() == static_cast<int>(RecommendService::Stage::Starting))
                {
                    stage.store(static_cast<int>(RecommendService::Stage::Stopped));
                }
            }
        } stageExit{ m_stage };

        m_stage = static_cast<int>(Stage::Starting);
        co_await resume_background();

        // Reuse an engine that is already up (previous app run, manual start).
        // Outside the spawn lock: a concurrent caller polls the same port and
        // both conclude the same thing.
        if (co_await HealthCheckAsync())
        {
            m_ready = true;
            m_stage = static_cast<int>(Stage::Ready);
            m_lastError = {};
            wm::app::Diag("rec engine ready (reuse)");
            co_return hstring{};
        }

        // The mutex guards only the synchronous spawn; no co_await while held.
        static std::mutex spawnMutex;
        bool spawned = false;
        {
            std::lock_guard lock{ spawnMutex };
            if (m_ready)
            {
                co_return hstring{};
            }
            if (m_process == nullptr || !m_spawnedHere)
            {
                m_ready = false;
                try
                {
                    m_lastError = SpawnEngine();
                }
                catch (...)
                {
                    // Same contract as above: a recommend-engine failure may
                    // only ever become a status line, never an unhandled fault.
                    m_lastError = hstring{ L"推荐引擎启动失败（进程创建异常）" };
                }
                if (!m_lastError.empty())
                {
                    wm::app::Diag("rec engine start failed: " + wm::app::Utf8(std::wstring{ m_lastError }));
                    co_return m_lastError;
                }
                spawned = true;
            }
            else
            {
                // Another caller of this instance already spawned the engine;
                // verify it is still alive, then fall through and poll too.
                DWORD exitCode = 0;
                if (GetExitCodeProcess(m_process, &exitCode) && exitCode != STILL_ACTIVE)
                {
                    m_lastError = hstring{ L"推荐引擎启动失败（进程已退出，详见引擎 logs\\errors.log；"
                                           L"也可能是端口 " + std::to_wstring(Port()) + L" 被占用）" };
                    co_return m_lastError;
                }
            }
        }

        for (int i = 0; i < StartPolls; ++i)
        {
            co_await resume_after(PollInterval);

            if (spawned && m_process != nullptr)
            {
                DWORD exitCode = 0;
                if (GetExitCodeProcess(m_process, &exitCode) && exitCode != STILL_ACTIVE)
                {
                    m_lastError = hstring{ L"推荐引擎启动失败（进程已退出，详见引擎 logs\\errors.log；"
                                           L"也可能是端口 " + std::to_wstring(Port()) + L" 被占用）" };
                    co_return m_lastError;
                }
            }
            if (co_await HealthCheckAsync())
            {
                m_ready = true;
                m_stage = static_cast<int>(Stage::Ready);
                m_lastError = {};
                wm::app::Diag("rec engine ready (spawned)");
                co_return hstring{};
            }
        }

        m_lastError = hstring{ L"推荐引擎启动超时（45 秒内未通过健康检查）" };
        wm::app::Diag("rec engine start timeout");
        co_return m_lastError;
    }

    void RecommendService::Shutdown()
    {
        m_ready = false;
        m_stage = static_cast<int>(Stage::Stopped);
        if (m_process != nullptr)
        {
            if (m_spawnedHere)
            {
                TerminateProcess(m_process, 0);
            }
            CloseHandle(m_process);
            m_process = nullptr;
        }
        if (m_job != nullptr)
        {
            CloseHandle(m_job);  // kill-on-close sweeps up any stragglers
            m_job = nullptr;
        }
    }

    // -----------------------------------------------------------------------
    // HTTP plumbing
    // -----------------------------------------------------------------------

    IAsyncOperation<hstring> RecommendService::RequestJsonAsync(hstring method, std::wstring path, std::string body)
    {
        co_await resume_background();
        // Steady clock: the diag lines are the only consumer and a wall-clock
        // jump must not turn into a nonsense duration.
        auto const started = std::chrono::steady_clock::now();
        auto const elapsedMs = [started]()
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - started).count();
        };
        try
        {
            HttpRequestMessage message{ HttpMethod{ method }, Uri{ hstring{ BaseUri() + path } } };
            if (!body.empty())
            {
                message.Content(HttpStringContent{ Wide(body) });
                message.Content().Headers().ContentType().MediaType(L"application/json");
            }

            auto response = co_await m_http.SendRequestAsync(message);
            auto buffer = co_await response.Content().ReadAsBufferAsync();
            std::string text(reinterpret_cast<char const*>(buffer.data()),
                             static_cast<std::size_t>(buffer.Length()));

            if (!response.IsSuccessStatusCode())
            {
                // FastAPI errors carry a "detail" field; show it when present.
                auto parsed = wm::core::json::Parse(text);
                auto const* detail = parsed ? parsed->Find("detail") : nullptr;
                std::wstring const reason = detail != nullptr && detail->isString()
                    ? std::wstring{ Utf16(detail->asString()) }
                    : std::to_wstring(static_cast<int>(response.StatusCode()));
                m_lastError = hstring{ L"推荐引擎请求失败：" + reason };
                co_return hstring{};
            }

            m_lastError = {};
            co_return hstring{ Utf16(text) };
        }
        catch (hresult_error const& e)
        {
            m_lastError = hstring{ L"推荐引擎请求异常：" + std::wstring{ e.message() } };
        }
        catch (...)
        {
            m_lastError = hstring{ L"推荐引擎请求异常（引擎可能未启动）" };
        }
        co_return hstring{};
    }

    IAsyncOperation<hstring> RecommendService::CallAfterStartAsync(hstring method, std::wstring path,
                                                                   std::string body, std::wstring cacheKey)
    {
        hstring const startError = co_await EnsureStartedAsync();
        if (!startError.empty())
        {
            m_lastError = startError;
            co_return hstring{};
        }
        // This is the number behind "点击时耗时太长": everything before it is
        // the engine handshake, everything after is a page paint.
        auto const started = std::chrono::steady_clock::now();
        hstring text;
        try
        {
            text = co_await RequestJsonAsync(std::move(method), path, std::move(body));
        }
        catch (...)
        {
            // RequestJsonAsync already maps WinRT faults to m_lastError; this
            // catch is the outer wall that keeps ANY unexpected exception in
            // the recommend chain from escaping into a fire-and-forget caller
            // (an abandoned faulted coroutine fail-fasts the whole app).
            m_lastError = hstring{ L"推荐引擎请求异常（引擎可能未启动）" };
            co_return hstring{};
        }

        Diag("rec http " + Utf8(path) + "=" + std::to_string(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count()) + "ms" +
            (text.empty() ? " failed" : ""));
        if (!text.empty() && !cacheKey.empty())
        {
            CachePut(cacheKey, text);
        }
        co_return text;
    }

    // -----------------------------------------------------------------------
    // /v1 endpoints
    // -----------------------------------------------------------------------

    IVector<w_music::RecommendItem> RecommendService::RowsOf(std::wstring_view jsonText, wchar_t const* listField)
    {
        auto rows = winrt::single_threaded_vector<w_music::RecommendItem>();
        auto parsed = jsonText.empty() ? std::nullopt : wm::core::json::Parse(Utf8(jsonText));
        if (parsed)
        {
            if (auto const* list = parsed->Find(Utf8(listField)); list != nullptr && list->isArray())
            {
                for (auto const& row : list->asArray())
                {
                    rows.Append(ParseRecommendRow(row));
                }
            }
        }
        return rows;
    }

    hstring RecommendService::NoteOf(std::wstring_view jsonText)
    {
        auto parsed = jsonText.empty() ? std::nullopt : wm::core::json::Parse(Utf8(jsonText));
        return parsed ? hstring{ CategoryNoteOf(*parsed) } : hstring{};
    }

    w_music::RecommendItem RecommendService::ParseRecommendRow(wm::core::json::Value const& row)
    {
        auto item = winrt::make<winrt::w_music::implementation::RecommendItem>();

        if (auto const* v = row.Find("track_id"); v != nullptr)
        {
            item.TrackId(Wide(v->asString()));
        }
        if (auto const* v = row.Find("score"); v != nullptr && v->isNumber())
        {
            double const score = std::clamp(v->asNumber(), 0.0, 1.0);
            item.Score(score);
            wchar_t buffer[8];
            swprintf(buffer, 8, L"%d%%", static_cast<int>(std::lround(score * 100.0)));
            item.ScoreText(hstring{ buffer });
        }
        else
        {
            // Cold start: no interest vector yet, so the engine returns no
            // score -- its picks are diversity-driven ("cold_start_diverse").
            item.ScoreText(hstring{ L"探索" });
            item.ScoreLabel(hstring{ L"冷启动" });
        }

        std::wstring reasons;
        if (auto const* list = row.Find("reasons"); list != nullptr && list->isArray())
        {
            for (auto const& reason : list->asArray())
            {
                if (!reasons.empty())
                {
                    reasons += L"、";
                }
                reasons += Utf16(reason.asString());
            }
        }
        else if (auto const* single = row.Find("reason"); single != nullptr && single->isString())
        {
            // Feed rows carry a singular reason marker instead of a list.
            std::string const marker = single->asString();
            if (marker == "cold_start_diverse")
            {
                reasons = L"冷启动期：按多样性探索全库";
            }
            else if (!marker.empty())
            {
                reasons = Utf16(marker);
            }
        }
        item.Reasons(hstring{ reasons });

        if (auto const* display = row.Find("display"); display != nullptr && display->isObject())
        {
            auto const* title = display->Find("title");
            auto const* artist = display->Find("artist");
            auto const* album = display->Find("album");
            auto const* filePath = display->Find("file_path");
            if (title != nullptr && title->isString() && !title->asString().empty())
            {
                item.Title(Wide(title->asString()));
            }
            else if (filePath != nullptr && filePath->isString() && !filePath->asString().empty())
            {
                item.Title(FileNameStem(filePath->asString()));
            }
            else if (auto const* fileName = row.Find("file_name");
                     fileName != nullptr && fileName->isString() && !fileName->asString().empty())
            {
                // The engine always knows the file name even when the row was
                // not found in the library database.
                item.Title(FileNameStem(fileName->asString()));
            }
            if (artist != nullptr && artist->isString())
            {
                item.Artist(Wide(artist->asString()));
            }
            if (album != nullptr && album->isString())
            {
                item.Album(Wide(album->asString()));
            }
            if (filePath != nullptr && filePath->isString())
            {
                item.FilePath(Wide(filePath->asString()));
            }

            // genre / language are the file's own claim (ADR-18): meta_source
            // says so, and without it they stay hidden rather than reading as
            // "analysed from the audio".
            auto const* metaSource = display->Find("meta_source");
            if (metaSource != nullptr && metaSource->isString() && metaSource->asString() != "none")
            {
                std::wstring tags;
                for (char const* key : { "genre", "language" })
                {
                    if (auto const* tag = display->Find(key);
                        tag != nullptr && tag->isString() && !tag->asString().empty())
                    {
                        if (!tags.empty())
                        {
                            tags += L" · ";
                        }
                        tags += Utf16(tag->asString());
                    }
                }
                if (!tags.empty())
                {
                    item.TagText(hstring{ L"文件标签：" + tags });
                }
            }
        }
        return item;
    }

    IVector<w_music::CategoryItem> RecommendService::ChipsOf(std::wstring_view jsonText)
    {
        auto result = winrt::single_threaded_vector<w_music::CategoryItem>();
        auto parsed = jsonText.empty() ? std::nullopt : wm::core::json::Parse(Utf8(jsonText));
        if (parsed && parsed->isArray())
        {
            for (auto const& entry : parsed->asArray())
            {
                auto chip = winrt::make<winrt::w_music::implementation::CategoryItem>();
                if (auto const* v = entry.Find("id"); v != nullptr)
                {
                    chip.Id(Wide(v->asString()));
                }
                if (auto const* v = entry.Find("name"); v != nullptr)
                {
                    chip.Label(Wide(v->asString()));
                }
                if (auto const* v = entry.Find("source"); v != nullptr && v->isString())
                {
                    chip.Source(Wide(v->asString()));
                }
                if (auto const* v = entry.Find("note"); v != nullptr && v->isString())
                {
                    chip.Note(Wide(v->asString()));
                }
                if (auto const* v = entry.Find("support"); v != nullptr && v->isNumber())
                {
                    chip.Support(static_cast<int32_t>(v->asInt()));
                }
                if (chip.IsDiscovered() && chip.Support() > 0)
                {
                    // The name of an auto category is generated from its
                    // cluster; the member count is what makes it checkable.
                    chip.SupportText(hstring{ std::to_wstring(chip.Support()) + L" 首" });
                }
                if (!chip.Id().empty())
                {
                    result.Append(std::move(chip));
                }
            }
        }
        return result;
    }

    IAsyncOperation<IVectorView<w_music::CategoryItem>> RecommendService::GetCategoriesAsync()
    {
        auto text = co_await CallAfterStartAsync(hstring{ L"GET" }, L"/v1/categories", {},
                                                 std::wstring{ kChipsKey });
        co_return ChipsOf(text).GetView();
    }

    hstring RecommendService::DiscoveryNoteOf(std::wstring_view jsonText)
    {
        auto parsed = jsonText.empty() ? std::nullopt : wm::core::json::Parse(Utf8(jsonText));
        auto const* meta = parsed ? parsed->Find("meta") : nullptr;
        if (meta == nullptr || !meta->isObject())
        {
            return hstring{ L"自动类别信息不可用" };
        }
        std::wstring const status = meta->Find("status") != nullptr
            ? std::wstring{ Utf16(meta->Find("status")->asString()) }
            : std::wstring{};
        int const library = IntOf(meta->Find("library_size"));
        int const k = IntOf(meta->Find("k"));
        auto const* silhouette = meta->Find("silhouette");

        if (status == L"ok" && silhouette != nullptr && silhouette->isNumber())
        {
            double const score = silhouette->asNumber();
            std::wstring note = L"在本库 " + std::to_wstring(library) + L" 首里聚出 " + std::to_wstring(k) +
                                L" 类，轮廓系数 " + [](double s)
            {
                wchar_t buffer[16];
                swprintf(buffer, 16, L"%.3f", s);
                return std::wstring{ buffer };
            }(score);
            // The engine itself calls anything under ~0.2 a fuzzy boundary; do
            // not let a k look like a confidence score.
            note += score < 0.25 ? L"（边界模糊，仅供参考）" : L"（簇间区分度尚可）";
            return hstring{ note };
        }
        if (status == L"library-too-small")
        {
            return hstring{ L"曲库只有 " + std::to_wstring(library) +
                            L" 首，不够做诚实的聚类，自动类别留空" };
        }
        if (status == L"no-sklearn")
        {
            return hstring{ L"引擎缺 sklearn，自动类别不可用（预设类别不受影响）" };
        }
        if (status == L"disabled")
        {
            return hstring{ L"引擎设置里关闭了自动发现" };
        }
        return hstring{ L"自动类别未产出结果（" + (status.empty() ? hstring{ L"未知状态" } : hstring{ status }) + L"）" };
    }

    IAsyncOperation<hstring> RecommendService::DiscoveryTextAsync()
    {
        auto text = co_await CallAfterStartAsync(hstring{ L"GET" }, L"/v1/categories/discovery", {},
                                                 std::wstring{ kDiscoveryKey });
        if (text.empty())
        {
            co_return m_lastError;
        }
        co_return DiscoveryNoteOf(text);
    }

    IAsyncOperation<IVectorView<w_music::RecommendItem>>
    RecommendService::GetFeedAsync(int32_t limit, std::vector<hstring> excludeTrackIds)
    {
        wm::core::json::Value body = wm::core::json::Object{};
        body["user_id"] = "local-user";  // same user id the CLI scripts use
        body["limit"] = limit;
        if (!excludeTrackIds.empty())
        {
            wm::core::json::Value excludes = wm::core::json::Array{};
            for (auto const& id : excludeTrackIds)
            {
                excludes.Push(wm::core::json::Value{ Utf8(id) });
            }
            body["exclude_track_ids"] = std::move(excludes);
        }

        // The key ignores exclude_track_ids on purpose: what the page paints
        // back is "the last feed I showed", whichever batch that was.
        auto text = co_await CallAfterStartAsync(hstring{ L"POST" }, L"/v1/feed/next",
                                                 wm::core::json::Serialize(body, false),
                                                 MakeKey(Answer::Feed, {}, limit));
        co_return RowsOf(text, L"items").GetView();
    }

    IAsyncOperation<IVectorView<w_music::RecommendItem>>
    RecommendService::GetSimilarByPathAsync(hstring filePath, int32_t limit)
    {
        wm::core::json::Value body = wm::core::json::Object{};
        body["file_path"] = Utf8(filePath);
        body["limit"] = limit;

        // Not cached: the answer belongs to whichever track was playing when it
        // was asked, and a stale "similar to X" list is worse than a slow one.
        auto text = co_await CallAfterStartAsync(hstring{ L"POST" }, L"/v1/recommend/similar",
                                                 wm::core::json::Serialize(body, false));
        co_return RowsOf(text, L"recommendations").GetView();
    }

    std::wstring RecommendService::CategoryNoteOf(wm::core::json::Value const& answer)
    {
        std::vector<std::wstring> parts;

        // support is the one number that matters on a small library: it says
        // how many tracks really land near the target, not how many rows the
        // engine was willing to print.
        auto const* support = answer.Find("support");
        if (support != nullptr && support->isNumber())
        {
            std::wstring line = L"落点在库里覆盖 " + std::to_wstring(static_cast<int>(support->asInt()));
            if (auto const* pool = answer.Find("candidate_pool");
                pool != nullptr && pool->isNumber())
            {
                line += L"/" + std::to_wstring(static_cast<int>(pool->asInt())) + L" 首";
            }
            if (auto const* low = answer.Find("low_support"); low != nullptr && low->asBool())
            {
                line += L"，低于支持度门槛：这份列表是按目标凑出来的排名，不是「这类歌有这么多」";
            }
            parts.push_back(std::move(line));
        }

        if (auto const* ignored = answer.Find("ignored_dims");
            ignored != nullptr && ignored->isArray() && !ignored->asArray().empty())
        {
            parts.push_back(L"本地量不出、已忽略：" + JoinStrings(ignored));
        }
        if (auto const* unscored = answer.Find("unscored_dims");
            unscored != nullptr && unscored->isArray() && !unscored->asArray().empty())
        {
            parts.push_back(L"过滤后这些维度没有数据可排：" + JoinStrings(unscored));
        }
        if (auto const* usable = answer.Find("usable_dims");
            usable != nullptr && usable->isNumber() && usable->asInt() == 0)
        {
            parts.push_back(L"没有任何维度参与打分，结果只是过滤后的清单");
        }

        auto const* applied = answer.Find("filters_applied");
        if (applied != nullptr && applied->isArray() && !applied->asArray().empty())
        {
            std::wstring names;
            for (auto const& entry : applied->asArray())
            {
                if (!names.empty())
                {
                    names += L"、";
                }
                names += FilterLabel(entry.asString());
            }
            std::wstring line = L"生效的硬过滤：" + names;
            if (auto const* estimated = answer.Find("filters_estimated");
                estimated != nullptr && estimated->isArray() && !estimated->asArray().empty())
            {
                std::wstring est;
                for (auto const& entry : estimated->asArray())
                {
                    if (!est.empty())
                    {
                        est += L"、";
                    }
                    est += FilterLabel(entry.asString());
                }
                line += L"，其中 " + est + L" 来自阈值化的估计值（人声判定实测并不可靠）";
            }
            parts.push_back(std::move(line));
        }

        if (auto const* unknown = answer.Find("unknown_filters");
            unknown != nullptr && unknown->isArray() && !unknown->asArray().empty())
        {
            parts.push_back(L"未识别的过滤条件（只报告，未生效）：" + JoinStrings(unknown));
        }

        // genre / vocal proxies: the engine answered a tag question with a
        // listening approximation because the library carries no such tag.
        for (char const* key : { "genre_proxies", "vocal_proxies" })
        {
            auto const* proxies = answer.Find(key);
            if (proxies == nullptr || !proxies->isArray())
            {
                continue;
            }
            for (auto const& proxy : proxies->asArray())
            {
                auto const* termField = proxy.Find("term");
                auto const* guessField = proxy.Find("guess");
                std::wstring const term = termField != nullptr ? Utf16(termField->asString()) : std::wstring{};
                std::wstring const guess = guessField != nullptr && !guessField->asString().empty()
                    ? Utf16(guessField->asString())
                    : (key == std::string{ "genre_proxies" } ? std::wstring{ L"按听感近似" }
                                                             : std::wstring{ L"按人声音区近似" });
                parts.push_back(L"「" + term + L"」没有标签可依，按听感近似：" + guess + L"（不是识别结果）");
            }
        }

        if (auto const* missing = answer.Find("tag_missing_tracks"); missing != nullptr)
        {
            if (missing->isNumber())
            {
                if (int const count = static_cast<int>(missing->asInt()); count > 0)
                {
                    parts.push_back(L"库里 " + std::to_wstring(count) + L" 首没有可用于该条件的标签");
                }
            }
            else if (missing->isArray() && !missing->asArray().empty())
            {
                parts.push_back(L"缺标签：" + JoinStrings(missing));
            }
        }

        // Free-text entry: report what the words actually mapped to, and
        // refuse to hide the ones the engine declined to answer.
        if (auto const* matched = answer.Find("matched_terms");
            matched != nullptr && matched->isArray() && !matched->asArray().empty())
        {
            std::wstring line = L"理解到的词：";
            bool first = true;
            for (auto const& term : matched->asArray())
            {
                auto const* word = term.Find("word");
                if (word == nullptr || !word->isString())
                {
                    continue;
                }
                if (!first)
                {
                    line += L"、";
                }
                first = false;
                std::wstring const side = term.Find("side") != nullptr
                    ? Utf16(term.Find("side")->asString())
                    : std::wstring{};
                line += L"「" + Utf16(term.Find("term") != nullptr ? term.Find("term")->asString() : "") +
                        L"」→ " + Utf16(word->asString());
                if (side == L"low")
                {
                    line += L"（取低侧）";
                }
            }
            if (!first)
            {
                parts.push_back(std::move(line));
            }
        }
        if (auto const* unmatched = answer.Find("unmatched_terms");
            unmatched != nullptr && unmatched->isArray() && !unmatched->asArray().empty())
        {
            std::wstring line = L"答不了的词：";
            bool first = true;
            for (auto const& term : unmatched->asArray())
            {
                std::wstring const word = Utf16(term.Find("term") != nullptr ? term.Find("term")->asString() : "");
                std::wstring const reason = UnmatchedReason(
                    term.Find("reason") != nullptr ? term.Find("reason")->asString() : std::string{});
                if (!first)
                {
                    line += L"、";
                }
                first = false;
                line += L"「" + word + L"」" + reason;
            }
            parts.push_back(std::move(line));
        }

        std::wstring note;
        for (auto const& part : parts)
        {
            if (!note.empty())
            {
                note += L"；";
            }
            note += part;
        }
        return note;
    }

    IAsyncOperation<IVectorView<w_music::RecommendItem>>
    RecommendService::GetCategoryAsync(hstring categoryId, int32_t limit)
    {
        wm::core::json::Value body = wm::core::json::Object{};
        body["category_id"] = Utf8(categoryId);
        body["limit"] = limit;
        co_return co_await RequestCategoryAsync(wm::core::json::Serialize(body, false),
                                                MakeKey(Answer::Category, categoryId, limit));
    }

    IAsyncOperation<IVectorView<w_music::RecommendItem>>
    RecommendService::SearchByTextAsync(hstring text, int32_t limit)
    {
        wm::core::json::Value body = wm::core::json::Object{};
        body["text"] = Utf8(text);
        body["limit"] = limit;
        co_return co_await RequestCategoryAsync(wm::core::json::Serialize(body, false),
                                                MakeKey(Answer::Text, text, limit));
    }

    IAsyncOperation<IVectorView<w_music::RecommendItem>>
    RecommendService::RequestCategoryAsync(std::string body, std::wstring cacheKey)
    {
        m_categoryNote = {};

        auto text = co_await CallAfterStartAsync(hstring{ L"POST" }, L"/v1/recommend/category",
                                                 std::move(body), std::move(cacheKey));
        m_categoryNote = NoteOf(text);
        co_return RowsOf(text, L"recommendations").GetView();
    }

    IAsyncAction RecommendService::SendFeedbackAsync(
        hstring trackId, hstring eventId, double playSeconds, double completionRatio)
    {
        if (!m_ready || trackId.empty())
        {
            co_return;
        }
        wm::core::json::Value body = wm::core::json::Object{};
        body["user_id"] = "local-user";
        body["track_id"] = Utf8(trackId);
        body["event"] = Utf8(eventId);
        if (playSeconds >= 0.0)
        {
            body["play_seconds"] = playSeconds;
        }
        if (completionRatio >= 0.0)
        {
            body["completion_ratio"] = std::clamp(completionRatio, 0.0, 1.0);
        }
        co_await RequestJsonAsync(hstring{ L"POST" }, L"/v1/feed/feedback",
                                  wm::core::json::Serialize(body, false));
    }

    // The engine side resolves file_path -> track_id with a read-only lookup
    // (server.py /v1/feed/feedback), so gestures on plain library tracks can
    // feed the taste profile without knowing content hashes.
    IAsyncAction RecommendService::SendFeedbackForPathAsync(
        hstring filePath, hstring eventId, double playSeconds, double completionRatio)
    {
        if (!m_ready || filePath.empty())
        {
            co_return;
        }
        wm::core::json::Value body = wm::core::json::Object{};
        body["user_id"] = "local-user";
        body["file_path"] = Utf8(filePath);
        body["event"] = Utf8(eventId);
        if (playSeconds >= 0.0)
        {
            body["play_seconds"] = playSeconds;
        }
        if (completionRatio >= 0.0)
        {
            body["completion_ratio"] = std::clamp(completionRatio, 0.0, 1.0);
        }
        co_await RequestJsonAsync(hstring{ L"POST" }, L"/v1/feed/feedback",
                                  wm::core::json::Serialize(body, false));
    }

    IAsyncAction RecommendService::ResetTasteAsync()
    {
        if (!m_ready)
        {
            co_return;
        }
        auto const text = co_await RequestJsonAsync(hstring{ L"POST" }, L"/v1/feed/reset?scope=all", "{}");
        if (text.empty())
        {
            co_return;
        }
        // The feed is now a function of an empty interest model: rows cached
        // against the old taste would be painted as if they were current.
        InvalidateCache();
    }

    IAsyncOperation<hstring> RecommendService::AnalyzeLibraryAsync(std::vector<std::wstring> trackPaths,
                                                                   std::vector<std::wstring> folders,
                                                                   std::function<void(hstring const&)> progress)
    {
        if (trackPaths.empty())
        {
            co_return hstring{ L"本地曲库为空：请先在「我的音乐」页添加音乐文件夹" };
        }

        hstring const startError = co_await EnsureStartedAsync();
        if (!startError.empty())
        {
            co_return startError;
        }

        // Analysis blocks every other engine query, so the page has to say so.
        m_stage = static_cast<int>(Stage::Analyzing);
        struct AnalyzeExit
        {
            std::atomic_int& stage;
            ~AnalyzeExit() { stage.store(static_cast<int>(RecommendService::Stage::Ready)); }
        } analyzeExit{ m_stage };

        std::vector<std::wstring> engineTracks;
        engineTracks.reserve(trackPaths.size());
        for (auto const& path : trackPaths)
        {
            if (EngineSupportedAudio(path))
            {
                engineTracks.push_back(path);
            }
        }
        if (engineTracks.empty())
        {
            co_return hstring{ L"曲库里没有引擎能分析的 mp3 / wav 文件（flac 等格式留在 w-music 播放，不进引擎）。" };
        }

        if (progress)
        {
            progress(hstring{ L"本地引擎已启动。可分析的音频共 " + std::to_wstring(engineTracks.size()) +
                              L" 首（引擎只支持 mp3 / wav），现在逐首检查并分析：" });
        }

        int totalIndexed = 0;
        int totalSkipped = 0;
        int totalFailed = 0;
        std::wstring errors;
        std::size_t const n = engineTracks.size();
        for (std::size_t i = 0; i < n; ++i)
        {
            std::wstring const& path = engineTracks[i];
            std::wstring const name = TrackDisplayName(path);

            // 跳过检查：GET /v1/analysis 是纯读库（没索引过是 404 → 空回答），
            // 已有当前版本全曲曲线的文件就不花那几十秒重新解码了。
            auto existing = co_await RequestJsonAsync(hstring{ L"GET" },
                                                      L"/v1/analysis?file_path=" + EncodeQuery(path), {});
            auto known = existing.empty() ? std::nullopt : wm::core::json::Parse(Utf8(existing));
            if (known && HasFullCurve(*known))
            {
                ++totalSkipped;
                if (progress)
                {
                    progress(hstring{ L"第 " + std::to_wstring(i + 1) + L" / " + std::to_wstring(n) +
                                      L" 首《" + name + L"》—— 引擎里已有最新分析，跳过" });
                }
                continue;
            }

            if (progress)
            {
                progress(hstring{ L"第 " + std::to_wstring(i + 1) + L" / " + std::to_wstring(n) +
                                  L" 首《" + name + L"》—— 正在分析：解码音频 → 提取特征（响度曲线、节奏、"
                                  L"调性、和声、人声、配器）→ 结构分段，一首通常十几秒" });
            }
            wm::core::json::Value body = wm::core::json::Object{};
            body["file_path"] = Utf8(hstring{ path });
            auto text = co_await RequestJsonAsync(hstring{ L"POST" }, L"/v1/tracks/index",
                                                  wm::core::json::Serialize(body, false));
            auto parsed = text.empty() ? std::nullopt : wm::core::json::Parse(Utf8(text));
            if (parsed && parsed->Find("track_id") != nullptr)
            {
                ++totalIndexed;
            }
            else
            {
                ++totalFailed;
                if (!errors.empty())
                {
                    errors += L"；";
                }
                errors += L"《" + name + L"》：" + std::wstring{ m_lastError };
            }

            // 分批推进：每分析满一批就歇一小会儿，并把阶段放回 Ready——期间
            // 推荐流补货、结构卡片取曲线都能插进来用引擎，整库分析不再把
            // 引擎一口气占满到最后。
            if ((i + 1) % AnalyzeBatchSize == 0 && i + 1 < n)
            {
                if (progress)
                {
                    progress(hstring{ L"已完成 " + std::to_wstring(i + 1) + L" / " + std::to_wstring(n) +
                                      L" 首（本批结束），歇 " +
                                      std::to_wstring(std::chrono::milliseconds{ AnalyzeBatchPause }.count() / 1000) +
                                      L" 秒让推荐流 / 结构图用一下引擎，随后继续…" });
                }
                m_stage = static_cast<int>(Stage::Ready);
                co_await resume_after(AnalyzeBatchPause);
                m_stage = static_cast<int>(Stage::Analyzing);
            }
        }

        if (totalIndexed > 0)
        {
            // The engine just learned new tracks: every cached ranking
            // describes the library as it was before this scan.
            InvalidateCache();

            // 结尾一次增量扫描：所有文件此刻都已分析过（逐首阶段写进了引擎的
            // 库），这一步只核对签名不重新解码，顺便重建推荐侧的 embedding +
            // FAISS——结构卡片用不到它们，但推荐页要用。
            if (progress)
            {
                progress(hstring{ L"逐首分析完成（新增 " + std::to_wstring(totalIndexed) +
                                  L" / 跳过 " + std::to_wstring(totalSkipped) + L" / 失败 " +
                                  std::to_wstring(totalFailed) +
                                  L"），正在重建推荐索引（embedding + FAISS），结构图不依赖这一步…" });
            }
            for (auto const& folder : folders)
            {
                wm::core::json::Value body = wm::core::json::Object{};
                body["root"] = Utf8(hstring{ folder });
                body["recursive"] = true;
                body["workers"] = ScanWorkers;
                co_await RequestJsonAsync(hstring{ L"POST" }, L"/v1/library/scan",
                                          wm::core::json::Serialize(body, false));
            }
        }

        std::wstring summary = L"曲库分析完成：本次新增 " + std::to_wstring(totalIndexed) +
                               L" 首，跳过已分析 " + std::to_wstring(totalSkipped) +
                               L" 首，失败 " + std::to_wstring(totalFailed) + L" 首";
        if (totalIndexed == 0 && totalFailed == 0 && totalSkipped > 0)
        {
            summary = L"曲库已全部分析过（跳过 " + std::to_wstring(totalSkipped) + L" 首），没有需要新分析的文件";
        }
        if (!errors.empty())
        {
            summary += L"；" + errors;
        }
        co_return hstring{ summary };
    }

    IAsyncOperation<hstring> RecommendService::AnalyzeTrackAsync(std::wstring filePath)
    {
        if (filePath.empty())
        {
            co_return hstring{ L"当前没有在播本地文件，结构分析只支持本地曲目。" };
        }

        hstring const startError = co_await EnsureStartedAsync();
        if (!startError.empty())
        {
            co_return startError;
        }

        // 跳过检查：这首在引擎里已经有当前版本的全曲曲线就直接成功，
        // 别让重复点击把已分析的歌再解码一遍（那要几十秒）。
        auto existing = co_await RequestJsonAsync(hstring{ L"GET" },
                                                  L"/v1/analysis?file_path=" + EncodeQuery(filePath), {});
        auto known = existing.empty() ? std::nullopt : wm::core::json::Parse(Utf8(existing));
        if (known && HasFullCurve(*known))
        {
            co_return hstring{};
        }

        m_stage = static_cast<int>(Stage::Analyzing);
        struct AnalyzeExit
        {
            std::atomic_int& stage;
            ~AnalyzeExit() { stage.store(static_cast<int>(RecommendService::Stage::Ready)); }
        } analyzeExit{ m_stage };

        wm::core::json::Value body = wm::core::json::Object{};
        body["file_path"] = Utf8(hstring{ filePath });
        auto text = co_await RequestJsonAsync(hstring{ L"POST" }, L"/v1/tracks/index",
                                              wm::core::json::Serialize(body, false));
        auto parsed = text.empty() ? std::nullopt : wm::core::json::Parse(Utf8(text));
        if (parsed && parsed->Find("track_id") != nullptr)
        {
            co_return hstring{};
        }
        co_return hstring{ L"《" + TrackDisplayName(filePath) + L"》分析失败：" + std::wstring{ m_lastError } };
    }

    void RecommendService::ForgetTimeline(std::wstring const& filePath)
    {
        std::lock_guard lock{ m_timelineMutex };
        m_timelines.erase(filePath);
    }

    IAsyncOperation<hstring> RecommendService::FeedStateTextAsync()
    {
        auto text = co_await CallAfterStartAsync(hstring{ L"GET" },
                                                 L"/v1/feed/state?user_id=local-user", {});
        if (text.empty())
        {
            co_return m_lastError;
        }
        auto parsed = wm::core::json::Parse(Utf8(text));
        if (!parsed)
        {
            co_return m_lastError;
        }
        auto const* hasHistory = parsed->Find("has_history");
        if (hasHistory == nullptr || !hasHistory->asBool())
        {
            co_return hstring{ L"还没有听歌行为：多听 / 点喜欢，推荐会越来越懂你" };
        }
        // Scope vectors are high-dimensional; summarize honestly without
        // pretending to know which "mood" they encode.
        int present = 0;
        for (char const* key : { "short_term", "medium_term", "long_term" })
        {
            if (auto const* scope = parsed->Find(key);
                scope != nullptr && scope->isObject() && !scope->asObject().empty())
            {
                ++present;
            }
        }
        co_return hstring{ L"口味画像已积累（" + std::to_wstring(present) + L"/3 个时间尺度）" };
    }
} // namespace wm::app
