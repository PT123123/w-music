# w-music

类 QQ 音乐的 Windows 桌面播放器：**WinUI 3 (C++/WinRT)** 界面 + **MediaPlayerElement** 播放 + **WASAPI loopback** 实时频谱。曲库本地优先，同时内置 **QQ 音乐在线源**（搜索 / 扫码登录 / 试听 / 歌词 / 下载），并接入姊妹项目 [music-recommend](https://github.com/PT123123/music-recommend) 提供**基于音频分析的本地个性化推荐**。

## 技术选型

| 层面 | 选择 | 说明 |
| --- | --- | --- |
| UI | WinUI 3 (Windows App SDK 2.3.1) + C++/WinRT | XAML、`x:Bind`、NavigationView |
| 播放 | `Windows.Media.Playback.MediaPlayer` 挂到 `MediaPlayerElement` | 解码交给 Media Foundation，支持 mp3/flac/m4a/wav… |
| 频谱 | WASAPI loopback 采集 + FFT | `IMMDeviceEnumerator` + `IAudioClient(AUDCLNT_STREAMFLAGS_LOOPBACK)` |
| 持久化 | 单个 JSON（core 层自带解析器） | `%LOCALAPPDATA%\w-music\library.json`，无外部依赖 |
| 数据/算法 | 平台无关 C++17（见 `core/`） | FFT、频谱、LRC 解析、曲库/歌单、播放队列、在线源引擎 |
| 在线源 | QQ 音乐官方 Web 接口直连（`QqSource`） | 搜索 / 歌词 / 扫码登录 / 试听 vkey 直链；会话 cookie 持久化到 `settings.json` |

## 目录结构

```
core/                     平台无关核心层（可用 g++ 直接编译并单测）
  include/wm/core/        Fft, SpectrumAnalyzer, LyricParser, Json, LibraryStore, PlayQueue,
                          OnlineSources（QqSource / QqLoginFlow）, ProviderEngine, ProviderAdapter
  src/  tests/            344 项断言（3 个测试程序），见下方"核心层测试"
src/w-music/              WinUI 3 应用
  App.* / MainWindow.*    应用入口 + 导航（我的音乐 / 推荐 / 在线 / 正在播放）+ 底部播放条 + 系统托盘
  Models.*  Models/       TrackItem / PlaylistItem / LyricLineItem / OnlineTrackItem / QualityChipItem /
                          RecommendItem / CategoryItem（XAML 可绑定）
  ViewModels.*  ViewModels/  PlayerViewModel / LibraryViewModel / RecommendViewModel
  Services/               LibraryService（扫描/持久化/歌单）、OnlineProviderService（在线源，含 QQ 直连）、
                          RecommendService（本地推荐引擎进程管理 + HTTP 客户端）、
                          BuiltinProviders（内置 CC 授权源）、DiscoverSettings（设置/QQ 登录态持久化）、
                          TrayIcon（Shell_NotifyIcon 托盘）、AppPaths、Services（单例）
  Audio/WasapiLoopback.*  WASAPI loopback 采集线程
  Controls/SpectrumView.* 直接操作 Rectangle 的频谱绘制（不走绑定，省开销）
  Controls/StructureTimelineView.* 全曲响度曲线 + 段落色块的 Canvas 绘制（同上，不走绑定）
  Views/                  LibraryPage / RecommendPage / OnlinePage / NowPlayingPage
adapters/                 适配器模板与文档（真实适配器放外部目录，见下）
tools/gen_assets.py       生成 MSIX 占位图标（历史保留）
tools/gen_icon.ps1        生成 Assets\app.ico（窗口/托盘/任务栏图标）
```

## 构建与运行

需要 **Visual Studio 2022**（"使用 C++ 的桌面开发"）、**Windows 10 SDK 10.0.26100**，以及 **just**
（`just --version` 能跑就行；本机在 `C:\Users\<你>\Tools\just.exe`）。

```powershell
just                    # 列出全部 recipe
just build              # 全量：投影 → IDL → cppwinrt → build.ninja → ninja（不跑单测）
just fast               # 复用已生成的投影，只重编（改 .cpp 时的内循环）
just test               # 跑 core 单测
just run                # 启动 build\w-music.exe（只运行，不构建）
just launch             # 同 just run（别名）
just workshop-deploy    # Release 构建 → 部署到 C:\workshop\w-music-<版本> → 启动
just deploy-workshop    # 同 workshop-deploy（别名）
just gen                # 强制重生成 C++/WinRT 投影后再构建（改过 .idl 时用）
just clean              # 删掉 build\（下次全量重生成，约 2 分钟）
just clean-soft         # 只删 obj / exe / 日志，保留上千个投影头文件
just tools              # 只打印探到的工具链路径
```

`justfile` 只是**最顶层入口**，每个 recipe 都把开关转发给 `build.ps1` → `tools\dev-build.ps1`，
后者是构建逻辑的唯一出处。两个 ps1 也都还能直接用：
`.\build.ps1 [-NoGen] [-NoTests] [-Clean] [-Release] [-ListOnly]`。整条链路是**纯 PowerShell + Ninja**——
不用 MSBuild、不用 .bat、不用 vcvars、也不经 git-bash。

脚本自己用 `Microsoft.VisualStudio.DevShell.dll`（纯 PowerShell）进 VS 环境，
然后：生成 Windows SDK + WinUI(WindowsAppSDK 全量元数据) 的 C++/WinRT 投影 → midlrt 编译 `*.idl`
→ `cppwinrt -component` 生成应用运行时类 → 生成 `build\build.ninja` → 跑 ninja 编译 `core/`
（并链接执行单测）与 `src/w-music/` 的各编译单元。产物在 `build\`。

> **提速备注**：`Enter-VsDevShell` 在本机每次要 40–50s，所以脚本把它的 `PATH/INCLUDE/LIB/LIBPATH`
> 缓存到 `build\toolenv.json`（VS/SDK 升级后 `cl.exe` 探不到会自动重算，`just clean` 会一并删掉）。
> 另外生成的 shim / `.g.cpp` 替身只在内容变化时才落盘，否则 mtime 一变 ninja 就会重编 11 个单元。
> 实测空转 `just fast` 从 ~53s 降到 ~13s。

> 本机没有 VS 的 "C++ v143 UWP tools" 组件（即 C++ XAML markup compiler，`Microsoft.Windows.UI.Xaml.Cpp.targets`），
> 所以**不做 MSIX 打包**；XAML 由 `tools\xaml-markup.ps1` 直接驱动 XamlCompiler 生成
> `build\gen\component\w_music\*.xaml.g.h` 与 XBF，非打包 WinUI 3 应用可正常构建运行。
> 产物 `build\w-music.exe` 依赖已注册的 **WindowsAppRuntime 2.3.1 框架包**（引导程序找不到会弹框提示）。
> `just run` 只启动界面（不构建），构建和单测分别用 `just build` / `just test`。

> **.idl 必须存成「UTF-8 with BOM」**：midlrt 对无 BOM 的文件按系统 ANSI 码页（本机 936）解码，
> 中文注释行尾的某些 UTF-8 字节会把下一行成员吞进注释——成员从 winmd 里静默消失（只在 C4819
> 警告里留一丝痕迹）。`dev-build.ps1` 现在会对非 ASCII 且无 BOM 的 .idl 直接报错拒绝构建。

### Release 构建与工作台部署（`just workshop-deploy`）

```powershell
just workshop-deploy    # 版本号 +1 → Release 构建 → 部署到 C:\workshop\w-music-<版本> → 启动
```

- `just build` 是**未优化**的 Debug 配置（`cl.exe` 不给 `/O` 就是 `/Od`）；`just workshop-deploy` 走
  `-Release`（`/O2 /Oi /Gy /DNDEBUG`），也就是 `.\build.ps1 -Release`。两套配置共用 `build\` 与同一份
  obj 文件名（这里没有 MSBuild 的 Debug/Release 输出目录），所以**切换配置 = 整树重编**：ninja 靠命令行
  变化自己发现，脚本额外打一行 `config : Release (was Debug …)` 把这件事说出来。
- 版本号只有一处：仓库根的 **`version.txt`**。`just workshop-deploy` **先**把它 patch +1、同步进
  `Package.appxmanifest` / `app.manifest` 的身份版本，**再**构建——顺序不能换：`tools\dev-build.ps1`
  用它的值生成 `build\obj\version.rc`，把版本作为 VERSIONINFO 资源嵌进 exe。先构建后改号的话，
  `C:\workshop\w-music-<版本>` 里的二进制会报着上一个版本号，之后分不清哪个目录是哪个构建；
  部署收尾会把目录名和 `(Get-Item w-music.exe).VersionInfo` 对一遍。
- 目录里装的是**能跑起来所需的全部文件**（非打包 WinUI 3 应用按 exe 所在目录解析一切，没有包可读）：
  `w-music.exe`、`Microsoft.WindowsAppRuntime.Bootstrap.dll`（exe 按名字导入它，系统只搜 exe 目录与
  系统路径，不会去 NuGet 缓存里找）、`app.ico`（窗口/托盘图标按路径加载）、`w_music\*.xbf`
  （每个 `InitializeComponent()` 都走 `ms-appx:///w_music/<页>.xaml`，而 `ms-appx:///` 就是 exe 目录）。
  用户数据（`library.json` / `settings.json` / `providers`）仍在 `%LOCALAPPDATA%\w-music`，换构建不动它。
- 同一个版本再部署会先复制到临时目录，校验通过后再替换正式目录（免得上一版删掉的页面 `.xbf` 残留成幽灵页面）；
  若那个目录里的 `w-music.exe` 正在运行，脚本会直接拒绝并提示先从托盘退出，而不是删一半。
- **新旧版本交接**：旧版本还在跑时启动新版本，新版本会让旧版本**优雅退出**——投递
  `WM_TRAY_GRACEFUL_EXIT`（`WM_APP+3`，`TrayIcon` 收到后走托盘"退出"的同一条清理路径：移除托盘
  图标、停推荐引擎子进程、正常关窗），等旧进程退干净（最多 6 秒）再把互斥量接过来自己启动。
  判定标准是 exe 路径（每个版本一个 workshop 目录，路径不同即"另一个构建"）；同一个 exe 双击
  第二次仍是老的"唤到前台"。0.1.21 及更早的旧实例不认识退出消息，新版本等超时后退回"唤到前台"，
  所以 **0.1.21 → 0.1.22 的这一次更新要手动退出一次旧实例**，之后所有版本间的交接全自动；
  全程不杀进程、不会双实例并行抢音频。交接过程在 `diag.log` 里有 `handoff ->` 系列痕迹。

首次启动 → 「**我的音乐**」页点 **添加音乐文件夹** → 选你的音乐目录 → 递归扫描并读取 `MusicProperties` 元数据建库。

> 界面结构（每页放什么、有哪些按键、有哪些提示）见 [docs/ui-architecture.md](docs/ui-architecture.md)。
> 侧栏只有三页：**我的音乐 / 推荐 / 在线**（页脚另有「正在播放」）——本机曲库只出现一次，
> 「推荐」一词在界面上只指推荐页那件事（播放模式里的「推荐流」已改名为「智能连播」）。

## 已实现的功能

### 1. 我的音乐页（曲库）
- 「**添加音乐文件夹**」走 shell 的 `IFileOpenDialog`（`FOS_PICKFOLDERS`）拿**绝对路径**：系统 COM 类，
  非打包进程也能解析。不用 `Windows.Storage.Pickers.FolderPicker` + `FutureAccessList`——那两个绑在
  **包身份**上，本应用是非打包的，调用即 `0x80040154 没有注册类`。
- **这个对话框开在自己的 STA 线程上，不占用 XAML 线程**：`IFileOpenDialog::Show` 只有等对话框立起来之后
  才开始泵消息，之前的 `CoCreateInstance`、恢复上次位置、枚举 shell 命名空间（还有任何注入本进程的
  shell 扩展）全都**没有消息泵**。0.1.27 直接在 UI 线程上调它，点一下就可能整窗未响应
  ——WER 记了一条 `AppHangTransient`（w-music.exe 0.1.27.0），`diag.log` 里那一轮连一行 `add-folder` 都没有，
  因为旧代码在这段路径上一个检查点都没打。现在：对话框在独立线程 Show，协程每 50ms 轮询等待、UI 线程照常泵消息；
  打开前把初始位置定成「最近一个还在磁盘上的曲库文件夹」，否则退回系统"音乐"文件夹，不再让 shell 去恢复
  可能已经拔掉的盘。`diag.log` 新增 `pick: dialog opening` / `not answered after 5s` /
  `dialog answered after <ms>ms path=…`，下次再卡就能直接指出卡在哪一段、卡了多久。
  两条机制都有独立探针兜底：`tools\pick_thread_probe.cpp`（`pwsh -File tools\pick-thread-probe.ps1`，五条断言）——
  对照臂证明 owner 线程一旦不停泵，自己的 `WM_TIMER` 心跳直接归零，而同样的停顿挪到工作线程上心跳照走；
  另一臂证明 owner 窗口在主线程、对话框在别的线程 Show 时，选定的文件夹仍能正常取回。
- 因此曲库记录的是路径而不是授权 token：`scanFolders` 与 `library.json` 一起放在
  `%LOCALAPPDATA%\w-music`，**部署新版本只换 `C:\workshop\w-music-<版本>` 目录，曲库与歌单不受影响**。
- 递归扫描，读取标题/艺术家/专辑/时长/码率，重扫不会清掉播放次数与喜爱状态；扫描按 100 首一批入库并落盘，
  中途崩溃也能在下一次启动时被重扫接上。收尾（歌单计数/落盘）出错只记 `diag.log`，不会把已导入的歌报成"导入失败"。
- **容器存 WinRT 对象不用 `map[id] = item`**：下标运算会**默认构造**一个 `TrackItem`，而 C++/WinRT 给可激活
  类生成的默认构造走的是**类激活**（RoActivateInstance）——非打包进程没有类注册，于是 `RefreshTracks()` /
  `RefreshPlaylists()` 在放进第一行之后就被 `0x80040154 没有注册类` 打断：`library.json` 明明读到了 271 首，
  侧栏歌单却一直空白，状态条还报"导入失败：没有注册类"。改用 `insert_or_assign`（只赋值，不默认构造）；
  扫描入库那条路一直用 `emplace`，所以它从没坏过——这正是"歌过一会儿又自己冒出来"的原因。
  `diag.log` 的 `bound lists tracks=… playlists=…` 行用来看两条列表有没有真被填上（正常应为 tracks=<曲库数> playlists=2+N）。
- 我的音乐页提供三种排法（**全部 / 最近添加 / 常听**，chip 单选，默认「全部」），
  以及本机曲库搜索（标题/艺术家/专辑）、**随机放一批**（从曲库里随机挑 20 首连播）、
  歌单侧栏（新建/删除/选中后播放）。视图 chip 与搜索框在同一行，计数沉在页脚。
  改版前的「发现音乐」页与本页展示的是同一份本机曲库，已删除并折进本页的三种排法。
- **同屏不出现同一个名字两次**：左栏顶部原来有个「全部音乐」按钮，和右边标题撞了，
  已改成栏目标题「歌单」；「全部音乐」只在右边留一枚返回胶囊（选中歌单时才出现，
  和三枚排法 chip 占同一个位置，版面不跳）。
- **播放键放的就是屏幕上这一批**：文案随当前范围翻（播放全部音乐 / 播放最近添加 / 播放常听 /
  播放歌单 / 播放这 N 首），实际播放的是搜索过滤后剩下的这批——和点行首时的队列一致。
  没有选中自建歌单时「删除歌单」是灰的，鼠标停上去说明原因。

### 2. 在线页（独立 tab）
- 导航栏单独一个「**在线**」标签：选源 → 关键词搜索 → 行内按钮**试听 / 下载**，
  支持多选批量下载；三个下载入口统一走并发队列（可取消/重试/断点续传），下载完成自动导入本地曲库（「我的音乐」直接可见），歌词条件允许时顺带存 `.lrc`。
- **内置源：QQ 音乐**（官方 Web 接口直连，`core/src/OnlineSources.cpp` 的 `QqSource`）。
  关键词搜索 → 行内**试听 / 下载**（登录后按账号权限取 vkey 直链，未登录仅免费音质）→ 下载完成自动导入曲库 → **歌词**随播放自动加载（QQ 歌词接口 `nobase64=1` 纯文本 LRC）。
  - **扫码登录**：QQ 区「扫码登录」按钮 → 弹出二维码对话框 → 轮询扫码/确认状态 → 成功后把会话 cookie 与 uin 持久化到 `settings.json`，重启自动恢复；登录后试听/下载继承当前账号的会员权益。点「退出登录」可随时清除。
  - 登录流程实现在 `core` 层（`QqLoginFlow`：取二维码 → `qrsig` → `hash33` 算 `ptqrtoken` → 轮询 `ptuiCB`），与 UI 解耦，便于单测。
- **内置源：ccMixter**（零配置可用）。ccMixter 是创作者自愿共享的 CC 授权社区音乐，公开 JSON 接口；
  因为其文件直链要求浏览器式 UA + Referer（播放器发不了），试听走"程序缓存到本地再播"（`preview: "cache"`），
  下载则带上适配器声明的请求头直取无损 FLAC。搜索按标签进行（jazz / piano / remix / acapella…）。
- **外部可插拔适配器**。把站点规则写成 JSON 放进 `%LOCALAPPDATA%\w-music\providers`
  （或 `WMUSIC_PROVIDER_DIR`，或 `<exe>\adapters`），点「重新加载」生效，**不用重新编译**；
  外部适配器与内置源同 id 时**覆盖内置**。字段说明见 `adapters/README.md`，模板 `adapters/template.json.example`，
  Jamendo（需免费 client_id）模板 `adapters/jamendo.json.example`。
- 引擎是通用的（`core/src/ProviderEngine.cpp`）：模板渲染 → HTTP → 按 `itemPattern`(HTML 正则)
  或 `listPath`(JSON 路径，`"$"` 为根数组) 切分记录，支持 `flattenPath`（嵌套文件数组展开）、
  字段提取（`regex` / `json` / `static`）→ 可选 detail 二次请求拿真实地址 → 可选 lyric。

> 版权提示：QQ 音乐是版权商业内容。内置源只调用其**公开 Web 接口**（搜索 / 歌词 / 扫码登录 / 试听直链），
> 不逆向私有加密协议；请用本人账号并遵守服务条款，下载内容仅限个人试听，勿再分发。

### 3. 列表管理
- 歌单：`新建 / 删除 / 重命名 / 加入曲目`，内置「我喜欢的音乐」「最近播放」（不可删除）。
- 喜爱：曲目行心形按钮、播放条、正在播放页均可切换，自动同步到内置喜爱歌单。
- 播放队列：`顺序播放 / 列表循环 / 随机播放 / 单曲循环`，随机模式保证一轮内不重复。
  五种模式（含默认的「智能连播」）在底部播放条右侧、主题按钮旁**常驻成一行胶囊**，白底那枚即当前模式，
  点哪枚直接切到哪枚；中间那枚图标按钮保留「按顺序循环切换」的老用法，两处共用同一个 `Player.Mode`
  （正在播放页的模式按钮也在同一条 `PropertyChanged("Mode")` 链上同步）。
- 点任意曲目即以**当前列表**为队列播放（下一曲有上下文）。

### 4. 歌词
- LRC 解析支持：`[mm:ss.xx]`、`[mm:ss]`、`[mm:ss:xx]`、一行多时间标签、`[offset:±ms]`、`<mm:ss.xx>` 增强逐字标签（自动剥离）、UTF-8 / UTF-16(BOM) / 换行符混合。
- 自动查找歌词：音乐文件同目录同名 `.lrc` → `lyrics\` 子目录 → 同名子目录。
- 实时高亮 + 自动居中滚动；**点击任意行跳转到该时间点**；`±0.5s` 微调整体偏移、可重置。
- **每行歌词带本地引擎的段落标记**（见 §6）：行左缘一条竖色带 = 这句落在哪个段落（同一段落反复出现 = 同一种颜色），
  段落**第一句**前面挂一枚小标签写「副歌 · A」「未命名 · B」。颜色与时间轴色块同源
  （`Controls/StructureTimelineView` 的 `StructureGroupColor`，两处不会是两种配色）。
  时间按 `(行时间 + 歌词偏移) / 1000` 秒算，所以 `±0.5s` 微调之后标记会跟着挪；歌词是后到的、
  偏移可能被改掉，这两条都走 `PropertyChanged("Lyrics" / "LyricOffsetMs")` 重贴一遍。
- **只有全曲分析才往歌词上贴**：旧版分析的段落时间是那 45 秒窗口里的相对偏移，贴到歌词上就等于把
  「窗口第 5 秒」读成「全曲第 5 秒」，所以 `analysis_scope != full_track` 时一律清空标记（宁可没有，不摆错的）。
  落在两段之间的缝隙里也不硬塞一个相近段落。

### 5. 推荐页（本地 MIR 引擎）
- 引擎是独立仓库 **[music-recommend](https://github.com/PT123123/music-recommend)**
  （`git@github.com:PT123123/music-recommend.git`）：对本地 MP3/WAV 做 MIR 特征提取
  （MFCC / 色度 / 节奏 / 和声 / 人声 / 结构）→ SQLite + FAISS → 歌曲相似 / 固定曲风 / 带时间衰减的动态 Feed，
  **全部来自音频分析，不是平台热榜或人工标签**。
- w-music 通过 `Services/RecommendService` 以**子进程**方式拉起引擎的 FastAPI 服务
  （`<引擎目录>\.venv\Scripts\python.exe scripts\run_server.py --port 26128`，仅监听 127.0.0.1），
  并挂到 kill-on-close 的 Job Object 上——w-music 退出引擎随之退出，端口上已有健康引擎时直接复用。
- 「**推荐**」页提供四类入口，全部走引擎同一套「库内分位」打分路径：
  - **重新生成 / 换一批**：带时间衰减的口味画像；
  - **曲风分类**：引擎 `categories.yaml` 的 **22 条预设**（高能量 / 低刺激 / 强节奏 / 明亮音色 / 极致高音女声 /
    低沉人声 / 纯音乐 / 慢速抒情 / 说唱感…），chips 自动换行；
  - **本曲库里自动发现的类别**（`auto-*`）：引擎在分位空间上做 KMeans，k 由轮廓系数在 [4,12] 中选，
    每簇 ≥ max(4, 4%×库)，查询目标直接来自簇质心；chip 上标成员数，标题行写 `k / 轮廓系数`，
    「分析曲库」完成后自动重取（曲库换了类别跟着重标定）；
  - **按描述找**：一句中文（如「安静又明亮的纯音乐」「不要快节奏」）交给引擎的 142 词词表做最长匹配，
    否定会翻转目标分位。
  另有 **像现在这首**（以当前播放曲目为种子）、**分析曲库**（把「我的音乐」里添加的文件夹交给引擎
  增量分析：新增 43s/首、重扫跳过不变文件）。
  页头一句话说的是「从你本机的歌里，下一首想听什么？」，机制说明也写成人话
  （「相似度是听音频算出来的（全部在本机跑），不看任何平台的标签。」），界面上不留 `Feed` 这类内部词。
- **「推荐引擎」折叠卡片**：引擎状态、引擎目录、打开目录、重启引擎、启动预热开关都收在这一张卡里，
  标题随状态翻转（运行中 / 启动中 / 正在分析曲库 / 未运行），并写明目录是从哪来的
  （环境变量 `WMUSIC_RECOMMEND_DIR` / 界面里保存的 / 默认位置）和缓存、设置文件的实际路径。
  改版前这些只能手改 `settings.json`，配错了界面上看不出问题。
- **智能连播（原「推荐流」）是默认播放模式**：下一首不再实时问引擎，而是从**预取缓冲**同步出队——切歌零等待。
  缓冲由后台协程维护：磁盘缓存里的上一份 feed 先行垫底（离线种子，引擎冷启动的几秒到几分钟里
  「下一曲」也有货），引擎就绪后走 `POST /v1/feed/next` 按口味画像增量补货（低于 4 首补、上限 6 首，
  请求带缓冲内曲目做排除；本地再避开最近 30 首播过的与本会话跳过/差评过的）。流按**时间窗**组织
  （深夜/清晨/上午/午间/下午/傍晚/夜晚）：跨窗自动整流重算，在途的旧窗口答案作废，旧余量撑到新流
  就绪（绝不空窗）。全程**不弹任何选择框**；缓冲空时降级为顺序队列推进并诚实标注「智能连播还没就绪」，
  绝不阻塞。播放的曲子追加进队列，所以上一曲/下一曲在智能连播里也能自然回退/前进。
- **正在播放页新增「接下来」卡片**：智能连播模式显示预取缓冲的前 3 行预告（点谁播谁、它前面的预告一并
  出队；「换一个」跳过当前预告并后台补新），底行诚实说明状态（已预载几首 / 引擎预热中先用顺序顶上）。
  顺序类模式显示队列的非破坏性预览（`PlayQueue::PeekNext`，标「顺序」）；随机模式明确「不预告下一首」。
- **点赞/差评走手势，不打断播放**（正在播放页封面区）：左滑 = 差评（回传引擎 + **从当前播放队列移除**
  + 立即流向智能连播下一首，同曲预告一并清出缓冲），右滑 = 点赞（回传引擎加权口味画像），长按封面 = 差评；
  动作只给一行 2.6 秒的轻提示。曲库曲没有引擎的内容 hash，feedback 按文件路径发送，由引擎做只读解析
  （`/v1/feed/feedback` 接受可选 `file_path`，未分析过的文件 404、静默跳过）。
- **主动探索留在推荐页**：聚类 chips（预设 + 自动发现）点进去就是一份可播放列表；「与我正在听的
  相似」= "更多 like this"。推荐行的播放顺序由队列接管（修掉了推荐列表放完一首就停的 bug——`rec:`
  行不在曲库索引里，Next/MediaEnded 现在从旁路表解析）。
- 每行推荐带**匹配度**（引擎归一化分数）与**推荐理由**（真实计算的分组相似度）；文件自带 tag 时另起一行
  显示「文件标签：曲风 · 语种」——那是文件自己的声明，不是音频分析出的结论。
- **回答落在应用目录里**：`%LOCALAPPDATA%\w-music\recommend-cache.json`（`core::RecommendCache`），
  存的是引擎的**原始 JSON 回答**（最多 32 条 / 单条 ≤ 512 KiB），换安装、换构建都不丢。打开页面时
  先把缓存里的上一次结果画出来（chips、自动发现类别、列表都是），再在后台问引擎要最新的，
  列表上方写明「**以下是 N 分钟前的结果，正在向引擎要最新的**」；缓存与实时回答走**同一套解析函数**，
  所以同一段 JSON 不会被解释成两种结果。
- **慢在哪里要说清楚**：等待条不再只是一个转圈，而是分阶段说明——「正在启动本地推荐引擎（首次约 5～10 秒）」
  / 「引擎正在分析曲库，这个请求排在它后面」 / 「正在向本地引擎查询」。首次进过这一页后
  `settings.json` 记 `recommendPrewarm: true`，下次启动就在后台把引擎拉起来，冷启动的等待被挪到开机阶段。
- 缓存的**诚实边界**：每条回答按曲库规模打指纹（`lib:<曲目数>`），曲库变了旧答案不再充当新答案；
  「分析曲库」（真的入库了新特征）与「重置口味」都会清掉缓存；**与我正在听的相似**不缓存
  （种子是当前这一首歌，隔天问已经答非所问）。任何一份缓存结果的展示门槛是 **14 天**
  （`kMaxUsableMs`），超过就连「旧结果」也不画；每次动作仍然会向引擎要一次最新答案，
  缓存只负责**先有内容可看**，不负责冒充最新。请求耗时逐条写进 `diag.log`（`rec http /v1/…=NNNms`）。
- 列表下方固定挂一条**诚实说明**（引擎每次类别回答都随结果返回的元数据）：落点在库里覆盖多少首
  （`support` / `low_support`，低于门槛时写明「这是按目标凑出来的排名，不是这类歌有这么多」）、实际生效的
  硬过滤及其中哪些只是阈值化**估计**（人声 / 纯音乐判定实测不可靠）、被忽略或无数据可排的维度、写错了的
  过滤条件（只报告不生效），以及文本查询里**答不了的词与原因**（情绪词没有本地测量支撑、语种/曲风无 tag
  可比对时不做近似猜测，改走 `genre_proxies` / `vocal_proxies` 会注明是听感近似）。
- 引擎目录解析顺序：环境变量 `WMUSIC_RECOMMEND_DIR` → `settings.json` 的 `recommendServerDir` →
  `<桌面>\music-recommend`；端口可用 `recommendServerPort` 覆盖（默认 26128）。


### 6. 正在播放页：结构时间轴 + 本曲分析（全曲动态、段落、事件）
- 数据只来自引擎的两个只读端点，播放器不自己复制 MIR 算法：
  - `GET /v1/analysis?file_path=…` 带回 `duration_seconds` + `stale` + `track_id` + `analysis_scope` +
    `dynamics.{time_seconds, rms_norm, meta, events}` + `segments[].{start, end, label, group, boundary_confidence, label_confidence}`；
  - 拿到的 `track_id` 再问一次 `GET /v1/tracks/{track_id}`：BPM / 调性 / 和弦 / 响度分布 / 人声这些**标量列**
    只在这一份里，`features_json` 里还带着「这几个数字究竟测在哪一段音频上」（`analysis_window`）和引擎自己那句
    `field_meaning`（例如 `bass_energy_ratio` 是 20–250 Hz 的比例，不是贝斯这条乐器轨）。
  界面不从曲线反推响度尺度：`dynamics.meta` 自己声明单位（dBFS）、平均电平、电平范围、每格几秒，照抄不猜。
  v3 的曲线走引擎自己的秒栅格（`time_seconds` + `rms_norm`）；旧的 64 点 `energy_curve` 没有时间轴，
  根本无法摆到时间线上，所以不画。

- 渲染在 `Controls/StructureTimelineView`（纯 C++ + Canvas，与 `SpectrumView` 同一套路）：固定 96 个柱位、
  14 个色块的形状池，只在 `SizeChanged` 整体重排，播放头每 tick 走 `SetPosition` 的快路；
  段落色块按重复组的字母取色（同一组 = 同一颜色，反复出现的副歌自然同色），边界竖线的透明度就是 `boundary_confidence`。
- **判定分数一律摆在界面上**：每张段落卡片第三行是「边界 0.74 · 命名 0.31」，每枚事件胶囊第二行是「置信 0.61」。
  边界可信不等于命名可信——
  没有监督模型时引擎把内部段落留成 `unknown`（界面写「未命名」），信息交给 A/B/C 分组承载。
  底栏一句「共 N 段 · 重复归为 M 组（同色就是同一段落反复出现）· 响度 K 点。」
- **时间轴下面还有「本曲分析」卡片**（就在歌词那一栏里，歌词上方）：一行状态（`本地引擎 · 全曲 + 最响窗口` /
  `本地引擎 · 最响窗口`）+ 六行数字（全曲响度曲线的尺度、节奏、调性与和声、响度分布、人声与配器、段落序列与重复分组），
  外加一排**动态事件胶囊**（堆叠 / 峰值 / 抽空 / 回落 / 释放）——点胶囊直接 seek 到那个时刻，
  鼠标停上去是引擎自己的证据串（`rms_rise:+14.1dB_over_18s`），想知道这个峰值凭什么算出来就看得见。
- **每个数字都带着它测自哪一段音频**：v3 之后动态 / 结构 / 响度分布是全曲，而 BPM / 调性 / 和声 / 人声 / 配器
  引擎仍然只在**最响的 45 秒窗口**上测，所以这几行写「（最响的 0:50–1:35 窗口）」而不是含糊过去。
  底注再补三句实话：引擎声明哪些是估计值（`estimate_flags`：和弦 / 旋律音高 / 人声存在 / 乐器能量 / 段落结构 / 动态事件）、
  「置信度是未校准的模型分数，不能当概率读」、以及 `field_meaning` 里那些「这个代理量**不是**什么」。
- 卡片只在引擎真的给出这一首的行时才出现（`a.ok` 为假就整张折叠），不摆空卡片；切歌时逐首清空
  （`AnalysisStateText` 回到「读取中…」），非本地文件（在线曲）不显示。
- 时间轴上点任意位置即 seek，段落卡片点进去从该段起点播。事件用 `Tapped` 而不是 `PointerPressed`：
  WinUI 3 的 `PointerRoutedEventArgs` 没有 `GetPosition`（`TappedRoutedEventArgs` 有）。
- x 轴不只信 `duration_seconds`：那是容器声明的秒数，尾部静音被剪掉、解码精度差异都可能让它比真实音频短，
  于是 `RecommendService::ParseTimeline` 取「曲线最后一格的右边界 / 最后一个段落末尾 / `duration_seconds`」三者最大值。
  引擎侧有对应的机器门：`tests/test_analysis_v2.py` 断言曲线覆盖范围与段落末尾都必须落在 `duration_seconds` 内，
  并把时长故意谎报成 28 秒做过反向对照（确凿失败在 `assert (29.75 + 0.25) <= (28.0 + 1e-06)`）。
- 不会为了一张曲线冷启动 Python：只有引擎已就绪、或上次打开过「推荐」页（`Settings().RecommendPrewarm()`）
  才发这个请求，否则卡片直接说明「结构分析要用本地推荐引擎；用过「推荐」页后这里会自动出曲线」。
  整个回传走 `fire_and_forget` + try/catch：一次 `stowed exception` 就足以让整个播放器没命，而一条曲线不值这个价。
- 迟到的答案会被丢弃（回调里比对载荷的 `filePath` 与当前曲目），在途请求未回来时不重复发起；
  内存里最多留 40 首分析（`TrackTimeline` 一份里同时装曲线、段落、事件和标量行），「分析曲库」之后整份作废重取
  （`InvalidateCache()` 先清它，否则画的是旧算法的分段）。命中条件是 `ok || analysis.ok`：
  旧版行虽然没有曲线，标量行照样值得缓存住，否则每次进这一页都多发两次 HTTP。
- **旧曲库不会假装有新数据**：改造之前入库的行没有全曲曲线，时间轴会明写「这首歌还是旧版分析，没有全曲响度曲线；
  在「推荐」页重新分析曲库后有」，「本曲分析」卡片里的数字则全部带「（最响的 … 窗口）」前缀 +
  一句「重新分析曲库后段落与响度曲线才覆盖全曲」。实测本机这 93 首库 `analysis_version` / `dynamics_json` 全为 NULL
  （最后一次分析 2026-09-25，`max(analyzed_at)`），所以在重新分析之前**画不出全曲形状**——这是事实，不是渲染失败。
- **窗口里的段落一律不画到全曲轴上**：旧行的 `segments` 其实存在，但那是最响的 45 秒窗口内的相对偏移
  （实测本机库里一条旧行：8 段铺在 0–45 秒，而 `duration_seconds` = 190.67，
  且 `label` / `group` / 两个置信度全为 NULL）。
  把它们画出来等于把窗口的形状冒充成这首歌的形状，所以 `ParseTimeline` 只在 `analysis_scope == "full_track"`
  时才收下 `segments` 与 `dynamics.events`——时间轴色块、段落卡片、歌词上的标记同为一个门（旧库里这几处都是空的，
  只有卡片里带窗口前缀的标量还在）。段落序列 (`segment_type_sequence`) 属于「引擎自己写的字符串」而不是时间戳，
  旧行照旧显示，但前缀会写明它测自哪个窗口。
  歌词上的段落标记也属于「只有全曲数据才画」的那一类，旧库里歌词是干净的。
- 这一段的效果只能靠 `diag.log` 核对（桌面 UI 不允许脚本点）：`rec http /v1/analysis?file_path=…=NNNms`、
  `rec http /v1/tracks/…=NNNms` 是两次请求，`rec analysis segs=N pts=K events=E fullTrack=0|1 row=0|1`
  是解析结论，`lyric structure lines=L sections=N tagged=T` 是段落真的贴到歌词上的凭据（旧库里不会出现这一行）。

## 频谱是怎么接的

`WasapiLoopback` 在后台线程抓系统混音（loopback）→ 转 float → `core::SpectrumAnalyzer`
（Hann 窗 + FFT + 对数分频 + dB 映射 + 快起慢落平滑）→ 结果放进缓冲，
UI 侧 66ms 的 `DispatcherQueueTimer` 取帧并让 `SpectrumView` 改 Rectangle 高度。
播放条与正在播放页可同时显示（多个 sink，页面卸载时自动注销）。

## 崩溃怎么查（diag.log + /MAP）

发布版**不带 PDB**，WER 只会给一个偏移量，所以 `App::App()` 里先装
`wm::app::InstallCrashLogger()`（`Services/AppPaths.cpp`）：

- **向量化异常处理器**（`AddVectoredExceptionHandler(1, …)`）先看到故障，写一行
  `AV code=… rip=+<rva> fault=… ts=<PE 时间戳> tid=… ui=…` 加一行 `AV stack +<rva> +<rva> …`
  （访问违例记前 12 次，栈上只挑落在 exe 代码段内的字，最多 24 个）；
  `SetUnhandledExceptionFilter` 再兜一层写 `CRASH` 同样的行。两者都只用 Win32 API 直接追加到
  `%LOCALAPPDATA%\w-music\diag.log`，不依赖 CRT。
  会抛但被吞掉的那几类（`EH1` C++ throw / `WT1` 跨线程 / `NC1` 没有注册类 / `STOWED`）用**自己的**
  配额计数：0.1.25 那次闪退 diag.log 里没有 AV 行，就是因为它们和 AV 共用一个计数，
  引擎健康检查在启动时抛的十几次把 4 次的 AV 配额提前吃光了。同一处的重入保护也从全局 bool 改成
  `thread_local`——以前别的线程正写着日志时，这次故障会被整行丢掉（`CRASH reentrant`），
  现在只挡同线程的自我重入；追加写用 `FILE_APPEND_DATA`，本身不需要锁。
- 链接规则带 `/MAP`，产物 `build\w-music.map` 与 exe 是同一次链接。解析：

```powershell
python tools\crash_symbols.py    # 读 diag.log 的故障行，按 map 里最近的导出符号还原调用栈
python tools\crash_symbols.py +bd3ec    # 已知偏移时直接解
```

  `ts=` 对不上就是拿错了 map——先确认 map 的时间戳和 AV 行的时间戳一致。
  **进程死得太快、diag.log 里没有故障行**时，去应用程序日志要 `Application Error`（id 1000）事件：
  它的「故障偏移」就是 exe 内的 RVA，直接喂给上面第二行命令即可（0.1.25 的 `+bd3ec` 这么来的）。

**C++/WinRT 协程参数规则**（0.1.21 修的那次闪退就是它）：协程函数**别用引用参数**。MSVC 把
`T const&` 按引用存进协程帧，而 IDL 方法进来时先过 generated produce shim，shim 里的接口是个临时对象；
第一次 `co_await` 之后再读它就是访问已释放内存。`fire_and_forget` 更直接——调用方（比如 XAML 事件处理函数）
在第一个挂起点就返回了，它的局部变量当场作废。凡是 await 之后还要用的参数一律**按值**
（`CategoryItem category` / `hstring text` / `std::string mid`），帧自己持有引用计数。
`SelectCategoryAsync`（点「本曲库里自动发现的类别」chip 闪退，`category.Note()` 在 await 后读）
就是这条规则的样本，同类写法在 `LoadOnlineLyric` / `ShowAddToPlaylistDialog` /
`DownloadItemsAsync` / `ResolveNet24Tier` / `RunNet24Download` / `ImportFileAsync` / `ScanPathAsync` 一并改了。

**页面订阅进程级单例必须配对 Loaded / Unloaded**（0.1.25 修的那次闪退就是它）：`wm::app::Player()`
是 `static` 单例，活得比任何页面久，而 `{ this, &Page::OnX }` 形式的委托存的是**裸实现指针**，
不会给页面加引用计数。`Frame.Navigate` 默认不缓存页面，离开「正在播放」就把实现对象释放了，
下一次 `RaisePropertyChanged`（进度定时器每个 tick 都发）直接打进野指针——
0xC0000005 at `NowPlayingPage::UpdateTransport`（在曲库里点歌触发，就是因为它在放歌）。
规则：**控件自己的事件**（`Click` / `ItemClick` / `PointerPressed`）在构造函数订阅没问题，
它们和控件同生共死；**订阅单例的一律挪到 `Loaded` 拿 token、`Unloaded` 用 token 退订**
（`RecommendPage` 一直是这么写的，`NowPlayingPage` 以前漏了）。

**输入法注册失败不该带走整个进程**（2026-11-01 界面改版后查出来的）：改版后进程偶发退出，
退出码 `0xC0000409`，WER 记的是 `Application Error 1000`、异常代码 `0xC000027B`
（`STATUS_STOWED_EXCEPTION`）、故障模块 `Microsoft.UI.Xaml.dll`。
不是自己的 bug：微信输入法（WeType TSF）想注册自己的 `IUIManagerEventSink`，
IID `{CD91D690-A7E8-4265-9B38-8BB3BBABA7DE}`，在 TSF 里找不到代理 →
`REGDB_E_PROXYNOTREG`（`0x80040155`）→ XAML 把它 stow 住 → 之后 XAML fail-fast，进程就没了。
`diag.log` 里能看到三行连着出现：`unhandled exception hr=0x80040155`、
紧跟一个 `fault=0000000000000000` 的 `EH1`（XAML 自己的异常传递帧，不是访存错），
最后一行 `unhandled exception hr=0x80040155`。

触发条件是**启动页上有文本输入框**：改版前 `LibraryPage` 一个输入框都没有（搜索框在
「发现音乐」页，那页不是启动页），改版后搜索框（`AutoSuggestBox`）跟着歌单一起搬到了
「我的音乐」——而「我的音乐」正是启动页（`MainWindow.cpp` 里 `NavigateTo(L"library")`），
输入法一上来就挂上去，于是每次启动都可能中招。**修法**在 `App.cpp` 的 `UnhandledException`：
只对 `0x80040155` 这一个 HRESULT 置 `e.Handled(true)`，其余异常照旧终止进程，
真的 bug 还能留下崩溃报告。改完之后连续 5 次启动全部活着，`Application Error` 记录 +0。

`tools\crash-rate.ps1` 是配套的复现夹具：按次起进程、等窗口、等它稳定，记录这一轮
`diag.log` 新增的行、进程是活着还是自己死了、以及新增了几条 WER 记录。
`powershell -File tools\crash-rate.ps1 -Exe <exe> -Runs 5 -SettleSeconds 45`。
**注意**：应用点关闭是「收进托盘」而不是退出，所以夹具收尾只能强杀，
强杀本身会产生一条 `0xC000027B` 的 WER 记录——那是夹具的噪声，不是应用崩了；
判据看的是进程有没有在稳定期里自己死掉。

## 核心层测试

核心层不依赖 WinRT。`just build`（或 `.\build.ps1`）会用 MSVC（`/std:c++20`）把它编译成
`build\test_*.exe` 并直接跑，`just test` 可以只重跑已构建好的这些二进制；
也可以单独用 g++（Linux/WSL 下同样通过）：

```bash
g++ -std=c++17 -I core/include core/src/*.cpp core/src/sqlite3.c core/tests/test_core.cpp -o test_core && ./test_core
# 94 passed, 0 failed
g++ -std=c++17 -I core/include core/src/*.cpp core/src/sqlite3.c core/tests/test_provider.cpp -o test_provider && ./test_provider
# provider: 104 checks, 0 failed
g++ -std=c++17 -I core/include core/src/*.cpp core/src/sqlite3.c core/tests/test_online_sources.cpp -o test_online && ./test_online
# online sources: 146 checks, 0 failed
```

覆盖：FFT（直流/单频峰值定位/非法尺寸）、频谱（高频能量分布、值域、静音衰减）、
LRC（多标签/offset/增强标签/UTF-16/序列化往返）、JSON（嵌套/Unicode/错误输入/round-trip）、
曲库（持久化、重扫不丢统计、歌单增删）、播放队列（四种模式语义）；
在线源引擎（模板渲染、URL 编码、JSON 路径、根数组("$")、嵌套展开、正则提取、HTML 实体、
HTML 与 JSON 两条完整管线、detail 二次解析、限流条数、失败路径）；
QQ 音乐（`QqSource::Lyric` 歌词解析、`QqLoginFlow::Hash33`、二维码上下文解析、`ptuiCB` 轮询状态解析、会话 cookie 拼接）。

## 已知限制 / 下一步

- 封面：目前是统一占位图标，未读取内嵌封面（可用 `StorageFile.GetThumbnailAsync(MusicView)` 填 `TrackItem.Cover`）。
- 下载：三个入口（自定义源批量、QQ 单曲、无损站单曲）统一走 `DownloadQueueService` 并发队列
  （上限 3，在线页底部面板显示每首进度/结果）：支持取消单项或整个队列、失败重试、
  文件级断点续传（写 `<目标>.part` + HTTP Range，服务器不支持时自动从头），队列持久化在
  `%LOCALAPPDATA%\w-music\downloads.json`，重启后未完成项自动续跑、已入库的完成项被跳过；
  适配器有 lyric step 时仍顺带存同名 `.lrc`。在线结果列表还没有封面图。
- 导入/扫描的收尾步骤（刷新歌单计数、落盘）单独记在 `diag.log` 的 `scan tail <步骤> hr=…` 行里：
  它们失败不会再把已经入库的歌报成"导入失败"，状态条会改说"（收尾步骤出错：…）"。
- 曲库已迁移到 SQLite（`%LOCALAPPDATA%\w-music\library.db`，增量写穿，不再整文件重写）：
  首次启动把旧 `library.json` 一次性迁入并改名为 `library.json.migrated.bak` 留作回退；
  数据库损坏时自动改存 `.corrupt.bak` 并从 JSON 副本恢复。`LibraryStore` 仍在 core 层。
- 歌词没有桌面歌词（悬浮窗），可用 `AppWindow` 的 `Presenter` 做 Always-On-Top 小窗。
- 界面改版（2026-11-01，见 [docs/ui-architecture.md](docs/ui-architecture.md)）留下的待办：
  - 「我的音乐」页目前一次列全量曲库，没有分页/虚拟化增量加载的优化；
  - 在线页的三个源（QQ 音乐 / 无损音乐 / 自定义源）共用一套结果行样式，
    音质 chip 与下载按钮在窄窗口下仍会挤；
  - 推荐页的「推荐引擎」卡片默认收起（状态仍写在卡片标题上），没有做成常驻状态条。
- 删掉一个页面后，`build\gen` 里会留下它旧的生成物（`.xbf` / `.xaml.g.h*` / `.g.h`），
  以前会被一起打进包里。`tools/dev-build.ps1` 现在会在 XAML 阶段之后扫一遍：
  名字不在当前页清单/类清单里的生成物直接删掉，部署清单也会跳过不认识的页，
  所以本版的部署清单是 6 个 XBF（App / MainWindow + 4 个页）。
- **构建并行度默认封 8**（`WMUSIC_NINJA_JOBS` 可覆盖）。这台机器 22 核，ninja 按核数跑满时
  Release 模式的 C++/WinRT 单元要提交的内存超过「内存 + 页面文件」能给的上，
  `cl.exe` 会报 `C1060: compiler is out of heap space`——是并行度的事，不是代码的事。
