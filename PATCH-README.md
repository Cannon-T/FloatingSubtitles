# 浮动字幕补丁集（cinematic-fallback 分支）

本分支含四个补丁：`cinematic-fallback`（电影镜头回退）、
`onscreen-clamp`（锚点出画时夹回画面内）、
`dialogue-speaker-name`（对话字幕显示说话人）与
`pua-dragon-fallback` / `pua-dual-subtitle`（龙语 PUA 双通道显示）。

## 补丁四：龙语 PUA 字符回退 (pua-dragon-fallback) + CJK 标签处理

**问题**：ANK / 大学汉化把龙语编码为 Unicode 私用区码位（U+E027–U+E049），
字形只存在于 Scaleform 的 `Dragon_script` SWF 字体里，游戏中显示为假名。
ImGui 自己加载的 TTF 字体没有这些字形，于是浮动字幕里整段龙语变成一串 `?`；
同时 `WrapCJKText()` 逐字符硬切，完全不解析 `<br>` / `<font>` 标签，导致
`<br>` 被当成字面文字显示出来。

**做法**：

1. `Manager.cpp` 新增 `ContainsPrivateUseChars()`；`UpdateSubtitleInfo()` 对含 PUA
   的一般字幕走 `BuildOffscreenSubtitle()` 并 `kSkip`，把**未经修改的原文**交给
   Scaleform 固定底部通道（自带 Dragon_script 字形与 `<br>` 换行，龙语显示假名）。
2. `pua-dual-subtitle`：同一分支额外设置 `kDraw` 并计算可见性/透明度；`Draw()` 对
   含 PUA 的字幕调用新增的 `StripPrivateUseChars()`，丢掉 `<br>` 之前的龙语段
   （或逐字符剔除 PUA 码位），让浮动字幕只显示中文翻译。纯龙语无翻译时跳过浮动绘制。
3. `Subtitles.cpp` 的 `WrapCJKText()` 复用 `SplitText()` 处理 `<br>` 换行，并剥离
   `<font ...>` 等标签，避免中文行里出现字面标签文本。

| 文件 | 改动 |
|---|---|
| `src/Manager.cpp` | 新增 `ContainsPrivateUseChars()` / `StripPrivateUseChars()`；`UpdateSubtitleInfo()` 增 PUA 双通道分支；`DrawProcessedSubtitle()` 改收 `std::string`；`Draw()` 绘制剥离版 |
| `src/Manager.h` | `DrawProcessedSubtitle()` 签名改为 `const std::string&` |
| `src/Subtitles.cpp` | `WrapCJKText()` 改为按 `SplitText()` 分段、剥离标签 |

**验证要点**：龙吼台词底部固定字幕显示假名龙语 + 正确换行（与未浮动时一致），
同时头顶浮动字幕显示中文翻译；两处都不再出现 `????` 或字面 `<br>`；普通中文浮动字幕照常显示。

---

## 补丁三：对话字幕显示说话人 (dialogue-speaker-name)

**问题**：原版两条字幕通道不同。普通字幕走 HUD `ShowSubtitle`，受
`bShowSubtitleSpeakerName` 控制，自带「名字: 台词」；对话字幕走
`DialogueMenu.ShowDialogueText`，原版不带名字。之前 `bDialogueSubtitles=0`，
对话字幕完全交还原版，所以没有名字。浮动字幕的 `bShowSpeakerName` 只作用于
它自己 ImGui 画的头顶字幕，够不着对话框那行。

**做法**：三块现成零件拼起来——

1. `UpdateSubtitleInfo()` 里对 `isDialogueSpeaker` 单独分支：不浮动，走
   `BuildOffscreenSubtitle(..., true)` 并 `kSkip`。位置仍在 DialogueMenu 文本框，
   CCC 的移动黑条功能只搬该文本框，不影响内容。
2. `BuildOffscreenSubtitle()` 的对话分支拼上名字，复用
   `ModAPIHandler::GetReferenceName()`（接 NND 的 `kSubtitles` 命名上下文）与
   `speakerColorU32` 颜色，受现有 `bShowSpeakerName` 开关控制。
