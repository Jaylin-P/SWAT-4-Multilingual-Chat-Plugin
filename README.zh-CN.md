# SWAT 4 多语言聊天与事件播报客户端插件（`Swat4CnChat`）

[English](README.md) | [简体中文](README.zh-CN.md)

> 由 **SWAT4 中文社区** 制作并开源 — 官方网站：https://swat4.cn

本插件为 **纯客户端独立插件**（`dinput8.dll` + `Swat4CnChat.ini`），**不修改任何游戏地图、脚本（`.u`）或材质（`.utx`）文件**，已安装本插件的玩家可与未安装插件的玩家 **100% 正常局域网 / 互联网联机**（零版本冲突、零 MD5 校验报错）。

## 支持操作系统
- **Windows 10 / Windows 11**（32 位 / 64 位 / ARM64）：**开箱即用**，无需任何额外运行库。
- **Windows 7 SP1 / Windows 8 / Windows 8.1**（32 位 / 64 位）：**完整兼容**（零 Win8+ 系统内核 API 依赖，并针对 Win7 自动将默认字体 `Microsoft YaHei UI` 回退为系统自带的 `Microsoft YaHei` 微软雅黑）。
  - *注：若在极简/未打补丁的旧版 Windows 7 SP1 上提示缺少 `api-ms-win-crt-*.dll`，安装微软官方 **Visual C++ 2015–2022 Redistributable (x86)** 或系统更新 `KB2999226` 即可（大多数日常 Win7 电脑已自带）。*
- **不支持 Windows XP / Vista**。

## 支持的游戏版本与模组
- SWAT 4 原版（1.0 / 1.1）
- SWAT 4：斯氏集团（TSS / `Swat4X.exe`）
- SEF 及其衍生模组、SSF、SAS 等各类模组
- 可与 ReShade / DXVK / dgVoodoo 等第三方 `d3d9.dll` 画质补丁直接共存，无需改名或链式配置。

## 支持语言与核心特性
- **支持几乎所有常用语言**：简体中文、繁体中文、日语、韩语、俄语、德/法/西/葡/波兰语、阿拉伯语、泰语、越南语等完整 Unicode 字符（由 Windows 系统字体自动回退渲染）。
- **原生输入法支持**：窗口化 / 无边框模式下直接弹出系统输入法候选框；独占全屏模式下自动在游戏内绘制高清 D3D9 输入法候选条。
- **零冲突兼容未装插件玩家**：
  - 发送纯英文/数字/符号时按原版明文直发，未装插件的玩家直接正常阅读；
  - 发送中文/多语言时自动采用 `~c:` 紧凑安全编码发送（超长消息自动分片），装了本插件的玩家自动高清还原显示，SWAT4 中文社区网站实时战况公屏也会同步自动解码显示中文！
- **游戏事件播报统一接管**：默认在插件高清聊天框内同步显示游戏原版及模组的全部事件播报（击杀、逮捕、自杀/误杀、进出服、换队、投票、踢人/封禁、任务目标、VIP/拆弹/公文包、服务器公告等），完整保留原版 `[c=RRGGBB]` 阵营配色与粗体，并自动隐藏原版重复行。
- **智能输入法自动防误触**：平时游玩/移动时自动屏蔽系统输入法（防止按 `WASD` / `Shift` 弹出拼音框卡手），只有按 `T` / `Y` 打开聊天框时才自动启用输入法，发完或按 `Esc` 立即自动屏蔽。
- **完整输入体验**：支持 `Ctrl+V` 粘贴、`Ctrl+C`/`X` 复制剪切、方向键移动光标、`↑`/`↓` 调出历史发言、`PageUp`/`PageDown` 与鼠标滚轮翻看历史记录。

## 安装方法（关键：必须放到 `Swat4.exe` / `Swat4X.exe` 所在目录！）

将 **`dinput8.dll`** 和 **`Swat4CnChat.ini`** 复制到游戏主程序目录即可：