3. `HandlesDialogueSubtitles()` 为真时，`DialogueMenu_ProcessMessage` hook 会吞掉
   原版 `showText` 消息，因此只有我们注入的带名字版本，不会重影。

| 文件 | 改动 |
|---|---|
| `src/Manager.cpp` | `UpdateSubtitleInfo()` 增 `isDialogueSpeaker` 分支；`BuildOffscreenSubtitle()` 对话分支拼名字 |

**启用条件**：MOD 的 `bDialogueSubtitles=1`（且原版 `Interface\Skyrim.ini` 的
`bDialogueSubtitles=1`，默认开）。未装 Alternate Conversation Camera（源码里
`!ACCInstalled()` 判断）；装了 CCC（SceneDirector.dll）不受影响。
名字开关沿用 `bShowSpeakerName`，不需要新增 MCM 项。

**验证要点**：玩家与 NPC 对话时，底部字幕前出现带颜色的说话人名字；NPC 之间
闲聊仍走浮动、头顶带名字（若有开）；关掉 `bShowSpeakerName` 后对话名字消失。

---

## 补丁二：锚点出画夹取 (onscreen-clamp)

**问题**：可见性判定用说话者身体（包围球 + 眼/头/躯干/脚射线），但浮动字幕的
绘制锚点是 head node + `fHeadOffset`（默认 20，再乘 `height/128`）。贴脸、俯角
过大、电影特写时，身体仍判 `kVisible`，锚点却投影到画面外（y 为负 / 超出上下
左右）。旧代码只拦相机背后的点（`zDepth < 0`），不夹取屏幕坐标，于是文字画在
画面外被裁掉；又因判 `kVisible` 不会走离屏回退 → 底部位移也没有 → 两头落空。

**做法**：在 `DrawProcessedSubtitle()` 里，字幕已折行后、绘制前，按真实行宽与
行数把 `params.pos` 夹到可视区内（留 8px 或 2% 边距）。界内是 no-op，只有锚点
出画才被拉回边缘；保留浮动设计，不改成固定位置。

| 文件 | 改动 |
|---|---|
| `src/Manager.cpp` | 新增 `ClampSubtitlePos()`；`DrawProcessedSubtitle()` 改按值传 ScreenParams 并在绘制前夹取 |
| `src/Manager.h` | `DrawProcessedSubtitle()` 签名改为按值传参 |

**验证要点**：贴脸看 NPC 脚、相机大俯角、准星不在头顶时，字幕仍贴在画面上边缘
附近可见，不再消失；正常距离下位置与打补丁前完全一致。

---

# 补丁一：电影镜头回退 (cinematic-fallback)

## 这个补丁做什么

Cinematic Conversation Camera（SceneDirector.dll）在拍摄 NPC 之间聊天时，会把全局标志
`PhotoMode_IsActive` 拉到 1，拍摄结束还原。本补丁让浮动字幕在检测到该标志为 1 时，
把通用字幕（general subtitles，即 NPC 之间的聊天）交还给原版 HUD，显示固定在屏幕底部，
而不是浮在 NPC 头顶——这样特写镜头下字幕不会飞出画面。

- 玩家和 NPC 的对话字幕（dialogue）不受影响，本来就是原版固定位置。
- 没装 CCC / 没在拍摄时，标志为 0，补丁完全不介入，行为与官方原版一致。
- 可随时关闭：MCM 里新增开关 `Cinematic Fallback`（电影镜头回退），或直接改 INI `bCinematicFallback=0`。

## 改动文件

| 文件 | 改动 |
|---|---|
| `src/Manager.cpp` | 新增 `IsCinematicSceneActive()`；`ShowGeneralSubtitles()` 开头加回退判断；读取新开关 |
| `src/Manager.h` | `StoredSettings` 增 `cinematicFallback` 字段 |
| `Skyrim/Data/MCM/Config/FloatingSubtitles/config.json` | 增加 MCM 开关项 |
| `Skyrim/Data/MCM/Config/FloatingSubtitles/settings.ini` | 增加 `bCinematicFallback = 1` |
| `Skyrim/Data/Interface/Translations/FloatingSubtitles_{ENGLISH,CHINESE}.txt` | 增加开关的显示文本 |

独立补丁文件：`../cinematic-fallback.patch`（`git apply` 可用）。

## 构建（需要 C++ 工具链）

本机当前**没有** Visual Studio / CMake / vcpkg，无法本地编译。两条路：

### 路线 A：GitHub Actions 云端编译（推荐，最省事）

本仓库自带 `.github/workflows/main.yml`，push 后自动编译 SE/AE 并打包成 FOMOD。

1. 在 GitHub 上 fork `powerof3/FloatingSubtitles`。
2. 把本目录改动推到 fork 的任意分支：
   ```
   git remote add myfork https://github.com/<你的账号>/FloatingSubtitles.git
   git push myfork HEAD:cinematic-fallback
   ```
3. 打开 fork 的 Actions 页，等 `Main` 工作流跑完，在 Artifacts 下载打包好的 7z。
4. 从 7z 里取 **SE 1.5.97** 那份 `po3_FloatingSubtitles.dll`。

### 路线 B：本地编译

需要 Visual Studio 2022（含 C++ 桌面开发）、CMake、vcpkg。

```
git clone --recursive https://github.com/powerof3/FloatingSubtitles.git
cd FloatingSubtitles
# 把本补丁的 6 个文件覆盖进去（或 git apply ../cinematic-fallback.patch）
cmake --preset vs2022-se
cmake --build --preset vs2022-se
```

产物在 `build-se/Release/po3_FloatingSubtitles.dll`。

## 安装到 MO2

1. 只替换 DLL：`D:\iniRePather-Skyrim\mods\[MY]浮动字幕-Floating Subtitles\SKSE\Plugins\po3_FloatingSubtitles.dll`
   （先备份原 DLL）。覆盖后为保险可删掉同目录的 `.pdb`。
2. 把补丁自带的 `Skyrim\Data\MCM\Config\FloatingSubtitles\{config.json,settings.ini}` 和
   `Interface\Translations\FloatingSubtitles_*.txt` 覆盖到 mod 对应目录。
   - 注意：实际生效的用户配置在 `overwrite\MCM\Settings\FloatingSubtitles.ini`，
     那里没有 `bCinematicFallback` 时会用默认值 1（开）。想关就在 MCM 里关，或往那份 ini 的
     `[Settings]` 下加一行 `bCinematicFallback=0`。
3. 启用该 mod，保留 `bGeneralSubtitles=1`、`bShowSpeakerName=1`；要显示对话字幕说话人
   需把 `bDialogueSubtitles=1`（在 `overwrite\MCM\Settings\FloatingSubtitles.ini`，并确认原版
   `Skyrim.ini` 的 `[Interface]` 里 `bDialogueSubtitles=1`，默认开）。电影镜头那边
   `bFilmScenesAuto` 按你想要设置。
4. 进游戏测试：站定看两 NPC 聊天被拍时，字幕应显示在屏幕底部固定位置而不是头顶；
   拍摄结束字幕应回到头顶。MCM 里可切换开关对比。

## 验证过的事实

- `PhotoMode_IsActive` 由 CCC 源码 `src/Scene/OverlaySignal.cpp` 确认：拍摄他人对话时 raise 到 1，
  结束还原；未装 Photo Mode 时在内存中自建，不写插件/存档。
- CCC 只导出标准 SKSE 入口，无状态查询 API，故采用读取全局标志的方式。
- `RE::TESForm::LookupByEditorID<T>(const std::string_view&)` 在目标 CommonLib fork 的
  `include/RE/T/TESForm.h` 中确认存在。
- 回退机制来自浮动字幕源码自身：`HandlesGeneralSubtitles()` 为 false 时不 `kIgnore`，
  原版字幕消息放行到固定位置；同时 `SkipRender()` 跳过浮动渲染，不会双重显示。

## 风险

- 这是给 1.5.97 写的第三方补丁，未实机运行验证（本机无编译环境）。
- 浮动字幕本身在 1.5.97 有两条未修的崩溃报告；装前备份存档。