1. **玩资料片 TSS / SEF 及其衍生模组 / SSF / SAS 等模组**：
   放到 **`SWAT4\ContentExpansion\System\`**（即 `Swat4X.exe` 所在目录！**注意**：SEF / FR / FRTE 等模组的启动脚本都是调用 `ContentExpansion\System\Swat4X.exe`，所以不要放到 `SEF\System\` 目录）。
2. **玩 SWAT4 原版 1.1**：
   放到 **`SWAT4\Content\System\`**（即 `Swat4.exe` 所在目录）。

## 卸载方法
直接删除对应 `System` 目录下的 `dinput8.dll`（及可选删除 `Swat4CnChat.ini`）即可 100% 还原原版。

## 使用方法
- 进入游戏后，照常按原版聊天键（默认 **`T`** 公屏 / **`Y`** 队聊）即可呼出高清多语言输入框。
- 直接切换中文（或其他语言）输入法打字，按 **`Enter`** 发送，按 **`Esc`** 取消。
- 输入框打开时可用 **`PageUp` / `PageDown`** 或 **鼠标滚轮** 翻看历史消息，用 **`↑` / `↓`** 调出最近发过的消息。

## 配置说明（`Swat4CnChat.ini`）
- `Enabled=1`：总开关（改为 `0` 可临时关闭插件，完全透传原版）。
- `UiLanguage=zh`：界面语言（`zh` 简体中文 / `en` English）。
- `FontName=Microsoft YaHei UI`：渲染字体名称（在 Windows 7 上未安装时会自动回退到 `Microsoft YaHei` 微软雅黑 / `SimHei` / `SimSun`）。
- `FontSize=18`：基础字号（像素，推荐 `16`～`22`）。
- `AutoScaleFont=1`：是否随游戏分辨率自动微调字号（`1` 开启 / `0` 固定像素）。
- `UnifiedChat=1`：是否在高清聊天框统一显示英文/中文/网页聊天（设为 `0` 则只接管多语言消息）。
- `ShowGameEvents=1`：是否在高清聊天框内同步显示游戏事件播报（击杀/逮捕/进退服/换队/投票/任务/公告等，保留原版彩色；设为 `0` 则仅显示聊天）。
- `SuppressVanillaChat=1`：是否隐藏原版聊天栏里已接管的重复行（`~c:` 编码行永远自动隐藏）。
- `PosX=24`：聊天框左边距（像素）。
- `PosYRatio=0.72`：聊天框底部位置占画面高度的比例（`0.15`～`0.92`，默认 `0.72` 位于左下角 HUD 上方）。
- `Width=560`：聊天框基准宽度（像素，以 1920 宽为基准）。
- `AutoScaleWidth=1`：是否随游戏分辨率自适应缩放聊天框宽度与左边距，防止窗口化或低分辨率下聊天框过宽（`1` 开启 / `0` 固定像素）。
- `MaxVisibleLines=9`：同时显示的最大行数（输入状态下可用 `PageUp` / `PageDown` 或鼠标滚轮翻看历史）。
- `FadeSeconds=8`：无新消息后自动淡出秒数（默认 `8` 秒；设为 `0` 则永不淡出）。
- `BgOpacity=0`：输入框与激活态聊天背景不透明度（`0`～`255`；默认 `0` 为全透明无黑底）。
- `AutoDisableIme=1`：未开聊天框时自动屏蔽系统输入法，仅按 `T` / `Y` 打开聊天框时启用（设为 `0` 可关闭）。
- `DebugLog=0`：改为 `1` 后会在同目录生成 `Swat4CnChat.log` 用于排障。

## 常见问题排查（Windows 10 全屏切屏）
- 本插件 `v1.5.7` 已采用**零 COM 代理直挂 + 原生 `EndScene` 绘制架构**：向游戏直接返回原生 `IDirect3D9`/`IDirect3DDevice9`（彻底消除代理壳引用计数错位与设备泄漏，并支持无限次动态虚表重挂，连续切屏聊天框永不消失），`Present()` 完全纯透传（零二次 `BeginScene/EndScene`、绝不介入 `SetRes` 重建首帧、切屏零 `WndProc` 变更），彻底解决 Win10/11 独占全屏 `Alt+Tab` 切屏卡帧问题。
- 若极个别显卡驱动在原版独占全屏下仍受系统“全屏优化（FSO）”影响，可右键 `Swat4X.exe`（或 `Swat4.exe`）→ **属性** → **兼容性** → 勾选 **“禁用全屏优化”**，或改用窗口化 / 无边框窗口模式游玩。

## 预编译版本下载
前往 [GitHub Releases](https://github.com/Jaylin-P/SWAT-4-Multilingual-Chat-Plugin/releases) 直接下载编译好的 `dinput8.dll` 与配置包。

## 从源码编译
完整 C++17 源码位于 `src/` 目录，安装 [Zig](https://ziglang.org/) 后在根目录执行：
```powershell
# 编译英文默认版
.\src\build.ps1 -Lang en

# 编译中文默认版
.\src\build.ps1 -Lang zh
```

## 问题反馈
如在使用过程中遇到任何问题，请发送邮件反馈至 [support@swat4.cn](mailto:support@swat4.cn)（如有辅佐说明的附件，例如截图、`Swat4CnChat.log` 日志等，请一并带上）。

## 开源协议
本项目基于 [MIT License](LICENSE) 开源。
